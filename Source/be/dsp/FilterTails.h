/*
  ==============================================================================
    FilterTails.h
    The ringing that notes leave in their filters when they end, or when new
    notes take their voices over.
  ==============================================================================
*/

#pragma once
#include <JuceHeader.h>
#include <array>
#include <cmath>

namespace rdh::synth
{
// A note ends when its envelopes do, but at a low cutoff its filter still rings
// then: stopping there is a click. And the state of a filter means something
// only with the coefficients that made it, and is heard with the gain after it:
// a new note that takes a voice over does not go on with it when its own
// coefficients or its gain are others, or while a filter is moving. Both times
// what the old note left rings out here, without input, with the coefficients
// and the gain it had, and the voice's filter is empty.
//
// Without input a two-pole filter gives y[n] = -a1 y[n-1] - a2 y[n-2]: a tail
// is the two coefficients and the next two outputs, in double (at low cutoffs
// the difference of the two carries the phase). Its length is fixed when it is
// added: until it is below -140 dBFS. A fixed number of tails, no allocation,
// no lock; audio thread, or while nothing is drawn.
class FilterTails
{
public:
    static constexpr int kMaxTails = 64;

    // y0, y1: the filter's next two outputs without input, with the voice's gain.
    void add (double a1, double a2, double y0, double y1) noexcept
    {
        for (int i = 0; i < count; ++i)
        {
            auto& t = tails[(size_t) i];
            if (juce::exactlyEqual (t.a1, a1) && juce::exactlyEqual (t.a2, a2))   // the same filter: they ring as one
            {
                t.y0 += y0;
                t.y1 += y1;
                measure (t);
                return;
            }
        }
        Tail n;
        n.a1 = a1;
        n.a2 = a2;
        n.y0 = y0;
        n.y1 = y1;
        measure (n);
        if (n.left == 0)
            return;
        if (count < kMaxTails)
        {
            tails[(size_t) count++] = n;
            return;
        }
        // No room: the quietest of all, the new one included, is given up.
        int quietest = -1;
        double r = 0.0, least = reach (n, r);
        for (int i = 0; i < count; ++i)
            if (const double a = reach (tails[(size_t) i], r); a < least)
            {
                least = a;
                quietest = i;
            }
        if (quietest >= 0)
            tails[(size_t) quietest] = n;
    }

    void clear() noexcept       { count = 0; }

    // Hands the tails over to `other`, `gain` times as loud. They go on ringing there.
    void moveTo (FilterTails& other, double gain) noexcept
    {
        for (int i = 0; i < count; ++i)
            other.add (tails[(size_t) i].a1, tails[(size_t) i].a2, tails[(size_t) i].y0 * gain, tails[(size_t) i].y1 * gain);
        count = 0;
    }
    bool empty() const noexcept { return count == 0; }

    // Adds the tails' next num samples to every channel.
    void render (juce::AudioBuffer<float>& buffer, int start, int num) noexcept
    {
        for (int i = count; --i >= 0;)   // from the last, which takes the place of one that has ended
        {
            auto& t = tails[(size_t) i];
            const int n = juce::jmin (num, t.left);
            double y0 = t.y0, y1 = t.y1;
            for (int k = 0; k < n; ++k)
            {
                for (int ch = 0; ch < buffer.getNumChannels(); ++ch)
                    buffer.addSample (ch, start + k, (float) y0);
                const double y2 = -t.a1 * y1 - t.a2 * y0;
                y0 = y1;
                y1 = y2;
            }
            t.y0 = y0;
            t.y1 = y1;
            t.left -= n;
            if (t.left == 0)
                t = tails[(size_t) --count];
        }
    }

private:
    struct Tail
    {
        double a1 = 0.0, a2 = 0.0, y0 = 0.0, y1 = 0.0;
        int    left = 0;   // samples still to draw
    };

    // The most a tail can still reach. With m = -a1 / 2 and s the distance of
    // the poles from it, y[n] is y0 and (y1 - m y0) / s times two sequences
    // that stay within r^n; r is the larger pole's radius. With the poles close
    // together (Q 0.5) the second product is (y1 - m y0) n r^(n - 1) at most:
    // never more than 1 / (1 - r) times, and through the first k time constants
    // (1 / (1 - r) samples each) not more than k / (1 - r) times r^n.
    static double reach (const Tail& t, double& r, double k = 1.0) noexcept
    {
        const double m = -0.5 * t.a1, d = t.a2 - m * m;
        r = d >= 0.0 ? std::sqrt (t.a2) : std::abs (m) + std::sqrt (-d);
        return std::abs (t.y0) + std::abs (t.y1 - m * t.y0) / juce::jmax (std::sqrt (std::abs (d)), (1.0 - r) / k);
    }

    // The samples until the tail is below -140 dBFS, 34 time constants at the
    // most; 0 when it is already, or when the coefficients do not decay or the
    // values are not finite.
    static void measure (Tail& t) noexcept
    {
        constexpr double silence = 1.0e-7;
        double r = 1.0;
        const double a = reach (t, r), slow = reach (t, r, 34.0);
        t.left = r < 1.0 && a > silence && a < 1.0e6 ? 1 + (int) juce::jmin (1.0e6, std::log (slow / silence) / (1.0 - r)) : 0;
    }

    std::array<Tail, (size_t) kMaxTails> tails {};
    int count = 0;
};
} // namespace rdh::synth
