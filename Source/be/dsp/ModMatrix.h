/*
  ==============================================================================
    ModMatrix.h
    Rd-H Synth — 16-slot modulation matrix.

    Instance-level, evaluated once per block by RdhSynthAudioProcessor
    (block-rate by design). It never touches the audio signal itself — it only
    produces offsets that the processor applies to the *effective* parameter
    values before distributing them to voices. With no slot enabled the
    processor skips evaluate() entirely (zero cost when unused). One
    exception: while a live slot with an LFO source (and the LFO's depth not
    0) moves Cutoff or Reso, the voices evaluate the filter part again at every
    16th sample of the running position (LfoFilter.h), so the filter follows
    the LFO without block steps.

    Aggregated modulation is clamped to ±1 per destination BEFORE scaling
    so stacked slots cannot run away. Scales per destination:
    Cutoff ±4 oct, Reso ±5.0, Pitch ±24 st,
    Volume ×(1+mod) (clamped by the processor), FM OP Level ±1 (add, clamp01
    at application), FM OP Ratio ±1 oct.

    Per-note sources (MPE): Note Pressure (5, 0..1) and Note Slide (6, -1..+1).
    When a live slot uses one, the instance sources are summed once per block
    (instanceSum) and each voice adds its own note slots (noteOffsets) before
    the per-destination clamp. Master Volume from a note slot is not summed:
    it becomes the voice's note gain, clamp (1 - sum |amount| * d, 0, 1) with
    d = 1 - s / s (Note Pressure, amount > 0 / < 0) or max (0, -s) / max (0, s)
    (Note Slide), s = the source after the slot's curve. With no such slot
    evaluate() is used exactly as before.
    
  ==============================================================================
*/

#pragma once
#include <JuceHeader.h>
#include <cmath>

namespace rdh::synth {

//==============================================================================
struct ModSources
{
    float lfo1 = 0.0f, lfo2 = 0.0f;            // bipolar −1..+1 (× LFO depth)
    float velocity = 0.0f;                      // last-note velocity 0..1 (instance-level matrix)
    float aftertouch = 0.0f;                    // channel pressure 0..1
    float modWheel = 0.0f;                      // CC1 0..1
};

struct ModOffsets
{
    float cutoffOct     = 0.0f;                 // ±4 oct
    float resoAdd       = 0.0f;                 // ±5.0
    float pitchSemis    = 0.0f;                 // ±24 st (voice-wide: OSC + FM)
    float volScale      = 1.0f;                 // ×(1+mod); processor clamps 0..1
    float opLevelAdd[4] = {};                   // ±1, clamp01 at application
    float opRatioOct[4] = {};                   // ±1 oct
    bool  filterActive  = false;                // any Cutoff/Reso slot contributed
    bool  any           = false;
};

//==============================================================================
class ModMatrix
{
public:
    static constexpr int NUM_SLOTS = 16;

    enum Source      { SrcLFO1 = 0, SrcLFO2, SrcVelocity, SrcAfterTouch, SrcModWheel,
                       SrcNotePressure, SrcNoteSlide, NUM_SOURCES };
    enum Destination { DstOff = 0, DstCutoff, DstReso, DstPitch, DstVolume,
                       DstOp1Level, DstOp2Level, DstOp3Level, DstOp4Level,
                       DstOp1Ratio, DstOp2Ratio, DstOp3Ratio, DstOp4Ratio,
                       NUM_DESTS };

    struct Slot
    {
        int   source = SrcLFO1;
        int   dest   = DstOff;
        float amount = 0.0f;                    // −1..+1
        int   curve  = 0;                       // 0=Linear, 1=Exp(γ2), 2=Log(γ0.5)
        bool  enable = false;
    };

    Slot slots[NUM_SLOTS];

    ModOffsets evaluate (const ModSources& src) const noexcept
    {
        float agg[NUM_DESTS] = {};
        bool  any = false, filterTouched = false;

        for (const auto& s : slots)
        {
            // |amount| < 1e-4 is the 0 detent: the parameter grid is 0.001 and
            // the raw default is ≈4.7e-8, not 0 (float error of the quantised range).
            if (! s.enable || s.dest <= DstOff || s.dest >= NUM_DESTS
                || std::abs (s.amount) < 1.0e-4f)
                continue;

            const float v = applyCurve (pick (src, s.source), s.curve);
            agg[s.dest] += v * s.amount;
            any = true;
            if (s.dest == DstCutoff || s.dest == DstReso)
                filterTouched = true;
        }

        ModOffsets o;
        o.any = any;
        if (! any)
            return o;

        auto c1 = [] (float x) { return juce::jlimit (-1.0f, 1.0f, x); }; // per-dest clamp

        o.cutoffOct  = c1 (agg[DstCutoff]) * 4.0f;
        o.resoAdd    = c1 (agg[DstReso])   * 5.0f;
        o.pitchSemis = c1 (agg[DstPitch])  * 24.0f;
        o.volScale   = 1.0f + c1 (agg[DstVolume]);
        for (int i = 0; i < 4; ++i)
        {
            o.opLevelAdd[i] = c1 (agg[DstOp1Level + i]);
            o.opRatioOct[i] = c1 (agg[DstOp1Ratio + i]);
        }
        o.filterActive = filterTouched;
        return o;
    }

    //==========================================================================
    // Per-note evaluation (a live slot uses Note Pressure or Note Slide).

    struct Sum
    {
        float agg[NUM_DESTS] = {};
        bool  any = false;
        bool  filterTouched = false;
    };

    static bool isNoteSource (int source) noexcept { return source == SrcNotePressure || source == SrcNoteSlide; }

    // The same "live" test as evaluate(): enabled, a destination, amount outside the 0 detent.
    static bool isLive (const Slot& s) noexcept
    {
        return s.enable && s.dest > DstOff && s.dest < NUM_DESTS && std::abs (s.amount) >= 1.0e-4f;
    }

    bool usesNoteSources() const noexcept
    {
        for (const auto& s : slots)
            if (isLive (s) && isNoteSource (s.source))
                return true;
        return false;
    }

    // A note slot drives Master Volume: the voices apply a note gain.
    bool usesNoteGain() const noexcept
    {
        for (const auto& s : slots)
            if (isLive (s) && isNoteSource (s.source) && s.dest == DstVolume)
                return true;
        return false;
    }

    // Any live slot (instance or note) on Master Volume.
    bool touchesVolume() const noexcept
    {
        for (const auto& s : slots)
            if (isLive (s) && s.dest == DstVolume)
                return true;
        return false;
    }

    // Any live slot (instance or note) on Cutoff or Reso: the voices own the filter.
    bool touchesFilter() const noexcept
    {
        for (const auto& s : slots)
            if (isLive (s) && (s.dest == DstCutoff || s.dest == DstReso))
                return true;
        return false;
    }

    // The instance part: every live slot whose source is not per-note.
    Sum instanceSum (const ModSources& src) const noexcept
    {
        Sum sum;
        for (const auto& s : slots)
        {
            if (! isLive (s) || isNoteSource (s.source))
                continue;
            sum.agg[s.dest] += applyCurve (pick (src, s.source), s.curve) * s.amount;
            sum.any = true;
            if (s.dest == DstCutoff || s.dest == DstReso)
                sum.filterTouched = true;
        }
        return sum;
    }

    // One voice: the instance part plus its note slots, clamped and scaled as
    // evaluate() does; `gain` gets the note gain (1 without a note Volume slot).
    ModOffsets noteOffsets (const Sum& instance, float notePressure, float noteSlide, float& gain) const noexcept
    {
        Sum sum = instance;
        float depth = 0.0f;
        for (const auto& s : slots)
        {
            if (! isLive (s) || ! isNoteSource (s.source))
                continue;
            const bool pressure = s.source == SrcNotePressure;
            const float v = applyCurve (pressure ? notePressure : noteSlide, s.curve);
            if (s.dest == DstVolume)
            {
                const float d = pressure ? (s.amount > 0.0f ? 1.0f - v : v)
                                         : (s.amount > 0.0f ? juce::jmax (0.0f, -v) : juce::jmax (0.0f, v));
                depth += std::abs (s.amount) * d;
                continue;
            }
            sum.agg[s.dest] += v * s.amount;
            sum.any = true;
            if (s.dest == DstCutoff || s.dest == DstReso)
                sum.filterTouched = true;
        }
        gain = juce::jlimit (0.0f, 1.0f, 1.0f - depth);
        return finalize (sum);
    }

    // evaluate()'s clamp and scales on a sum.
    static ModOffsets finalize (const Sum& sum) noexcept
    {
        ModOffsets o;
        o.any = sum.any;
        if (! sum.any)
            return o;
        auto c1 = [] (float x) { return juce::jlimit (-1.0f, 1.0f, x); };
        o.cutoffOct  = c1 (sum.agg[DstCutoff]) * 4.0f;
        o.resoAdd    = c1 (sum.agg[DstReso])   * 5.0f;
        o.pitchSemis = c1 (sum.agg[DstPitch])  * 24.0f;
        o.volScale   = 1.0f + c1 (sum.agg[DstVolume]);
        for (int i = 0; i < 4; ++i)
        {
            o.opLevelAdd[i] = c1 (sum.agg[DstOp1Level + i]);
            o.opRatioOct[i] = c1 (sum.agg[DstOp1Ratio + i]);
        }
        o.filterActive = sum.filterTouched;
        return o;
    }

    // The sources' value for one slot (also used for the filter part evaluated by the voices).
    static float sourceValue (const ModSources& s, int source) noexcept { return pick (s, source); }

private:
    static float pick (const ModSources& s, int source) noexcept
    {
        switch (source)
        {
            case SrcLFO1:       return s.lfo1;
            case SrcLFO2:       return s.lfo2;
            case SrcVelocity:   return s.velocity;
            case SrcAfterTouch: return s.aftertouch;
            case SrcModWheel:   return s.modWheel;
            default:            return 0.0f;
        }
    }

public:
    // Sign-preserving curve: sign(x)·|x|^γ (bipolar sources keep polarity).
    static float applyCurve (float x, int curve) noexcept
    {
        if (curve == 0 || x == 0.0f) return x;                      // Linear
        const float a = std::abs (x);
        const float shaped = (curve == 1) ? a * a                   // Exp (γ=2)
                                          : std::sqrt (a);          // Log (γ=0.5)
        return x > 0.0f ? shaped : -shaped;
    }
};

//==============================================================================
// Filled by the processor at each block start; the voices read it (also in
// startNote, so a note starts with its own first values).
struct NoteMatrixContext
{
    bool             active = false;      // a live slot uses Note Pressure / Note Slide
    bool             gain   = false;      // ... one of them on Master Volume
    const ModMatrix* matrix = nullptr;
    ModMatrix::Sum   instance;            // the instance sources' part of this block
    float            cutoff    = 8000.0f; // parameters before the matrix
    float            resonance = 1.0f;
    float            cutoffMax = 20000.0f; // 0.49 sr
    float            opLevel[4] = {};     // operator levels before the matrix
};

} // namespace rdh::synth
