/*
  ==============================================================================
    LFO.h
    Rd-H Synth — instance-level LFO (modulation system).

    Owned by RdhSynthAudioProcessor (NOT per-voice): advanceBlock() returns the
    value at the block start and steps the phase by the whole block; the Mod
    Matrix reads it once per block. While a live slot with this LFO as its
    source moves the filter cutoff or resonance (depth not 0), the voices also
    compute it at every 16th sample of the running position from the state at
    the block start (the getters and waveValue below; LfoFilter.h), so the
    filter follows it without block steps. Other destinations (pitch, volume,
    FM levels and ratios) take the block-start value.

    S&H uses xorshift128+ with a per-instance seed (multi-instance safety,
    same scheme as NoiseGenerator). Sync division mapping is done by the caller (processor),
    which passes the final frequency in Hz.
    
  ==============================================================================
*/

#pragma once
#include <JuceHeader.h>
#include <atomic>
#include <cmath>

namespace rdh::synth {

//==============================================================================
class LFO
{
public:
    enum Wave { Sine = 0, Tri, Saw, Square, SampleHold };

    LFO()
    {
        // Per-instance seed (multi-instance independence): ticks ^ instance counter ^ object address.
        static std::atomic<uint64_t> counter { 0 };
        const auto inst  = counter.fetch_add (1, std::memory_order_relaxed);
        const auto ticks = (uint64_t) juce::Time::getHighResolutionTicks();
        state[0] = ticks ^ (inst << 32) ^ (uint64_t) (uintptr_t) this;
        state[1] = (ticks * 6364136223846793005ULL) ^ ~inst;
        if (state[0] == 0 && state[1] == 0) state[1] = 0x9E3779B97F4A7C15ULL;
        shValue = nextBipolar();
    }

    // Sample-rate change support: phase-increment conversion uses the
    // current sample rate; nothing else to cache.
    void prepare (double sr) { if (sr > 0.0) sampleRate = sr; }

    void setDepth (float d)                 { depth = d; }
    void setWave  (int w)                   { wave = juce::jlimit (0, 4, w); }
    void setPhaseOffsetDegrees (float deg)  { phaseOffset01 = (double) deg / 360.0; }

    // Retrig: called by the processor when a noteOn breaks silence
    // (all voices idle). Chord/legato noteOns while ringing do NOT reset.
    void resetPhase() { phase = 0.0; }

    // The state at the block start (read before advanceBlock): a voice moving
    // the filter computes the LFO at any sample of the block from these.
    double getPhase() const noexcept       { return phase; }
    double getPhaseOffset() const noexcept { return phaseOffset01; }
    double getSampleRate() const noexcept  { return sampleRate; }
    int    getWave() const noexcept        { return wave; }
    float  getDepth() const noexcept       { return depth; }
    float  getHold() const noexcept        { return shValue; }

    // The waveform at phase p (0..1); Sample & Hold returns its held value.
    static float waveValue (int w, double p, float hold) noexcept
    {
        switch (w)
        {
            case Sine:       return (float) std::sin (juce::MathConstants<double>::twoPi * p);
            case Tri:        return (float) (p < 0.5 ? 4.0 * p - 1.0 : 3.0 - 4.0 * p);
            case Saw:        return (float) (2.0 * p - 1.0);
            case Square:     return p < 0.5 ? 1.0f : -1.0f;
            case SampleHold: return hold;
            default:         return 0.0f;
        }
    }

    static double wrap01 (double p) noexcept
    {
        return p - std::floor (p);
    }

    // Advance by one block; returns the block-start value × depth (−1..+1).
    float advanceBlock (int numSamples, double hz) noexcept
    {
        const float v = valueAt (wrap01 (phase + phaseOffset01));

        phase += hz * (double) numSamples / sampleRate;
        if (phase >= 1.0)
        {
            phase -= std::floor (phase);
            if (wave == SampleHold)          // one hold per wrap (block-rate S&H)
                shValue = nextBipolar();
        }
        return v * depth;
    }

private:
    float valueAt (double p) const noexcept { return waveValue (wave, p, shValue); }

    // xorshift128+ (same generator family as NoiseGenerator, per-instance).
    uint64_t nextRaw() noexcept
    {
        uint64_t x = state[0];
        const uint64_t y = state[1];
        state[0] = y;
        x ^= x << 23;
        state[1] = x ^ y ^ (x >> 17) ^ (y >> 26);
        return state[1] + y;
    }

    float nextBipolar() noexcept
    {
        return (float) ((double) (nextRaw() >> 11) / (double) (1ULL << 53)) * 2.0f - 1.0f;
    }

    double   sampleRate    = 44100.0;
    double   phase         = 0.0;
    double   phaseOffset01 = 0.0;
    float    depth         = 1.0f;
    int      wave          = Sine;
    float    shValue       = 0.0f;
    uint64_t state[2]      = {};
};

} // namespace rdh::synth
