/*
  ==============================================================================
    AutoReduce.h
    CPU auto reduce: overload detection and the reduction stages.
    Plain C++17 (no JUCE) so it can be unit-tested on its own.

      OverloadDetector     sums processBlock calls into windows and reports
                           warning / overloaded / the overload event.
      AutoReduceController the stage (oversampling cap, voice limit) and the
                           recovery with its back-off.

    Both are driven by the processor on the audio thread; neither allocates,
    locks or logs.
  ==============================================================================
*/

#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace rdh::synth {

//==============================================================================
class OverloadDetector
{
public:
    static constexpr double kWarnLoad          = 0.8;   // a window above this warns
    static constexpr int    kWindowsToOverload = 10;    // consecutive warning windows
    static constexpr double kLowLoad           = 0.5;   // a window at or below this counts towards recovery

    // The window is the prepared block size, kept between 1 ms and 20 ms so
    // that hosts splitting blocks or passing a huge maximum still give a
    // sensible buffer period.
    static int windowSamplesFor (double sampleRate, int samplesPerBlock) noexcept
    {
        const int lo = (int) std::ceil  (sampleRate / 1000.0);
        const int hi = (int) std::floor (sampleRate / 50.0);
        return std::max (lo, std::min (samplesPerBlock, hi));
    }

    void prepare (double sampleRate, int windowSamples) noexcept
    {
        sr     = sampleRate > 0.0 ? sampleRate : 44100.0;
        target = std::max (1, windowSamples);
        clear();
        warning  = false;
        lastLoad = 0.0;
    }

    // Forgets the window being filled, the warning run, the overloaded state
    // and the low-load count: counting restarts with the next call.
    void clear() noexcept
    {
        accSeconds = 0.0;
        accSamples = 0;
        run        = 0;
        overloaded = false;
        lowSamples = 0;
    }

    // clear() and the warning too (prepare, release, offline, a reset).
    void reset() noexcept
    {
        clear();
        warning = false;
    }

    // One processBlock call. Returns true when this call completes a window
    // that enters the overloaded state (the overload event).
    bool addCall (double seconds, int numSamples) noexcept
    {
        if (numSamples <= 0)
            return false;

        accSeconds += seconds;
        accSamples += numSamples;
        if (accSamples < target)
            return false;

        const std::int64_t n    = accSamples;
        const double       load = accSeconds / ((double) n / sr);
        accSeconds = 0.0;
        accSamples = 0;
        if (! std::isfinite (load))
            return false;   // the window is discarded

        lastLoad = load;
        ++windows;
        lowSamples = (load <= kLowLoad) ? lowSamples + n : 0;

        if (load > kWarnLoad)
        {
            warning = true;
            if (run < kWindowsToOverload)
                ++run;
            if (run >= kWindowsToOverload && ! overloaded)
            {
                overloaded = true;
                return true;
            }
            return false;
        }

        warning    = false;
        run        = 0;
        overloaded = false;
        return false;
    }

    bool         isWarning()       const noexcept { return warning; }
    bool         isOverloaded()    const noexcept { return overloaded; }
    std::int64_t getLowLoadSamples() const noexcept { return lowSamples; }
    double       getLastLoad()     const noexcept { return lastLoad; }
    std::uint64_t getWindowCount()  const noexcept { return windows; }   // finite windows so far

private:
    double       sr         = 44100.0;
    int          target     = 512;
    double       accSeconds = 0.0;
    std::int64_t accSamples = 0;
    int          run        = 0;
    bool         warning    = false;
    bool         overloaded = false;
    std::int64_t lowSamples = 0;
    double       lastLoad   = 0.0;
    std::uint64_t windows   = 0;
};

//==============================================================================
struct ReductionStage
{
    int osCap;        // highest oversampling ratio allowed
    int voiceLimit;   // highest number of sounding voices

    bool operator== (const ReductionStage& o) const noexcept { return osCap == o.osCap && voiceLimit == o.voiceLimit; }
    bool operator!= (const ReductionStage& o) const noexcept { return ! (*this == o); }
};

//==============================================================================
// Stages 0 (none) to 4: the oversampling ratio first, then the voice limit.
// A stage with the same effect as the one before it at this sample rate is
// skipped both ways, so the current stage is always the lowest stage with
// its effect. A stage change is "pending" from the request until the
// processor reports it applied (markApplied); meanwhile nothing else is
// decided.
//
// Recovery: when every window has stayed at or below the low load for the
// current wait, go back one stage. Back-off, on a clock of samples whose
// origin is the last recovery: going up again within 30 s doubles the next
// wait and counts one quick re-escalation; 30 s without one restore the 5 s
// wait and a count of 0; at 3 quick re-escalations automatic recovery stops
// until the next reset.
class AutoReduceController
{
public:
    static constexpr int    kNumStages          = 5;
    static constexpr double kBaseWaitSeconds    = 5.0;
    static constexpr double kQuickWindowSeconds = 30.0;
    static constexpr int    kQuickLimit         = 3;

    static constexpr ReductionStage kStages[kNumStages] = { { 4, 16 }, { 2, 16 }, { 1, 16 }, { 1, 12 }, { 1, 8 } };

    enum class Change { None, Up, Down };

    void prepare (double sampleRate, int naturalOsRatio) noexcept
    {
        sr      = sampleRate > 0.0 ? sampleRate : 44100.0;
        natural = std::max (1, naturalOsRatio);
        reset();
    }

    // Stage 0, nothing pending, back-off forgotten.
    void reset() noexcept
    {
        stage           = 0;
        pending         = false;
        waitSeconds     = kBaseWaitSeconds;
        quickCount      = 0;
        tracking        = false;
        sinceRecovery   = 0;
        recoveryStopped = false;
    }

    // The wait differs from the base only while quickCount > 0.
    bool isAtRest() const noexcept
    {
        return stage == 0 && ! pending && quickCount == 0 && ! tracking && ! recoveryStopped;
    }

    ReductionStage effectiveOf (int s) const noexcept
    {
        const auto& k = kStages[s];
        return { std::min (natural, k.osCap), k.voiceLimit };
    }

    ReductionStage effective() const noexcept { return effectiveOf (stage); }

    int stageUp() const noexcept
    {
        for (int t = stage + 1; t < kNumStages; ++t)
            if (effectiveOf (t) != effectiveOf (stage))
                return t;
        return -1;
    }

    int stageDown() const noexcept
    {
        for (int t = stage - 1; t >= 0; --t)
            if (effectiveOf (t) != effectiveOf (stage))
            {
                while (t > 0 && effectiveOf (t - 1) == effectiveOf (t))
                    --t;
                return t;
            }
        return -1;
    }

    // Once per real-time block, after the detector has seen the block.
    Change onBlockEnd (int numSamples, bool overloadEvent, std::int64_t lowLoadSamples) noexcept
    {
        if (numSamples > 0 && tracking)
        {
            sinceRecovery += numSamples;
            if ((double) sinceRecovery > kQuickWindowSeconds * sr)
            {
                tracking    = false;
                waitSeconds = kBaseWaitSeconds;
                quickCount  = 0;
            }
        }

        if (pending)
            return Change::None;

        if (overloadEvent)
        {
            const int up = stageUp();
            if (up < 0)
                return Change::None;
            if (tracking)
            {
                waitSeconds *= 2.0;
                if (++quickCount >= kQuickLimit)
                    recoveryStopped = true;
                tracking = false;
            }
            stage   = up;
            pending = true;
            return Change::Up;
        }

        if (stage > 0 && ! recoveryStopped
            && lowLoadSamples >= (std::int64_t) std::llround (waitSeconds * sr))
        {
            const int down = stageDown();
            if (down < 0)
                return Change::None;
            stage         = down;
            pending       = true;
            tracking      = true;
            sinceRecovery = 0;
            return Change::Down;
        }
        return Change::None;
    }

    void markApplied() noexcept { pending = false; }

    int    getStage()          const noexcept { return stage; }
    bool   isPending()         const noexcept { return pending; }
    bool   isRecoveryStopped() const noexcept { return recoveryStopped; }
    double getWaitSeconds()    const noexcept { return waitSeconds; }
    int    getQuickCount()     const noexcept { return quickCount; }

private:
    double       sr              = 44100.0;
    int          natural         = 4;
    int          stage           = 0;
    bool         pending         = false;
    double       waitSeconds     = kBaseWaitSeconds;
    int          quickCount      = 0;
    bool         tracking        = false;
    std::int64_t sinceRecovery   = 0;
    bool         recoveryStopped = false;
};

} // namespace rdh::synth
