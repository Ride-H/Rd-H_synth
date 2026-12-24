/*
  ==============================================================================
    RdhSynthesiser.h
    juce::Synthesiser with a voice limit for the CPU auto reduce, and MPE.

    Voice limit. At the full voice count every call goes to juce::Synthesiser
    unchanged, except that the voice to take over is found without allocating
    memory (findVoiceToSteal; the same voice). Below it:
      - "sounding" voices are the active ones that are not fading out;
      - lowering the limit fades out the sounding voices over it;
      - a note-on with the sounding voices at the limit fades out one of them
        and starts the new note on a free voice (a fading voice with the least
        gain left if every other voice is busy).
    Victims are chosen as the performance spec's voice stealing says: the
    oldest released voice, else the oldest sounding one. Fades last 5 ms (RdhSynthVoice::beginFadeOut).

    MPE (MIDI Polyphonic Expression). Off by default; then every MIDI call goes
    to juce::Synthesiser unchanged. On: the channel's last bend / pressure /
    CC74 are tracked (MpeState) and handed to the voice a note starts on;
    member-channel messages reach the voices of that channel that are not
    released, master-channel bend and CC74 reach the whole zone, master pedals
    and CC120/121/123 act on the whole zone, member pedals and CC121/123 are
    ignored, RPN 0 and the zone layout (MCM) are decoded here. A released note
    (note-off, even when a pedal holds it, or an all-notes-off) is frozen: it
    no longer follows its member channel. Switching MPE on or off releases
    every note and resets the MPE state.
    Every voice must be an RdhSynthVoice.
  ==============================================================================
*/

#pragma once
#include <JuceHeader.h>
#include "SynthVoice.h"
#include "MpeState.h"
#include "dsp/FilterTails.h"
#include <array>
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
        if (mpeOn)
            mpeBeginNote (midiChannel);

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

    //==========================================================================
    // MPE

    // Once, after the voices are added (message thread).
    void attachMpe() noexcept
    {
        for (int i = 0; i < voices.size(); ++i)
            voiceAt (i)->setMpeContext ({ &mpe, &mpeStart });
    }

    // Once, after the voices are added (message thread): where a voice leaves
    // its filter's ringing when its note ends or a new one takes it over.
    void attachFilterTails() noexcept
    {
        for (int i = 0; i < voices.size(); ++i)
            voiceAt (i)->setFilterTails (&filterTails);
    }

    // At a new sample rate, and at a switch at zero output.
    void clearFilterTails() noexcept      { filterTails.clear(); looseTails.clear(); }
    bool filterTailsRing() const noexcept { return ! filterTails.empty(); }
    // At a preset load while no voice sounds: what still rings belongs to the old
    // preset. From here on it is added after the volume, `volume` being the one it
    // is heard with now, and no later change of the volume reaches it.
    void loosenFilterTails (double volume) noexcept { filterTails.moveTo (looseTails, volume); }
    bool looseTailsRing() const noexcept  { return ! looseTails.empty(); }
    void renderLooseTails (juce::AudioBuffer<float>& buffer) noexcept { looseTails.render (buffer, 0, buffer.getNumSamples()); }

    // Audio thread, block start: the mpe_enable and mpe_bend_range parameters.
    // Switching releases every note (tail-off) and resets the MPE state; a new
    // bend range drops any per-note range a member RPN 0 set.
    void setMpe (bool on, int bendRange) noexcept
    {
        if (on != mpeOn)
        {
            const juce::ScopedLock sl (lock);
            // Voices keep the bend they have (per-note and master, in
            // semitones) while they release: fixed before the state resets.
            for (int i = 0; i < voices.size(); ++i)
                voiceAt (i)->mpeLeaveZone();
            mpe.reset();
            mpeStart = {};
            juce::Synthesiser::allNotesOff (0, true);
            sentSustain.fill (false);   // the base just cleared its sustain state
            for (int ch = 1; ch <= kChannels; ++ch)
                if (sentSostenuto[(size_t) ch - 1])
                {
                    juce::Synthesiser::handleSostenutoPedal (ch, false);
                    sentSostenuto[(size_t) ch - 1] = false;
                }
            mpeOn    = on;
            mpeRange = mpe.parameterRange = bendRange;
            return;
        }
        if (bendRange != mpeRange)
        {
            mpeRange = mpe.parameterRange = bendRange;
            if (mpeOn)
            {
                const juce::ScopedLock sl (lock);
                for (auto& z : mpe.zones)
                    z.perNoteOverride = false;
                mpeRetargetAll();
            }
        }
    }

    bool isMpeOn() const noexcept                       { return mpeOn; }
    int  getMpeBendRangeParameter() const noexcept      { return mpeRange; }
    const rdh::synth::MpeState& getMpeState() const noexcept { return mpe; }

    // Offline diagnostics: the zones and the channel table.
    juce::String describeMpe() const
    {
        juce::String s ("mpe=");
        s << (mpeOn ? 1 : 0) << " range=" << mpeRange;
        for (int z = 0; z < 2; ++z)
        {
            const auto& zone = mpe.zones[(size_t) z];
            s << (z == 0 ? " lower=" : " upper=") << zone.members
              << "/m" << zone.masterRange << "/n" << (zone.perNoteOverride ? zone.perNoteRange : -1)
              << "/b" << zone.masterBend << "/s" << zone.masterCC74;
        }
        s << " ch=";
        for (int ch = 1; ch <= kChannels; ++ch)
        {
            const auto& c = mpe.channels[(size_t) ch - 1];
            s << (ch > 1 ? "," : "") << c.bend << ":" << c.pressure << ":" << c.cc74 << ":" << (juce::int64) c.generation
              << ":" << (c.lastSustain ? 1 : 0) << (c.lastSostenuto ? 1 : 0);
        }
        s << " sent=";
        for (int ch = 1; ch <= kChannels; ++ch)
            s << (sentSustain[(size_t) ch - 1] ? 1 : 0) << (sentSostenuto[(size_t) ch - 1] ? 1 : 0);
        return s;
    }

protected:
    using juce::Synthesiser::renderVoices;
    void renderVoices (juce::AudioBuffer<float>& buffer, int startSample, int numSamples) override
    {
        filterTails.render (buffer, startSample, numSamples);   // first: a note that ends in this call leaves its tail for the next
        juce::Synthesiser::renderVoices (buffer, startSample, numSamples);
    }

    void handleMidiEvent (const juce::MidiMessage& m) override
    {
        const int ch = m.getChannel();
        if (! mpeOn || ch < 1 || ch > kChannels || ! m.isController())
        {
            juce::Synthesiser::handleMidiEvent (m);
            return;
        }

        const int cc = m.getControllerNumber();
        if (cc == 120 || cc == 123)   // the base sends both to allNotesOff before handleController
        {
            mpeAllOff (ch, cc);
            return;
        }
        switch (cc)
        {
            case 101: case 100: case 99: case 98: case 6: case 38: case 96: case 97:
            {
                const auto before  = mpe.zones;   // fixed size: no allocation
                const auto changed = mpe.controller (ch, cc, m.getControllerValue());
                if (changed == rdh::synth::MpeState::Rpn::ZoneLayout)
                    mpeZoneLayoutChanged (before);
                else if (changed == rdh::synth::MpeState::Rpn::BendRange)
                    mpeRetargetAll();
                return;
            }
            default:
                juce::Synthesiser::handleMidiEvent (m);   // reaches handleController below
        }
    }

    void noteOff (int midiChannel, int midiNoteNumber, float velocity, bool allowTailOff) override
    {
        if (mpeOn)
            for (int i = 0; i < voices.size(); ++i)
            {
                auto* v = voiceAt (i);
                if (v->getCurrentlyPlayingNote() == midiNoteNumber && v->isPlayingChannel (midiChannel) && v->isKeyDown())
                    v->mpeFreeze();
            }
        juce::Synthesiser::noteOff (midiChannel, midiNoteNumber, velocity, allowTailOff);
    }

    void allNotesOff (int midiChannel, bool allowTailOff) override
    {
        if (! mpeOn)
        {
            juce::Synthesiser::allNotesOff (midiChannel, allowTailOff);
            return;
        }
        for (int i = 0; i < voices.size(); ++i)
            if (midiChannel <= 0 || voices.getUnchecked (i)->isPlayingChannel (midiChannel))
                voiceAt (i)->mpeFreeze();
        juce::Synthesiser::allNotesOff (midiChannel, allowTailOff);
        restorePedalsAfterAllOff();
    }

    void handlePitchWheel (int midiChannel, int wheelValue) override
    {
        if (! mpeOn)
        {
            juce::Synthesiser::handlePitchWheel (midiChannel, wheelValue);
            return;
        }
        const auto where = mpe.locate (midiChannel);
        if (where.role == rdh::synth::MpeRole::Member)
        {
            auto& c = mpe.channels[(size_t) midiChannel - 1];
            c.bend = wheelValue;
            for (int i = 0; i < voices.size(); ++i)
                if (auto* v = voiceAt (i); isFollowing (*v, midiChannel, c.generation))
                    v->mpeSetNoteBend (wheelValue);
        }
        else if (where.role == rdh::synth::MpeRole::Master)
        {
            mpe.zones[(size_t) where.zone].masterBend = wheelValue;
            mpeRetargetAll();   // every voice of the zone, released ones included
        }
    }

    void handleChannelPressure (int midiChannel, int value) override
    {
        if (! mpeOn)
        {
            juce::Synthesiser::handleChannelPressure (midiChannel, value);
            return;
        }
        if (mpe.locate (midiChannel).role != rdh::synth::MpeRole::Member)
            return;   // master and outside channels: the instance AfterTouch source (processor)
        auto& c = mpe.channels[(size_t) midiChannel - 1];
        c.pressure = value;
        for (int i = 0; i < voices.size(); ++i)
            if (auto* v = voiceAt (i); isFollowing (*v, midiChannel, c.generation))
                v->mpeSetNotePressure ((float) value / 127.0f);
    }

    void handleAftertouch (int midiChannel, int midiNoteNumber, int value) override
    {
        if (! mpeOn)
        {
            juce::Synthesiser::handleAftertouch (midiChannel, midiNoteNumber, value);
            return;
        }
        // Addressed by note number: any voice of that note and channel that is
        // not frozen (generation not checked, so every note of a chord on one
        // channel gets its own value).
        for (int i = 0; i < voices.size(); ++i)
        {
            auto* v = voiceAt (i);
            if (v->getCurrentlyPlayingNote() == midiNoteNumber && v->isPlayingChannel (midiChannel) && ! v->isMpeFrozen())
                v->aftertouchChanged (value);
        }
    }

    void handleController (int midiChannel, int controllerNumber, int value) override
    {
        if (! mpeOn)
        {
            juce::Synthesiser::handleController (midiChannel, controllerNumber, value);
            return;
        }
        const auto where = mpe.locate (midiChannel);
        auto& c = mpe.channels[(size_t) midiChannel - 1];
        switch (controllerNumber)
        {
            case 64:
            case 66:
                (controllerNumber == 64 ? c.lastSustain : c.lastSostenuto) = value >= 64;
                alignPedals (controllerNumber == 66);
                return;

            case 74:
                if (where.role == rdh::synth::MpeRole::Member)
                {
                    c.cc74 = value;
                    for (int i = 0; i < voices.size(); ++i)
                        if (auto* v = voiceAt (i); isFollowing (*v, midiChannel, c.generation))
                            v->mpeSetNoteSlide (rdh::synth::mpeSlideFromCC (value));
                }
                else if (where.role == rdh::synth::MpeRole::Master)
                {
                    mpe.zones[(size_t) where.zone].masterCC74 = value;
                }
                return;

            case 121:
                if (where.role == rdh::synth::MpeRole::Master)
                    mpeResetZoneControllers (where.zone);
                else if (where.role == rdh::synth::MpeRole::Outside)
                    juce::Synthesiser::handleController (midiChannel, controllerNumber, value);
                return;   // members: ignored

            default:
                juce::Synthesiser::handleController (midiChannel, controllerNumber, value);
        }
    }

private:
    static constexpr int kChannels = rdh::synth::MpeState::kChannels;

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

    // With all 16 voices sounding: the voice juce::Synthesiser would take, but
    // found without its list of candidates, which is freed and allocated anew
    // at every call. In this order: the oldest with the same pitch, released,
    // sounding only because of a pedal, any. The lowest and the highest note
    // that are not released come last.
    juce::SynthesiserVoice* findVoiceToSteal (juce::SynthesiserSound* sound, int /*midiChannel*/, int midiNote) const override
    {
        juce::SynthesiserVoice* low = nullptr;
        juce::SynthesiserVoice* top = nullptr;
        for (auto* v : voices)
        {
            if (! v->canPlaySound (sound) || v->isPlayingButReleased())
                continue;
            if (low == nullptr || v->getCurrentlyPlayingNote() < low->getCurrentlyPlayingNote())
                low = v;
            if (top == nullptr || v->getCurrentlyPlayingNote() > top->getCurrentlyPlayingNote())
                top = v;
        }
        if (top == low)
            top = nullptr;

        const auto oldest = [this, sound] (auto&& fits) -> juce::SynthesiserVoice*
        {
            juce::SynthesiserVoice* found = nullptr;
            for (auto* v : voices)
                if (v->canPlaySound (sound) && fits (*v) && (found == nullptr || v->wasStartedBefore (*found)))
                    found = v;
            return found;
        };
        const auto inner = [low, top] (const juce::SynthesiserVoice& v) { return &v != low && &v != top; };

        if (auto* v = oldest ([midiNote] (const auto& x) { return x.getCurrentlyPlayingNote() == midiNote; }))
            return v;
        if (auto* v = oldest ([&inner] (const auto& x) { return inner (x) && x.isPlayingButReleased(); }))
            return v;
        if (auto* v = oldest ([&inner] (const auto& x) { return inner (x) && ! x.isKeyDown(); }))
            return v;
        if (auto* v = oldest (inner))
            return v;
        return top != nullptr ? top : low;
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

    //==========================================================================
    // MPE helpers (audio thread, inside the synthesiser's lock).

    // A voice that is not released and still holds its channel's newest note.
    static bool isFollowing (const RdhSynthVoice& v, int channel, std::uint32_t generation) noexcept
    {
        return v.isVoiceActive() && v.getMpeChannel() == channel && ! v.isMpeFrozen()
            && v.getMpeGeneration() == generation;
    }

    void mpeBeginNote (int channel) noexcept
    {
        if (channel < 1 || channel > kChannels)
        {
            mpeStart = {};
            return;
        }
        auto& c = mpe.channels[(size_t) channel - 1];
        // The channel's current note stops following it: its per-note bend
        // stays at its semitones (later range changes do not move it).
        for (int i = 0; i < voices.size(); ++i)
            if (auto* v = voiceAt (i); isFollowing (*v, channel, c.generation))
                v->mpeFixPerNote();
        ++c.generation;
        const auto where = mpe.locate (channel);
        mpeStart.mpe        = true;
        mpeStart.channel    = channel;
        mpeStart.zone       = where.zone;
        mpeStart.role       = where.role;
        mpeStart.generation = c.generation;
        mpeStart.bend       = c.bend;
        mpeStart.pressure   = c.pressure;
        mpeStart.cc74       = c.cc74;
    }

    // CC120 / CC123 with MPE on. Members: CC120 acts on the channel, CC123 is
    // ignored. Master: both act on every channel of the zone. Outside a zone:
    // the channel, as the base would.
    void mpeAllOff (int channel, int cc) noexcept
    {
        const auto where = mpe.locate (channel);
        if (where.role == rdh::synth::MpeRole::Member)
        {
            if (cc == 120)
                allNotesOff (channel, true);
            return;
        }
        if (where.role == rdh::synth::MpeRole::Master)
        {
            for (int ch = 1; ch <= kChannels; ++ch)
                if (mpe.locate (ch).zone == where.zone)
                    allNotesOff (ch, true);
            return;
        }
        allNotesOff (channel, true);
    }

    // Master CC121: the zone's channels and master back to their defaults,
    // and the not-released voices of the zone with them.
    void mpeResetZoneControllers (int zone) noexcept
    {
        auto& z = mpe.zones[(size_t) zone];
        z.masterBend = 8192;
        z.masterCC74 = 64;
        for (int ch = 1; ch <= kChannels; ++ch)
        {
            const auto where = mpe.locate (ch);
            if (where.zone != zone || where.role != rdh::synth::MpeRole::Member)
                continue;
            auto& c = mpe.channels[(size_t) ch - 1];
            c.resetValues();
            for (int i = 0; i < voices.size(); ++i)
                if (auto* v = voiceAt (i); isFollowing (*v, ch, c.generation))
                {
                    v->mpeSetNoteBend (c.bend);
                    v->mpeSetNotePressure (0.0f);
                    v->mpeSetNoteSlide (0.0f);
                }
        }
        mpeRetargetAll();   // the master bend of every voice of the zone
    }

    // After an MCM: voices whose channel is no longer in their zone keep the
    // values they had (frozen, the master bend fixed in semitones), computed
    // with the zones as they were before the MCM (`before`); the others follow
    // the new ranges, and the pedals are re-aligned.
    void mpeZoneLayoutChanged (const std::array<rdh::synth::MpeZone, 2>& before) noexcept
    {
        std::uint32_t leaving = 0;
        for (int i = 0; i < voices.size(); ++i)
        {
            auto* v = voiceAt (i);
            if (v->getMpeChannel() != 0 && v->getMpeZone() >= 0
                && mpe.locate (v->getMpeChannel()).zone != v->getMpeZone())
                leaving |= 1u << i;
        }
        if (leaving != 0)
        {
            const auto after = mpe.zones;
            mpe.zones = before;   // the voices read the ranges and the master bend from here
            for (int i = 0; i < voices.size(); ++i)
                if ((leaving >> i) & 1u)
                    voiceAt (i)->mpeLeaveZone();
            mpe.zones = after;
        }
        mpeRetargetAll();   // the zone's ranges went back to their defaults
        alignPedals (false);
    }

    // A bend input changed: each sounding MPE voice recomputes its total and
    // ramps to it if it differs (frozen and out-of-zone terms stay as kept).
    void mpeRetargetAll() noexcept
    {
        for (int i = 0; i < voices.size(); ++i)
            if (auto* v = voiceAt (i); v->isVoiceActive() && v->getMpeChannel() != 0)
                v->mpeRetarget();
    }

    // Pedal state each channel should have: inside a zone the zone master's
    // last CC64 / CC66, outside the channel's own.
    bool wantSustain (int channel) const noexcept
    {
        const auto where = mpe.locate (channel);
        const int src = where.zone >= 0 ? rdh::synth::MpeState::masterChannelOf (where.zone) : channel;
        return mpe.channels[(size_t) src - 1].lastSustain;
    }

    bool wantSostenuto (int channel) const noexcept
    {
        const auto where = mpe.locate (channel);
        const int src = where.zone >= 0 ? rdh::synth::MpeState::masterChannelOf (where.zone) : channel;
        return mpe.channels[(size_t) src - 1].lastSostenuto;
    }

    // Sends the base only the differences from what it was last sent (a
    // repeated "up" would stop releasing voices again). A sostenuto press is
    // sent only for a real CC66 event, not when a channel joins a zone, so a
    // note started outside the zone is not caught.
    void alignPedals (bool allowSostenutoPress) noexcept
    {
        for (int ch = 1; ch <= kChannels; ++ch)
        {
            const auto i = (size_t) ch - 1;
            if (const bool want = wantSustain (ch); want != sentSustain[i])
            {
                juce::Synthesiser::handleSustainPedal (ch, want);
                sentSustain[i] = want;
            }
            if (const bool want = wantSostenuto (ch); want != sentSostenuto[i] && (! want || allowSostenutoPress))
            {
                juce::Synthesiser::handleSostenutoPedal (ch, want);
                sentSostenuto[i] = want;
            }
        }
    }

    // juce::Synthesiser::allNotesOff clears every channel's sustain state
    // (juce_Synthesiser.cpp:400); sostenuto lives in the voices and is kept.
    void restorePedalsAfterAllOff() noexcept
    {
        sentSustain.fill (false);
        alignPedals (false);
    }

    int voiceLimit = kMaxVoices;
    rdh::synth::FilterTails filterTails;
    rdh::synth::FilterTails looseTails;   // what still rang at a preset load: drawn past the volume

    bool                     mpeOn    = false;
    int                      mpeRange = rdh::synth::MpeZone::kDefaultPerNoteRange;
    rdh::synth::MpeState     mpe;
    rdh::synth::MpeStart     mpeStart;
    std::array<bool, kChannels> sentSustain {};
    std::array<bool, kChannels> sentSostenuto {};
};
