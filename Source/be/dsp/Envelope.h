#pragma once
#include <JuceHeader.h>

namespace rdh::synth
{
// An ADSR envelope based on juce::ADSR from JUCE 8.0.12
// (modules/juce_audio_basics/utilities/juce_ADSR.h, Copyright (c) Raw Material
// Software Limited; JUCE is dual licensed, and is used here under the AGPLv3
// like this project). Modified 2026-12 for this project: the release rate
// from the note-off value (below). The arithmetic, the types and
// the stage changes are the same, so the values are the same, with one
// difference: in the release stage, setParameters computes the release rate
// from the value the envelope had when it was released, not from the sustain
// level.
//
// juce::ADSR replaces the release rate with sustain / (release x sr) on every
// setParameters, and this synth passes the parameters every block. A note
// released before its sustain stage then stopped at the next block (sustain 0)
// or released far too slowly (a small sustain). Released in the sustain stage,
// the value is the sustain, so both rates are the same value and nothing
// changes there; a release-time change during the release gives
// value at the note-off / (new release x sr), which is juce::ADSR's rate in
// that case too. A second noteOff during the release recomputes the rate from
// the current value as juce::ADSR does, and keeps the value at the note-off.
class Envelope
{
public:
    using Parameters = juce::ADSR::Parameters;

    Envelope() { recalculateRates(); }

    void setParameters (const Parameters& newParameters)
    {
        jassert (sampleRate > 0.0);
        parameters = newParameters;
        recalculateRates();
    }

    const Parameters& getParameters() const noexcept { return parameters; }
    bool isActive() const noexcept    { return state != State::idle; }
    bool isReleasing() const noexcept { return state == State::release; }
    // Attack, decay or release: the value changes from sample to sample.
    bool isMoving() const noexcept    { return state != State::idle && state != State::sustain; }
    // The current stage's change per sample (its size; 0 when not moving).
    float getStageRate() const noexcept
    {
        return state == State::attack ? attackRate
             : state == State::decay ? decayRate
             : state == State::release ? releaseRate : 0.0f;
    }

    // The current stage (attack, decay or release) may end within the next n samples.
    bool stageEndsWithin (int n) const noexcept
    {
        const float d = (float) n * getStageRate();
        return state == State::attack ? envelopeVal + d >= 1.0f
             : state == State::decay ? envelopeVal - d <= parameters.sustain
             : state == State::release && envelopeVal - d <= 0.0f;
    }

    void setSampleRate (double newSampleRate) noexcept
    {
        jassert (newSampleRate > 0.0);
        sampleRate = newSampleRate;
    }

    void reset() noexcept
    {
        envelopeVal = 0.0f;
        state = State::idle;
    }

    void noteOn() noexcept
    {
        if (attackRate > 0.0f)
        {
            state = State::attack;
        }
        else if (decayRate > 0.0f)
        {
            envelopeVal = 1.0f;
            state = State::decay;
        }
        else
        {
            envelopeVal = parameters.sustain;
            state = State::sustain;
        }
    }

    void noteOff() noexcept
    {
        if (state != State::idle)
        {
            if (parameters.release > 0.0f)
            {
                if (state != State::release)
                    releaseStart = envelopeVal;
                releaseRate = (float) (envelopeVal / (parameters.release * sampleRate));
                state = State::release;
            }
            else
            {
                reset();
            }
        }
    }

    float getNextSample() noexcept
    {
        switch (state)
        {
            case State::idle:
            {
                return 0.0f;
            }

            case State::attack:
            {
                envelopeVal += attackRate;

                if (envelopeVal >= 1.0f)
                {
                    envelopeVal = 1.0f;
                    goToNextState();
                }

                break;
            }

            case State::decay:
            {
                envelopeVal -= decayRate;

                if (envelopeVal <= parameters.sustain)
                {
                    envelopeVal = parameters.sustain;
                    goToNextState();
                }

                break;
            }

            case State::sustain:
            {
                envelopeVal = parameters.sustain;
                break;
            }

            case State::release:
            {
                envelopeVal -= releaseRate;

                if (envelopeVal <= 0.0f)
                    goToNextState();

                break;
            }
        }

        return envelopeVal;
    }

    int   getStage() const noexcept        { return (int) state; }   // 0 idle, 1 attack, 2 decay, 3 sustain, 4 release
    // Read-only state for the test builds' traces and the unit test (no effect
    // on the values).
    float getValue() const noexcept        { return envelopeVal; }
    float getReleaseStart() const noexcept { return releaseStart; }
    float getReleaseRate() const noexcept  { return releaseRate; }
    // The rate juce::ADSR would use in the release stage after setParameters.
    float getJuceReleaseRate() const noexcept { return getRate (parameters.sustain, parameters.release, sampleRate); }

private:
    static float getRate (float distance, float timeInSeconds, double sr) noexcept
    {
        return timeInSeconds > 0.0f ? (float) (distance / (timeInSeconds * sr)) : -1.0f;
    }

    void recalculateRates() noexcept
    {
        attackRate  = getRate (1.0f, parameters.attack, sampleRate);
        decayRate   = getRate (1.0f - parameters.sustain, parameters.decay, sampleRate);
        releaseRate = getRate (state == State::release ? releaseStart : parameters.sustain, parameters.release, sampleRate);

        if ((state == State::attack && attackRate <= 0.0f)
            || (state == State::decay && (decayRate <= 0.0f || envelopeVal <= parameters.sustain))
            || (state == State::release && releaseRate <= 0.0f))
        {
            goToNextState();
        }
    }

    void goToNextState() noexcept
    {
        if (state == State::attack)
        {
            state = (decayRate > 0.0f ? State::decay : State::sustain);
            return;
        }

        if (state == State::decay)
        {
            state = State::sustain;
            return;
        }

        if (state == State::release)
            reset();
    }

    enum class State { idle, attack, decay, sustain, release };

    State state = State::idle;
    Parameters parameters;
    float releaseStart = 0.0f;   // the value at the note-off; sits in what is padding in juce::ADSR

    double sampleRate = 44100.0;
    float envelopeVal = 0.0f, attackRate = 0.0f, decayRate = 0.0f, releaseRate = 0.0f;
};

// Same size and member offsets as juce::ADSR, so the classes that hold one
// (the FM operators above all) keep their layout.
static_assert (sizeof (Envelope) == sizeof (juce::ADSR), "Envelope must keep juce::ADSR's size");
} // namespace rdh::synth
