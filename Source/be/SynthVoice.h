/*
  ==============================================================================
    SynthVoice.h
    Rd-H Synth – 16-voice polyphonic voice:
      3× Oscillator (OSC 1-3) + 2-OP FM Engine + White Noise Generator
      + OSCEnv(ADSR) + IIR filter + Unison + Pitch Envelope

    Notes:
      - FM output is not multiplied by the OSC gain scale: the FM section is
        independent of the oscillators.
      - No std::pow in the render loop: unison detune multipliers are cached;
        the pitch envelope uses std::exp2f and exits early when its amount is 0.
      - MAX_UNISON_VOICES / NUM_OSCS live in class scope.
  ==============================================================================
*/

#pragma once
#include <JuceHeader.h>
#include "dsp/FMEngine.h"
#include "dsp/NoiseGenerator.h"
#include "MpeState.h"
#include "dsp/ModMatrix.h"
#include "dsp/TwoPoleGlide.h"
#include "dsp/Envelope.h"
#include "dsp/LfoFilter.h"
#include "dsp/FilterTails.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <vector>

//==============================================================================
// The voice filter with access to its state: to hand a direct-form-I state back
// to the transposed form after a coefficient move, and to read what a note
// leaves in it. No members are added.
class RdhIIRFilter : public juce::IIRFilter
{
public:
    void  setState (float s1, float s2) noexcept { v1 = s1; v2 = s2; }
    float state1() const noexcept                { return v1; }
    float state2() const noexcept                { return v2; }
    bool  isEmpty() const noexcept               { return juce::exactlyEqual (v1, 0.0f) && juce::exactlyEqual (v2, 0.0f); }
};

// The legacy filter path's move, owned by the processor: log2 cutoff and log2
// Q glides at their state of the block start, and the exact coefficients the
// move ends on. Voices copy it and advance their copies the same way.
struct LegacyFilterMove
{
    rdh::synth::TwoPoleGlide f, q;
    juce::IIRCoefficients    target;
    bool active() const noexcept { return f.active || q.active; }
};

// What every voice reads in a block, written by the processor once per block
// (the voices keep a pointer to it): whether a change may begin a correction
// (false in a block that switches a preset at zero output), the running
// position of the block's first sample (the filter moves update on its
// multiples of 16 and 4), the legacy path's move (nullptr while the voice
// filter path is on), the LFO on the filter (nullptr when no LFO moves
// Cutoff or Reso in this block), and whether the filter envelope's amount is
// in use (the processor's threshold: the parameter's 0 is not exactly 0).
struct VoiceBlockContext
{
    bool                    rampsAllowed = false;
    std::int64_t            pos = 0;
    const LegacyFilterMove* legacy = nullptr;
    bool                    legacyMoving = false;   // legacy != nullptr and its move is under way
    const rdh::synth::LfoFilterContext* lfo = nullptr;
    bool                    filterEnvOn = false;
};

//==============================================================================
class RdhSynthSound : public juce::SynthesiserSound
{
public:
    bool appliesToNote    (int) override { return true; }
    bool appliesToChannel (int) override { return true; }
};

//==============================================================================
class RdhSynthVoice : public juce::SynthesiserVoice
{
public:
    static constexpr int MAX_UNISON_VOICES = 4;
    static constexpr int NUM_OSCS          = 3;

    bool canPlaySound (juce::SynthesiserSound* s) override
    {
        return dynamic_cast<RdhSynthSound*> (s) != nullptr;
    }

    //==========================================================================
    void setCurrentPlaybackSampleRate (double newRate) override
    {
        juce::SynthesiserVoice::setCurrentPlaybackSampleRate (newRate);

        // Synthesiser::addVoice() propagates the synth's
        // sample rate to each voice at construction — before prepareToPlay —
        // so this is called with 0. Never push an invalid rate into the child
        // DSP (Envelope::setSampleRate asserts > 0, as juce::ADSR's); the real rate arrives
        // when prepareToPlay later calls this again.
        if (newRate <= 0.0)
            return;

        oscEnv.setSampleRate        (newRate);
        pitchEnvelope.setSampleRate (newRate);
        filterEnv.setSampleRate     (newRate);
        cutoffSmoothed.reset        (newRate, 0.005);   // 5 ms ramp (click-safe)
        for (auto& f : iirFilter) f.reset();
        fmEngine.prepare  (newRate);
        noiseGen.prepare  (newRate);
        mpeRampLength = juce::jmax (1, (int) std::lround (0.005 * newRate));
        {
            const int L = juce::jmax (1, (int) std::lround (0.005 * newRate));
            fadeGain.resize ((size_t) L + 1);   // prepare time, not the audio thread
            for (int k = 0; k <= L; ++k)
                fadeGain[(size_t) k] = 0.5f - 0.5f * std::cos (juce::MathConstants<float>::pi * (float) k / (float) L);
        }
        noteGainMove.setTiming (0.0025, newRate, 1.0e-5);   // as the Master Volume's
        ampCorr.setTiming (0.0025, newRate, 1.0e-5);    // tau 2.5 ms, every sample
        fenvCorr.setTiming (0.0025, newRate, 1.0e-5);
        corrF.setTiming (0.006, newRate / 16.0, 1.0e-4); // tau 6 ms, every 16 samples (log2)
        corrQ.setTiming (0.006, newRate / 16.0, 1.0e-4);
        for (auto& k : knob) k.move.setTiming (0.006, newRate / 16.0, 1.0e-4);
        envOctaves.move.setTiming (0.006, newRate / 16.0, 1.0e-4);
        endRamps();
    }

    //==========================================================================
    void startNote (int midiNote, float velocity,
                    juce::SynthesiserSound*, int /*pitchWheel*/) override
    {
        baseFreqHz      = juce::MidiMessage::getMidiNoteInHertz (midiNote);
        currentVelocity = velocity;
        fadeLeft        = 0;
        mpeBeginNote();
        ampCorr.stop();
        ampCorrFresh = false;
        fenvCorr.stop();
        fenvCorrFresh = false;
        finishFilterMove();

        for (auto& uniPhases : phase)
            for (auto& p : uniPhases) p = 0.0;

        oscEnv.noteOn();
        pitchEnvelope.noteOn();
        filterEnv.noteOn();          // propagate noteOn to every EG (multi-EG lifecycle)
        filterSubCount = 0;
        const bool noteMatrix = noteCtx != nullptr && noteCtx->active;
        NoteEval eval {};
        if (noteMatrix)
        {
            // The note starts with its own matrix values: the levels
            // are read by the FM noteOn, the factors are built from its baseInc.
            eval = evaluateNoteMatrix();
            for (int i = 0; i < 4; ++i)
                fmEngine.setOperatorLevel (i, eval.level[i]);
        }
        fmEngine.noteOn (velocity, static_cast<float> (baseFreqHz));
        noiseGen.noteOn (velocity);
        if (noteMatrix)
        {
            pitchModFactor = (double) eval.pitch;
            setFMPitchRatioFactors (eval.pitch, eval.ratio);
            cutoffSmoothed.setCurrentAndTargetValue (eval.cutoff);   // not the previous note's value
            resoTarget = eval.reso;
        }
        else
        {
            alignBaseCutoff();
        }
        // The filter envelope starts, or an LFO moves the filter: the note
        // starts on the state-variable filter.
        fenvSvf = blockCtx->filterEnvOn && filterEnv.isMoving();
        startFilter (noteMatrix ? (double) eval.gain : 1.0);
        if (blockCtx->lfo != nullptr)
            captureLfoNotes();
        if (blockCtx->lfo != nullptr || fenvSvf)
            startSvfMove (true);
        noteGain = eval.gain;
        noteGainMove.active = false;
        noteGainOn  = noteMatrix && (noteCtx->gain || eval.gain != 1.0f);
        if (mpeBendCur != 0.0)   // a zero initial sum leaves the FM factors alone
            mpeSyncFm();
    }

    void stopNote (float /*velocity*/, bool allowTailOff) override
    {
        if (allowTailOff)
        {
           #if RDH_TEST_HOOKS
            if (relTraceSink != nullptr)
                traceReleaseNoteOff();
           #endif
            // A note-off before the first sample of the block in which a
            // sustain correction began: the envelope releases from the value it
            // still holds (the old sustain), so the correction is found again
            // from both envelopes after their note-off.
            rdh::synth::Envelope old;
            if (ampCorrFresh)
            {
                ampCorr.offset (-ampLastDelta);
                old = ampOldCopy;
                old.noteOff();
            }
            oscEnv.noteOff();
            if (ampCorrFresh)
            {
                rdh::synth::Envelope now = oscEnv;
                ampLastDelta = (double) old.getNextSample() - (double) now.getNextSample();
                ampCorr.offset (ampLastDelta);
            }
            pitchEnvelope.noteOff();
            rdh::synth::Envelope fold;
            if (fenvCorrFresh)
            {
                fenvCorr.offset (-fenvLastDelta);
                fold = fenvOldCopy;
                fold.noteOff();
            }
            const bool rested = ! filterEnv.isMoving();
            filterEnv.noteOff();
            if (fenvCorrFresh)
            {
                rdh::synth::Envelope now = filterEnv;
                fenvLastDelta = (double) fold.getNextSample() - (double) now.getNextSample();
                fenvCorr.offset (fenvLastDelta);
            }
            // A held start (see filterEnvBlock) draws the release too, unless
            // the envelope came to rest earlier in this block and the cutoff is
            // there too (heldFall).
            if (fenvHold && ! heldLate() && (rested || ! (blockCtx->filterEnvOn && filterEnv.isReleasing())))
                endHold (false);
            if (! fenvHold && blockCtx->filterEnvOn && blockCtx->rampsAllowed && voiceFilterPath && filterEnv.isReleasing() && ! onSvfPath())
                enterFenvSvf();   // the release moves the cutoff from here
            fmEngine.noteOff();
            noiseGen.noteOff();
        }
        else
        {
            takeFilterState();
            oscEnv.reset();
            pitchEnvelope.reset();
            filterEnv.reset();
            fmEngine.reset();
            noiseGen.reset();
            fadeLeft = 0;
            ampCorr.stop();
            ampCorrFresh = false;
            fenvCorr.stop();
            fenvCorrFresh = false;
            finishFilterMove();
            clearCurrentNote();
        }
    }

    void pitchWheelMoved (int) override {}
    void controllerMoved (int, int) override {}

    // Polyphonic aftertouch for this voice's note and channel: Note Pressure
    // (with MPE on or off; with MPE on the synthesiser skips frozen voices).
    void aftertouchChanged (int value) override { mpe.pressure = (float) value / 127.0f; }

    //==========================================================================
    void renderNextBlock (juce::AudioBuffer<float>& buffer,
                          int startSample, int numSamples) override
    {
        // Voice stays alive while ANY envelope (OSC / FM ops / Noise) is active,
        // so long FM/Noise releases are not cut off (every envelope keeps the voice alive).
        ampCorrFresh = fenvCorrFresh = false;   // from here a note-off follows the first drawn sample
       #if RDH_TEST_HOOKS
        relTracePos = blockCtx->pos + startSample + numSamples;   // where a note-off after this call falls
       #endif
        // A voice without a note draws nothing. One whose envelopes went idle between
        // two calls (its note rested at level 0 and was released there) draws this
        // one: its filter still rings, and is handed over at the end as always.
        if (! isVoiceActive()) { finishNote (startSample); return; }

        // The legacy path's move: a sounding voice joins it (a note that
        // starts during the move too).
        if (filterMoving && ! filterMoveLegacy && ! voiceFilterPath)
            moveToLegacyPath();   // a voice-path move whose path has ended
        if (filterMoving)
        {
            if (filterMoveLegacy && legPos != blockCtx->pos && blockCtx->legacy != nullptr)
            {
                legF = blockCtx->legacy->f;   // the block's first call: the copies restart from the processor's state
                legQ = blockCtx->legacy->q;
                legPos = blockCtx->pos;
            }
        }
        else if (blockCtx->legacyMoving && ! voiceFilterPath)
            beginLegacyMove (startSample);

        const double sr    = getSampleRate();

        // Block-rate voice-wide pitch modulation. factor==1.0 (default /
        // matrix off) leaves baseF bit-identical to baseFreqHz.
        const double baseF = baseFreqHz * pitchModFactor;

        int activeOscs = 0;
        for (int o = 0; o < NUM_OSCS; ++o)
            if (oscEnabled[o]) ++activeOscs;

        // gainScale normalises OSC mix; 0 if no OSC active.
        // FM output is intentionally NOT multiplied by this (FM is independent of the oscillators).
        const float gainScale = (activeOscs > 0)
                                ? 0.18f / static_cast<float> (numUnison * activeOscs)
                                : 0.0f;

        // MPE: while a pitch bend is applied or ramping, the block is drawn in
        // short segments with the bend's factor updated between them (a
        // separate function, so this path stays as it was).
       #ifdef RDH_ENGINE_PROBES
        if (! (mpeRampActive || mpeBendRatio != 1.0 || noteGainOn || mpeForceSegments))
            probeSegments.push_back ({ startSample, numSamples, mpeBendCur, 1.0 });
       #endif
        if (mpeRampActive || mpeBendRatio != 1.0 || noteGainOn || mpeForceSegments)
        {
            if (renderMpeSegments (buffer, startSample, numSamples, sr, gainScale))
            {
                dropFilterState();   // an auto reduce fade ended the note, at gain 0: nothing is left to ring
                return;
            }
        }
        else if (ramping())
        {
            if (renderRamping (buffer, startSample, numSamples, startSample, sr, baseF, gainScale))
            {
                dropFilterState();
                return;
            }
        }
        else if (renderSamples (buffer, startSample, numSamples, startSample, sr, baseF, gainScale))
        {
            dropFilterState();
            return;
        }

        if (! anyEnvelopeActive())
        {
            takeFilterState();
            ringOut (blockCtx->pos + startSample + numSamples);   // the envelopes are at 0, the filter is not
            finishNote (startSample + numSamples);
        }
    }

    //==========================================================================
    // OSC / ADSR / Filter setters (called from processBlock, RT-safe)
    //==========================================================================
    void setOscillators (int w1, int w2, bool en2, int w3, bool en3)
    {
        waveTypes[0] = w1;
        waveTypes[1] = w2;  oscEnabled[1] = en2;
        waveTypes[2] = w3;  oscEnabled[2] = en3;
    }

    void setNumUnison (int n)
    {
        numUnison = juce::jlimit (1, MAX_UNISON_VOICES, n);
        rebuildDetuneMultipliers();
    }

    void setUnisonDetune (float c)
    {
        unisonDetuneCents = c;
        rebuildDetuneMultipliers();
    }

    void setPitchEnvAmount (float s) { pitchEnvAmountSemitones = s; }

    void setPitchEnvAttack (float attackSec)
    {
        juce::ADSR::Parameters p { attackSec, 0.05f, 0.0f, 0.05f };
        pitchEnvelope.setParameters (p);
    }

    // A sustain change while the note sounds: the envelope takes the new
    // value at once (a jump in the sustain stage), so the difference of the
    // two envelopes' next values is added to the envelope and moved back to 0
    // (TwoPoleGlide). The release does not use the sustain (Envelope), so a
    // change during the release is passed on as it is.
    void setADSRParameters (const juce::ADSR::Parameters& p) { oscEnv.setParameters (p); }

    // The processor calls this instead when the block's sustain differs from
    // the last block's.
    void setADSRParametersSustainChanged (const juce::ADSR::Parameters& p)
    {
        if (juce::exactlyEqual (p.sustain, oscEnv.getParameters().sustain) || ! blockCtx->rampsAllowed || ! isVoiceActive()
            || oscEnv.isReleasing())   // the release does not use the sustain: nothing to bridge
            oscEnv.setParameters (p);
        else
            changeAmpSustain (p);
    }

    RDH_NOINLINE void changeAmpSustain (const juce::ADSR::Parameters& p) noexcept
    {
        ampOldCopy = oscEnv;
        rdh::synth::Envelope before = oscEnv;
        oscEnv.setParameters (p);
        rdh::synth::Envelope after = oscEnv;
        ampLastDelta = (double) before.getNextSample() - (double) after.getNextSample();
        ampCorr.offset (ampLastDelta);
        ampCorrFresh = true;
    }

    // The processor's per-block context, set once (see VoiceBlockContext).
    void setBlockContextSource (const VoiceBlockContext* c) noexcept { blockCtx = c != nullptr ? c : &noBlockContext; }

    // At a zero-output switch and when preparing: every correction ends.
    void endRamps() noexcept
    {
        ampCorr.stop();
        ampCorrFresh = false;
        fenvCorr.stop();
        fenvCorrFresh = false;
        corrF.stop();
        corrQ.stop();
        endAmountMove();
        fineUntil = moveUntil = 0;
        if (filterMoving && filterMoveLegacy)
            for (auto& fl : iirFilter) fl.setCoefficients (legFinal());
        else if (filterMoving && dfWarm >= 2)
            iirFilter[0].setCoefficients (juce::IIRCoefficients (dfC[0], dfC[1], dfC[2], 1.0, dfC[3], dfC[4]));
        filterMoving = false;
        lfoPath = dfLoad = dfNote = svfOn = fenvSvf = fenvHold = false;
        taken = {};
    }

    // Where a voice leaves its filter's ringing when its note ends or a new one
    // takes it over (nullptr: it is dropped).
    void setFilterTails (rdh::synth::FilterTails* t) noexcept { filterTails = t; }

    // Preparing while no voice sounds (at an unchanged sample rate the
    // synthesiser does not reach the voices): every correction and move ends.
    void finishRampsKeepingState() noexcept
    {
        ampCorr.stop();
        ampCorrFresh = false;
        fenvCorr.stop();
        fenvCorrFresh = false;
        finishFilterMove();
        legPos = -1;
    }

    void setFilterCoefficients (const juce::IIRCoefficients& c)
    {
        for (auto& f : iirFilter) f.setCoefficients (c);
    }

    //==========================================================================
    // Modulation setters (called from processBlock each block, RT-safe)
    //==========================================================================
    // As the amp envelope's sustain (setADSRParameters), for the filter
    // envelope while the voice filter path is on.
    void setFilterEnvParams (const juce::ADSR::Parameters& p) { filterEnv.setParameters (p); }

    // `pathOn`: the voice filter path in this block (the voice's own flag is
    // still the last block's: the filter target is set after the envelope).
    void setFilterEnvParamsSustainChanged (const juce::ADSR::Parameters& p, bool pathOn)
    {
        if (juce::exactlyEqual (p.sustain, filterEnv.getParameters().sustain) || ! blockCtx->rampsAllowed || ! pathOn || ! isVoiceActive()
            || filterEnv.isReleasing())
            filterEnv.setParameters (p);
        else
            changeFilterEnvSustain (p);
    }

    RDH_NOINLINE void changeFilterEnvSustain (const juce::ADSR::Parameters& p) noexcept
    {
        fenvOldCopy = filterEnv;
        rdh::synth::Envelope before = filterEnv;
        filterEnv.setParameters (p);
        rdh::synth::Envelope after = filterEnv;
        fenvLastDelta = (double) before.getNextSample() - (double) after.getNextSample();
        fenvCorr.offset (fenvLastDelta);
        fenvCorrFresh = true;
        beginFilterMove (false);
    }


    // The legacy path's coefficients changed (the processor's filterChanged).
    // `glide`: the processor moves them (the voice joins in renderNextBlock if
    // it sounds). `leaving`: the voice filter path just ended; a sounding voice
    // moves from its coefficients to the legacy ones by its own correction.
    void setLegacyCoefficients (const juce::IIRCoefficients& c, bool glide, bool leaving)
    {
        const bool sounding = blockCtx->rampsAllowed && isVoiceActive();
        if (glide && sounding)
            return;
        if (leaving && sounding && blockCtx->legacy != nullptr)
        {
            moveToLegacyPath();
            return;
        }
        if (filterMoving)
            finishFilterMove();
        setFilterCoefficients (c);
    }

    // A filter parameter changed while the voice filter path is on (or the
    // path just began), after the block's filter setters: a sounding voice
    // moves from the coefficients it uses to the new values by a correction.
    // `jumpBase`: the cutoff parameter changed or the path began, so the base
    // cutoff is set to its target at once (the correction does the ramp).
    // `egStarts`: the filter envelope amount left 0, so the envelope, stopped
    // until now, starts its attack (filterEnvBlock has held the start or put
    // the voice on the state-variable filter): the fine section by time, as at
    // a note start.
    void beginVoiceFilterMove (bool jumpBase, bool egStarts) noexcept
    {
        if (! blockCtx->rampsAllowed || ! isVoiceActive() || ! voiceFilterPath)
            return;
        double f0, q0;
        currentFQ (f0, q0);
        if (fenvHold && heldLate())
            f0 = heldWant;   // the cutoff the envelope asks for: what the limit still holds back would go into
                             // the correction, and a release would add it on the way up
        if (jumpBase)
            cutoffSmoothed.setCurrentAndTargetValue (cutoffSmoothed.getTargetValue());
        voiceBase = cutoffSmoothed.getCurrentValue();
        float baseF = voiceBase, baseQ = resoTarget;
        const float fenv = envelopeNow();
        const double sr = getSampleRate();
        if (lfoPath && blockCtx->lfo != nullptr)   // the LFO path: the values at the block's first multiple of 16
        {
            const auto& c = *blockCtx->lfo;
            lfoFilterAt (c, lfoNotes, c.notePath ? lfoNumNotes : 0, c.grid, baseF, baseQ);
            keepLfoRef (c);
            // From the values looked ahead for that point before the change, not
            // from those in use: a jump of the LFO between the two would go into
            // the correction. None in the fine section, and none to trust after a
            // rate change in this block (looked ahead with the old increment):
            // from the old settings' values there, which lfoFilterBlock has kept,
            // with the last block's envelope amount, as lfoValuesAt works them out.
            if (svfOn && svfHaveNext && ! dfFirst)
                svfFQ (svfNext, f0, q0);
            else if (joinHave)
            {
                const float fP = joinF < 0.0f ? baseF : joinF, qP = joinF < 0.0f ? baseQ : joinQ;
                const float effP = envOctaves.move.active ? withEnvelope (fP, fenv, sr)
                                                          : juce::jlimit (20.0f, (float) (sr * 0.49), fP * std::exp2f (fenv * fenvAmountWas * 7.0f));
                f0 = juce::jlimit (20.0, sr * 0.49, std::exp2 (std::log2 ((double) effP) + joinS2F));
                q0 = juce::jlimit (0.1, 10.0, std::exp2 (std::log2 ((double) qP) + joinS2Q));
            }
        }
        joinHave = false;
        const double eff = (double) withEnvelope (baseF, fenv, sr);
        corrF.offset (std::log2 (f0) - std::log2 (eff) - corrF.s2);
        corrQ.offset (std::log2 (q0) - std::log2 ((double) baseQ) - corrQ.s2);
        if (egStarts && (fenvSvf || fenvHold))
            fineUntil = blockCtx->pos + fineSamples (sr);
        if (fenvHold)
            moveUntil = std::numeric_limits<std::int64_t>::max();   // until endHold
        beginFilterMove (false);
    }

    // A matrix source or slot gave a sounding voice that stays on its path
    // another cutoff or resonance: the difference between the old and the new
    // values, both with the envelope's present value, goes into the corrections.
    // Not the coefficients in use, as for a knob: they are some samples old, and
    // the envelope's own motion since then would be taken for a change to join, in
    // every block of a wheel that keeps moving.
    void joinFilterTarget() noexcept
    {
        if (! blockCtx->rampsAllowed || ! isVoiceActive() || ! voiceFilterPath)
            return;
        cutoffSmoothed.setCurrentAndTargetValue (cutoffSmoothed.getTargetValue());
        voiceBase = cutoffSmoothed.getCurrentValue();
        const float fenv = envelopeNow();
        const auto  at   = [&] (float base) { return std::log2 ((double) withEnvelope (base, fenv, getSampleRate())); };
        corrF.offset (at (cutoffWas) - at (voiceBase));
        corrQ.offset (std::log2 ((double) resoWas) - std::log2 ((double) resoTarget));
        beginFilterMove (false);
    }

    // The filter envelope on the voice filter, once per block while the voice
    // filter path is on, after the block's filter setters and before
    // lfoFilterBlock and beginVoiceFilterMove. While the envelope moves (attack,
    // decay, release) and its amount is in use, the voice's filter is the
    // state-variable filter of the LFO path: with coefficients changed every 64
    // samples the transposed form steps at each change, and near the upper
    // limit of the cutoff its poles ring close to the Nyquist frequency. A
    // sounding voice enters it here (note starts and note-offs enter at their
    // own sample) and leaves it once the envelope has reached its sustain or
    // its end, or the amount is no longer in use: the direct form I continues
    // and lands on the normal path's coefficients at a 64-sample boundary.
    // An amount that leaves 0 while the note sounds, with no LFO on the filter,
    // starts the envelope from a held start instead (`egStarts`, renderHeld):
    // for the same motion through a sound's low partials the state-variable
    // filter gives a louder 1-8 kHz band than the direct form I. It lasts until
    // the envelope rests and the cutoff, which falls no faster than a limit
    // (heldFall), is there; an LFO that starts meanwhile waits for the cutoff.
    void filterEnvBlock (bool egStarts) noexcept
    {
        const bool moving = blockCtx->filterEnvOn && filterEnv.isMoving();
        if (fenvHold)
        {
            if (! heldLate() && (! moving || blockCtx->lfo != nullptr))   // an LFO that starts waits until the cutoff is there (lfoFilterBlock)
                endHold (moving);
        }
        else if (fenvSvf)
        {
            if (! moving)
                leaveFenvSvf();
        }
        else if (moving && blockCtx->rampsAllowed && isVoiceActive())
        {
            if (egStarts && blockCtx->lfo == nullptr && ! lfoPath)
            {
                fenvHold = heldFirst = true;   // beginVoiceFilterMove starts the move
                double q;
                currentFQ (heldF, q);
                heldWant = heldF;
                heldPos  = blockCtx->pos;
               #if RDH_TEST_HOOKS
                traceFilterEvent (blockCtx->pos, "fhold");
               #endif
            }
            else
                enterFenvSvf();
        }
    }

    // An LFO on the filter (the block context's `lfo`), once per block while
    // it is set or was set in the previous block, after the block's filter
    // setters and applyNoteMatrix and before beginVoiceFilterMove. A sounding
    // voice enters the LFO path (the move re-anchored to the context's values)
    // or leaves it (re-anchored to the normal path's values); on the path, a
    // change of the context's values or the voice's note slots against those
    // its coefficients were anchored to is joined at the block's first
    // multiple of 16 (which may lie past a short block: a block without one
    // still updates the coefficients during a fine section) by adding the log2
    // difference to the corrections. Both sides are evaluated with this block's
    // LFO phases and increments, so the difference holds only the compared
    // values (not a rate change, which could put a waveform's jump between
    // them). The cutoff and the resonance knob move by glides of their own
    // (KnobGlide): a fixed difference would be wrong once the LFO has moved on,
    // at the limits and where it adds to a low resonance. A held start
    // (filterEnvBlock) goes on until its cutoff is there; the voice enters the
    // LFO path after it.
    void lfoFilterBlock() noexcept
    {
        joinHave = false;
        const auto* c = blockCtx->lfo;
        if (fenvHold)   // the LFO waits (filterEnvBlock); until then what it gives per block is a target to move to, as a wheel's
        {
            if (filterTargetMoved)
                joinFilterTarget();
            return;
        }
        if (c == nullptr)
        {
            if (lfoPath)
                leaveLfoPath();
            return;
        }
        if (! blockCtx->rampsAllowed || ! isVoiceActive())
            return;
        if (! lfoPath || ! filterMoving || filterMoveLegacy)
        {
            enterLfoPath();
            return;
        }
        // A rate change is not joined (the phase runs on), but the value looked
        // ahead for this block's first multiple of 16 was extrapolated with the
        // old increment: a jump of the waveform in between would come back 16
        // samples later. The filter takes its current and next values from this
        // block again, at its first sample.
        if (svfOn && (! rdh::synth::TwoPoleGlide::same (c->lfo[0].inc, lfoRef.lfo[0].inc)
                      || ! rdh::synth::TwoPoleGlide::same (c->lfo[1].inc, lfoRef.lfo[1].inc)))
            dfFirst = true;
        const int nn = c->notePath ? lfoNumNotes : 0;
        joinHave = true;   // for beginVoiceFilterMove: joinF < 0 = the context's own values (nothing to join)
        joinF    = -1.0f;
        joinS2F  = corrF.s2;
        joinS2Q  = corrQ.s2;
        if (! c->sameValuesAs (lfoRef) || ! rdh::synth::LfoFilterContext::sameNotes (lfoNotes, nn, lfoRefNotes, lfoRefNumNotes))
        {
            for (int i = 0; i < 2; ++i)
            {
                lfoRef.lfo[i].phase = c->lfo[i].phase;
                lfoRef.lfo[i].inc   = c->lfo[i].inc;
            }
            lfoRef.start = c->start;
            float fP, qP, fC, qC;
            lfoFilterAt (lfoRef, lfoRefNotes, lfoRefNumNotes, c->grid, fP, qP);
            knob[0].to (lfoRef.cutoff, c->cutoff);
            knob[1].to (lfoRef.resonance, c->resonance);
            lfoFilterAt (*c, lfoNotes, nn, c->grid, fC, qC);
            const double dF = std::log2 ((double) fP) - std::log2 ((double) fC);
            const double dQ = std::log2 ((double) qP) - std::log2 ((double) qC);
            joinF = fP;
            joinQ = qP;
            if (! rdh::synth::TwoPoleGlide::same (dF, 0.0))
                corrF.offset (dF);
            if (! rdh::synth::TwoPoleGlide::same (dQ, 0.0))
                corrQ.offset (dQ);
           #if RDH_TEST_HOOKS
            if (lfoTraceSink != nullptr)
            {
                char buf[120];
                std::snprintf (buf, sizeof (buf), "LFC v=%d pos=%lld dF=%.17g dQ=%.17g\n", lfoTraceVoice, (long long) c->grid, dF, dQ);
                *lfoTraceSink << buf;
            }
           #endif
        }
        keepLfoRef (*c);
    }

    bool isOnLfoPath() const noexcept { return lfoPath; }
    bool isOnFilterEnvPath() const noexcept { return fenvSvf; }
    bool isOnHeldStart() const noexcept { return fenvHold; }

    // After a switch at zero output (the filter state cleared and the moves
    // ended): a sounding voice whose filter an LFO or the filter envelope moves
    // starts the state-variable filter again from this block's values.
    void restartSvfFilter() noexcept
    {
        if (! isVoiceActive())
            return;
        fenvSvf = blockCtx->filterEnvOn && filterEnv.isMoving();
        if (fenvSvf)
        {
            alignBaseCutoff();
            voiceBase = cutoffSmoothed.getCurrentValue();
        }
        if (blockCtx->lfo != nullptr || fenvSvf)
            startSvfMove (false);
    }

    // Every block, before the filter target, filterEnvBlock and lfoFilterBlock:
    // the amount in use at the end of the last block is kept, and what lfoFilterBlock kept in the last
    // block is dropped. `pathOn`: the voice filter path in this block (the
    // voice's own flag is still the last block's).
    void setFilterEnvAmount (float a, bool pathOn) noexcept
    {
        joinHave = false;
        fenvAmountWas = amountInUse;
        if (! juce::exactlyEqual (a, filterEnvAmount))
            changeFilterEnvAmount (a, pathOn);
    }
    void setPitchModFactor  (double f)                         { pitchModFactor = f; }

    void setFMPitchRatioFactors (float pitchFactor, const float* ratioFactorPerOp)
    {
        fmMatrixPitch = pitchFactor;
        std::copy (ratioFactorPerOp, ratioFactorPerOp + rdh::synth::FMEngine::MAX_OPERATORS, fmMatrixRatios.begin());
        if (mpeAppliedRatio != 1.0)
            fmEngine.setPitchRatioFactors ((float) ((double) pitchFactor * mpeAppliedRatio), ratioFactorPerOp);
        else
            fmEngine.setPitchRatioFactors (pitchFactor, ratioFactorPerOp);
    }

    // Enables the voice's own coefficients: every 64 samples, or the
    // state-variable filter while the filter envelope or an LFO moves them
    // (filterEnvBlock, lfoFilterBlock). While active the
    // legacy processor-side setFilterCoefficients path must stay quiet; the
    // processor forces a coefficient resync when the path deactivates.
    void setFilterTarget (float cutoffHz, float reso, bool active)
    {
        voiceFilterPath   = active;
        filterTargetMoved = active && (! juce::exactlyEqual (cutoffHz, cutoffSmoothed.getTargetValue()) || ! juce::exactlyEqual (reso, resoTarget));
        cutoffWas = cutoffSmoothed.getTargetValue();
        resoWas   = resoTarget;
        if (active)
        {
            cutoffSmoothed.setTargetValue (cutoffHz);
            resoTarget = reso;
        }
    }

    // This block gave the voice another cutoff or resonance: a knob, or a matrix
    // source or slot.
    bool isFilterTargetMoved() const noexcept { return filterTargetMoved; }

    // Every block, after the FM and noise setters and the voice's own matrix
    // values: a sounding voice moves to what changed.
    void applyFmAndNoiseSettings() noexcept
    {
        const bool glide = blockCtx->rampsAllowed && isVoiceActive();
        fmEngine.applySettings (glide);
        noiseGen.applySettings (glide);
    }

    //==========================================================================
    // FM setters
    //==========================================================================
    void setFMEnabled        (bool e)  { fmEngine.setEnabled (e); }
    void setFMOsRatioCap     (int cap) { fmEngine.setOsRatioCap (cap); }
    int  getFMOsRatio() const noexcept { return fmEngine.getOsRatio(); }
    void setFMOutputLevel    (float l) { fmEngine.setOutputLevel (l); }
    void setFMAlgorithmSet   (rdh::synth::FMEngine::AlgoSet s) { fmEngine.setAlgorithmSet (s); }
    void settleFMAlgorithmSetSwitch() noexcept                   { fmEngine.finishAlgoSetSwitch(); }
    // A preset switch at zero output: the voice's filter starts again, empty
    // and with the new coefficients from its next sample (the base cutoff at its
    // target, taken at once). Filled with the old ones first, it would ring into
    // the fade-in (cutoff 20000 -> 300).
    void resetFilterState() noexcept
    {
        iirFilter[0].reset();
        alignBaseCutoff();
        filterSubCount = 0;
    }
    void setFMAlgorithm      (int a)   { fmEngine.setAlgorithm (a); }
    void setFMFeedback       (float f) { fmEngine.setFeedback (f); }
    void setFMOperatorEg     (int idx, const rdh::synth::FMEngine::OperatorEgExtras& x)
    {
        fmEngine.setOperatorEg (idx, x);
    }
    void setFMOperatorFeedback (int idx, float amount) { fmEngine.setOperatorFeedback (idx, amount); }
    void setFMOperatorParams (int idx, const rdh::synth::OperatorParams& p)
    {
        fmEngine.setOperatorParams (idx, p);
    }

    //==========================================================================
    // Noise setters
    //==========================================================================
    void setNoiseEnabled    (bool  e) { noiseGen.setEnabled (e); }
    void setNoiseType       (int   t) { noiseGen.setType (t); }
    void setNoiseLevel      (float l) { noiseGen.setLevel (l); }
    void setNoiseFilterSend (float s) { noiseGen.setFilterSend (s); }
    void setNoiseDirectOut  (float d) { noiseGen.setDirectOut (d); }
    void setNoiseEGParams   (float a, float d, float s, float r)
    {
        noiseGen.setEGParams (a, d, s, r);
    }

   #if RDH_TEST_HOOKS
    // Offline diagnostics (read-only): the settings this voice was given.
    juce::String describeSettings() const
    {
        const auto a = oscEnv.getParameters();
        const auto c = iirFilter[0].getCoefficients();
        juce::String s = juce::String ("waves=") + juce::String (waveTypes[0]) + "," + juce::String (waveTypes[1]) + ","
                       + juce::String (waveTypes[2]) + " on=" + (oscEnabled[1] ? "1" : "0") + (oscEnabled[2] ? "1" : "0")
                       + " unison=" + juce::String (numUnison) + "," + juce::String (unisonDetuneCents, 4)
                       + " adsr=" + juce::String (a.attack, 6) + "," + juce::String (a.decay, 6) + ","
                       + juce::String (a.sustain, 6) + "," + juce::String (a.release, 6)
                       + " iir=";
        for (int k = 0; k < 5; ++k)
            s << juce::String (c.coefficients[k], 9) << (k < 4 ? "," : "");
        s << " cutoffTarget=" << juce::String (cutoffSmoothed.getTargetValue(), 4) << " reso=" << juce::String (resoTarget, 4)
          << " voiceFilter=" << (voiceFilterPath ? "1" : "0") << " fenv=" << juce::String (filterEnvAmount, 6)
          << " pitchEnv=" << juce::String (pitchEnvAmountSemitones, 6) << " " << fmEngine.describeSettings()
          << " noise=" << noiseGen.describeSettings();
        return s;
    }
    void seedNoiseForTesting (std::uint64_t seed) noexcept { noiseGen.seedForTesting (seed); }
    // The parameter-change moves under way ("" when none).
    juce::String describeRamps() const
    {
        if (! ampCorr.active && ! fenvCorr.active && ! filterMoving)
            return {};
        return juce::String ("amp=") + (ampCorr.active ? "1:" : "0:") + juce::String (ampCorr.s2, 6)
             + " fenv=" + (fenvCorr.active ? "1:" : "0:") + juce::String (fenvCorr.s2, 6)
             + " filt=" + (filterMoving ? (filterMoveLegacy ? "legacy" : "voice") : "off") + ":" + juce::String (dfWarm)
             + " corr=" + juce::String (corrF.s2, 5) + "," + juce::String (corrQ.s2, 5)
             + " leg=" + juce::String (legF.s2, 5) + "," + juce::String (legQ.s2, 5)
             + " fine=" + juce::String ((juce::int64) fineUntil) + " until=" + juce::String ((juce::int64) moveUntil);
    }

    // Release traces (--trace-release). The processor sets the sink before the
    // voices render each block; the lines are read by offline release checks.
    // Floats are printed with 9 significant digits (exact for float).
    void setReleaseTraceSink (juce::String* sink, int voiceIndex) noexcept { relTraceSink = sink; relTraceVoice = voiceIndex; }
    void setLfoTraceSink (juce::String* sink, int voiceIndex) noexcept     { lfoTraceSink = sink; lfoTraceVoice = voiceIndex; }
    static juce::String relG9 (float v)
    {
        char b[40];
        std::snprintf (b, sizeof (b), "%.9g", (double) v);
        return b;
    }
    template <typename Fn>
    void forEachTracedEnvelope (Fn&& fn) const
    {
        static const char* const ops[] = { "op1", "op2", "op3", "op4", "op5", "op6" };
        fn (0, "amp", oscEnv);
        fn (1, "fenv", filterEnv);
        fn (2, "noise", noiseGen.envelope());
        fn (3, "pitch", pitchEnvelope);
        for (int i = 0; i < fmEngine.operatorCount(); ++i)
            fn (4 + i, ops[i], fmEngine.operatorEnvelope (i));
    }
    // The stages before the block's parameters, so that an envelope they stop
    // (a release from the value 0: rate 0) is reported with juce::ADSR's rate.
    void snapshotReleaseStages() noexcept
    {
        relPrevStage.fill (0);
        forEachTracedEnvelope ([&] (int k, const char*, const rdh::synth::Envelope& e) { relPrevStage[(size_t) k] = (std::uint8_t) e.getStage(); });
    }
    // After this block's parameters, before it is drawn: every envelope that
    // is not idle (stage 1 attack .. 4 release, value, value at the note-off,
    // release rate, juce::ADSR's release rate, sustain, release), then what
    // decides whether each one is heard, and which FM operators were given new
    // envelope values since the last block.
    juce::String describeReleaseBlock()
    {
        juce::String s;
        forEachTracedEnvelope ([&] (int k, const char* kind, const rdh::synth::Envelope& e)
        {
            const auto& p = e.getParameters();
            if (! e.isActive())
            {
                if (relPrevStage[(size_t) k] == 4)   // stopped by this block's parameters
                    s << "RELSTOP v" << relTraceVoice << " " << kind << " start=" << relG9 (e.getReleaseStart())
                      << " juce=" << relG9 (e.getJuceReleaseRate()) << " sus=" << relG9 (p.sustain) << " rel=" << relG9 (p.release) << "\n";
                return;
            }
            s << "REL v" << relTraceVoice << " " << kind << " st=" << e.getStage() << " val=" << relG9 (e.getValue())
              << " start=" << relG9 (e.getReleaseStart()) << " rate=" << relG9 (e.getReleaseRate())
              << " juce=" << relG9 (e.getJuceReleaseRate()) << " sus=" << relG9 (p.sustain) << " rel=" << relG9 (p.release) << "\n";
        });
        int changed = 0;
        for (int i = 0; i < fmEngine.operatorCount(); ++i)
        {
            const auto& p = fmEngine.operatorEnvelope (i).getParameters();
            auto& q = relTraceOpParams[(size_t) i];
            if (! juce::exactlyEqual (p.attack, q.attack) || ! juce::exactlyEqual (p.decay, q.decay)
                || ! juce::exactlyEqual (p.sustain, q.sustain) || ! juce::exactlyEqual (p.release, q.release))
                changed |= 1 << i;
            q = p;
        }
        if (s.isNotEmpty())
            s << "AUD v" << relTraceVoice << " fm=" << (fmEngine.isEnabled() ? 1 : 0) << " adsr=" << (fmEngine.usesAdsr() ? 1 : 0)
              << " noise=" << (noiseGen.isEnabled() ? 1 : 0) << " fpath=" << (voiceFilterPath ? 1 : 0)
              << " famt=" << relG9 (filterEnvAmount) << " pamt=" << relG9 (pitchEnvAmountSemitones) << " opchg=" << changed << "\n";
        return s;
    }
    void traceReleaseNoteOff()
    {
        forEachTracedEnvelope ([&] (int, const char* kind, const rdh::synth::Envelope& e)
        {
            if (! e.isActive())
                return;
            const auto& p = e.getParameters();
            *relTraceSink << "RELOFF pos=" << relTracePos << " v" << relTraceVoice << " " << kind << " st=" << e.getStage()
                          << " val=" << relG9 (e.getValue()) << " sus=" << relG9 (p.sustain) << " rel=" << relG9 (p.release)
                          << " n=" << (e.isReleasing() ? 2 : 1) << "\n";
        });
    }
   #endif

    // Offline diagnostics (read-only): whether a note is assigned, whether any
    // envelope still rings, and the FM engine's envelope states.
    juce::String describe() const
    {
        return juce::String ("playing=") + (getCurrentlyPlayingNote() >= 0 ? "1" : "0")
             + " env=" + (anyEnvelopeActive() ? "1" : "0")
             + " fm: " + fmEngine.describe()
             + " note=" + juce::String (getCurrentlyPlayingNote());
    }

    //==========================================================================
    // CPU auto reduce: fade this voice out over 5 ms (raised cosine), then stop it (audio
    // thread). A new note, a hard stop or the envelopes ending clear the fade;
    // a note-off during the fade starts the release and the fade goes on.
    void beginFadeOut() noexcept
    {
        if (fadeLeft > 0 || getCurrentlyPlayingNote() < 0)
            return;
        if (fadeGain.size() < 2)   // not prepared
            return;
        fadeLength = juce::jlimit (1, (int) fadeGain.size() - 1, (int) std::lround (0.005 * getSampleRate()));
        fadeLeft   = fadeLength;
    }

    bool isFadingOut()        const noexcept { return fadeLeft > 0; }
    int  getFadeSamplesLeft() const noexcept { return fadeLeft; }

    //==========================================================================
    // MPE (driven by RdhSynthesiser on the audio thread). The voice keeps its
    // note's channel, zone, generation and per-note values; "frozen" means the
    // note was released (or a newer note took its channel) and no longer
    // follows its member channel.
    struct MpeContext
    {
        const rdh::synth::MpeState* state = nullptr;
        const rdh::synth::MpeStart* start = nullptr;
    };
    void setMpeContext (const MpeContext& c) noexcept   { mpeCtx = c; }

    // Per-note Mod Matrix: the processor's block context, set once.
    void setNoteMatrixContext (const rdh::synth::NoteMatrixContext* c) noexcept { noteCtx = c; }

    // Block start, per-note evaluation on: this voice's filter target, pitch
    // and FM factors, operator levels 1-4 and note gain from the block's
    // instance sources and its own Note Pressure / Note Slide.
    void applyNoteMatrix (bool filterPath) noexcept
    {
        const auto e = evaluateNoteMatrix();
        setFilterTarget (e.cutoff, e.reso, filterPath);
        if (blockCtx->lfo != nullptr)
            captureLfoNotes();
        pitchModFactor = (double) e.pitch;
        setFMPitchRatioFactors (e.pitch, e.ratio);
        for (int i = 0; i < 4; ++i)
            fmEngine.setOperatorLevel (i, e.level[i]);
        setNoteGainTarget (e.gain, noteCtx->gain);
    }

    // Block start, per-note evaluation off: a note gain still applied moves
    // to 1, then the voice stops applying it.
    void noteMatrixOff() noexcept
    {
        if (noteGainOn)
            setNoteGainTarget (1.0f, false);
    }

    float getNotePressure() const noexcept { return mpe.pressure; }

    // Note Slide with the zone master's CC74 added, clamped to +-1.
    float getNoteSlideTotal() const noexcept
    {
        return juce::jlimit (-1.0f, 1.0f, mpe.slide + mpeMasterSlide());
    }

    int           getMpeChannel()    const noexcept     { return mpe.channel; }
    int           getMpeZone()       const noexcept     { return mpe.zone; }
    std::uint32_t getMpeGeneration() const noexcept     { return mpe.generation; }
    bool          isMpeFrozen()      const noexcept     { return mpe.frozen; }
    void mpeFreeze() noexcept
    {
        if (mpe.frozen)
            return;
        mpe.frozenPerNote = mpePerNoteSemitones();
        mpe.frozen = true;
    }

    // A newer note started on this voice's channel: the per-note bend stays at
    // its semitones. Not "frozen": polyphonic aftertouch, addressed
    // by note number, still reaches the voice while its key is down.
    void mpeFixPerNote() noexcept
    {
        if (mpe.frozen || mpe.perNoteFixed)
            return;
        mpe.frozenPerNote = mpePerNoteSemitones();
        mpe.perNoteFixed  = true;
    }
    void          mpeSetNoteBend     (int bend14) noexcept  { mpe.bend = bend14; mpeRetarget(); }
    void          mpeSetNotePressure (float p)    noexcept  { mpe.pressure = p; }
    void          mpeSetNoteSlide    (float s)    noexcept  { mpe.slide = s; }

    // The voice's channel left its zone (zone layout change): it keeps its
    // values and no longer follows the zone's master.
    void mpeLeaveZone() noexcept
    {
        mpeFreeze();
        mpe.fixedMaster      = mpeMasterSemitones();
        mpe.fixedMasterSlide = mpeMasterSlide();
        mpe.leftZone    = true;
    }

    // A bend input changed (member or master bend, a range, the zone): the
    // total becomes the ramp's new target. An unchanged target changes nothing.
    void mpeRetarget() noexcept
    {
        const double target = mpePerNoteSemitones() + mpeMasterSemitones();
        if (juce::exactlyEqual (target, mpeBendTarget))
            return;
        mpeBendStart  = mpeBendCur;
        mpeBendTarget = target;
        mpeRampStep   = 0;
        mpeRampLeft   = 0;
        mpeRampLast   = false;
        mpeRampActive = true;
    }

   #if RDH_TEST_HOOKS
    void   setMpeForceSegments (bool on) noexcept { mpeForceSegments = on; }
   #endif
   #ifdef RDH_ENGINE_PROBES
    const rdh::synth::FMEngine& probeFmEngine() const noexcept { return fmEngine; }
    double probeOscPhase (int u, int o) const noexcept           { return phase[u][o]; }
    void   probeSetOscPhase (int u, int o, double p) noexcept    { phase[u][o] = p; }
    // Each renderSamples call since the last take: its position in the
    // block, length, bend (semitones) and the factor used.
    struct ProbeSegment { int start = 0, length = 0; double semitones = 0.0, ratio = 1.0; };
    std::vector<ProbeSegment> probeTakeSegments() { auto s = probeSegments; probeSegments.clear(); return s; }
    double probeMpeTarget()  const noexcept { return mpeBendTarget; }
    bool   probeMpeRamping() const noexcept { return mpeRampActive; }
   #endif

    juce::String describeMpe() const
    {
        return "ch=" + juce::String (mpe.channel) + " z=" + juce::String (mpe.zone)
             + " gen=" + juce::String ((juce::int64) mpe.generation)
             + " frz=" + juce::String (mpe.frozen ? 1 : 0) + " fix=" + juce::String (mpe.perNoteFixed ? 1 : 0)
             + " left=" + juce::String (mpe.leftZone ? 1 : 0)
             + " bend=" + juce::String (mpe.bend)
             + " pres=" + juce::String (mpe.pressure, 4) + " slide=" + juce::String (mpe.slide, 4)
             + " slidetot=" + juce::String (getNoteSlideTotal(), 4)
             + " gain=" + juce::String (noteGain, 6) + "/" + juce::String (noteGainMove.active ? noteGainMove.target : (double) noteGain, 6)
             + ":" + juce::String (noteGainMove.active ? 1 : 0) + " gon=" + juce::String (noteGainOn ? 1 : 0)
             + " semi=" + juce::String (mpeBendCur, 6) + "/" + juce::String (mpeBendTarget, 6)
             + " ramp=" + juce::String (mpeRampActive ? 1 : 0) + ":" + juce::String (mpeRampStep);
    }

   #if RDH_TEST_HOOKS
    // Renderer diagnostics (message thread, between blocks): fades that began
    // or ended since the last call, with the sample offset within the block.
    struct FadeEvent { bool start; int offset; };
    std::vector<FadeEvent> takeFadeEvents()
    {
        std::vector<FadeEvent> v (fadeLog.begin(), fadeLog.begin() + fadeLogCount);
        fadeLogCount = 0;
        return v;
    }
   #endif

private:
    // A move or correction is under way (see renderSamples).
    bool renderRamping (juce::AudioBuffer<float>& target, int targetStart, int n, int absStart,
                        double sr, double baseF, float gainScale) noexcept
    {
        // FM or noise settings on their way: one sample at a time, so that the
        // loops stay as they are.
        int done = 0;
        for (; done < n && (fmEngine.isMoving() || noiseGen.isMoving()); ++done)
        {
            fmEngine.step();
            noiseGen.step();
            if (renderMoving (target, targetStart + done, 1, absStart + done, sr, baseF, gainScale))
                return true;
        }
        return done < n && renderMoving (target, targetStart + done, n - done, absStart + done, sr, baseF, gainScale);
    }

    bool renderMoving (juce::AudioBuffer<float>& target, int targetStart, int n, int absStart,
                       double sr, double baseF, float gainScale) noexcept
    {
        if (fenvHold)
            return renderHeld (target, targetStart, n, absStart, sr, baseF, gainScale);
       #if RDH_TEST_HOOKS
        const bool wasMoving = filterMoving;
        const bool ended = onSvfPath() ? renderSamples<true, true> (target, targetStart, n, absStart, sr, baseF, gainScale)
                                       : renderSamples<true> (target, targetStart, n, absStart, sr, baseF, gainScale);
        if (wasMoving && ! filterMoving && ! ended)
            traceFilterEvent (blockCtx->pos + absStart + n, "landed");   // within this call
        return ended;
       #else
        return onSvfPath() ? renderSamples<true, true> (target, targetStart, n, absStart, sr, baseF, gainScale)
                           : renderSamples<true> (target, targetStart, n, absStart, sr, baseF, gainScale);
       #endif
    }

    // The per-sample voice loop (kept out of line so that what calls it, with
    // or without MPE, does not change how it is compiled). Adds n samples to
    // target from targetStart; absStart is the same position in the block
    // (fade log). Returns true when an auto reduce fade ended and stopped the
    // voice.
    // Lfo: the state-variable filter of the LFO path, also used while the
    // filter envelope moves (it does not change inside the loop; a loop of its
    // own, so that the other moves are compiled as before).
    template <bool Ramping = false, bool Lfo = false>
    RDH_NOINLINE bool renderSamples (juce::AudioBuffer<float>& target, int targetStart, int n, int absStart,
                                     double sr, double baseF, float gainScale) noexcept
    {
        const int numCh = target.getNumChannels();

        for (int i = 0; i < n; ++i)
        {
            // --- Pitch envelope (exp2f + early exit when amount == 0) ---
            const float pitchEnvSamp = pitchEnvelope.getNextSample();
            double modFreq = baseF;
            if (pitchEnvAmountSemitones != 0.0f)
                modFreq *= static_cast<double> (
                    std::exp2f (pitchEnvSamp * pitchEnvAmountSemitones / 12.0f));

            // --- OSC (unison) — cached detuneMultiplier avoids per-sample std::pow ---
            float oscSum = 0.0f;
            for (int u = 0; u < numUnison; ++u)
            {
                const double freq = modFreq * uniDetuneMultiplier[u]; // cached multiplier, no std::pow

                for (int o = 0; o < NUM_OSCS; ++o)
                {
                    if (!oscEnabled[o]) continue;
                    oscSum      += generateSample (phase[u][o], waveTypes[o]);
                    phase[u][o] += freq / sr;
                    // Subtracting the whole part instead of 1: identical for a phase in
                    // [1, 2) (an increment below 1), and it folds an increment above 1
                    // (the pitch pushed past the sample rate) back into [0, 1) so the
                    // saw / triangle stay bounded. No extra comparison in the loop.
                    if (phase[u][o] >= 1.0) phase[u][o] -= std::floor (phase[u][o]);
                }
            }

            // --- OSC gain envelope ---
            float envVal = oscEnv.getNextSample();
            if constexpr (Ramping)
                if (ampCorr.active)
                    envVal += (float) ampCorr.step();

            // --- FM (NOT multiplied by gainScale or oscEnv; has its own EG) ---
            const float fmSamp = fmEngine.template processSample<Ramping ? (Lfo ? 2 : 1) : 0>();

            // --- Noise ---
            const float noiseRaw      = noiseGen.processSample();
            const float noiseToFilter = noiseRaw * noiseGen.getFilterSend();
            const float noiseDirect   = noiseRaw * noiseGen.getDirectOut();

            // --- Signal path ---
            // OSC × oscEnv(gain) → Mixer → Filter
            // FM: independent EG, no oscEnv scaling
            // Noise filterSend: own EG inside NoiseGen, no oscEnv scaling
            const float toFilter = oscSum * gainScale * envVal * currentVelocity
                                   + fmSamp
                                   + noiseToFilter;

            float filtered = 0.0f;
            bool  moved    = false;
            if constexpr (Ramping)
            {
                if (filterMoving)
                {
                    if constexpr (Lfo)
                        filtered = lfoSvfSample (toFilter, absStart + i, sr);
                    else
                        filtered = filterMoveSample (toFilter, absStart + i, sr);
                    moved = true;
                }
            }
            if (! moved)
            {
            // Per-64-sample coefficient path (the filter envelope at rest or
            // its amount 0 / matrix Cutoff-Reso without an LFO).
            // Default (voiceFilterPath == false) skips everything → legacy
            // processor-side coefficients stay in charge, output bit-exact.
            if (voiceFilterPath)
            {
                const float fenv = filterEnv.getNextSample(); // per-sample EG advance
                if (filterSubCount == 0)
                {
                    const float base = cutoffSmoothed.skip (64);
                    const float eff  = juce::jlimit (20.0f, (float) (sr * 0.49),
                                                     base * std::exp2f (fenv * filterEnvAmount * 7.0f));
                    iirFilter[0].setCoefficients (
                        juce::IIRCoefficients::makeLowPass (sr, eff, resoTarget));
                }
                if (++filterSubCount >= 64) filterSubCount = 0;
            }

            filtered = iirFilter[0].processSingleSampleRaw (toFilter);
            }

            // Noise direct-out bypasses filter
            float finalOut = filtered + noiseDirect;

            // Auto reduce fade-out: a raised cosine, gain 0.5 (1 + cos (pi j / L))
            // on its j-th sample, then the voice stops (a linear fade of the same
            // length leaves an audible click on loud notes). Voices that are not
            // fading are not multiplied.
            bool fadeDone = false;
            if (fadeLeft > 0)
            {
                if (fadeLeft == fadeLength)
                    logFade (true, absStart + i);
                finalOut *= fadeGain[(size_t) fadeLeft];
                fadeDone = (--fadeLeft == 0);
            }

            for (int ch = 0; ch < numCh; ++ch)
                target.addSample (ch, targetStart + i, finalOut);

            if (fadeDone)
            {
                logFade (false, absStart + i + 1);
                stopNote (0.0f, false);
                return true;
            }
        }

        return false;
    }

    // Segments: while the bend ramps, the block is drawn in
    // segments of at most 16 samples; at each segment start (r = 0) the ramp
    // steps: k + 1, current = start + (target - start) * min (1, 16 k / L),
    // r = 16. r carries over between calls, and the ramp ends after the
    // segment in which min (...) reached 1. With the ramp done and the factor
    // constant the rest is one call. Before each call the factor goes to the
    // oscillators and, when it changed, to the FM engine.
    // Returns as renderSamples; the caller ends the note once, at the end.
    RDH_NOINLINE bool renderMpeSegments (juce::AudioBuffer<float>& buffer, int startSample, int numSamples,
                                         double sr, float gainScale) noexcept
    {
        int done = 0;
        while (done < numSamples)
        {
            const bool segmented = mpeRampActive || noteGainOn || mpeForceSegments;
            if (segmented && mpeRampLeft == 0)
            {
                if (mpeRampActive)
                {
                    ++mpeRampStep;
                    const double frac = juce::jmin (1.0, 16.0 * (double) mpeRampStep / (double) mpeRampLength);
                    mpeBendCur   = mpeBendStart + (mpeBendTarget - mpeBendStart) * frac;
                    mpeBendRatio = std::exp2 (mpeBendCur / 12.0);
                    mpeRampLast  = frac >= 1.0;
                }
                mpeRampLeft = 16;
            }
            const int len = segmented ? juce::jmin (mpeRampLeft, numSamples - done) : numSamples - done;
            const double r = mpeBendRatio;
            mpeSyncFm();
           #ifdef RDH_ENGINE_PROBES
            probeSegments.push_back ({ startSample + done, len, mpeBendCur, r });
           #endif
            if (noteGainOn)
            {
                // (d) the segment is drawn into the voice's work area, then
                // added to every output channel with the per-sample note gain
                // (also the part drawn before a fade ended).
                std::fill (noteWork.begin(), noteWork.begin() + len, 0.0f);
                float* workChannels[1] = { noteWork.data() };
                juce::AudioBuffer<float> work (workChannels, 1, len);
                const bool ended = ramping()
                                 ? renderRamping (work, 0, len, startSample + done, sr, baseFreqHz * pitchModFactor * r, gainScale)
                                 : renderSamples (work, 0, len, startSample + done, sr, baseFreqHz * pitchModFactor * r, gainScale);
                if (! noteGainMove.active)                 // settled: one gain for the segment
                {
                    for (int i = 0; i < len; ++i)
                        noteWork[(size_t) i] *= noteGain;
                }
                else
                {
                    for (int i = 0; i < len; ++i)
                    {
                        if (noteGainMove.active)
                            noteGain = (float) noteGainMove.step();
                        noteWork[(size_t) i] *= noteGain;
                    }
                }
                for (int ch = 0; ch < buffer.getNumChannels(); ++ch)
                {
                    float* out = buffer.getWritePointer (ch, startSample + done);
                    for (int i = 0; i < len; ++i)
                        out[i] += noteWork[(size_t) i];
                }
                if (ended)
                    return true;
            }
            else if (ramping() ? renderRamping (buffer, startSample + done, len, startSample + done, sr,
                                                baseFreqHz * pitchModFactor * r, gainScale)
                               : renderSamples (buffer, startSample + done, len, startSample + done, sr,
                                                baseFreqHz * pitchModFactor * r, gainScale))
            {
                return true;
            }
            done += len;
            if (segmented)
            {
                mpeRampLeft -= len;
                if (mpeRampLeft == 0 && mpeRampLast)
                    mpeRampActive = mpeRampLast = false;
            }
        }
        return false;
    }

    // Note start, MPE on or off: drop everything the previous note left, then,
    // if the synthesiser started this note with MPE on, take its channel's
    // values. A voice started with MPE off has no channel and gets no MPE
    // messages.
    void mpeBeginNote() noexcept
    {
        mpe = MpeVoiceState{};
        mpeBendCur = mpeBendStart = mpeBendTarget = 0.0;
        mpeBendRatio    = 1.0;
        mpeAppliedRatio = 1.0;   // FMEngine::noteOn starts every operator at its baseInc
        mpeRampStep = mpeRampLeft = 0;
        mpeRampActive = mpeRampLast = false;
        const auto* s = mpeCtx.start;
        if (s == nullptr || ! s->mpe)
            return;
        mpe.channel    = s->channel;
        mpe.zone       = s->zone;
        mpe.role       = s->role;
        mpe.generation = s->generation;
        if (s->role == rdh::synth::MpeRole::Member)
        {
            mpe.bend     = s->bend;
            mpe.pressure = (float) s->pressure / 127.0f;
            mpe.slide    = rdh::synth::mpeSlideFromCC (s->cc74);
        }
        mpeBendCur = mpeBendTarget = mpePerNoteSemitones() + mpeMasterSemitones();
        mpeBendRatio = std::exp2 (mpeBendCur / 12.0);
    }

    struct NoteEval
    {
        float cutoff = 8000.0f, reso = 1.0f, pitch = 1.0f, gain = 1.0f;
        float ratio[rdh::synth::FMEngine::MAX_OPERATORS] = { 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f };
        float level[4] = {};
    };

    // The processor's formulas, with this voice's offsets (noteCtx active).
    NoteEval evaluateNoteMatrix() const noexcept
    {
        const auto& c = *noteCtx;
        NoteEval e;
        float gain = 1.0f;
        const auto o = c.matrix->noteOffsets (c.instance, mpe.pressure, getNoteSlideTotal(), gain);
        e.cutoff = juce::jlimit (20.0f, c.cutoffMax, c.cutoff * std::exp2f (o.cutoffOct));
        e.reso   = juce::jlimit (0.1f, 10.0f, c.resonance + o.resoAdd);
        e.pitch  = std::exp2f (o.pitchSemis / 12.0f);
        for (int i = 0; i < 4; ++i)
        {
            e.ratio[i] = std::exp2f (o.opRatioOct[i]);
            e.level[i] = juce::jlimit (0.0f, 1.0f, c.opLevel[i] + o.opLevelAdd[i]);
        }
        e.gain = c.gain ? gain : 1.0f;
        return e;
    }

    // A new note gain target, moved to as the Master Volume. `keepOn`: a note
    // Volume slot exists; without one the gain stops being applied once it is
    // back at 1.
    void setNoteGainTarget (float target, bool keepOn) noexcept
    {
        if (! blockCtx->rampsAllowed)   // switched at zero output
        {
            noteGainMove.active = false;
            noteGain = target;
        }
        else if (noteGainMove.active || ! juce::exactlyEqual (target, noteGain))
            noteGainMove.moveTo ((double) noteGain, (double) target);
        noteGainOn = keepOn || noteGainMove.active || ! juce::exactlyEqual (noteGain, 1.0f);
    }

    float mpeMasterSlide() const noexcept
    {
        if (mpe.leftZone)
            return mpe.fixedMasterSlide;
        if (mpe.channel == 0 || mpeCtx.state == nullptr || mpe.zone < 0)
            return 0.0f;
        return rdh::synth::mpeSlideFromCC (mpeCtx.state->zones[(size_t) mpe.zone].masterCC74);
    }

    // Bend terms in semitones: per-note (kept once released or once a newer
    // note took the channel) and master (kept once the channel left its zone).
    double mpePerNoteSemitones() const noexcept
    {
        if (mpe.frozen || mpe.perNoteFixed)
            return mpe.frozenPerNote;
        if (mpe.role != rdh::synth::MpeRole::Member || mpeCtx.state == nullptr || mpe.zone < 0)
            return 0.0;
        return rdh::synth::MpeState::bendToUnit (mpe.bend) * (double) mpeCtx.state->perNoteRange (mpe.zone);
    }

    double mpeMasterSemitones() const noexcept
    {
        if (mpe.leftZone)
            return mpe.fixedMaster;
        if (mpe.channel == 0 || mpeCtx.state == nullptr || mpe.zone < 0)
            return 0.0;
        const auto& z = mpeCtx.state->zones[(size_t) mpe.zone];
        return rdh::synth::MpeState::bendToUnit (z.masterBend) * (double) z.masterRange;
    }

    // The FM operators get matrix pitch x bend (as float) when the bend factor
    // differs from the one they have.
    void mpeSyncFm() noexcept
    {
        if (juce::exactlyEqual (mpeBendRatio, mpeAppliedRatio))
            return;
        mpeAppliedRatio = mpeBendRatio;
        fmEngine.setPitchRatioFactors ((float) ((double) fmMatrixPitch * mpeBendRatio), fmMatrixRatios.data());
    }

    void finishNote (int offset) noexcept
    {
        if (fadeLeft > 0)
            logFade (false, offset);
        fadeLeft = 0;
        fenvCorr.stop();
        finishFilterMove();
       #if RDH_TEST_HOOKS
        if (lfoTraceSink != nullptr && filterEnv.isActive())
            *lfoTraceSink << "LFX v=" << lfoTraceVoice << " pos=" << juce::String ((juce::int64) (blockCtx->pos + offset))
                          << " st=" << filterEnv.getStage() << " val=" << relG9 (filterEnv.getValue()) << "\n";
       #endif
        // These do not keep the voice alive (FM and noise when they are switched
        // off): what is left of a release must not go into the next note.
        filterEnv.reset();
        pitchEnvelope.reset();
        fmEngine.reset();
        noiseGen.resetEnvelope();
        clearCurrentNote();
    }

    void logFade (bool start, int offset) noexcept
    {
       #if RDH_TEST_HOOKS
        if (fadeLogCount < (int) fadeLog.size())
            fadeLog[(size_t) fadeLogCount++] = { start, offset };
       #else
        juce::ignoreUnused (start, offset);
       #endif
    }

    //==========================================================================
    // Voice is active while any sub-envelope (OSC / FM / Noise) still rings.
    // NB: deliberately NOT named isVoiceActive() — that is a juce::SynthesiserVoice
    // virtual and overriding it would change the Synthesiser's voice-allocation logic.
    bool anyEnvelopeActive() const noexcept
    {
        return oscEnv.isActive()
            || fmEngine.isActive()
            || (noiseGen.isEnabled() && noiseGen.isActive())
            || ampCorr.active;   // a sustain correction still moving: the note is not over
    }

    // A correction or move is under way: the block is drawn by renderRamping
    // (renderSamples<true, Lfo>).
    bool ramping() const noexcept
    {
        return ampCorr.active || fenvCorr.active || filterMoving || fmEngine.isMoving() || noiseGen.isMoving();
    }

    //==========================================================================
    // Filter moves (parameter changes while the note sounds). While the
    // coefficients move the voice filter runs as direct form I (state = the
    // last two inputs and outputs): for content well below the cutoff its
    // output barely jumps when the coefficients change, unlike the transposed
    // form whose state belongs to the old coefficients.
    void beginFilterMove (bool legacyKind) noexcept
    {
        if (! filterMoving)
        {
            filterMoving = true;
            dfWarm = 0;
            if (iirFilter[0].isEmpty())   // a note's first sample: the history is empty too, nothing to collect
                startEmptyMove();
            // The base cutoff of the coefficients in use: the normal path took it
            // with skip (64) at its last 64-sample boundary.
            voiceBase = cutoffSmoothed.getCurrentValue();
        }
        filterMoveLegacy = legacyKind;
        if (legacyKind)
        {
            lfoPath = svfOn = fenvSvf = fenvHold = false;
            endAmountMove();
        }
    }

    // A move that begins on an empty filter runs as direct form I from its
    // first sample, with the move's coefficients there.
    void startEmptyMove() noexcept
    {
        const auto now = iirFilter[0].getCoefficients();
        std::copy (now.coefficients, now.coefficients + 5, dfC);
        dfX1 = dfX2 = dfY1 = dfY2 = 0.0f;
        dfWarm = 2;
        dfFirst = true;
       #if RDH_TEST_HOOKS
        traceFilterEvent (blockCtx->pos, "empty");
       #endif
    }

    // From the coefficients in use to the legacy path's values by the voice's
    // own correction (the voice filter path just ended).
    void moveToLegacyPath() noexcept
    {
        if (blockCtx->legacy == nullptr)
        {
            finishFilterMove();
            return;
        }
        double f0, q0;
        currentFQ (f0, q0);
        fenvCorr.stop();   // the filter envelope stops mattering on the legacy path
        fineUntil = moveUntil = 0;
        legF = blockCtx->legacy->f;
        legQ = blockCtx->legacy->q;
        legPos = blockCtx->pos;
        corrF.offset (std::log2 (f0) - legF.s2 - corrF.s2);
        corrQ.offset (std::log2 (q0) - legQ.s2 - corrQ.s2);
        beginFilterMove (true);
    }

    void beginLegacyMove (int startSample) noexcept
    {
        legF = blockCtx->legacy->f;
        legQ = blockCtx->legacy->q;
        legPos = blockCtx->pos;
        for (std::int64_t p = blockCtx->pos; p < blockCtx->pos + startSample; ++p)   // a note that starts within the block
            if ((p & 15) == 0)
            {
                if (legF.active) legF.step();
                if (legQ.active) legQ.step();
            }
        beginFilterMove (true);
    }

    juce::IIRCoefficients legFinal() const noexcept { return blockCtx->legacy != nullptr ? blockCtx->legacy->target : iirFilter[0].getCoefficients(); }

    // A state-variable filter's g and k as a cutoff and a Q.
    void svfFQ (const rdh::synth::LfoSvf::Coeffs& c, double& f, double& q) const noexcept
    {
        const double sr = getSampleRate();
        f = juce::jlimit (20.0, sr * 0.49, std::atan (c.g) * sr / juce::MathConstants<double>::pi);
        q = juce::jlimit (0.1, 10.0, 1.0 / c.k);
    }

    // The cutoff and Q of the coefficients in use (inverse of makeLowPass).
    void currentFQ (double& f, double& q) const noexcept
    {
        if (svfOn)   // the state-variable filter: the values in use (the midpoint's too)
        {
            svfFQ (svfC, f, q);
            return;
        }
        float c[5];
        if (filterMoving && dfWarm >= 2)
            std::copy (dfC, dfC + 5, c);
        else
        {
            const auto now = iirFilter[0].getCoefficients();
            std::copy (now.coefficients, now.coefficients + 5, c);
        }
        const double k  = juce::jmax (1.0e-12, (double) c[0]);
        const double n2 = juce::jmax (1.0e-12, 1.0 - (double) c[3] / (2.0 * k));
        const double n  = std::sqrt (n2);
        const double nq = juce::jmax (1.0e-12, 1.0 / k - 1.0 - n2);   // n / Q
        const double sr = getSampleRate();
        f = juce::jlimit (20.0, sr * 0.49, std::atan (1.0 / n) * sr / juce::MathConstants<double>::pi);
        q = juce::jlimit (0.1, 10.0, n / nq);
    }

    // The voice's note slots on Cutoff / Reso (Note Pressure / Note Slide) at
    // the block start or the note start, as ModMatrix::noteOffsets reads them.
    void captureLfoNotes() noexcept
    {
        lfoNumNotes = 0;
        if (noteCtx == nullptr || ! noteCtx->active)
            return;
        const float slide = getNoteSlideTotal();
        for (const auto& s : noteCtx->matrix->slots)
        {
            using M = rdh::synth::ModMatrix;
            if (! M::isLive (s) || ! M::isNoteSource (s.source) || (s.dest != M::DstCutoff && s.dest != M::DstReso))
                continue;
            auto& n  = lfoNotes[lfoNumNotes++];
            n.dest   = s.dest;
            n.amount = s.amount;
            n.value  = M::applyCurve (s.source == M::SrcNotePressure ? mpe.pressure : slide, s.curve);
        }
    }

    // The context (and note slots) the voice's coefficients are anchored to.
    void keepLfoRef (const rdh::synth::LfoFilterContext& c) noexcept
    {
        lfoRef = c;
        lfoRefNumNotes = c.notePath ? lfoNumNotes : 0;
        std::copy (lfoNotes, lfoNotes + lfoRefNumNotes, lfoRefNotes);
    }

    // The state-variable filter draws the voice: an LFO moves the filter
    // (lfoPath), or the filter envelope does (fenvSvf), or both.
    bool onSvfPath() const noexcept { return lfoPath || fenvSvf; }

    // The base cutoff at its target at once: at a note start (an idle voice
    // does not advance it, so it still holds an earlier note's value, or the
    // initial 8000 Hz) and at a restart at zero output.
    void alignBaseCutoff() noexcept
    {
       #if RDH_TEST_HOOKS
        if (lfoTraceSink != nullptr && ! juce::exactlyEqual (cutoffSmoothed.getCurrentValue(), cutoffSmoothed.getTargetValue()))
            *lfoTraceSink << "LFN v=" << lfoTraceVoice << " pos=" << juce::String ((juce::int64) blockCtx->pos)
                          << " from=" << relG9 (cutoffSmoothed.getCurrentValue()) << " to=" << relG9 (cutoffSmoothed.getTargetValue()) << "\n";
       #endif
        cutoffSmoothed.setCurrentAndTargetValue (cutoffSmoothed.getTargetValue());
    }

    // The fine section by time from the filter envelope's start: the attack
    // (at most 50 ms: a longer one moves slowly, see fenvSpeed) plus 20 ms.
    std::int64_t fineSamples (double sr) const noexcept
    {
        return (std::int64_t) std::ceil ((juce::jmin (0.05, (double) filterEnv.getParameters().attack) + 0.02) * sr);
    }

    // The envelope's value for a move that starts now. At rest: its next value (a
    // new sustain, joined by fenvCorr). Moving: the value it has, for its next
    // step is its own motion, not a jump for the correction to take back.
    float envelopeNow() const noexcept
    {
        rdh::synth::Envelope e = filterEnv;
        return (blockCtx->filterEnvOn && filterEnv.isMoving() ? filterEnv.getValue() : e.getNextSample()) + (float) fenvCorr.s2;
    }

    // A base cutoff with the filter envelope at `fenv`, within the limits. While
    // the amount is on its way (envOctaves), in log2 between what the amount it
    // comes from and the new one give there: when the envelope goes back to 0
    // meanwhile, both go back to the base, and so does the cutoff.
    float withEnvelope (float base, float fenv, double sr) const noexcept
    {
        const float to = juce::jlimit (20.0f, (float) (sr * 0.49), base * std::exp2f (fenv * filterEnvAmount * 7.0f));
        return envOctaves.move.active ? withMovingAmount (base, fenv, sr, to) : to;
    }

    RDH_NOINLINE float withMovingAmount (float base, float fenv, double sr, float to) const noexcept
    {
        return juce::jlimit (20.0f, (float) (sr * 0.49), envOctaves.between (cutoffFrom (base, fenv, sr), to));
    }

    float cutoffFrom (float base, float fenv, double sr) const noexcept   // what the amount it comes from gives
    {
        return juce::jlimit (20.0f, (float) (sr * 0.49), base * std::exp2f (fenv * (float) envOctaves.comesFrom()));
    }

    RDH_NOINLINE void stepAmount() noexcept
    {
        envOctaves.move.step();
        amountInUse = envOctaves.move.active ? (float) (envOctaves.move.s2 / 7.0) : filterEnvAmount;
    }

    void endAmountMove() noexcept
    {
        envOctaves.move.stop();
        amountInUse = filterEnvAmount;
    }

    // The amount changed. A sounding voice moves the amount itself, not the cutoff
    // by a fixed difference: that would stay when the envelope goes back to 0 (a
    // note-off, a short decay) and carry the cutoff far past the base. So too when
    // the amount leaves 0 and the envelope, which stood still meanwhile, is up. A
    // change on the way starts from the amount that gives the cutoff in use (within
    // the limits), with the speed the cutoff has.
    // To 0 the correction does the move (beginVoiceFilterMove): the envelope no
    // longer counts, so nothing is added to it.
    RDH_NOINLINE void changeFilterEnvAmount (float a, bool pathOn) noexcept
    {
        const float was = filterEnvAmount;
        const float fenv = envelopeNow();
        const bool onWay = envOctaves.move.active, place = onWay && fenv > 1.0e-3f;
        const double sr = getSampleRate();
        float base = voiceBase, q = resoTarget;
        if (onWay && lfoPath)
            lfoFilterAt (lfoRef, lfoRefNotes, lfoRefNumNotes, blockCtx->pos, base, q);
        // The amount (in octaves) that gives the cutoff in use, within the limits: the
        // one the glide is at, unless a limit cuts one of its two sides.
        const auto inUse = [&]
        {
            const double now = std::log2 ((double) withEnvelope (base, fenv, sr) / (double) base), at = envOctaves.move.s2;
            const double plain = std::log2 ((double) juce::jlimit (20.0f, (float) (sr * 0.49), base * std::exp2f (fenv * (float) at)) / (double) base);
            return std::abs (plain - now) < 1.0e-5 ? at : now / (double) fenv;
        };
        if (! pathOn || ! blockCtx->filterEnvOn || ! blockCtx->rampsAllowed || ! isVoiceActive() || (! voiceFilterPath && fenv < 1.0e-3f))
        {
            if (place && lfoPath)
                fenvAmountWas = (float) (inUse() / 7.0);   // for beginVoiceFilterMove, whose limits come after it
            filterEnvAmount = a;
            endAmountMove();
            return;
        }
        const auto rate = [&] { return envOctaves.rate (cutoffFrom (base, fenv, sr), juce::jlimit (20.0f, (float) (sr * 0.49), base * std::exp2f (fenv * filterEnvAmount * 7.0f))); };
        const double before = place ? rate() : 0.0;
        if (place)
            envOctaves.place (inUse());
        envOctaves.toLog (7.0 * (double) was, 7.0 * (double) a);
        filterEnvAmount = a;
        amountInUse = (float) (envOctaves.move.s2 / 7.0);
        if (onWay)
            envOctaves.widen();
        if (place)
            envOctaves.speedBy (before, rate());
        if (voiceFilterPath)   // entering it: beginVoiceFilterMove, later in this block
            beginFilterMove (false);
    }

    // How far the envelope's stage moves the cutoff in 16 samples, in octaves (a
    // cutoff held at its limits is not told apart), and the speeds from which
    // its coefficients are computed every 4 and every 2 samples.
    float fenvSpeed() const noexcept { return std::abs (amountInUse) * 7.0f * 16.0f * filterEnv.getStageRate(); }
    static constexpr float kFenvFast = 0.02f, kFenvVeryFast = 0.25f;

    // A note start (`noteStart`) or a reset on the state-variable filter: the
    // voice's move from its next sample, with the first coefficients from the
    // values there. fenvSvf is set by the caller.
    void startSvfMove (bool noteStart) noexcept
    {
        filterMoving = true;
        filterMoveLegacy = false;
        lfoPath = blockCtx->lfo != nullptr;
        for (auto& k : knob) k.move.stop();
        endAmountMove();
        dfLoad = true;
        dfNote = noteStart && fenvSvf;
        svfOn = false;
        dfWarm = 0;
        if (lfoPath)
            keepLfoRef (*blockCtx->lfo);
       #if RDH_TEST_HOOKS
        if (lfoPath)
            traceFilterEvent (blockCtx->pos, "start");
        if (fenvSvf)
            traceFilterEvent (blockCtx->pos, "fstart");
       #endif
    }

    // A sounding voice enters the state-variable filter because the filter
    // envelope moves: its move re-anchored from the coefficients in use. On the
    // LFO path it is there already and its values hold the envelope: anchored
    // again, the LFO's own motion since the last update (a square's jump) would
    // be taken for a change to join.
    RDH_NOINLINE void enterFenvSvf() noexcept
    {
        fenvSvf = true;
        if (! (lfoPath && filterMoving && ! filterMoveLegacy))
        {
            beginVoiceFilterMove (filterTargetMoved, false);
            filterTargetMoved = false;   // joined with it: not once more in this block
            if (! filterMoving || filterMoveLegacy)
                fenvSvf = false;
            else if (dfWarm >= 2 && ! svfOn)   // a direct form I move was running: its history becomes the filter's state
                lfoSvfEnter();
        }
       #if RDH_TEST_HOOKS
        if (fenvSvf)
            traceFilterEvent (blockCtx->pos, "fenter");
       #endif
    }

    // A held start: the filter envelope started on a sounding note because its
    // amount left 0 (fenvHold, until the envelope rests, a release included, and
    // the cutoff is there: heldLate).
    // The voice is drawn by the direct form I with coefficients along the
    // envelope, and by the state-variable filter while the cutoff is above a
    // border, where the direct form's poles ring close to the Nyquist
    // frequency. The form is chosen at multiples of the update's step on the
    // running position (so not by the block's length), from the cutoff in use
    // and from where the envelope's stage takes it by the next choice.
    RDH_NOINLINE bool renderHeld (juce::AudioBuffer<float>& target, int targetStart, int n, int absStart,
                                  double sr, double baseF, float gainScale) noexcept
    {
        const double border = juce::jmin (11000.0, sr * 0.25);
        for (int done = 0; done < n;)
        {
            const std::int64_t pos = blockCtx->pos + absStart + done;
            if (heldFirst || (pos & 3) == 0)
            {
                const float speed = fenvSpeed();
                heldStep = speed > kFenvVeryFast ? 2 : speed > kFenvFast || pos < fineUntil ? 4 : 16;
            }
            // 16 samples at once, but 4 where a stage may end or the amount is on its way: the next one may need the finer steps.
            const int step = heldStep;
            const int unit = step < 16 ? step : (pos & 3) == 0 && ! envOctaves.move.active && ! filterEnv.stageEndsWithin (17) ? 16 : 4;
            const int len = juce::jmin (n - done, unit - (int) (pos & (unit - 1)));
            if (heldFirst || (pos & (step - 1)) == 0)
            {
                heldFirst = false;
                double f, q;
                currentFQ (f, q);
                const double way = filterEnv.getStage() == 1 ? 1.0 : -1.0;   // the attack rises, the others fall
                const double next = f * std::exp2 (way * (double) amountInUse * 7.0 * (double) filterEnv.getStageRate() * (double) step);
                // Below Q 0.7 the filter's faster pole comes near the Nyquist frequency at lower cutoffs.
                const bool svf = juce::jmax (f, next) > border * juce::jmin (1.0, q / 0.7);
                if (svf != fenvSvf)
                    switchHeldForm (svf, pos);
                else if (! svf && step < 16 && dfWarm >= 2)
                    dfFirst = true;   // new coefficients at this sample
            }
            const bool ended = fenvSvf ? renderSamples<true, true> (target, targetStart + done, len, absStart + done, sr, baseF, gainScale)
                                       : renderSamples<true> (target, targetStart + done, len, absStart + done, sr, baseF, gainScale);
            if (ended)
                return true;
            done += len;
        }
        return false;
    }

    // The other form takes over with the state and the coefficients in use
    // (dfC and the history are kept at every sample by both). The move is not
    // anchored again: the coefficients in use are some samples old, and the
    // envelope's own motion since then would be taken for a change to join.
    void switchHeldForm (bool svf, std::int64_t pos) noexcept
    {
        fenvSvf = svf;
        heldWant = heldF;   // the state-variable filter follows the envelope itself
        if (! svf)
            dfLoad = dfNote = svfOn = false;
        else if (dfWarm >= 2 && ! svfOn)
            lfoSvfEnter();
        dfFirst = true;
        svfHaveNext = false;
       #if RDH_TEST_HOOKS
        traceFilterEvent (pos, svf ? "hsvf" : "hdf1");
       #else
        juce::ignoreUnused (pos);
       #endif
    }

    // The cutoff of a held start falls no faster than the filter's ringing dies
    // away. The direct form I continues the slope of its past output, and with a
    // cutoff that falls the same slope is a larger swing. So 1 / cutoff grows by
    // at most 2 pi / Q in a second: at that speed what the falling cutoff adds to
    // the ringing is just what the ringing loses, and it stays as large as it is.
    // A fast envelope arrives a little later (2 ms at 160 Hz and Q 2, 16 ms at
    // 100 Hz and Q 10), and the hold lasts until it is there.
    double heldFall (double f, double q, std::int64_t pos, double sr) noexcept
    {
        const double slowest = 1.0 / (1.0 / heldF + juce::MathConstants<double>::twoPi * (double) (pos - heldPos) / (sr * q));
        heldWant = f;
        heldF    = juce::jmax (f, slowest);
        heldPos  = pos;
        return heldF;
    }
    bool heldLate() const noexcept { return heldF > heldWant; }

    // Ends a held start at the block's first sample or at a note-off, once the
    // cutoff is there: `svf`, the state-variable filter goes on (an LFO moves the
    // filter from here on); otherwise the envelope rests or its amount is no
    // longer in use, and the move ends as after any other change.
    RDH_NOINLINE void endHold (bool svf) noexcept
    {
        fenvHold = false;
        moveUntil = 0;
        if (svf)
        {
            if (! fenvSvf)
                switchHeldForm (true, blockCtx->pos);
            return;
        }
        fineUntil = 0;
        if (fenvSvf)
            leaveFenvSvf();
    }

    // The filter envelope no longer moves the cutoff. Unless an LFO keeps the
    // state-variable filter, the direct form I continues from dfC and the
    // history (filterMoveSample) and ends the move as after any other change.
    void leaveFenvSvf() noexcept
    {
        fenvSvf = false;
        fineUntil = 0;
        if (! lfoPath)
            dfLoad = dfNote = svfOn = false;
       #if RDH_TEST_HOOKS
        traceFilterEvent (blockCtx->pos, "fexit");
       #endif
    }

   #if RDH_TEST_HOOKS
    RDH_NOINLINE void traceFilterEvent (std::int64_t pos, const char* kind)
    {
        if (lfoTraceSink != nullptr)
            *lfoTraceSink << "LFE v=" << lfoTraceVoice << " pos=" << juce::String ((juce::int64) pos) << " " << kind << "\n";
    }
   #endif

    // A sounding voice enters the LFO path: its move re-anchored from the
    // coefficients in use to the context's values.
    void enterLfoPath() noexcept
    {
        svfHaveNext = false;   // looked ahead without the LFO: not a start for beginVoiceFilterMove
        lfoPath = true;
        for (auto& k : knob) k.move.stop();
        beginVoiceFilterMove (false, false);
        if (! filterMoving || filterMoveLegacy)
            lfoPath = false;
        else if (dfWarm >= 2 && ! svfOn)   // a direct form I move was running: its history becomes the filter's state
            lfoSvfEnter();
        else if (svfOn)   // already there for the filter envelope: its next value was looked ahead without the LFO
            dfFirst = true;
       #if RDH_TEST_HOOKS
        if (lfoPath)
            traceFilterEvent (blockCtx->pos, "enter");
       #endif
    }

    // A context's cutoff and resonance for this voice at running position `at`.
    // After a change of the cutoff or resonance knob the filter moves, in log2,
    // from what the old knob value gives there to what the new one gives, each
    // with the LFO and within the limits: where the LFO holds both at a limit
    // the filter stays at it.
    void lfoFilterAt (const rdh::synth::LfoFilterContext& c, const rdh::synth::LfoFilterContext::NoteTerm* notes, int numNotes,
                      std::int64_t at, float& cutoffHz, float& reso) const noexcept
    {
        const auto m = c.matrixAt (at, notes, numNotes);
        c.with (m, c.cutoff, c.resonance, cutoffHz, reso);
        if (knob[0].move.active || knob[1].move.active)
            knobsAt (c, m, cutoffHz, reso);
    }

    RDH_NOINLINE void knobsAt (const rdh::synth::LfoFilterContext& c, rdh::synth::LfoFilterContext::Matrix m, float& cutoffHz, float& reso) const noexcept
    {
        float f, q;
        c.with (m, knob[0].from, knob[1].from, f, q);
        cutoffHz = juce::jlimit (20.0f, c.cutoffMax, knob[0].between (f, cutoffHz));
        reso     = juce::jlimit (0.1f, 10.0f, knob[1].between (q, reso));
    }

    // The LFO no longer moves the filter: on the voice filter path the move is
    // re-anchored to the normal path's values, the base cutoff set to its
    // target at once (its 5 ms ramp would move the coefficients in 64-sample
    // steps; the correction does the ramp). While the filter envelope moves
    // (fenvSvf) the voice stays on the state-variable filter, which takes its
    // current and next values from this block again. When the voice path ended,
    // renderNextBlock moves to the legacy path.
    void leaveLfoPath() noexcept
    {
        lfoPath = false;
        if (! fenvSvf)
            dfLoad = svfOn = false;   // dfC and the history continue the filter in direct form I
        if (filterMoving && ! filterMoveLegacy)
            beginVoiceFilterMove (true, false);
        if (svfOn)
            dfFirst = true;
       #if RDH_TEST_HOOKS
        traceFilterEvent (blockCtx->pos, "exit");
       #endif
    }

    //==========================================================================
    // What a note leaves in the voice's filter. The state is only ever used with
    // the coefficients that made it: it is kept while they stay, and otherwise
    // rings out by itself (FilterTails) or is dropped, but never converted to
    // other coefficients.
    bool filterHas (const juce::IIRCoefficients& a, const juce::IIRCoefficients& b) const noexcept   // these, or ones between the two
    {
        const auto now = iirFilter[0].getCoefficients();
        for (int i = 0; i < 5; ++i)
        {
            const auto [lo, hi] = std::minmax (a.coefficients[i], b.coefficients[i]);
            if (! (now.coefficients[i] >= lo && now.coefficients[i] <= hi))
                return false;
        }
        return true;
    }

    void emptyFilter() noexcept
    {
       #if RDH_TEST_HOOKS
        if (! iirFilter[0].isEmpty())
            traceFilterEvent (blockCtx->pos, "drop");
       #endif
        iirFilter[0].reset();
    }

    void dropFilterState() noexcept
    {
        taken = {};
        emptyFilter();
    }

    // Whether the new note's filter begins with the coefficients the voice's
    // filter has and nothing moves them. On the voice filter path: the
    // coefficients that its first sample will set.
    bool goesOnWithFilter() const noexcept
    {
        if (blockCtx->lfo != nullptr || fenvSvf)
            return false;
        if (! voiceFilterPath)
            return ! blockCtx->legacyMoving;
        auto env  = filterEnv;
        auto base = cutoffSmoothed;
        const double sr = getSampleRate();
        const float f = base.skip (64), fenv = env.getNextSample();
        const auto own = [&] (float e)
        {
            return juce::IIRCoefficients::makeLowPass (
                sr, juce::jlimit (20.0f, (float) (sr * 0.49), f * std::exp2f (e * filterEnvAmount * 7.0f)), resoTarget);
        };
        // At the amount's zero detent the raw amount is not 0 and still turns
        // the cutoff by a rounding step or two, by where the envelope stands:
        // the last note's coefficients are those of some value from 0 to 1.
        return blockCtx->filterEnvOn ? filterHas (own (fenv), own (fenv)) : filterHas (own (0.0f), own (1.0f));
    }

    // A note start: the voice's filter is empty, or still holds what the note
    // that it takes over left. A note that begins with other or moving
    // coefficients, or with another gain than the filter was heard with (the
    // gain comes after the filter), starts from an empty filter, as on a free
    // voice; what the old note left rings out by itself.
    void startFilter (double newGain) noexcept
    {
        const double heardWith = taken.live ? taken.gain : noteGainOn ? (double) noteGain : 1.0;
        if (taken.moving || ! juce::exactlyEqual (heardWith, newGain) || ! goesOnWithFilter())
            ringOut (blockCtx->pos);
        taken = {};
    }

    // What takeFilterState has taken goes on without the voice, from its next
    // sample (at `pos`), and the voice's filter is empty.
    void ringOut ([[maybe_unused]] std::int64_t pos) noexcept
    {
        if (taken.live && filterTails != nullptr)
        {
            filterTails->add (taken.a1, taken.a2, taken.y0, taken.y1);
           #if RDH_TEST_HOOKS
            traceFilterEvent (pos, "tail");
           #endif
        }
        dropFilterState();
    }

    // The end of a note (ringOut) or a hard stop, before anything is reset: the
    // next two outputs of the sounding voice's filter without input, in the form
    // it has now, with the voice's gain. After a hard stop a new note that takes
    // the voice over follows at once (startFilter); without one they are dropped
    // (an auto reduce fade's end, a new sample rate).
    RDH_NOINLINE void takeFilterState() noexcept
    {
        taken = {};
        if (! isVoiceActive())
            return;
        double y0 = 0.0, y1 = 0.0;
        if (svfOn)
        {
            double c[5];
            rdh::synth::LfoSvf::biquad (svfC, c);
            taken.a1 = c[3];
            taken.a2 = c[4];
            lfoSvf.ringing (svfC, y0, y1);
        }
        else
        {
            // The transposed form's state, or the one that continues the
            // direct form I: its first output is s1, the next s2 - a1 s1.
            const bool direct = filterMoving && dfWarm >= 2;
            const auto now = iirFilter[0].getCoefficients();
            const float* c = direct ? dfC : now.coefficients;
            taken.a1 = c[3];
            taken.a2 = c[4];
            const double s1 = direct ? (double) c[1] * dfX1 + (double) c[2] * dfX2 - taken.a1 * dfY1 - taken.a2 * dfY2 : (double) iirFilter[0].state1();
            const double s2 = direct ? (double) c[2] * dfX1 - taken.a2 * dfY1 : (double) iirFilter[0].state2();
            y0 = s1;
            y1 = s2 - taken.a1 * s1;
        }
        taken.gain = (noteGainOn ? (double) noteGain : 1.0) * (fadeLeft > 0 ? (double) fadeGain[(size_t) fadeLeft] : 1.0);
        taken.y0 = taken.gain * y0;
        taken.y1 = taken.gain * y1;
        taken.live = true;
        taken.moving = filterMoving;
    }

    // Ends a move whose note is over: the filter is left empty, on the legacy
    // path with the exact coefficients the move was going to.
    void finishFilterMove() noexcept
    {
        lfoPath = dfLoad = dfNote = svfOn = fenvSvf = fenvHold = false;
        endAmountMove();
        if (! filterMoving)
            return;
        filterMoving = false;
        corrF.stop();
        corrQ.stop();
        fineUntil = moveUntil = 0;
        if (filterMoveLegacy)
            for (auto& fl : iirFilter) fl.setCoefficients (legFinal());
       #if RDH_TEST_HOOKS
        traceFilterEvent (blockCtx->pos, "drop");
       #endif
        iirFilter[0].reset();
    }

    void handBackState() noexcept
    {
        const auto now = iirFilter[0].getCoefficients();
        const float* c = now.coefficients;
        iirFilter[0].setState (c[1] * dfX1 + c[2] * dfX2 - c[3] * dfY1 - c[4] * dfY2,
                               c[2] * dfX1 - c[4] * dfY1);
    }

    // The state-variable filter's values at running position `at`: the matrix's
    // filter part there (without an LFO: the base cutoff and the resonance), the
    // filter envelope `fenv` and the corrections on top (no log2 / exp2 round
    // trip while a correction is idle), as the filter's coefficients.
    RDH_NOINLINE rdh::synth::LfoSvf::Coeffs lfoValuesAt (std::int64_t at, float fenv, double sr) noexcept
    {
        float fC = voiceBase, qC = resoTarget;
        if (const auto* lc = blockCtx->lfo)
            lfoFilterAt (*lc, lfoNotes, lc->notePath ? lfoNumNotes : 0, at, fC, qC);
        const float  eff = withEnvelope (fC, fenv, sr);
        const double fq  = corrF.active ? juce::jlimit (20.0, sr * 0.49, std::exp2 (std::log2 ((double) eff) + corrF.s2)) : (double) eff;
        const double qq  = corrQ.active ? juce::jlimit (0.1, 10.0, std::exp2 (std::log2 ((double) qC) + corrQ.s2)) : (double) qC;
       #if RDH_TEST_HOOKS
        if (lfoTraceSink != nullptr)
        {
            char buf[160];
            std::snprintf (buf, sizeof (buf), "LFG v=%d pos=%lld f=%.9g q=%.9g fq=%.17g qq=%.17g fine=%d\n",
                           lfoTraceVoice, (long long) at, (double) fC, (double) qC, fq, qq, lfoTraceFine);
            *lfoTraceSink << buf;
        }
       #endif
        return rdh::synth::LfoSvf::fromFQ (fq, qq, sr);
    }

    // The coefficients in use change: the direct form I's biquad is kept equal
    // to them, so that every way out of this path (finishFilterMove, endRamps,
    // the re-anchor of a move, the legacy path) continues from the biquad and
    // the input / output history as the filter would.
    void setLfoSvfCoeffs (const rdh::synth::LfoSvf::Coeffs& c) noexcept
    {
        const double was = svfC.g;
        svfC = c;
        double b[5];
        rdh::synth::LfoSvf::biquad (c, b);
        for (int i = 0; i < 5; ++i)
            dfC[i] = (float) b[i];
        if (lfoPath && was > 1.0)
            leaveTop (was);
    }

    // The cutoff was above a quarter of the sample rate (g = `was` > 1) at the
    // last sample. Where an LFO moves the cutoff of filtered noise and takes it
    // down from there, the part of the filter's state that comes from up there
    // goes with it: the noise fills that part, and a square or saw LFO would let
    // it out as a very loud ringing. Every other sound stays as it is.
    RDH_NOINLINE void leaveTop (double was) noexcept
    {
        if (svfOn && svfC.g < was && noiseGen.feedsFilter() && blockCtx->lfo != nullptr && blockCtx->lfo->movesCutoff())
            lfoSvf.fall (was, juce::jmax (1.0, svfC.g), dfY1);
    }

    // The filter takes over from the direct form I history and the biquad in
    // use (their cutoff and resonance decoded): the output continues.
    RDH_NOINLINE void lfoSvfEnter() noexcept
    {
        svfOn = false;
        double f, q;
        currentFQ (f, q);
        setLfoSvfCoeffs (rdh::synth::LfoSvf::fromFQ (f, q, getSampleRate()));
        lfoSvf.setFromHistory (svfC, dfX1, dfX2, dfY1, dfY2);
        svfOn = true;
        svfHaveNext = false;
        dfFirst = true;
    }

    // A coefficient update of the state-variable filter (pos: the running position):
    //  - at a multiple of 16 p: the value looked ahead for p (one point earlier)
    //    is used, and the value for p + 16 is looked ahead (the filter envelope
    //    and the corrections of p: they act 16 samples late on this path);
    //  - at p + 8: the average of the g and k of p and p + 16;
    //  - entering, after a note start or a reset, and after the fine section:
    //    the value at this sample and the next multiple of 16 (no midpoint
    //    before it);
    //  - in the fine section (the filter envelope starting, or while its stage
    //    moves the cutoff fast, judged at each multiple of 4): the value here
    //    every 4 samples, or every 2 while a stage of a few milliseconds moves
    //    it by octaves.
    RDH_NOINLINE void lfoSvfUpdate (std::int64_t pos, float fenv, double sr) noexcept
    {
        const float speed = fenvSpeed();
        svfMask = speed > kFenvVeryFast ? 1 : speed > kFenvFast ? 3 : 7;
       #if RDH_TEST_HOOKS
        lfoTraceFine = (pos < fineUntil ? 1 : 0) | (svfMask != 7 ? 2 : 0) | (svfMask == 1 ? 4 : 0);
       #endif
        if (svfMask != 7 || pos < fineUntil)
        {
            dfFirst = false;
            setLfoSvfCoeffs (lfoValuesAt (pos, fenv, sr));
            svfHaveNext = false;
            return;
        }
        if (dfFirst || ! svfHaveNext)
        {
            dfFirst = false;
            svfCur = lfoValuesAt (pos, fenv, sr);
            setLfoSvfCoeffs (svfCur);
            svfNext = lfoValuesAt ((pos + 16) & ~(std::int64_t) 15, fenv, sr);
            svfHaveNext = true;
            svfShort = (pos & 15) != 0;
            return;
        }
        if ((pos & 15) == 0)
        {
            svfCur = svfNext;
            setLfoSvfCoeffs (svfCur);
            svfNext = lfoValuesAt (pos + 16, fenv, sr);
            svfShort = false;
        }
        else if ((pos & 15) == 8 && ! svfShort)
        {
            setLfoSvfCoeffs (rdh::synth::LfoSvf::fromGK (0.5 * (svfCur.g + svfNext.g), 0.5 * (svfCur.k + svfNext.k)));
           #if RDH_TEST_HOOKS
            if (lfoTraceSink != nullptr)
            {
                char buf[200];
                std::snprintf (buf, sizeof (buf), "LFM v=%d pos=%lld g=%.17g k=%.17g a1=%.9g a2=%.9g a3=%.9g\n", lfoTraceVoice,
                               (long long) pos, svfC.g, svfC.k, (double) svfC.a1, (double) svfC.a2, (double) svfC.a3);
                *lfoTraceSink << buf;
            }
           #endif
        }
    }

    // One sample of the state-variable filter (an LFO or the filter envelope
    // moves it; the direct form I's history kept for the way out). The envelope,
    // the base cutoff and the corrections advance as in filterMoveSample; the
    // updates are out of line, so the per-sample part stays small.
    float lfoSvfSample (float x, int posInBlock, double sr) noexcept
    {
        const std::int64_t pos = blockCtx->pos + posInBlock;
        float fenv = 0.0f;
        if (voiceFilterPath)
        {
            fenv = filterEnv.getNextSample();
            if (fenvCorr.active)
                fenv += (float) fenvCorr.step();
            if (filterSubCount == 0)
                voiceBase = cutoffSmoothed.skip (64);
            if (++filterSubCount >= 64) filterSubCount = 0;
        }
        if ((pos & 15) == 0)
        {
            if (corrF.active) corrF.step();
            if (corrQ.active) corrQ.step();
            if (envOctaves.move.active) stepAmount();
            for (auto& k : knob) k.step();
        }
        if (dfWarm < 2)   // entering: two samples as the transposed form, collecting the history
        {
            if (dfLoad)
                loadLfoCoefficients (pos, fenv, sr);
            const float y = iirFilter[0].processSingleSampleRaw (x);
            dfX2 = dfX1; dfX1 = x; dfY2 = dfY1; dfY1 = y;
            if (++dfWarm == 2)
            {
                const auto now = iirFilter[0].getCoefficients();
                std::copy (now.coefficients, now.coefficients + 5, dfC);
                lfoSvfEnter();
            }
            return y;
        }
        // Every 8 samples (svfMask); every 4 or 2 in the fine section, and at the
        // first multiple of 4 after the envelope's stage became fast.
        if (dfFirst || (pos & svfMask) == 0 || ((pos & 3) == 0 && (pos < fineUntil || fenvSpeed() > kFenvFast)))
            lfoSvfUpdate (pos, fenv, sr);
        float y = lfoSvf.process (svfC, x);
        JUCE_SNAP_TO_ZERO (y);
        dfX2 = dfX1; dfX1 = x; dfY2 = dfY1; dfY1 = y;
        return y;
    }

    // A note start or a reset on the state-variable filter: the first
    // coefficients (from the LFO's context, or the base cutoff and the
    // resonance), set as the transposed form's before its two warm-up samples.
    // At a note start the envelope's fine section begins here: the note's first
    // sample is not known before (startNote knows only the block).
    RDH_NOINLINE void loadLfoCoefficients (std::int64_t pos, float fenv, double sr) noexcept
    {
        dfLoad = false;
        if (dfNote)
        {
            dfNote = false;
            fineUntil = pos + fineSamples (sr);
        }
       #if RDH_TEST_HOOKS
        traceFilterEvent (pos, "first");
       #endif
        float fC = voiceBase, qC = resoTarget;
        if (const auto* lc = blockCtx->lfo)
            lc->filterAt (pos, lfoNotes, lc->notePath ? lfoNumNotes : 0, fC, qC);
        iirFilter[0].setCoefficients (juce::IIRCoefficients::makeLowPass (
            sr, juce::jlimit (20.0f, (float) (sr * 0.49), fC * std::exp2f (fenv * filterEnvAmount * 7.0f)), qC));
    }

    // One sample of the voice filter during a move (posInBlock: the sample's
    // position in the block).
    float filterMoveSample (float x, int posInBlock, double sr) noexcept
    {
        const std::int64_t pos = blockCtx->pos + posInBlock;
        float fenv = 0.0f;
        bool  boundary = false;
        if (voiceFilterPath)   // the envelope and the base cutoff advance as in the normal path
        {
            fenv = filterEnv.getNextSample();
            if (fenvCorr.active)
                fenv += (float) fenvCorr.step();
            if (filterSubCount == 0)
            {
                voiceBase = cutoffSmoothed.skip (64);
                boundary = true;
            }
            if (++filterSubCount >= 64) filterSubCount = 0;
        }
        if ((pos & 15) == 0)
        {
            if (filterMoveLegacy)
            {
                if (legF.active) legF.step();
                if (legQ.active) legQ.step();
            }
            if (corrF.active) corrF.step();
            if (corrQ.active) corrQ.step();
            if (envOctaves.move.active) stepAmount();
        }

        if (dfWarm < 2)   // entering: two samples as the transposed form, collecting the history
        {
            const float y = iirFilter[0].processSingleSampleRaw (x);
            dfX2 = dfX1; dfX1 = x; dfY2 = dfY1; dfY1 = y;
            if (++dfWarm == 2)
            {
                const auto now = iirFilter[0].getCoefficients();
                std::copy (now.coefficients, now.coefficients + 5, dfC);
                dfFirst = true;
            }
            return y;
        }

        const bool settled = ! corrF.active && ! corrQ.active && ! fenvCorr.active && ! envOctaves.move.active && pos >= fineUntil && pos >= moveUntil
                          && ! (filterMoveLegacy && (legF.active || legQ.active));
        if (settled && (filterMoveLegacy || boundary))
        {
            // Land on the exact coefficients (the processor's, or the normal
            // path's at this 64-sample boundary) and hand the state back.
            if (filterMoveLegacy)
                iirFilter[0].setCoefficients (legFinal());
            else
                iirFilter[0].setCoefficients (juce::IIRCoefficients::makeLowPass (
                    sr, juce::jlimit (20.0f, (float) (sr * 0.49), voiceBase * std::exp2f (fenv * filterEnvAmount * 7.0f)), resoTarget));
            handBackState();
            filterMoving = false;
            fineUntil = moveUntil = 0;
            return iirFilter[0].processSingleSampleRaw (x);
        }

        const int period = pos < fineUntil ? 4 : 16;
        if (dfFirst || (pos % period) == 0)
        {
            dfFirst = false;
            double lf, lq;
            if (filterMoveLegacy)
            {
                lf = legF.s2;
                lq = legQ.s2;
            }
            else
            {
                lf = std::log2 ((double) withEnvelope (voiceBase, fenv, sr));
                lq = std::log2 ((double) resoTarget);
            }
            double fq = juce::jlimit (20.0, sr * 0.49, std::exp2 (lf + corrF.s2));
            const double qq = juce::jlimit (0.1, 10.0, std::exp2 (lq + corrQ.s2));
            if (fenvHold)
                fq = heldFall (fq, qq, pos, sr);
            const auto c = juce::IIRCoefficients::makeLowPass (sr, fq, qq);
            std::copy (c.coefficients, c.coefficients + 5, dfC);
        }
        float y = dfC[0] * x + dfC[1] * dfX1 + dfC[2] * dfX2 - dfC[3] * dfY1 - dfC[4] * dfY2;
        JUCE_SNAP_TO_ZERO (y);
        dfX2 = dfX1; dfX1 = x; dfY2 = dfY1; dfY1 = y;
        return y;
    }

    //==========================================================================
    // Rebuild the cached per-unison detune multipliers (called only on parameter change).
    void rebuildDetuneMultipliers()
    {
        for (int u = 0; u < numUnison; ++u)
        {
            const double t = (numUnison > 1)
                             ? 2.0 * u / static_cast<double> (numUnison - 1) - 1.0
                             : 0.0;
            uniDetuneMultiplier[u] = std::pow (2.0, t * unisonDetuneCents / 1200.0);
        }
    }

    //==========================================================================
    float generateSample (double p, int type) const noexcept
    {
        switch (type)
        {
            case 0: return static_cast<float> (std::sin (juce::MathConstants<double>::twoPi * p));
            case 1: return static_cast<float> (2.0 * p - 1.0);
            case 2: return p < 0.5 ? 1.0f : -1.0f;
            case 3: return static_cast<float> (std::abs (2.0 * p - 1.0) * 2.0 - 1.0);
            default: return 0.0f;
        }
    }

    //==========================================================================
    double phase[MAX_UNISON_VOICES][NUM_OSCS] = {};
    double uniDetuneMultiplier[MAX_UNISON_VOICES] = { 1.0, 1.0, 1.0, 1.0 };
    double baseFreqHz              = 440.0;
    float  currentVelocity         = 1.0f;
    int    waveTypes[NUM_OSCS]     = { 1, 1, 2 };
    bool   oscEnabled[NUM_OSCS]    = { true, false, false };
    int    numUnison               = 1;
    float  unisonDetuneCents       = 10.0f;
    float  pitchEnvAmountSemitones = 0.0f;

    rdh::synth::Envelope      oscEnv;
    rdh::synth::Envelope      pitchEnvelope;
    RdhIIRFilter    iirFilter[1];

    // Modulation state. filterEnv is a modulation EG —
    // deliberately NOT part of anyEnvelopeActive(): it produces no gain, so a
    // voice whose amp EGs are idle is silent and must be returned regardless.
    rdh::synth::Envelope filterEnv;
    juce::LinearSmoothedValue<float> cutoffSmoothed { 8000.0f };
    float  filterEnvAmount = 0.0f;
    float  resoTarget      = 1.0f;
    bool   voiceFilterPath = false;
    int    filterSubCount  = 0;
    double pitchModFactor  = 1.0;

    rdh::synth::FMEngine       fmEngine;
    rdh::synth::NoiseGenerator noiseGen;

    int fadeLeft   = 0;   // auto reduce fade-out: samples left (0 = not fading)
    int fadeLength = 1;

    // MPE (kept after every member above).
    struct MpeVoiceState
    {
        int                   channel    = 0;      // 0: started with MPE off
        int                   zone       = -1;
        rdh::synth::MpeRole   role       = rdh::synth::MpeRole::Outside;
        std::uint32_t         generation = 0;
        bool                  frozen     = false;
        bool                  perNoteFixed = false;   // a newer note took the channel
        bool                  leftZone   = false;
        int                   bend       = 8192;   // per-note values
        float                 pressure   = 0.0f;   // Note Pressure 0..1
        float                 slide      = 0.0f;   // Note Slide -1..1
        double                frozenPerNote = 0.0; // per-note bend (semitones) kept once frozen or fixed
        double                fixedMaster   = 0.0; // master bend (semitones) kept once out of the zone
        float                 fixedMasterSlide = 0.0f; // master CC74 (Note Slide) kept once out of the zone
    };
    MpeVoiceState mpe;
    MpeContext    mpeCtx;

    // MPE pitch bend (semitones) and its ramp.
    double mpeBendCur      = 0.0;
    double mpeBendStart    = 0.0;
    double mpeBendTarget   = 0.0;
    double mpeBendRatio    = 1.0;   // exp2 (mpeBendCur / 12)
    double mpeAppliedRatio = 1.0;   // the ratio last given to the FM engine
    int    mpeRampLength   = 221;   // lround (0.005 sr)
    int    mpeRampStep     = 0;     // k
    int    mpeRampLeft     = 0;     // samples left in the current 16-sample segment
    bool   mpeRampActive   = false;
    bool   mpeRampLast     = false; // the current segment reached the target
    float  fmMatrixPitch   = 1.0f;  // the processor's FM pitch / ratio factors
   #ifdef RDH_ENGINE_PROBES
    std::vector<ProbeSegment> probeSegments;
   #endif
   #if RDH_TEST_HOOKS
    bool   mpeForceSegments = false; // test builds: segments with a constant factor
   #else
    static constexpr bool mpeForceSegments = false;
   #endif
    std::array<float, rdh::synth::FMEngine::MAX_OPERATORS> fmMatrixRatios { 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f };
   #if RDH_TEST_HOOKS
    std::array<FadeEvent, 8> fadeLog {};
    int fadeLogCount = 0;
   #endif

    // Per-note Mod Matrix and the note gain; after the
    // existing members so that their layout stays as it was.
    const rdh::synth::NoteMatrixContext* noteCtx = nullptr;
    bool   noteGainOn     = false;   // segments draw into noteWork and apply noteGain
    float  noteGain       = 1.0f;
    rdh::synth::TwoPoleGlide noteGainMove;
    std::array<float, 16> noteWork {};

    // Parameter changes while the note sounds; after the existing members so
    // that their layout stays as it was.
    static inline const VoiceBlockContext noBlockContext {};
    const VoiceBlockContext* blockCtx = &noBlockContext;
    rdh::synth::TwoPoleGlide ampCorr;   // added to the amp envelope, moved to 0
    rdh::synth::Envelope ampOldCopy;              // the envelope with the old values, kept until the block's first sample
    double ampLastDelta = 0.0;
    bool   ampCorrFresh = false;        // a correction began in this block, nothing drawn yet
    rdh::synth::TwoPoleGlide fenvCorr;  // the same for the filter envelope (voice filter path)
    rdh::synth::Envelope fenvOldCopy;
    double fenvLastDelta = 0.0;
    bool   fenvCorrFresh = false;
    bool   filterTargetMoved = false;   // in this block (setFilterTarget), and the values before
    float  cutoffWas = 8000.0f, resoWas = 1.0f;
    // Filter moves: direct form I state and coefficients, the legacy move's
    // copies, the voice's own log2 corrections, and positions.
    bool   filterMoving = false, filterMoveLegacy = false, dfFirst = false;
    int    dfWarm = 0;
    float  dfX1 = 0.0f, dfX2 = 0.0f, dfY1 = 0.0f, dfY2 = 0.0f;
    float  dfC[5] = {};
    rdh::synth::TwoPoleGlide legF, legQ, corrF, corrQ;
    std::int64_t legPos = -1, fineUntil = 0, moveUntil = 0;
    float  voiceBase = 8000.0f;
    // The auto reduce fade's gains by samples left, 0.5 - 0.5 cos (pi k / L)
    // for k = 0..L, made when preparing: the voice loop only reads them (a
    // library call or extra arithmetic there changed how the compiler laid
    // out the loop, +1 to +3% instructions for every voice).
    std::vector<float> fadeGain;
    // An LFO on the filter (after the members above, which keep their
    // offsets): the voice's move uses the context's values (lfoPath); the next
    // sample loads the first coefficients from it (dfLoad); the voice's note
    // slots on the filter now and in the reference its coefficients are
    // anchored to.
    bool lfoPath = false, dfLoad = false;
    int  lfoNumNotes = 0, lfoRefNumNotes = 0;
    rdh::synth::LfoFilterContext::NoteTerm lfoNotes[rdh::synth::ModMatrix::NUM_SLOTS] {};
    rdh::synth::LfoFilterContext::NoteTerm lfoRefNotes[rdh::synth::ModMatrix::NUM_SLOTS] {};
    rdh::synth::LfoFilterContext lfoRef;
    // The LFO path's filter: its state, the coefficients in use, the value at
    // the last multiple of 16 and the one looked ahead; svfOn while it runs.
    rdh::synth::LfoSvf lfoSvf;
    rdh::synth::LfoSvf::Coeffs svfC, svfCur, svfNext;
    bool svfOn = false, svfHaveNext = false, svfShort = false;
    // The filter envelope moves the filter (the same filter without or with an
    // LFO); the next sample is a note's first one (with dfLoad); the next update
    // is where the position has none of these bits (7, or 3 / 1 in a fast stage).
    // A held start (see renderHeld), its first sample to come, its update step.
    bool fenvSvf = false, dfNote = false, fenvHold = false, heldFirst = false;
    std::uint8_t heldStep = 16;
    int  svfMask = 7;
    // The cutoff and the resonance knob on the LFO path: a glide in log2 that
    // keeps its value and speed when the knob moves on (automation in short
    // blocks), and the knob value it comes from. Both ways onto the path begin
    // without one.
    struct KnobGlide
    {
        rdh::synth::TwoPoleGlide move;
        float from = 0.0f;

        void to (float was, float now) noexcept
        {
            if (! juce::exactlyEqual (was, now))
                toLog (std::log2 ((double) was), std::log2 ((double) now));
        }

        void toLog (double was, double now) noexcept
        {
            move.moveTo (was, now);
            begin();
        }

        // For withEnvelope, whose limits cut what the value gives. The value moved to
        // `at`, with the speed it has; how far (log2) what it gives goes from `a` to
        // `b` for one of its own steps; and a speed that keeps the first's (at most 4
        // times its own: nothing moves where a limit holds both).
        void place (double at) noexcept
        {
            move.s1 += at - move.s2;
            move.s2 = at;
        }

        double rate (float a, float b) const noexcept { return std::abs (start) > 0.0 ? std::log2 ((double) a / b) / start : 0.0; }

        void speedBy (double was, double now) noexcept
        {
            if (now > 0.0)
                move.s1 = move.s2 + (move.s1 - move.s2) * juce::jmin (4.0, was / now);
        }

        // A new target next to the value while it still moves fast: the scale is taken
        // over 0.01 octaves at least, not from the rounding of two equal values.
        void widen() noexcept
        {
            if (std::abs (start) < 0.01)
                start = start < 0.0 ? -0.01 : 0.01;
        }

        double comesFrom() const noexcept { return move.target + start; }   // in log2

        // Every 16 samples. A speed kept from an earlier change can carry the
        // glide on past where it came from, or past the target: then it comes
        // from where it is, so the filter stays between two values that a knob
        // value gives.
        void step() noexcept
        {
            if (! move.active)
                return;
            move.step();
            const double d = move.s2 - move.target;
            if (d * start <= 0.0 || std::abs (d) > std::abs (start))
                begin();
        }

        // Between what `from` and what the knob's new value give, in log2.
        float between (float a, float b) const noexcept
        {
            return move.active && std::abs (start) > 0.0 ? (float) (b * std::exp2 ((move.s2 - move.target) / start * std::log2 ((double) a / b))) : b;
        }

    private:
        void begin() noexcept
        {
            start = move.s2 - move.target;
            from  = (float) std::exp2 (move.s2);
        }

        double start = 0.0;
    };
    KnobGlide knob[2];
    // The filter envelope's amount on its way, in octaves at the envelope's full
    // value (withEnvelope); only while the voice's filter moves. Not KnobGlide's own
    // step(): past where it comes from or its target it goes on in the same scale, as
    // corrF would, and what is past shrinks with the envelope as the rest does.
    KnobGlide envOctaves;
    float     amountInUse = 0.0f;   // filterEnvAmount, or where it is on its way there
    // The old settings' filter values at the block's first multiple of 16, and
    // the corrections before the join (lfoFilterBlock -> beginVoiceFilterMove).
    bool   joinHave = false;
    float  joinF = 0.0f, joinQ = 0.0f, fenvAmountWas = 0.0f;
    double joinS2F = 0.0, joinS2Q = 0.0;
    // What the end of a note or a hard stop found in the filter
    // (takeFilterState): whether there was a sounding note and whether a move was
    // under way, the coefficients, the next two outputs, the gain they were heard
    // with.
    struct TakenFilter
    {
        bool   live = false, moving = false;
        double a1 = 0.0, a2 = 0.0, y0 = 0.0, y1 = 0.0, gain = 1.0;
    };
    TakenFilter taken;
    rdh::synth::FilterTails* filterTails = nullptr;
    // A held start's cutoff in the direct form, the one the envelope asked for
    // there (lower: the limit still holds the first up), and their sample (heldFall).
    double heldF = 1000.0, heldWant = 1000.0;
    std::int64_t heldPos = 0;
   #if RDH_TEST_HOOKS
    juce::String* lfoTraceSink = nullptr;
    int           lfoTraceVoice = 0;
    int           lfoTraceFine = 0;   // the fine section's reasons at the last update (1 time, 2 speed, 4 every 2 samples)
    // Release traces (last, so the other members keep their offsets).
    juce::String*        relTraceSink = nullptr;
    int                  relTraceVoice = 0;
    std::int64_t         relTracePos = 0;
    std::array<juce::ADSR::Parameters, rdh::synth::FMEngine::MAX_OPERATORS> relTraceOpParams {};
    std::array<std::uint8_t, 4 + rdh::synth::FMEngine::MAX_OPERATORS> relPrevStage {};
   #endif
};
