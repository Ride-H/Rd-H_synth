/*
  ==============================================================================
    RdhSynthesiser.h
    juce::Synthesiser with a voice limit for the CPU auto reduce.

    At the full voice count every call goes to juce::Synthesiser unchanged.
    Below it:
      - "sounding" voices are the active ones that are not fading out;
      - lowering the limit fades out the sounding voices over it;
      - a note-on with the sounding voices at the limit fades out one of them
        and starts the new note on a free voice (a fading voice with the least
        gain left if every other voice is busy).
    Victims are chosen as the performance spec's voice stealing says: the
    oldest released voice, else the oldest sounding one. Fades last 5 ms (RdhSynthVoice::beginFadeOut).
    Every voice must be an RdhSynthVoice.
  ==============================================================================
*/

#pragma once
#include <JuceHeader.h>
#include "SynthVoice.h"
#include <cstdint>

class RdhSynthesiser : public juce::Synthesiser
{
public:
    static constexpr int kMaxVoices = 16;

    // Audio thread, block start. Returns the voices that started fading out
    // because the limit is now below the sounding count (bit i = voice i).
    std::uint32_t setVoiceLimit (int n) noexcept
    {
        voiceLimit = juce::jlimit (1, kMaxVoices, n);
        if (voiceLimit >= kMaxVoices)
            return 0;

        const juce::ScopedLock sl (lock);
        std::uint32_t mask = 0;
        for (int excess = countSoundingVoices() - voiceLimit; excess > 0; --excess)
        {
            const int i = pickVictim();
            if (i < 0)
                break;
            voiceAt (i)->beginFadeOut();
            mask |= 1u << i;
        }
        return mask;
    }

    int getVoiceLimit() const noexcept { return voiceLimit; }

    int countSoundingVoices() const noexcept
    {
        int n = 0;
        for (int i = 0; i < voices.size(); ++i)
            if (voices.getUnchecked (i)->isVoiceActive() && ! voiceAt (i)->isFadingOut())
                ++n;
        return n;
    }

    void noteOn (int midiChannel, int midiNoteNumber, float velocity) override
    {
        if (voiceLimit >= kMaxVoices)
        {
            juce::Synthesiser::noteOn (midiChannel, midiNoteNumber, velocity);
            return;
        }

        const juce::ScopedLock sl (lock);
        for (auto* sound : sounds)
        {
            if (! sound->appliesToNote (midiNoteNumber) || ! sound->appliesToChannel (midiChannel))
                continue;

            // As juce::Synthesiser: a note still ringing (pedal) is released first.
            for (auto* voice : voices)
                if (voice->getCurrentlyPlayingNote() == midiNoteNumber && voice->isPlayingChannel (midiChannel))
                    stopVoice (voice, 1.0f, true);

            if (countSoundingVoices() >= voiceLimit)
                if (const int i = pickVictim(); i >= 0)
                    voiceAt (i)->beginFadeOut();

            startVoice (freeOrFadingVoice (sound), sound, midiChannel, midiNoteNumber, velocity);
        }
    }

private:
    RdhSynthVoice* voiceAt (int i) const noexcept
    {
        return static_cast<RdhSynthVoice*> (voices.getUnchecked (i));
    }

    // The oldest released sounding voice, else the oldest sounding voice.
    // -1 if none.
    int pickVictim() const noexcept
    {
        int released = -1, held = -1;
        for (int i = 0; i < voices.size(); ++i)
        {
            auto* v = voiceAt (i);
            if (! v->isVoiceActive() || v->isFadingOut())
                continue;
            int& best = v->isPlayingButReleased() ? released : held;
            if (best < 0 || v->wasStartedBefore (*voiceAt (best)))
                best = i;
        }
        return released >= 0 ? released : held;
    }

    juce::SynthesiserVoice* freeOrFadingVoice (juce::SynthesiserSound* sound) const noexcept
    {
        for (auto* v : voices)
            if (! v->isVoiceActive() && v->canPlaySound (sound))
                return v;

        RdhSynthVoice* best = nullptr;
        for (int i = 0; i < voices.size(); ++i)
        {
            auto* v = voiceAt (i);
            if (v->isFadingOut() && v->canPlaySound (sound)
                && (best == nullptr || v->getFadeSamplesLeft() < best->getFadeSamplesLeft()))
                best = v;
        }
        return best;
    }

    int voiceLimit = kMaxVoices;
};
