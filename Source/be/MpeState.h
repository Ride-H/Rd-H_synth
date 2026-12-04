/*
  ==============================================================================
    MpeState.h
    MPE (MIDI Polyphonic Expression) channel and zone state for the
    synthesiser. Plain C++17 (no JUCE) so it can be unit-tested on its own.

      MpeZone      lower (master ch 1) or upper (master ch 16): member
                   count, pitch-bend ranges, the master's bend, CC74 and
                   pedals.
      MpeChannel   per MIDI channel: the RPN selection, the last bend /
                   pressure / CC74 received (kept while no note sounds), the
                   last CC64 / CC66 received, and a generation number that
                   advances with each note started on the channel.
      MpeState     the two zones, the 16 channels, and the decoding of RPN 0
                   (pitch-bend range) and RPN 6 (zone layout, "MCM").

    RPN decoding: a parameter is selected with CC101/100 (RPN) or CC99/98
    (NRPN); only the data-entry MSB (CC6) of RPN 0 or RPN 6 is acted on.
    NRPNs, the null RPN (127/127), CC38 and CC96/97 are ignored, and values
    are 7-bit: a pitch-bend range is whole semitones, clamped to 0-96.
    Fixed-size state only: nothing here allocates.
  ==============================================================================
*/

#pragma once
#include <algorithm>
#include <array>
#include <cstdint>

namespace rdh::synth {

//==============================================================================
struct MpeZone
{
    static constexpr int kDefaultPerNoteRange = 48;
    static constexpr int kDefaultMasterRange  = 2;

    int  members         = 0;                     // member channels; 0 = zone off
    int  masterRange     = kDefaultMasterRange;   // semitones
    bool perNoteOverride = false;                 // a member RPN 0 set the per-note range
    int  perNoteRange    = kDefaultPerNoteRange;  // used while perNoteOverride
    int  masterBend      = 8192;                  // 14-bit, 8192 = centre
    int  masterCC74      = 64;
};

enum class MpeRole { Outside, Master, Member };

struct MpeChannel
{
    static constexpr std::uint8_t kNone = 0xff;

    std::uint8_t  paramMsb      = kNone;   // selected (N)RPN number, MSB / LSB
    std::uint8_t  paramLsb      = kNone;
    bool          paramIsNrpn   = false;
    int           bend          = 8192;    // last values received on the channel
    int           pressure      = 0;
    int           cc74          = 64;
    bool          lastSustain   = false;   // last CC64 / CC66 received here, any role
    bool          lastSostenuto = false;
    std::uint32_t generation    = 0;       // advances with each note started (wraps; compare for equality)

    void resetValues() noexcept { bend = 8192; pressure = 0; cc74 = 64; }
};

// What the synthesiser hands to the voice it is starting (written in noteOn,
// read in the voice's startNote: JUCE does not tell the voice its channel).
struct MpeStart
{
    bool          mpe        = false;   // false: MPE was off when the note started
    int           channel    = 0;
    int           zone       = -1;
    MpeRole       role       = MpeRole::Outside;
    std::uint32_t generation = 0;
    int           bend       = 8192;    // the channel's last values (members only)
    int           pressure   = 0;
    int           cc74       = 64;
};

// 7-bit CC74 to Note Slide (bipolar, 64 = 0).
inline float mpeSlideFromCC (int cc) noexcept
{
    return std::clamp ((float) (cc - 64) / 63.0f, -1.0f, 1.0f);
}

//==============================================================================
class MpeState
{
public:
    static constexpr int kChannels = 16;
    static constexpr int kLower = 0, kUpper = 1;

    struct Location { int zone = -1; MpeRole role = MpeRole::Outside; };

    enum class Rpn { None, BendRange, ZoneLayout };

    MpeState() noexcept { reset(); }

    // Defaults: lower zone with 15 member channels, no upper zone, values at
    // their defaults, no RPN selected, pedals up. Generations are kept, so a
    // voice from before the reset never matches a channel's generation.
    void reset() noexcept
    {
        zones[kLower] = MpeZone{};
        zones[kUpper] = MpeZone{};
        zones[kLower].members = 15;
        mcmReceived = false;
        for (auto& c : channels)
        {
            const auto g = c.generation;
            c = MpeChannel{};
            c.generation = g;
        }
    }

    Location locate (int channel) const noexcept
    {
        if (channel < 1 || channel > kChannels)
            return {};
        const auto& lo = zones[kLower];
        const auto& up = zones[kUpper];
        if (lo.members > 0)
        {
            if (channel == 1)                   return { kLower, MpeRole::Master };
            if (channel <= 1 + lo.members)      return { kLower, MpeRole::Member };
        }
        if (up.members > 0)
        {
            if (channel == 16)                  return { kUpper, MpeRole::Master };
            if (channel >= 16 - up.members)     return { kUpper, MpeRole::Member };
        }
        return {};
    }

    static int masterChannelOf (int zone) noexcept { return zone == kLower ? 1 : 16; }

    // Per-note pitch-bend range of a zone (semitones): the member RPN 0
    // override if one was received, else the mpe_bend_range parameter.
    int perNoteRange (int zone) const noexcept
    {
        const auto& z = zones[(size_t) zone];
        return z.perNoteOverride ? z.perNoteRange : parameterRange;
    }

    // 14-bit pitch bend to -1..+1 (as juce::MPEValue::asSignedFloat).
    static double bendToUnit (int bend14) noexcept
    {
        return bend14 < 8192 ? (bend14 - 8192) / 8192.0 : (bend14 - 8192) / 8191.0;
    }

    int parameterRange = MpeZone::kDefaultPerNoteRange;   // mpe_bend_range (set by the synthesiser)

    // Feeds the RPN-related controllers (101, 100, 99, 98, 6, 38, 96, 97).
    // Returns what changed; any other controller number returns None.
    Rpn controller (int channel, int cc, int value) noexcept
    {
        if (channel < 1 || channel > kChannels)
            return Rpn::None;
        auto& c = channels[(size_t) channel - 1];
        const auto v = (std::uint8_t) std::clamp (value, 0, 127);
        switch (cc)
        {
            case 101: c.paramMsb = v; c.paramIsNrpn = false; return Rpn::None;
            case 100: c.paramLsb = v; c.paramIsNrpn = false; return Rpn::None;
            case 99:  c.paramMsb = v; c.paramIsNrpn = true;  return Rpn::None;
            case 98:  c.paramLsb = v; c.paramIsNrpn = true;  return Rpn::None;
            case 6:   break;
            default:  return Rpn::None;   // 38, 96, 97 and anything else
        }

        if (c.paramIsNrpn || c.paramMsb == MpeChannel::kNone || c.paramLsb == MpeChannel::kNone
            || (c.paramMsb == 127 && c.paramLsb == 127))
            return Rpn::None;

        const int number = (c.paramMsb << 7) | c.paramLsb;
        if (number == 0)
            return setBendRange (channel, v) ? Rpn::BendRange : Rpn::None;
        if (number == 6)
            return setZoneLayout (channel, v) ? Rpn::ZoneLayout : Rpn::None;
        return Rpn::None;
    }

    std::array<MpeZone, 2>             zones {};
    std::array<MpeChannel, kChannels>  channels {};
    bool                               mcmReceived = false;   // an MCM set a zone since the last reset

private:
    bool setBendRange (int channel, int semitones) noexcept
    {
        const int range = std::clamp (semitones, 0, 96);
        const auto where = locate (channel);
        if (where.zone < 0)
            return false;
        auto& z = zones[(size_t) where.zone];
        if (where.role == MpeRole::Master)
        {
            z.masterRange = range;
        }
        else
        {
            z.perNoteOverride = true;
            z.perNoteRange    = range;
        }
        return true;
    }

    // MCM: only on channel 1 (lower) or 16 (upper), 0-15 member channels.
    // The zone just set wins an overlap; the other one shrinks (not below 0).
    // Setting a zone returns its ranges to the defaults.
    bool setZoneLayout (int channel, int members) noexcept
    {
        if (members > 15 || (channel != 1 && channel != 16))
            return false;
        const int zone  = channel == 1 ? kLower : kUpper;
        const int other = 1 - zone;
        auto& z = zones[(size_t) zone];
        mcmReceived       = true;
        z.members         = members;
        z.perNoteOverride = false;
        z.masterRange     = MpeZone::kDefaultMasterRange;
        auto& o = zones[(size_t) other];
        if (members > 0 && o.members > 0 && members + o.members > 14)
            o.members = std::max (0, 14 - members);
        return true;
    }
};

} // namespace rdh::synth
