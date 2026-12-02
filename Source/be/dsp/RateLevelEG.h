/*
  ==============================================================================
    RateLevelEG.h
    Four-time / four-level envelope used by the FM operators of the DX7
    algorithm set.

      Idle → [Onset: 0 → L4 over G, only if L4 > 0] → Seg1 (→ L1 over T1)
           → Seg2 (→ L2 over T2) → Seg3 (→ L3 over T3) → Hold (L3)
      noteOff → Release (current value → L4 over T4)
           → [Tail: L4 → 0 over G, only if L4 > 0] → Idle

    Times are segment durations in seconds (like juce::ADSR decay/release),
    levels are linear 0..1, segments are straight lines. G is a fixed 5 ms
    glide that keeps L4 > 0 and Hold-level changes free of steps.

    Each straight piece is evaluated as start + delta * (k / N) from an integer
    sample counter, so rounding never accumulates over long segments.

    Changing a parameter of the running segment re-plans the rest of it from
    the current value, keeping the fraction already completed. A remainder of
    1 ms or more is never shortened below 1 ms; a remainder already under 1 ms
    is never lengthened, so a target change in a segment's last samples
    completes within those samples. Hold-level (L3) changes glide over G.
    Real-time safe: fixed size, no allocation, no locks.
    Namespace: rdh::synth.
  ==============================================================================
*/

#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>

namespace rdh::synth {

class RateLevelEG
{
public:
    struct Params
    {
        float time[4]  { 0.001f, 0.001f, 0.2f, 0.3f };   // T1..T4, seconds
        float level[4] { 1.0f,   1.0f,   0.7f, 0.0f };   // L1..L4
    };

    enum class Stage : std::uint8_t { Idle, Onset, Seg1, Seg2, Seg3, Hold, Release, Tail };

    static constexpr float kGlideSeconds = 0.005f;
    static constexpr float kMinSeconds   = 0.001f;
    static constexpr float kMaxSeconds   = 10.0f;
    static constexpr float kZeroLevel    = 1.0e-4f;   // L4 below this counts as 0

    void prepare (double osRate) noexcept
    {
        rate = osRate > 0.0 ? osRate : 44100.0;
        nMin = std::max (1, (int) std::lround (kMinSeconds * rate));
        reset();
    }

    void reset() noexcept
    {
        stage = Stage::Idle;
        env   = 0.0f;
        k = n = nFull = 0;
        p0 = 0.0f;
    }

    // Block-rate. Sanitises the input, then re-plans the running segment only
    // when its own time or target level changed.
    void setParams (const Params& raw) noexcept
    {
        const Params defaults;
        Params np;
        for (int i = 0; i < 4; ++i)
        {
            const float t = std::isfinite (raw.time[i])  ? raw.time[i]  : defaults.time[i];
            const float l = std::isfinite (raw.level[i]) ? raw.level[i] : defaults.level[i];
            np.time[i]  = std::clamp (t, kMinSeconds, kMaxSeconds);
            np.level[i] = std::clamp (l, 0.0f, 1.0f);
        }
        if (np.level[3] < kZeroLevel)
            np.level[3] = 0.0f;

        const Params old = params;
        params = np;

        switch (stage)
        {
            case Stage::Onset:   replanIfChanged (kGlideSeconds, kGlideSeconds, old.level[3], np.level[3]); break;
            case Stage::Seg1:    replanIfChanged (old.time[0], np.time[0], old.level[0], np.level[0]); break;
            case Stage::Seg2:    replanIfChanged (old.time[1], np.time[1], old.level[1], np.level[1]); break;
            case Stage::Seg3:    replanIfChanged (old.time[2], np.time[2], old.level[2], np.level[2]); break;
            case Stage::Release: replanIfChanged (old.time[3], np.time[3], old.level[3], np.level[3]); break;
            case Stage::Hold:
                if (! same (np.level[2], old.level[2]))
                    beginPiece (np.level[2], lengthFor (kGlideSeconds));
                break;
            case Stage::Tail:    // target is always 0: L4 changes are ignored
            case Stage::Idle:
                break;
        }
    }

    void noteOn() noexcept
    {
        if (stage == Stage::Idle)
        {
            env = 0.0f;
            if (params.level[3] > 0.0f)
            {
                beginSegment (Stage::Onset, params.level[3], kGlideSeconds);
                return;
            }
        }
        beginSegment (Stage::Seg1, params.level[0], params.time[0]);
    }

    void noteOff() noexcept
    {
        if (stage == Stage::Idle || stage == Stage::Release || stage == Stage::Tail)
            return;
        beginSegment (Stage::Release, params.level[3], params.time[3]);
    }

    bool  isActive() const noexcept { return stage != Stage::Idle; }
    Stage getStage() const noexcept { return stage; }

    float getNextSample() noexcept
    {
        switch (stage)
        {
            case Stage::Idle:
                return 0.0f;

            case Stage::Hold:
                if (k < n)
                    advance();
                return env;

            case Stage::Onset:
            case Stage::Seg1:
            case Stage::Seg2:
            case Stage::Seg3:
            case Stage::Release:
            case Stage::Tail:
                advance();
                return env;
        }
        return env;
    }

private:
    // Exact comparison on purpose: only an actual parameter change re-plans.
    static bool same (float a, float b) noexcept { return std::equal_to<float>() (a, b); }

    int lengthFor (float seconds) const noexcept
    {
        return std::max (nMin, (int) std::lround ((double) seconds * rate));
    }

    void beginPiece (float target, int length) noexcept
    {
        start  = env;
        goal   = target;
        delta  = target - env;
        k      = 0;
        n      = std::max (1, length);
        invN   = 1.0f / (float) n;
    }

    void beginSegment (Stage s, float target, float seconds) noexcept
    {
        stage = s;
        nFull = lengthFor (seconds);
        p0    = 0.0f;
        beginPiece (target, nFull);
    }

    // Keeps the completed fraction p of the segment; the rest takes
    // (1 − p) of the new duration, but at least what the 1 ms floor allows
    // without lengthening a remainder already shorter than 1 ms.
    void replanIfChanged (float oldTime, float newTime, float oldTarget, float newTarget) noexcept
    {
        if (same (oldTime, newTime) && same (oldTarget, newTarget))
            return;
        const float p        = p0 + ((float) k / (float) n) * (1.0f - p0);
        const int   newFull  = lengthFor (newTime);
        const int   byShare  = (int) std::lround ((double) newFull * (1.0 - (double) p));
        const int   floorLen = std::min (nMin, n - k);
        p0    = p;
        nFull = newFull;
        beginPiece (newTarget, std::max (1, std::max (floorLen, byShare)));
    }

    void advance() noexcept
    {
        if (++k >= n)
        {
            env = goal;
            endPiece();
        }
        else
        {
            env = start + delta * ((float) k * invN);
        }
    }

    void endPiece() noexcept
    {
        switch (stage)
        {
            case Stage::Onset:   beginSegment (Stage::Seg1, params.level[0], params.time[0]); break;
            case Stage::Seg1:    beginSegment (Stage::Seg2, params.level[1], params.time[1]); break;
            case Stage::Seg2:    beginSegment (Stage::Seg3, params.level[2], params.time[2]); break;
            case Stage::Seg3:    stage = Stage::Hold; k = n; break;
            case Stage::Hold:    k = n; break;      // Hold-level glide finished
            case Stage::Release:
                if (params.level[3] > 0.0f) beginSegment (Stage::Tail, 0.0f, kGlideSeconds);
                else                        reset();
                break;
            case Stage::Tail:    reset(); break;
            case Stage::Idle:    break;
        }
    }

    Params params;
    double rate  = 44100.0;
    int    nMin  = 44;
    Stage  stage = Stage::Idle;
    float  env   = 0.0f;
    // current straight piece
    float  start = 0.0f, goal = 0.0f, delta = 0.0f, invN = 1.0f;
    int    k = 0, n = 0;
    // running segment: nominal length and fraction completed when the piece began
    int    nFull = 0;
    float  p0    = 0.0f;
};

} // namespace rdh::synth
