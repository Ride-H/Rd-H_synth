#pragma once
#include "TwoPoleGlide.h"
#include <array>
#include <cstddef>
#include <cstdint>

namespace rdh::synth
{
// How fast an FM or noise setting that changes while a note sounds moves to its
// new value: TwoPoleGlide's tau, the Master Volume's. A sound that is switched
// off leaves about 62 dB less than its peak in the 1-8 kHz band (a low note;
// 52 dB an octave above A2: the same as the volume's own).
inline constexpr double kSettingGlideSeconds = 0.0025;

// The settings of a sound source (up to 32) that take effect at once while
// nothing sounds and by a glide of their own while a note does. The owner keeps
// the values in use and passes how to read and set one. want() takes a setting;
// apply(), once per block after the setters and at a note start, lets what
// changed take effect; step() moves by one sample.
template <int N>
class GlidedValues
{
public:
    static_assert (N <= 32, "one bit per value");

    template <typename Get>
    explicit GlidedValues (Get&& get)
    {
        for (int k = 0; k < N; ++k)
            wanted[(size_t) k] = get (k);
    }

    void setTiming (double tauSeconds, double updatesPerSecond, double endEps) noexcept
    {
        for (auto& g : glides)
        {
            g.setTiming (tauSeconds, updatesPerSecond, endEps);
            g.active = false;   // not at its value yet: the next apply() sees to it
        }
    }

    void want (int k, float value) noexcept
    {
        auto& w = wanted[(size_t) k];
        if (value < w || value > w)
        {
            w = value;
            open |= bit (k);
        }
    }

    bool isMoving() const noexcept { return open != 0; }   // after apply()

    template <typename Get, typename Set>
    void apply (bool glide, Get&& get, Set&& set) noexcept
    {
        forEachOpen ([&] (int k)
        {
            auto& g = glides[(size_t) k];
            const float now = get (k), to = wanted[(size_t) k];
            if (glide && (g.active || to < now || to > now))
                return g.moveTo ((double) now, (double) to);
            g.active = false;
            set (k, to);
            open &= ~bit (k);
        });
    }

    template <typename Set>
    void step (Set&& set) noexcept
    {
        forEachOpen ([&] (int k)
        {
            auto& g = glides[(size_t) k];
            set (k, (float) g.step());
            if (! g.active)
                open &= ~bit (k);
        });
    }

private:
    static constexpr std::uint32_t bit (int k) noexcept { return (std::uint32_t) 1 << k; }

    template <typename F>
    void forEachOpen (F&& f) noexcept
    {
        std::uint32_t left = open;
        for (int k = 0; left != 0; ++k, left >>= 1)
            if ((left & 1u) != 0)
                f (k);
    }

    std::uint32_t open = 0;   // one bit per value that is not yet what is wanted
    std::array<float, (size_t) N> wanted {};
    std::array<TwoPoleGlide, (size_t) N> glides;
};
} // namespace rdh::synth
