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
#include <array>
#include <vector>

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
        // DSP (juce::ADSR::setSampleRate asserts > 0); the real rate arrives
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
    }

    //==========================================================================
    void startNote (int midiNote, float velocity,
                    juce::SynthesiserSound*, int /*pitchWheel*/) override
    {
        baseFreqHz      = juce::MidiMessage::getMidiNoteInHertz (midiNote);
        currentVelocity = velocity;
        fadeLeft        = 0;

        for (auto& uniPhases : phase)
            for (auto& p : uniPhases) p = 0.0;

        oscEnv.noteOn();
        pitchEnvelope.noteOn();
        filterEnv.noteOn();          // propagate noteOn to every EG (multi-EG lifecycle)
        filterSubCount = 0;
        fmEngine.noteOn (velocity, static_cast<float> (baseFreqHz));
        noiseGen.noteOn (velocity);
    }

    void stopNote (float /*velocity*/, bool allowTailOff) override
    {
        if (allowTailOff)
        {
            oscEnv.noteOff();
            pitchEnvelope.noteOff();
            filterEnv.noteOff();
            fmEngine.noteOff();
            noiseGen.noteOff();
        }
        else
        {
            oscEnv.reset();
            pitchEnvelope.reset();
            filterEnv.reset();
            fmEngine.reset();
            noiseGen.reset();
            fadeLeft = 0;
            clearCurrentNote();
        }
    }

    void pitchWheelMoved (int) override {}
    void controllerMoved (int, int) override {}

    //==========================================================================
    void renderNextBlock (juce::AudioBuffer<float>& buffer,
                          int startSample, int numSamples) override
    {
        // Voice stays alive while ANY envelope (OSC / FM ops / Noise) is active,
        // so long FM/Noise releases are not cut off (every envelope keeps the voice alive).
        if (! anyEnvelopeActive()) { finishNote (startSample); return; }

        const double sr    = getSampleRate();
        const int    numCh = buffer.getNumChannels();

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

        for (int i = 0; i < numSamples; ++i)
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
                    if (phase[u][o] >= 1.0) phase[u][o] -= 1.0;
                }
            }

            // --- OSC gain envelope ---
            const float envVal = oscEnv.getNextSample();

            // --- FM (NOT multiplied by gainScale or oscEnv; has its own EG) ---
            const float fmSamp = fmEngine.processSample();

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

            // Per-64-sample coefficient path (FilterEnv / matrix Cutoff-Reso).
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

            const float filtered = iirFilter[0].processSingleSampleRaw (toFilter);

            // Noise direct-out bypasses filter
            float finalOut = filtered + noiseDirect;

            // Auto reduce fade-out: gain (L - j) / L on its j-th sample, then
            // the voice stops. Voices that are not fading are not multiplied.
            bool fadeDone = false;
            if (fadeLeft > 0)
            {
                if (fadeLeft == fadeLength)
                    logFade (true, startSample + i);
                finalOut *= (float) fadeLeft / (float) fadeLength;
                fadeDone = (--fadeLeft == 0);
            }

            for (int ch = 0; ch < numCh; ++ch)
                buffer.addSample (ch, startSample + i, finalOut);

            if (fadeDone)
            {
                logFade (false, startSample + i + 1);
                stopNote (0.0f, false);
                return;
            }
        }

        if (! anyEnvelopeActive())
            finishNote (startSample + numSamples);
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

    void setADSRParameters (const juce::ADSR::Parameters& p) { oscEnv.setParameters (p); }

    void setFilterCoefficients (const juce::IIRCoefficients& c)
    {
        for (auto& f : iirFilter) f.setCoefficients (c);
    }

    //==========================================================================
    // Modulation setters (called from processBlock each block, RT-safe)
    //==========================================================================
    void setFilterEnvParams (const juce::ADSR::Parameters& p) { filterEnv.setParameters (p); }
    void setFilterEnvAmount (float a)                          { filterEnvAmount = a; }
    void setPitchModFactor  (double f)                         { pitchModFactor = f; }

    void setFMPitchRatioFactors (float pitchFactor, const float* ratioFactorPerOp)
    {
        fmEngine.setPitchRatioFactors (pitchFactor, ratioFactorPerOp);
    }

    // Enables the per-64-sample coefficient path. While active the
    // legacy processor-side setFilterCoefficients path must stay quiet; the
    // processor forces a coefficient resync when the path deactivates.
    void setFilterTarget (float cutoffHz, float reso, bool active)
    {
        voiceFilterPath = active;
        if (active)
        {
            cutoffSmoothed.setTargetValue (cutoffHz);
            resoTarget = reso;
        }
    }

    //==========================================================================
    // FM setters
    //==========================================================================
    void setFMEnabled        (bool e)  { fmEngine.setEnabled (e); }
    void setFMOsRatioCap     (int cap) { fmEngine.setOsRatioCap (cap); }
    int  getFMOsRatio() const noexcept { return fmEngine.getOsRatio(); }
    void setFMOutputLevel    (float l) { fmEngine.setOutputLevel (l); }
    void setFMAlgorithmSet   (rdh::synth::FMEngine::AlgoSet s) { fmEngine.setAlgorithmSet (s); }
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
    // CPU auto reduce: fade this voice out over 5 ms, then stop it (audio
    // thread). A new note, a hard stop or the envelopes ending clear the fade;
    // a note-off during the fade starts the release and the fade goes on.
    void beginFadeOut() noexcept
    {
        if (fadeLeft > 0 || getCurrentlyPlayingNote() < 0)
            return;
        fadeLength = juce::jmax (1, (int) std::lround (0.005 * getSampleRate()));
        fadeLeft   = fadeLength;
    }

    bool isFadingOut()        const noexcept { return fadeLeft > 0; }
    int  getFadeSamplesLeft() const noexcept { return fadeLeft; }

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
    void finishNote (int offset) noexcept
    {
        if (fadeLeft > 0)
            logFade (false, offset);
        fadeLeft = 0;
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
            || (noiseGen.isEnabled() && noiseGen.isActive());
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

    juce::ADSR      oscEnv;
    juce::ADSR      pitchEnvelope;
    juce::IIRFilter iirFilter[1];

    // Modulation state. filterEnv is a modulation EG —
    // deliberately NOT part of anyEnvelopeActive(): it produces no gain, so a
    // voice whose amp EGs are idle is silent and must be returned regardless.
    juce::ADSR filterEnv;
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
   #if RDH_TEST_HOOKS
    std::array<FadeEvent, 8> fadeLog {};
    int fadeLogCount = 0;
   #endif
};
