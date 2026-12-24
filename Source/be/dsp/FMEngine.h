/*
  ==============================================================================
    FMEngine.h
    DX-style FM engine.
      Phase 1: 2-OP, fixed OP2(mod) → OP1(carrier).
      Phase 2: 4-OP, 4 selectable algorithms, OP4 feedback, wavetable
               oscillator, Key Scaling, ADSR change guard.
      Phase 3: selectable algorithm set — the original 4 (default, unchanged)
               or the 6-OP DX7 set of 32 (Dx7Algorithms.h). The DX7 set uses
               a four-time / four-level envelope per operator (RateLevelEG.h)
               instead of the ADSR.
    Anti-aliasing: 4× oversampling at ≤48 kHz, 2× at ≤96 kHz, 1× above,
    brought down with a half-band filter per halving (FMDecimator).
    CPU auto reduce may cap the ratio lower; the envelopes then keep running
    at the ratio the sample rate selects.
    Namespace: rdh::synth.
    
  ==============================================================================
*/

#pragma once
#include <JuceHeader.h>
#include "WaveTable.h"
#include "Envelope.h"
#include "Dx7Algorithms.h"
#include "RateLevelEG.h"
#include "GlidedValues.h"
#include <array>
#include <cmath>
#include <limits>

// Keeps code that runs only under the CPU auto reduce out of the per-sample
// hot path (see FMEngine::processSampleSlow).
#if defined (_MSC_VER)
 #define RDH_NOINLINE __declspec (noinline)
#else
 #define RDH_NOINLINE __attribute__ ((noinline))
#endif

namespace rdh::synth {

//==============================================================================
struct OperatorParams
{
    float ratio    = 1.0f;   // 0.50 – 32.00
    float detune   = 0.0f;   // cents, -100 – +100
    float level    = 0.5f;   // 0.0 – 1.0 (output amplitude / modulation index)
    float attack   = 0.001f; // seconds
    float decay    = 0.2f;
    float sustain  = 0.5f;
    float release  = 0.3f;
    float velSens  = 0.5f;   // velocity sensitivity 0.0 – 1.0
    float keyScale = 0.0f;   // level key scaling 0.0 (off) – 1.0
};

//==============================================================================
// Brings the oversampled output down to the sample rate: a half-band filter
// for each halving, made of two all-pass branches (the elliptic design; one
// multiplication per coefficient and output sample). Whatever would fold below
// 20 kHz (at 44.1 kHz; in proportion at other rates) is at least 90 dB down.
// The plain average it replaces took only 10 to 20 dB off high partials. A
// one-zero filter at the end gives the treble the average's level (within
// 0.4 dB up to 20 kHz), so that existing sounds keep their tone. It decays
// through denormal numbers unless the caller turns them off (processBlock does).
//==============================================================================
class FMDecimator
{
public:
    void reset() noexcept { *this = {}; }

    // Nothing to hear is left in it (looked at once a block, by isActive); with
    // halvingsRun false only align counts.
    bool quiet (bool halvingsRun) const noexcept
    {
        float m = std::abs (in1) + std::abs (in2) + std::abs (out1) + std::abs (out2);
        if (halvingsRun)
        {
            m = juce::jmax (m, std::abs (last));
            for (float v : firstA)  m = juce::jmax (m, std::abs (v));
            for (float v : firstB)  m = juce::jmax (m, std::abs (v));
            for (float v : secondA) m = juce::jmax (m, std::abs (v));
            for (float v : secondB) m = juce::jmax (m, std::abs (v));
        }
        return ! (m >= 1.0e-4f);     // true for a NaN too: it must not keep a voice for ever
    }

    // How much later than the average's the output is, in samples (at low
    // frequencies). The operators start this much ahead, so that the FM keeps
    // its place against the oscillators.
    static constexpr double headStart (int ratio) noexcept { return ratio == 4 ? 4.4911 : ratio == 2 ? 1.4861 : 0.0; }

    // x: the `ratio` samples (4, 2 or 1) of one output sample, oldest first.
    forcedinline float process (const float* x, int ratio) noexcept
    {
        const float y = halvings (x, ratio);
        return ratio == 4 ? align (y) : y;
    }

    // A second-order all-pass that evens out the delay of the 4 to 1 filter:
    // with it, and the head start, the output keeps the average's phase within
    // 2.5 degrees up to 15 kHz at 44.1 kHz, so that the FM adds up with an
    // oscillator of the same pitch as before. From 88.2 kHz the 2 to 1 filter
    // alone comes within 4 degrees.
    forcedinline float align (float x) noexcept
    {
        const float y = 0.052088193f * (x - out2) - 0.314826721f * (in1 - out1) + in2;
        in2 = in1;    in1 = x;
        out2 = out1;  out1 = y;
        return y;
    }

    // process without align.
    forcedinline float halvings (const float* x, int ratio) noexcept
    {
        if (ratio == 4)
        {
            const float early = halve (x[0], x[1], kFirstA, kFirstB, firstA, firstB);
            const float late  = halve (x[2], x[3], kFirstA, kFirstB, firstA, firstB);
            return treble (halve (early, late, kSecondA, kSecondB, secondA, secondB), 0.156f, 0.25f);
        }
        if (ratio == 2)
            return treble (halve (x[0], x[1], kSecondA, kSecondB, secondA, secondB), 0.125f, 0.5f);
        return x[0];
    }

private:
    // A chain of first-order all-pass sections at the output rate. d holds the
    // last input of each section, then the last output.
    template <size_t N>
    static forcedinline float branch (float x, const float (&a)[N], float (&d)[N + 1]) noexcept
    {
        for (size_t i = 0; i < N; ++i)
        {
            const float y = (x - d[i + 1]) * a[i] + d[i];
            d[i] = x;
            x = y;
        }
        d[N] = x;
        return x;
    }

    // Two samples to one; the gain of 2 is taken out in treble().
    template <size_t A, size_t B>
    static forcedinline float halve (float early, float late, const float (&a)[A], const float (&b)[B],
                                     float (&da)[A + 1], float (&db)[B + 1]) noexcept
    {
        return branch (late, a, da) + branch (early, b, db);
    }

    forcedinline float treble (float x, float c, float gain) noexcept
    {
        const float y = (x + c * last) * (gain / (1.0f + c));
        last = x;
        return y;
    }

    // First halving (4 to 2): flat to 20 kHz, -96 dB from 68.2 kHz at 176.4 kHz.
    // Second (2 to 1): flat to 20 kHz, -91 dB from 24.1 kHz at 88.2 kHz.
    static constexpr float kFirstA[]  = { 0.066374827f, 0.675123611f };
    static constexpr float kFirstB[]  = { 0.274208605f };
    static constexpr float kSecondA[] = { 0.047668043f, 0.343093383f, 0.674728251f, 0.937005924f };
    static constexpr float kSecondB[] = { 0.174489415f, 0.516950860f, 0.812016322f };

    float firstA[3] {}, firstB[2] {}, secondA[5] {}, secondB[4] {};
    float last = 0.0f;
    float in1 = 0.0f, in2 = 0.0f, out1 = 0.0f, out2 = 0.0f;   // align
};

//==============================================================================
// Single FM Operator: wavetable sine oscillator + independent ADSR.
// Output (scaled by env·velocity·level·keyScale) doubles as the modulation
// signal fed into other operators' phase (in cycles). ADSR runs at the
// oversampled rate so time constants are preserved.
//==============================================================================
// Hot-only state. The cold config (OperatorParams + the ADSR change-detection
// guard) lives in FMEngine::opCold so the per-sample hot footprint is smaller and
// the active operators pack into fewer cache lines (in-host cold-cache mitigation).
// Arithmetic in process() is unchanged → bit-exact (verified by RdhRender PCM MD5).
class FMOperator
{
public:
    void prepare (double osRate)
    {
        adsr.setSampleRate (osRate);
        reset();
    }

    // Cold path (FMEngine, message thread): push ADSR config when it changes.
    void setADSR (const juce::ADSR::Parameters& ap) { adsr.setParameters (ap); }

    // Level/keyScale → precomputed hot gain (bit-exact = level * keyScaleFactor).
    void  setLevel (float level) noexcept { levelVal = level; levelKey = levelVal * keyScaleFactor; }
    float getLevel() const noexcept       { return levelVal; }

    // startPhase: in [0, 1).
    void noteOnHot (float vel, double phaseIncrement, float keyScaleFac, float level, double startPhase) noexcept
    {
        velocity       = vel;
        setPhaseInc (phaseIncrement);
        keyScaleFactor = keyScaleFac;
        levelVal       = level;
        levelKey       = levelVal * keyScaleFactor;   // bit-exact: level * keyScale
        phase          = startPhase;
        prevOut1 = prevOut2 = 0.0f;
        adsr.noteOn();
    }

    // Same per-note setup as noteOnHot, for operators whose envelope is
    // supplied from outside (DX7 set): the ADSR is not started.
    void noteOnHotNoEnv (float vel, double phaseIncrement, float keyScaleFac, float level, double startPhase) noexcept
    {
        velocity       = vel;
        setPhaseInc (phaseIncrement);
        keyScaleFactor = keyScaleFac;
        levelVal       = level;
        levelKey       = levelVal * keyScaleFactor;
        phase          = startPhase;
        prevOut1 = prevOut2 = 0.0f;
    }

    // Auto reduce: advances the ADSR without using the values, so that it
    // keeps its time base while fewer oversampled samples are processed.
    void skipEnvelope (int n) noexcept
    {
        for (int i = 0; i < n; ++i)
            adsr.getNextSample();
    }

    void noteOff() { adsr.noteOff(); }
    void reset()   { adsr.reset(); phase = 0.0; prevOut1 = prevOut2 = 0.0f; }
    bool isActive() const { return adsr.isActive(); }
    const Envelope& envelope() const noexcept { return adsr; }

    // Block-rate pitch/ratio modulation writes the scaled
    // increment; hot layout unchanged. Same audio thread as process() — no race.
    // Only its fraction is kept (exact; below 1 the increment itself): a sine is
    // the same after whole cycles, and the one subtraction in advancePhase()
    // then keeps the phase in [0, 1). A high note at a high ratio steps by more
    // than a cycle, and a phase that grows loses its fraction in process()'s
    // single precision.
    void setPhaseInc (double inc) noexcept { phaseInc = inc - std::floor (inc); }

    // By any number of cycles; the phase stays in [0, 1).
    void shiftPhase (double cycles) noexcept
    {
        phase += cycles;
        phase -= std::floor (phase);
    }

    float prevAvg() const noexcept { return (prevOut1 + prevOut2) * 0.5f; }

    // Unified process: modCycles = phase modulation input in cycles (incl. feedback).
    // forcedinline: called per operator per oversampled sample. Left to the
    // compiler, one more test in FMEngine::processSample's dispatch was
    // enough to move it out of line in builds without link-time optimisation
    // (about +9% instructions in a 16-voice FM render with Apple clang).
    forcedinline float process (float modCycles) noexcept
    {
        const float env = adsr.getNextSample();
       #ifdef RDH_ENGINE_PROBES
        probeEnv = env; ++probeCalls;
       #endif
        const float s   = wtSine (wrap01 (static_cast<float> (phase) + modCycles));
        advancePhase();
        const float o   = s * env * velocity * levelKey;   // = velocity*(level*keyScale): bit-exact
        prevOut2 = prevOut1;
        prevOut1 = o;
        return o;
    }

    // process() with the envelope value supplied by the caller; identical
    // arithmetic otherwise.
    forcedinline float processWithEnv (float modCycles, float env) noexcept
    {
       #ifdef RDH_ENGINE_PROBES
        probeEnv = env; ++probeCalls;
       #endif
        const float s   = wtSine (wrap01 (static_cast<float> (phase) + modCycles));
        advancePhase();
        const float o   = s * env * velocity * levelKey;
        prevOut2 = prevOut1;
        prevOut1 = o;
        return o;
    }

   #ifdef RDH_ENGINE_PROBES
    // Engine test only: the envelope value of the last processed sample,
    // processed samples, phase and increment.
    float         probeEnv   = 0.0f;
    std::uint64_t probeCalls = 0;
    double getPhase()    const noexcept { return phase; }
    double getPhaseInc() const noexcept { return phaseInc; }
    void   probeNudge (double d) noexcept { phase += d; }
   #endif

private:
    void advancePhase() noexcept
    {
        phase += phaseInc;
        if (phase >= 1.0) phase -= 1.0;
    }

    Envelope   adsr;
    double     phase          = 0.0;
    double     phaseInc       = 0.0;
    float      velocity       = 1.0f;
    float      keyScaleFactor = 1.0f;
    float      levelVal       = 0.5f;   // mirror of OperatorParams::level (per-block automation)
    float      levelKey       = 0.5f;   // = levelVal * keyScaleFactor (per-sample gain)
    float      prevOut1       = 0.0f;
    float      prevOut2       = 0.0f;
};

//==============================================================================
// FMEngine – matrix-based engine, up to 6 operators. Default state reproduces
// Phase 1 (2-OP OP2→OP1) so existing v2.0 FM presets sound unchanged.
//==============================================================================
class FMEngine
{
public:
    static constexpr int MAX_OPERATORS = 6;
    static constexpr int FB_OP         = 3;   // original set: OP4 carries the single feedback loop
    // A feedback loop across operators (DX7 algorithms 4 and 6) returns a
    // quarter of the amount a self-feedback would; at full scale most of the
    // range turns noisy. Only applied to the algorithm's feedback, never to an
    // operator's own feedback.
    static constexpr float LOOP_FEEDBACK_SCALE = 0.25f;

    // Which algorithm table fm_algorithm indexes. LegacyV20 is the default and
    // is what every preset without the DX7 schema uses.
    enum class AlgoSet { LegacyV20 = 0, Dx7V21 = 1 };

    // The four envelope values that exist only in the DX7 set; attack, decay,
    // sustain and release come from OperatorParams (T1, T3, L3, T4).
    struct OperatorEgExtras
    {
        float level1 = 1.0f;     // L1: peak
        float time2  = 0.001f;   // T2: to the break point
        float level2 = 1.0f;     // L2: break point
        float level4 = 0.0f;     // L4: start / end level
    };

    FMEngine() { initPhase1Default(); }

    // The oversampling ratio the sample rate selects.
    static int naturalOsRatioFor (double sr) noexcept { return (sr <= 50000.0) ? 4 : (sr <= 100000.0) ? 2 : 1; }

    void prepare (double baseSR)
    {
        baseSampleRate = baseSR;
        naturalOsRatio = naturalOsRatioFor (baseSR);
        osRatio  = wantedOsRatio = averageRatio = naturalOsRatio;
        envSteps = 1;
        settleOsRatio();
        const double osRate = baseSR * osRatio;
        for (auto& op : ops)
            op.prepare (osRate);
        for (auto& e : rlEg)
            e.prepare (osRate);
        // A new sample rate must reach the operator ADSRs even when their
        // times are unchanged: Envelope::setSampleRate (as juce::ADSR's) does not recompute
        // its rates, setParameters does.
        for (auto& c : opCold)
            c.lastA = c.lastD = c.lastR = -1.0f;
        fadeStep = 1.0f / (RateLevelEG::kGlideSeconds * (float) baseSR);
        settings.setTiming (kSettingGlideSeconds, baseSR, 1.0e-5);
        catchLength = juce::jmax (1, (int) std::lround (0.0015 * baseSR));
        catchLeft = 0;
        owed.fill (0.0);
        settleSwitch();
    }

    // CPU auto reduce (block rate, audio thread): caps the oversampling ratio
    // (4, 2 or 1). The filter belongs to the ratio the sample rate selects; a
    // capped engine gives the plain average (reducedOutput). While a note
    // sounds, the output goes from one to the other over 5 ms, with the higher
    // of the two ratios processed until then.
    void setOsRatioCap (int cap) noexcept
    {
        const int c = cap >= 4 ? 4 : cap >= 2 ? 2 : 1;
        const int r = juce::jmin (naturalOsRatio, c);
        if (r == wantedOsRatio)
            return;
        wantedOsRatio = r;
        if (r < naturalOsRatio)
            averageRatio = r;
        if (! isActive())
        {
            settleOsRatio();
            return;
        }
        if (! reducing)
            filterMix = 1.0f + 2.0f * fadeStep;   // the held averages fill first (later)
        reducing = true;
        if (r > osRatio && r == naturalOsRatio)
            filterMix = -0.3f;   // 1.5 ms for the filter to fill before it is heard
        if (r > osRatio || filterMix <= 0.0f)
            changeOsRatio (r);
    }

    // The ratio asked for (the cap, or the natural one).
    int getOsRatio() const noexcept { return wantedOsRatio; }

    void noteOn (float vel, float baseHz)
    {
        // A voice the synthesiser considers free gets no reset() before a new
        // note, so a pending set switch is settled here: the note always
        // starts in the new set.
        settleSwitch();
        applySettings (false);
        settleOsRatio();
        catchLeft = -1;
        owed.fill (0.0);
        const double osRate = baseSampleRate * osRatio;
        const double ahead  = FMDecimator::headStart (naturalOsRatio) * osRatio;   // in oversampled samples
        // Per-note hot values are computed here from the cold params,
        // using the same formulas as before → bit-exact.
        const float note     = 69.0f + 12.0f * std::log2 (juce::jmax (1.0e-3f, baseHz) / 440.0f);
        const float ks       = juce::jlimit (-1.0f, 1.0f, (note - 60.0f) / 48.0f);
        for (int i = 0; i < activeOpCount; ++i)
        {
            OperatorCold&         c = opCold[(size_t) i];
            const OperatorParams& p = c.params;
            const float  velScaled  = 1.0f - p.velSens * (1.0f - vel);
            const double det        = std::pow (2.0, p.detune / 1200.0);
            const double inc        = baseHz * (double) p.ratio * det / osRate;
            const float  keyScale   = juce::jmax (0.0f, 1.0f - p.keyScale * ks);
            const double start      = inc * ahead - std::floor (inc * ahead);
            c.baseInc = inc;   // modulation base for setPitchRatioFactors
            c.inc     = inc;
            if (egMode == EgMode::Adsr)
            {
                ops[(size_t) i].noteOnHot (velScaled, inc, keyScale, p.level, start);
            }
            else
            {
                ops[(size_t) i].noteOnHotNoEnv (velScaled, inc, keyScale, p.level, start);
                rlEg[(size_t) i].noteOn();
            }
        }
    }

    // Both envelope kinds get the note-off whatever the mode; the inactive
    // kind is idle, where noteOff does nothing.
    void noteOff()
    {
        for (int i = 0; i < activeOpCount; ++i)
            ops[(size_t) i].noteOff();
        for (auto& e : rlEg)
            e.noteOff();
    }

    void reset()
    {
        settleSwitch();
        for (auto& op : ops) op.reset();
        for (auto& e : rlEg) e.reset();
        settleOsRatio();
    }

    bool isActive() const
    {
        if (! enabled) return false;
        for (int i = 0; i < activeOpCount; ++i)
            if (ops[(size_t) i].isActive()) return true;
        for (const auto& e : rlEg)
            if (e.isActive()) return true;
        // Its last samples: a voice ends at the start of a block. Below the
        // natural ratio the halvings stand still with what they had.
        return ! decimator.quiet (osRatio == naturalOsRatio)
            || (reducing && std::abs (held[0]) + std::abs (held[1]) > 1.0e-4f);
    }

    bool  isEnabled()           const { return enabled; }
    void  setEnabled (bool e)
    {
        if (e && ! enabled)
            emptyDecimator();   // what it held when the FM was switched off
        enabled = e;
    }
    // The levels, the feedback amounts and the original set's sustains take
    // effect in applySettings().
    void  setOutputLevel (float l)    { settings.want (OutputLevel, l); }
    void  setFeedback (float f)       { settings.want (Feedback, juce::jlimit (0.0f, 1.0f, f)); }

    void setOperatorParams (int idx, const OperatorParams& p)
    {
        if (idx < 0 || idx >= MAX_OPERATORS) return;
        OperatorCold& c = opCold[(size_t) idx];
        c.params = p;
        settings.want (Level + idx, p.level);
        settings.want (Sustain + idx, p.sustain);

        // Change-detection guard: only re-push ADSR when its times change.
        if (! juce::exactlyEqual (p.attack,  c.lastA) || ! juce::exactlyEqual (p.decay,   c.lastD)
         || ! juce::exactlyEqual (p.release, c.lastR))
        {
            juce::ADSR::Parameters ap;
            ap.attack  = juce::jmax (0.001f, p.attack);
            ap.decay   = juce::jmax (0.001f, p.decay);
            ap.sustain = setting (Sustain + idx);
            ap.release = juce::jmax (0.001f, p.release);
            ops[(size_t) idx].setADSR (ap);
            c.lastA = p.attack; c.lastD = p.decay; c.lastR = p.release;
        }
    }

    // Every block, after the setters: while a note sounds (`glide`) what changed
    // is moved to, one step() per sample, else it is set at once.
    void applySettings (bool glide) noexcept
    {
        settings.apply (glide && enabled, [this] (int k) { return setting (k); }, [this] (int k, float v) { use (k, v); });
    }
    bool isMoving() const noexcept { return settings.isMoving(); }
    void step() noexcept           { settings.step ([this] (int k, float v) { use (k, v); }); }

    // One operator's level only (a voice's own Mod Matrix result, block-rate):
    // as the level of setOperatorParams, also used by the next noteOn.
    void setOperatorLevel (int idx, float level) noexcept
    {
        if (idx < 0 || idx >= MAX_OPERATORS) return;
        opCold[(size_t) idx].params.level = level;
        settings.want (Level + idx, level);
    }

    // DX7 set only (block-rate): completes the operator's four-time /
    // four-level envelope from OperatorParams (attack, decay, sustain,
    // release) plus the four extra values. Pushed to the envelope only when
    // one of the eight values changed.
    void setOperatorEg (int idx, const OperatorEgExtras& x) noexcept
    {
        if (idx < 0 || idx >= MAX_OPERATORS) return;
        const OperatorParams& p = opCold[(size_t) idx].params;
        RateLevelEG::Params rp;
        rp.time[0]  = p.attack;   rp.level[0] = x.level1;
        rp.time[1]  = x.time2;    rp.level[1] = x.level2;
        rp.time[2]  = p.decay;    rp.level[2] = p.sustain;
        rp.time[3]  = p.release;  rp.level[3] = x.level4;
        RateLevelEG::Params& last = rlLast[(size_t) idx];
        bool changed = false;
        for (int i = 0; i < 4; ++i)
            changed = changed || ! juce::exactlyEqual (rp.time[i],  last.time[i])
                              || ! juce::exactlyEqual (rp.level[i], last.level[i]);
        if (changed)
        {
            rlEg[(size_t) idx].setParams (rp);
            last = rp;
        }
    }

    // DX7 set only (block-rate): the operator's own feedback, added to the
    // algorithm's feedback. A non-finite value (e.g. "nan" in a preset) is 0.
    void setOperatorFeedback (int idx, float amount) noexcept
    {
        if (idx < 0 || idx >= MAX_OPERATORS) return;
        settings.want (OwnFeedback + idx, std::isfinite (amount) ? juce::jlimit (0.0f, 1.0f, amount) : 0.0f);
    }

    // Block-rate pitch & per-OP ratio modulation.
    // Scales each active operator's phase increment around the noteOn-captured
    // baseInc (kept in OperatorCold — hot layout unchanged, zero
    // footprint growth). factors == 1 writes baseInc back bit-exactly. The
    // fm_opN_ratio parameter itself still latches at noteOn; the matrix
    // modulates around it.
    void setPitchRatioFactors (float pitchFactor, const float* ratioFactorPerOp) noexcept
    {
        const double ahead = FMDecimator::headStart (naturalOsRatio) * osRatio;   // as in noteOn
        bool moved = false;
        for (int i = 0; i < activeOpCount; ++i)
        {
            OperatorCold& c = opCold[(size_t) i];
            const double was = c.inc;
            c.inc = c.baseInc * (double) pitchFactor * (double) ratioFactorPerOp[i];
            ops[(size_t) i].setPhaseInc (c.inc);
            // The head start follows; nothing moves when the pitch stays. At once
            // before the note's first sample, else over 1.5 ms (catchUp): a jump of
            // the phase is a click, and a pitch that keeps moving a noise.
            const double shift = (c.inc - was) * ahead;
            if (catchLeft < 0)
                ops[(size_t) i].shiftPhase (shift);
            else if (! juce::exactlyEqual (shift, 0.0))
            {
                owed[(size_t) i] += shift;
                moved = true;
            }
        }
        if (moved)
            catchLeft = catchLength;
    }

    // Called every block, before setAlgorithm(); repeated calls with the same
    // value change nothing. The envelope kind follows the set and an
    // envelope's state cannot carry over to the other kind, so a switch always
    // ends with every operator of both kinds reset. While a note sounds, the
    // FM output first fades out over 5 ms in the old set; a switch back during
    // the fade cancels it and fades back in instead.
    void setAlgorithmSet (AlgoSet s) noexcept
    {
        const bool sounding = enabled && anyEnvelopeRunning();
        switch (switchState)
        {
            case SwitchState::Steady:
                if (s == algoSet) return;
                pendingSet = s;
                if (sounding) switchState = SwitchState::FadingOut;
                else          commitPendingSet();
                return;

            case SwitchState::FadingOut:          // s is either pendingSet or algoSet
                if (s == pendingSet)
                {
                    if (! sounding) commitPendingSet();
                    return;
                }
                buildTopology (latestAlgorithm);  // cancelled: back to the current set
                if (sounding)
                {
                    switchState = SwitchState::FadingIn;
                }
                else
                {
                    fadeGain    = 1.0f;
                    switchState = SwitchState::Steady;
                }
                return;

            case SwitchState::FadingIn:
                if (! sounding)
                {
                    if (s == algoSet) { fadeGain = 1.0f; switchState = SwitchState::Steady; }
                    else              { pendingSet = s; commitPendingSet(); }
                    return;
                }
                if (s == algoSet) return;
                pendingSet  = s;
                switchState = SwitchState::FadingOut;   // from the current gain
                return;
        }
    }

    // Select an algorithm from the current set. Builds the connection matrix /
    // carrier flags / process order / feedback operator; no per-sample
    // topological work.
    void setAlgorithm (int id) noexcept
    {
        latestAlgorithm = id;
        if (switchState == SwitchState::FadingOut)
            return;   // keep the old set's topology until the fade completes
        buildTopology (id);
    }

    // Read-only state for the test builds' release traces.
    const Envelope& operatorEnvelope (int i) const noexcept { return ops[(size_t) i].envelope(); }
    int  operatorCount() const noexcept { return activeOpCount; }
    bool usesAdsr() const noexcept { return egMode == EgMode::Adsr; }

   #ifdef RDH_ENGINE_PROBES
    const FMOperator& probeOperator (int i) const noexcept { return ops[(size_t) i]; }
    double probeBaseInc (int i) const noexcept { return opCold[(size_t) i].baseInc; }
    void   probeNudgePhase (int i, double d) noexcept { ops[(size_t) i].probeNudge (d); }
   #endif

private:
    enum Setting { OutputLevel, Feedback, Level, OwnFeedback = Level + MAX_OPERATORS, Sustain = OwnFeedback + MAX_OPERATORS,
                   numSettings = Sustain + MAX_OPERATORS };

    float setting (int k) const noexcept
    {
        if (k == OutputLevel) return outputLevel;
        if (k == Feedback)    return feedbackAmount;
        if (k < OwnFeedback)  return ops[(size_t) (k - Level)].getLevel();
        if (k < Sustain)      return selfFb[(size_t) (k - OwnFeedback)];
        return ops[(size_t) (k - Sustain)].envelope().getParameters().sustain;
    }

    void use (int k, float v) noexcept
    {
        if (k == OutputLevel)     outputLevel = v;
        else if (k == Feedback)   feedbackAmount = v;
        else if (k < OwnFeedback) ops[(size_t) (k - Level)].setLevel (v);
        else if (k < Sustain)     selfFb[(size_t) (k - OwnFeedback)] = v;
        else
        {
            auto& op = ops[(size_t) (k - Sustain)];
            auto  ap = op.envelope().getParameters();
            ap.sustain = v;
            op.setADSR (ap);
        }
    }

    void buildTopology (int id) noexcept
    {
        clearTopology();
        if (algoSet == AlgoSet::Dx7V21)
        {
            applyDx7Algorithm (id);
            return;
        }

        feedbackOp    = FB_OP;
        feedbackSrc   = FB_OP;
        activeOpCount = 4;
        // process order: modulators (OP4..) before carriers — valid for all below
        processOrder[0] = 3; processOrder[1] = 2; processOrder[2] = 1; processOrder[3] = 0;
        orderCount = 4;

        switch (id)
        {
            case 1: // 2並列: OP4→OP2, OP3→OP1
                algorithm[3][1] = true; algorithm[2][0] = true;
                isCarrier[0] = true; isCarrier[1] = true;
                break;
            case 2: // 2-to-1集約: OP4→OP2, OP3→OP2, OP2→OP1
                algorithm[3][1] = true; algorithm[2][1] = true; algorithm[1][0] = true;
                isCarrier[0] = true;
                break;
            case 3: // 加算: 全OPキャリア・変調なし
                isCarrier[0] = isCarrier[1] = isCarrier[2] = isCarrier[3] = true;
                break;
            case 0: // 直列(Chain): OP4→OP3→OP2→OP1
            default:
                algorithm[3][2] = true; algorithm[2][1] = true; algorithm[1][0] = true;
                isCarrier[0] = true;
                break;
        }
    }

public:
    // Returns one audio-rate output sample (oversampled internally).
    // Copies 1 and 2 are the same code for the voice's parameter-move loop and
    // its LFO-path loop: separate instances, so that each copy (and its slow
    // path) keeps one loop as its only caller. Link-time-optimised builds
    // inline them into that loop only then; with two callers they stayed out
    // of line (about +12% instructions for an oscillator-only sound).
    template <int Copy = 0>
    float processSample() noexcept
    {
        if (! enabled) return 0.0f;
        if (catchLeft != 0) catchUp();
        if (egMode != EgMode::Adsr || switchState != SwitchState::Steady || reducing) return processSampleSlow<Copy>();
        float y[4];
        for (int k = 0; k < osRatio; ++k)
        {
            float out[MAX_OPERATORS] = {};
            for (int oi = 0; oi < orderCount; ++oi)
            {
                const int op = processOrder[oi];
                float modInput = 0.0f;
                for (int m = 0; m < activeOpCount; ++m)
                    if (algorithm[(size_t) m][(size_t) op]) modInput += out[(size_t) m];

                const float fb = (op == feedbackOp) ? feedbackAmount * ops[(size_t) op].prevAvg() : 0.0f;
                out[(size_t) op] = ops[(size_t) op].process (modInput + fb);
            }

            float carrierSum = 0.0f;
            for (int c = 0; c < activeOpCount; ++c)
                if (isCarrier[(size_t) c]) carrierSum += out[(size_t) c];
            y[k] = carrierSum;
        }
        return decimator.process (y, osRatio) * outputLevel;
    }

    // A preset switch at zero output (the processor's fade) finishes an
    // algorithm-set switch at once instead of fading the FM out over 5 ms.
    void finishAlgoSetSwitch() noexcept { settleSwitch(); }

    // Offline diagnostics: the settings this engine was given.
    juce::String describeSettings() const
    {
        juce::String s = juce::String ("fm=") + (enabled ? "1" : "0") + " out=" + juce::String (outputLevel, 6)
                       + " fb=" + juce::String (feedbackAmount, 6) + " set=" + (algoSet == AlgoSet::Dx7V21 ? "dx7" : "v20")
                       + " algo=" + juce::String (latestAlgorithm);
        for (const auto& c : opCold)
            s << " op(" << juce::String (c.params.ratio, 4) << "," << juce::String (c.params.level, 6) << ","
              << juce::String (c.params.attack, 6) << "," << juce::String (c.params.decay, 6) << ","
              << juce::String (c.params.sustain, 6) << "," << juce::String (c.params.release, 6) << ")";
        return s;
    }

    // One line for offline diagnostics: set, envelope kind, and the state of
    // each operator's ADSR (A/I) and four-time / four-level envelope.
    juce::String describe() const
    {
        static const char stageChar[] = { 'I', 'O', '1', '2', '3', 'H', 'R', 'T' };
        juce::String adsrStates, rlStates;
        for (const auto& op : ops) adsrStates << (op.isActive() ? 'A' : 'I');
        for (const auto& e : rlEg) rlStates << stageChar[(int) e.getStage()];
        return juce::String ("set=") + (algoSet == AlgoSet::Dx7V21 ? "dx7" : "v20")
             + " eg=" + (egMode == EgMode::RateLevel ? "rl" : "adsr")
             + " adsr=" + adsrStates + " rl=" + rlStates
             + " slow=" + juce::String ((juce::int64) slowSamples)
             + " switch=" + (switchState == SwitchState::Steady ? "steady"
                            : switchState == SwitchState::FadingOut ? "out" : "in")
             + " os=" + juce::String (wantedOsRatio);
    }

private:
    // The DX7-set path (and set-switch fades): same matrix and order as
    // processSample(); the envelope source follows egMode. Feedback adds, on
    // top of the original set's term: a loop (the algorithm's feedback taken
    // from another operator, scaled by LOOP_FEEDBACK_SCALE) and each operator's
    // own feedback, both only possible in the DX7 set. With the operator
    // feedback at 0 and no loop, the arithmetic is the original one.
    template <int Copy>
    float processSampleSlow() noexcept
    {
        // Under auto reduce a separate, never inlined copy runs.
        // With the envelope stepping in this function, the compiler laid out
        // the voice's hot loop differently: about +7% (original set) and +14%
        // (DX7 set) instructions with auto reduce off, in link-time-optimised
        // builds.
        if (reducing)
            return processSampleReduced();
        return processSampleSlowImpl<false, Copy>();
    }

    RDH_NOINLINE float processSampleReduced() noexcept { return processSampleSlowImpl<true, 0>(); }

    template <bool reduced, int Copy>
    float processSampleSlowImpl() noexcept
    {
        ++slowSamples;
        float samples[4];
        for (int k = 0; k < osRatio; ++k)
        {
            // Auto reduce: each envelope advances envSteps samples per
            // processed sample and the last is used. The envelopes are
            // independent, so stepping them all before the operator loop gives
            // each the same sequence as stepping it just before its own sample.
            if constexpr (reduced)
                for (int oi = 0; oi < orderCount; ++oi)
                {
                    const int op = processOrder[oi];
                    if (egMode == EgMode::RateLevel)
                        for (int s = 1; s < envSteps; ++s)
                            rlEg[(size_t) op].getNextSample();
                    else
                        ops[(size_t) op].skipEnvelope (envSteps - 1);
                }

            float out[MAX_OPERATORS] = {};
            for (int oi = 0; oi < orderCount; ++oi)
            {
                const int op = processOrder[oi];
                float modInput = 0.0f;
                for (int m = 0; m < activeOpCount; ++m)
                    if (algorithm[(size_t) m][(size_t) op]) modInput += out[(size_t) m];

                float fb = 0.0f;
                if (op == feedbackOp)
                    fb = (feedbackSrc == feedbackOp)
                       ? feedbackAmount * ops[(size_t) op].prevAvg()
                       : (feedbackAmount * LOOP_FEEDBACK_SCALE) * ops[(size_t) feedbackSrc].prevAvg();
                if (egMode == EgMode::RateLevel && ! juce::exactlyEqual (selfFb[(size_t) op], 0.0f))
                    fb += selfFb[(size_t) op] * ops[(size_t) op].prevAvg();
                out[(size_t) op] = (egMode == EgMode::RateLevel)
                                 ? ops[(size_t) op].processWithEnv (modInput + fb, rlEg[(size_t) op].getNextSample())
                                 : ops[(size_t) op].process (modInput + fb);
            }

            float carrierSum = 0.0f;
            for (int c = 0; c < activeOpCount; ++c)
                if (isCarrier[(size_t) c]) carrierSum += out[(size_t) c];
            samples[k] = carrierSum;
        }
        float y;
        if constexpr (reduced) y = reducedOutput (samples);
        else                   y = decimator.process (samples, osRatio);
        if (switchState != SwitchState::Steady)
            y *= advanceFade();
        return y * outputLevel;
    }

    // The output of an engine whose ratio is, was or will be capped: the plain
    // average of averageRatio of the samples, or, on the way from or to the
    // natural ratio, a mix with the filter's output. Then one step of the way.
    float reducedOutput (const float* x) noexcept
    {
        float mean = 0.0f;
        for (int k = 0; k < osRatio; k += osRatio / averageRatio)
            mean += x[k];
        mean = later (mean / static_cast<float> (averageRatio));
        if (osRatio != naturalOsRatio)
            return naturalOsRatio == 4 ? decimator.align (mean) : mean;

        const float filtered = decimator.halvings (x, osRatio);
        const float y = mean + juce::jlimit (0.0f, 1.0f, filterMix) * (filtered - mean);
        filterMix += wantedOsRatio == naturalOsRatio ? fadeStep : -fadeStep;
        if (filterMix >= 1.0f && wantedOsRatio == naturalOsRatio)
        {
            filterMix = 1.0f;
            reducing  = false;
        }
        else if (filterMix <= 0.0f && wantedOsRatio != naturalOsRatio)
        {
            changeOsRatio (wantedOsRatio);
        }
        return naturalOsRatio == 4 ? decimator.align (y) : y;
    }

    // One sample's part of what the head start still owes after a pitch change.
    RDH_NOINLINE void catchUp() noexcept
    {
        if (catchLeft > 0)
        {
            for (int i = 0; i < activeOpCount; ++i)
            {
                const double step = owed[(size_t) i] / catchLeft;
                ops[(size_t) i].shiftPhase (step);
                owed[(size_t) i] -= step;
            }
            --catchLeft;
        }
        else
        {
            catchLeft = 0;   // the note's first sample
        }
    }

    // The average has no delay of its own, but the operators start ahead by the
    // filter's: it is held back by whole samples (2, or 1 where the natural
    // ratio is 2) before align, so that the FM keeps its place against the
    // oscillators.
    float later (float x) noexcept
    {
        const float y = held[naturalOsRatio == 4 ? 1 : 0];
        held[1] = held[0];
        held[0] = x;
        return y;
    }

    void emptyDecimator() noexcept
    {
        decimator.reset();
        held[0] = held[1] = 0.0f;
    }

    // Every operator's increment and its modulation base are multiplied by old
    // ratio / new ratio, a power of two, so the phase advance per base sample
    // is unchanged; the envelopes keep ticking at the natural rate (envSteps
    // per processed sample).
    void changeOsRatio (int r) noexcept
    {
        const double f = (double) osRatio / (double) r;
        for (size_t i = 0; i < (size_t) MAX_OPERATORS; ++i)
        {
            opCold[i].baseInc *= f;
            opCold[i].inc     *= f;
            ops[i].setPhaseInc (opCold[i].inc);
        }
        osRatio  = r;
        envSteps = naturalOsRatio / r;
    }

    // Nothing sounds (or a new note begins): the ratio asked for applies at
    // once, and the filter is empty.
    void settleOsRatio() noexcept
    {
        if (osRatio != wantedOsRatio)
            changeOsRatio (wantedOsRatio);
        reducing  = wantedOsRatio != naturalOsRatio;
        filterMix = reducing ? 0.0f : 1.0f;
        emptyDecimator();
    }

    // Gain for the current base-rate sample, then one step towards 0 (fading
    // out) or 1 (fading back in).
    float advanceFade() noexcept
    {
        const float g = fadeGain;
        if (switchState == SwitchState::FadingOut)
        {
            fadeGain -= fadeStep;
            if (fadeGain <= 0.0f)
                commitPendingSet();
        }
        else if (switchState == SwitchState::FadingIn)
        {
            fadeGain += fadeStep;
            if (fadeGain >= 1.0f)
            {
                fadeGain    = 1.0f;
                switchState = SwitchState::Steady;
            }
        }
        return g;
    }

    // The pending set becomes current: topology from the latest algorithm
    // number, every envelope of both kinds reset.
    void commitPendingSet() noexcept
    {
        algoSet = pendingSet;
        egMode  = (algoSet == AlgoSet::Dx7V21) ? EgMode::RateLevel : EgMode::Adsr;
        buildTopology (latestAlgorithm);
        for (auto& op : ops) op.reset();
        for (auto& e : rlEg) e.reset();
        emptyDecimator();   // it still holds the old set's sound at full gain
        fadeGain    = 1.0f;
        switchState = SwitchState::Steady;
    }

    // Ends a switch at once (reset / prepare / noteOn): a pending set is
    // committed, a cancelled one simply returns to full gain.
    void settleSwitch() noexcept
    {
        if (switchState == SwitchState::FadingOut)
        {
            commitPendingSet();
        }
        else if (switchState == SwitchState::FadingIn)
        {
            fadeGain    = 1.0f;
            switchState = SwitchState::Steady;
        }
    }

    bool anyEnvelopeRunning() const noexcept
    {
        for (const auto& op : ops)  if (op.isActive()) return true;
        for (const auto& e : rlEg)  if (e.isActive())  return true;
        return false;
    }

    void clearTopology() noexcept
    {
        for (auto& row : algorithm) row.fill (false);
        for (auto& c : isCarrier)   c = false;
    }

    // DX7 set: all 6 operators, evaluated OP6 → OP1. A DX7 modulator always has
    // a higher number than its target (checked at compile time in
    // Dx7Algorithms.h), so descending order satisfies every dependency.
    void applyDx7Algorithm (int id) noexcept
    {
        const Dx7Algorithm& a = DX7_ALGORITHMS[(size_t) juce::jlimit (0, NUM_DX7_ALGORITHMS - 1, id)];
        activeOpCount = MAX_OPERATORS;
        orderCount    = MAX_OPERATORS;
        feedbackOp    = a.feedbackOp;
        feedbackSrc   = a.feedbackSource();
        for (int op = 0; op < MAX_OPERATORS; ++op)
        {
            processOrder[op]       = MAX_OPERATORS - 1 - op;
            isCarrier[(size_t) op] = a.isCarrier (op);
            for (int m = 0; m < MAX_OPERATORS; ++m)
                algorithm[(size_t) m][(size_t) op] = a.modulates (m, op);
        }
    }

    void initPhase1Default() noexcept
    {
        clearTopology();
        feedbackSrc   = FB_OP;
        activeOpCount = 2;
        algorithm[1][0] = true;       // OP2 → OP1
        isCarrier[0]    = true;       // OP1 carrier
        processOrder[0] = 1; processOrder[1] = 0;
        orderCount = 2;
    }

    std::array<FMOperator, MAX_OPERATORS> ops;            // hot per-sample state
    // Cold config, referenced only on the message thread (setOperatorParams / noteOn).
    // Separated from the hot FMOperator so the per-sample working set is smaller.
    struct OperatorCold
    {
        OperatorParams params;
        float lastA = -1.0f, lastD = -1.0f, lastR = -1.0f; // ADSR change-guard cache
        double baseInc = 0.0; // noteOn increment, modulation base (cold — hot layout unchanged)
        double inc     = 0.0; // the increment in use, with the whole cycles that the operator leaves out
    };
    std::array<OperatorCold, MAX_OPERATORS> opCold;
    std::array<std::array<bool, MAX_OPERATORS>, MAX_OPERATORS> algorithm {}; // [mod][carrier]
    std::array<bool, MAX_OPERATORS> isCarrier {};
    int    processOrder[MAX_OPERATORS] = { 1, 0, 0, 0, 0, 0 };
    int    orderCount     = 2;
    int    activeOpCount  = 2;
    int    feedbackOp     = FB_OP;
    AlgoSet algoSet       = AlgoSet::LegacyV20;
    bool   enabled        = false;
    float  outputLevel    = 1.0f;
    float  feedbackAmount = 0.0f;
    int    osRatio        = 4;
    double baseSampleRate = 44100.0;

    // DX7-set envelope state. Kept after every member above so the layout the
    // original set uses is unchanged.
    enum class EgMode { Adsr, RateLevel };
    EgMode egMode = EgMode::Adsr;
    std::array<RateLevelEG, MAX_OPERATORS> rlEg;
    std::array<RateLevelEG::Params, MAX_OPERATORS> rlLast = makeUnsetParams();
    juce::uint64 slowSamples = 0;   // diagnostics: samples rendered on the DX7 / fade path

    enum class SwitchState { Steady, FadingOut, FadingIn };
    SwitchState switchState     = SwitchState::Steady;
    AlgoSet     pendingSet      = AlgoSet::LegacyV20;
    int         latestAlgorithm = 0;
    float       fadeGain        = 1.0f;
    float       fadeStep        = 1.0f / (RateLevelEG::kGlideSeconds * 44100.0f);

    // Multiple feedback (DX7 set). Kept after every member above.
    int feedbackSrc = FB_OP;                     // operator whose output the algorithm's feedback returns
    std::array<float, MAX_OPERATORS> selfFb {};  // each operator's own feedback amount

    // CPU auto reduce. Kept after every member above. osRatio is the ratio
    // in use; the envelopes and the ADSRs stay prepared at the natural one.
    int   naturalOsRatio = 4;
    int   envSteps       = 1;      // envelope samples per processed sample (natural / current)
    int   wantedOsRatio  = 4;      // the cap, or the natural ratio
    int   averageRatio   = 4;      // how many of the samples reducedOutput averages
    float filterMix      = 1.0f;   // 0 (or below) the average, 1 the filter
    bool  reducing       = false;  // reducedOutput gives the output

    FMDecimator decimator;
    float held[2] {};              // the last averages (later)
    int   catchLeft = 0, catchLength = 66;            // catchUp: samples to go (-1: the note has not begun)
    std::array<double, MAX_OPERATORS> owed {};        // cycles

    GlidedValues<numSettings> settings { [this] (int k) { return setting (k); } };   // the values in use are above

    static std::array<RateLevelEG::Params, MAX_OPERATORS> makeUnsetParams() noexcept
    {
        std::array<RateLevelEG::Params, MAX_OPERATORS> a;
        for (auto& p : a)
            for (int i = 0; i < 4; ++i)
                p.time[i] = p.level[i] = std::numeric_limits<float>::quiet_NaN();   // never equal: first push always applies
        return a;
    }
};

} // namespace rdh::synth
