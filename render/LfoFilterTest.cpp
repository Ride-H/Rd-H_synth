// Unit test for rdh::synth::LfoSvf (the low-pass of the LFO path) and
// rdh::synth::FilterTails (what notes taken over, or just ended, leave ringing).
// Built as the CMake target RdhLfoFilterTest; exits 1 on any failure. Random
// inputs use fixed seeds, so every run gives the same result.
//
// 1. With fixed values the float filter follows a double-precision filter of
//    the same form, and above 1 kHz also juce::IIRFilter with makeLowPass.
// 2. Entering: from a direct form I's history the filter continues it.
// 3. Leaving: the biquad made from g and k is makeLowPass's, and a direct form
//    I with the filter's history continues the filter.
// 4. Abrupt jumps of the cutoff at a high resonance (a square LFO of 16 / 50 Hz
//    over +-4 octaves, fast sweeps near 20 Hz) stay bounded.
// 5. Without input the state never grows, whatever the sequence of values: in
//    the voice's pattern (a value every 16 samples, the average of two
//    neighbours' g and k at the 8th sample in between) and in random order.
// 6. What the filter still gives without input: its next two outputs, and with
//    the biquad's coefficients all the others.
// 7. Tails: each one is that ringing until it is below -140 dBFS, in blocks of
//    any length; the same filter's ring as one; without room the quietest is
//    given up; what does not decay or is not finite is not taken.
// 8. Before the cutoff falls from near half the sample rate: the state becomes
//    what the lower g gives for the same outputs and inputs, still never grows
//    without input, and white noise no longer leaves a ringing many times
//    larger than itself.
#include <JuceHeader.h>
#include "FilterTails.h"
#include "LfoFilter.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <random>
#include <vector>

using rdh::synth::FilterTails;
using rdh::synth::LfoSvf;

static int checks = 0, failures = 0;
#define CHECK(cond, ...) do { ++checks; if (! (cond)) { ++failures; std::printf ("FAIL %s:%d: ", __FILE__, __LINE__); std::printf (__VA_ARGS__); std::printf ("\n"); } } while (0)

namespace
{
const double pi = juce::MathConstants<double>::pi;

struct SvfD   // the same form in double precision
{
    double ic1 = 0.0, ic2 = 0.0;
    double process (double g, double k, double x)
    {
        const double a1 = 1.0 / (1.0 + g * (g + k)), a2 = g * a1, a3 = g * a2;
        const double v3 = x - ic2, v1 = a1 * ic1 + a2 * v3, v2 = ic2 + a2 * ic1 + a3 * v3;
        ic1 = 2.0 * v1 - ic1;
        ic2 = 2.0 * v2 - ic2;
        return v2;
    }
};

struct Ring   // a filter without input: y[n] = -a1 y[n-1] - a2 y[n-2]
{
    double a1 = 0.0, a2 = 0.0, y0 = 0.0, y1 = 0.0;
    double next()
    {
        const double y = y0, y2 = -a1 * y1 - a2 * y0;
        y0 = y1;
        y1 = y2;
        return y;
    }
};

// The tails' output over n samples, drawn in blocks of random length on two channels.
template <typename Uni>
std::vector<float> draw (FilterTails& tails, int n, Uni&& uni, bool& sameOnBoth)
{
    juce::AudioBuffer<float> buffer (2, n);
    buffer.clear();
    for (int at = 0; at < n;)
    {
        const int num = juce::jmin (n - at, 1 + (int) uni (0.0, 700.0));
        tails.render (buffer, at, num);
        at += num;
    }
    sameOnBoth = std::equal (buffer.getReadPointer (0), buffer.getReadPointer (0) + n, buffer.getReadPointer (1));
    return { buffer.getReadPointer (0), buffer.getReadPointer (0) + n };
}

void makeLowPassD (double sr, double f, double q, double c[5])   // JUCE's formula, in double
{
    const double n = 1.0 / std::tan (pi * f / sr), n2 = n * n, c1 = 1.0 / (1.0 + n / q + n2);
    c[0] = c1; c[1] = 2.0 * c1; c[2] = c1; c[3] = 2.0 * c1 * (1.0 - n2); c[4] = c1 * (1.0 - n / q + n2);
}
}

int main()
{
    std::mt19937 rng (20261211);
    auto uni = [&] (double a, double b) { return std::uniform_real_distribution<double> (a, b) (rng); };
    const double rates[] = { 44100.0, 96000.0, 192000.0 };

    // ---- 1. fixed values ----------------------------------------------------
    {
        double worstD = 0.0, worstJ = 0.0;
        for (const double sr : rates)
            for (int t = 0; t < 60; ++t)
            {
                const double f = std::exp (uni (std::log (20.0), std::log (0.49 * sr))), q = std::exp (uni (std::log (0.1), std::log (10.0)));
                const auto c = LfoSvf::fromFQ (f, q, sr);
                LfoSvf s; SvfD d;
                juce::IIRFilter j; j.setCoefficients (juce::IIRCoefficients::makeLowPass (sr, f, q));
                double peak = 0.0, errD = 0.0, errJ = 0.0;
                for (int i = 0; i < 4096; ++i)
                {
                    const float x = (float) uni (-1.0, 1.0);
                    const double ref = d.process (c.g, c.k, x);
                    const float y = s.process (c, x);
                    const float yj = j.processSingleSampleRaw (x);
                    peak = std::max (peak, std::abs (ref));
                    errD = std::max (errD, std::abs (y - ref));
                    errJ = std::max (errJ, (double) std::abs (y - yj));
                }
                worstD = std::max (worstD, errD / peak);
                if (f >= 1000.0)
                    worstJ = std::max (worstJ, errJ / peak);
            }
        CHECK (worstD <= 5.0e-4, "fixed values: float vs double %.3g (limit 5e-4)", worstD);
        CHECK (worstJ <= 1.0e-3, "fixed values above 1 kHz: vs juce::IIRFilter %.3g (limit 1e-3)", worstJ);
        std::printf ("1. fixed values: %.3g of the peak (double), %.3g (JUCE, >= 1 kHz)\n", worstD, worstJ);
    }

    // ---- 2. entering from a direct form I's history --------------------------
    // ---- 3. leaving to a direct form I ----------------------------------------
    {
        double worstIn = 0.0, worstOut = 0.0, worstCoef = 0.0;
        for (const double sr : rates)
            for (int t = 0; t < 60; ++t)
            {
                const double f = std::exp (uni (std::log (20.0), std::log (0.49 * sr))), q = std::exp (uni (std::log (0.1), std::log (10.0)));
                const auto c = LfoSvf::fromFQ (f, q, sr);
                double b[5], m[5];
                LfoSvf::biquad (c, b);
                makeLowPassD (sr, f, q, m);
                for (int i = 0; i < 5; ++i)
                    worstCoef = std::max (worstCoef, std::abs (b[i] - m[i]) / std::max (std::abs (m[i]), 1.0));
                std::vector<double> x (310);
                for (auto& v : x) v = (double) (float) uni (-1.0, 1.0);
                // 2: a double direct form I, its history rounded to float, then the float filter
                double x1 = 0, x2 = 0, y1 = 0, y2 = 0, peak = 0.0;
                for (int i = 0; i < 300; ++i)
                {
                    const double y = m[0] * x[(size_t) i] + m[1] * x1 + m[2] * x2 - m[3] * y1 - m[4] * y2;
                    x2 = x1; x1 = x[(size_t) i]; y2 = y1; y1 = y; peak = std::max (peak, std::abs (y));
                }
                LfoSvf s;
                s.setFromHistory (c, (float) x1, (float) x2, (float) y1, (float) y2);
                for (int i = 300; i < 302; ++i)
                {
                    const double y = m[0] * x[(size_t) i] + m[1] * x1 + m[2] * x2 - m[3] * y1 - m[4] * y2;
                    x2 = x1; x1 = x[(size_t) i]; y2 = y1; y1 = y;
                    worstIn = std::max (worstIn, std::abs (s.process (c, (float) x[(size_t) i]) - y) / std::max (peak, 1.0e-9));
                }
                // 3: the float filter (its history kept), then a double direct form I from that history
                LfoSvf r; SvfD d;
                double hx1 = 0, hx2 = 0, hy1 = 0, hy2 = 0, pk = 0.0;
                for (int i = 0; i < 300; ++i)
                {
                    const float y = r.process (c, (float) x[(size_t) i]);
                    hx2 = hx1; hx1 = x[(size_t) i]; hy2 = hy1; hy1 = y; pk = std::max (pk, (double) std::abs (y));
                }
                d.ic1 = r.ic1; d.ic2 = r.ic2;
                for (int i = 300; i < 302; ++i)
                {
                    const double y = m[0] * x[(size_t) i] + m[1] * hx1 + m[2] * hx2 - m[3] * hy1 - m[4] * hy2;
                    hx2 = hx1; hx1 = x[(size_t) i]; hy2 = hy1; hy1 = y;
                    worstOut = std::max (worstOut, std::abs (d.process (c.g, c.k, x[(size_t) i]) - y) / std::max (pk, 1.0e-9));
                }
            }
        CHECK (worstCoef <= 1.0e-12, "biquad from g, k vs makeLowPass: %.3g (limit 1e-12 x max (|c|, 1))", worstCoef);
        CHECK (worstIn <= 1.0e-5, "entering: %.3g of the peak (limit 1e-5)", worstIn);
        CHECK (worstOut <= 1.0e-5, "leaving: %.3g of the peak (limit 1e-5)", worstOut);
        std::printf ("2. entering %.3g, 3. leaving %.3g, biquad %.3g\n", worstIn, worstOut, worstCoef);
    }

    // ---- 4. abrupt jumps at a high resonance ------------------------------------
    {
        struct Case { const char* name; double f0, q, rate; int wave; };   // wave: 0 sine, 1 triangle, 3 square
        const Case cases[] = { { "square 16 Hz, cutoff 2000, Q 10", 2000.0, 10.0, 16.0, 3 }, { "square 50 Hz, cutoff 2000, Q 5", 2000.0, 5.0, 50.0, 3 },
                               { "sine 50 Hz, cutoff 20, Q 10", 20.0, 10.0, 50.0, 0 }, { "triangle 50 Hz, cutoff 20, Q 5", 20.0, 5.0, 50.0, 1 },
                               { "square 50 Hz, cutoff 100, Q 10", 100.0, 10.0, 50.0, 3 } };
        const double sr = 44100.0;
        for (const auto& cs : cases)
        {
            LfoSvf s; LfoSvf::Coeffs c {};
            bool finite = true; double peak = 0.0;
            for (int i = 0; i < (int) (2.0 * sr); ++i)
            {
                if (i % 16 == 0)
                {
                    const double ph = std::fmod (cs.rate * i / sr, 1.0);
                    const double v = cs.wave == 3 ? (ph < 0.5 ? 1.0 : -1.0) : cs.wave == 0 ? std::sin (2.0 * pi * ph) : (ph < 0.5 ? 4.0 * ph - 1.0 : 3.0 - 4.0 * ph);
                    c = LfoSvf::fromFQ (juce::jlimit (20.0, 0.49 * sr, cs.f0 * std::exp2 (4.0 * v)), cs.q, sr);
                }
                const float x = (float) (0.3 * (2.0 * std::fmod (110.0 * i / sr, 1.0) - 1.0));
                const float y = s.process (c, x);
                finite = finite && std::isfinite (y);
                peak = std::max (peak, (double) std::abs (y));
            }
            const double db = 20.0 * std::log10 (peak + 1.0e-15);
            CHECK (finite && db <= 12.0, "%s: finite %d, peak %.1f dBFS (limit +12)", cs.name, (int) finite, db);
        }
        std::printf ("4. abrupt jumps: %d cases\n", (int) (sizeof (cases) / sizeof (cases[0])));
    }

    // ---- 5. without input the state never grows ----------------------------------
    {
        const double gLo = std::tan (pi * 20.0 / 192000.0), gHi = std::tan (pi * 0.49);
        auto randomGK = [&] { return LfoSvf::fromGK (std::exp (uni (std::log (gLo), std::log (gHi))), std::exp (uni (std::log (0.1), std::log (10.0)))); };
        double worst = 0.0;
        for (int t = 0; t < 120; ++t)
        {
            LfoSvf s;
            s.ic1 = (float) uni (-1.0, 1.0); s.ic2 = (float) uni (-1.0, 1.0);
            const double n0 = std::hypot ((double) s.ic1, (double) s.ic2);
            const bool voicePattern = (t % 2) == 0;
            auto cur = randomGK(), next = randomGK();
            for (int i = 0; i < 10000; ++i)
            {
                if (voicePattern && i % 16 == 0 && i > 0)
                {
                    cur = next;
                    next = randomGK();
                }
                const auto c = ! voicePattern ? randomGK()
                             : (i % 16) < 8   ? cur
                                              : LfoSvf::fromGK (0.5 * (cur.g + next.g), 0.5 * (cur.k + next.k));
                s.process (c, 0.0f);
                worst = std::max (worst, std::hypot ((double) s.ic1, (double) s.ic2) / n0);
            }
        }
        CHECK (worst <= 1.0 + 1.0e-6, "zero input: the state grew to %.9g of its start (limit 1 + 1e-6)", worst);
        std::printf ("5. zero input: largest state norm %.9g of the start\n", worst);
    }

    auto anyFilter = [&] (double sr) { return LfoSvf::fromFQ (std::exp (uni (std::log (20.0), std::log (0.49 * sr))), std::exp (uni (std::log (0.1), std::log (10.0))), sr); };

    // ---- 6. what the filter still gives without input ------------------------------
    {
        double worst = 0.0, worstLater = 0.0;
        for (const double sr : rates)
            for (int t = 0; t < 200; ++t)
            {
                const auto c = anyFilter (sr);
                LfoSvf s;
                for (int i = 0; i < 300; ++i)
                    s.process (c, (float) uni (-1.0, 1.0));
                SvfD d;
                d.ic1 = s.ic1;
                d.ic2 = s.ic2;
                double b[5];
                LfoSvf::biquad (c, b);
                Ring r { b[3], b[4] };
                s.ringing (c, r.y0, r.y1);
                const double size = std::hypot (d.ic1, d.ic2);
                for (int i = 0; i < 4000; ++i)
                {
                    const double err = std::abs (r.next() - d.process (c.g, c.k, 0.0)) / size;
                    (i < 2 ? worst : worstLater) = std::max (i < 2 ? worst : worstLater, err);
                }
            }
        CHECK (worst <= 1.0e-12 && worstLater <= 1.0e-6, "ringing: %.3g of the state off in the first two samples (limit 1e-12), %.3g later (limit 1e-6)", worst, worstLater);
        std::printf ("6. ringing: %.3g of the state off in the first two samples, %.3g later\n", worst, worstLater);
    }

    // ---- 7. tails -------------------------------------------------------------------
    {
        const auto ring = [&] (double f, double q, double y0, double y1)
        {
            double b[5];
            LfoSvf::biquad (LfoSvf::fromFQ (f, q, 48000.0), b);
            return Ring { b[3], b[4], y0, y1 };
        };
        const auto add = [] (FilterTails& t, const Ring& r) { t.add (r.a1, r.a2, r.y0, r.y1); };
        // The largest difference from the sum of the rings.
        const auto off = [&] (FilterTails& t, std::vector<Ring> rings, int n)
        {
            bool same = false;
            const auto y = draw (t, n, uni, same);
            CHECK (same, "tails: the two channels differ");
            double worst = 0.0;
            for (int i = 0; i < n; ++i)
            {
                double sum = 0.0;
                for (auto& r : rings) sum += r.next();
                worst = std::max (worst, std::abs (y[(size_t) i] - sum));
            }
            return worst;
        };

        // One tail: the filter's ringing to its end, then nothing.
        double worst = 0.0;
        for (const double sr : rates)
            for (int t = 0; t < 60; ++t)
            {
                const auto c = anyFilter (sr);
                LfoSvf s;
                for (int i = 0; i < 300; ++i)
                    s.process (c, (float) uni (-1.0, 1.0));
                double b[5];
                LfoSvf::biquad (c, b);
                Ring r { b[3], b[4] };
                s.ringing (c, r.y0, r.y1);
                FilterTails tails;
                add (tails, r);
                worst = std::max (worst, off (tails, { r }, (int) (3.0 * sr)));
            }
        // The longest: 20 Hz and Q 10 take 2.6 s, at any sample rate.
        for (const double sr : rates)
        {
            double b[5];
            LfoSvf::biquad (LfoSvf::fromFQ (20.0, 10.0, sr), b);
            const Ring r { b[3], b[4], 0.5, 0.5 };
            FilterTails tails;
            add (tails, r);
            worst = std::max (worst, off (tails, { r }, (int) (3.0 * sr)));
        }
        CHECK (worst <= 1.0e-6, "one tail: %.3g off the filter's ringing (limit 1e-6)", worst);

        // Both poles in one place (Q 0.5): the ringing is the slowest to go down, and is drawn to -140 dBFS too.
        double slow = 0.0;
        for (const double sr : rates)
            for (int t = 0; t < 60; ++t)
            {
                double b[5];
                const double f = std::exp (uni (std::log (20.0), std::log (0.2 * sr))), size = uni (0.1, 0.5);
                LfoSvf::biquad (LfoSvf::fromFQ (f, 0.5, sr), b);
                const Ring r { b[3], b[4], size, size * (-0.5 * b[3] + std::min (0.5, 2.0 * pi * f / sr)) };
                FilterTails tails;
                add (tails, r);
                slow = std::max (slow, off (tails, { r }, (int) (3.0 * sr)));
            }
        CHECK (slow <= 2.0e-7, "one tail, Q 0.5: %.3g off the filter's ringing (limit 2e-7)", slow);
        {
            FilterTails tails;
            add (tails, ring (1000.0, 1.0, 0.5, 0.4));
            bool same = false;
            const auto y = draw (tails, 48000, uni, same);
            const auto last = std::find_if (y.rbegin(), y.rend(), [] (float v) { return ! juce::exactlyEqual (v, 0.0f); });
            CHECK (y.rend() - last < 1000, "one tail: still drawn after %d samples", (int) (y.rend() - last));
            CHECK (tails.empty(), "one tail: it has rung out and still takes a place");
        }

        // The same filter's tails ring as one and take one place: 100 of them and 63 others all fit.
        {
            FilterTails tails;
            std::vector<Ring> all;
            for (int i = 0; i < 163; ++i)
            {
                all.push_back (i < 100 ? ring (300.0, 2.0, uni (-0.1, 0.1), uni (-0.1, 0.1)) : ring (200.0 + 40.0 * i, 1.0, uni (0.05, 0.1), uni (0.05, 0.1)));
                add (tails, all.back());
            }
            const double e = off (tails, all, 20000);
            CHECK (e <= 1.0e-4, "100 tails of one filter and 63 others: %.3g off their sum (limit 1e-4)", e);
        }

        // Filters that share one coefficient only are two.
        {
            FilterTails tails;
            const std::vector<Ring> two { { -1.9, 0.91, 0.5, 0.4 }, { -1.9, 0.95, 0.5, 0.4 } };
            for (const auto& r : two)
                add (tails, r);
            const double e = off (tails, two, 20000);
            CHECK (e <= 1.0e-6, "two tails with one coefficient in common: %.3g off their sum (limit 1e-6)", e);
        }

        // Without room the quietest goes: one of those there, or the new one.
        for (const bool quietIsNew : { false, true })
        {
            FilterTails tails;
            std::vector<Ring> loud;
            const auto quiet = ring (150.0, 1.0, 0.001, 0.001);
            if (! quietIsNew)
                add (tails, quiet);
            for (int i = 0; i < FilterTails::kMaxTails; ++i)
            {
                loud.push_back (ring (400.0 + 50.0 * i, 1.0, uni (0.05, 0.1), uni (0.05, 0.1)));
                add (tails, loud.back());
            }
            if (quietIsNew)
                add (tails, quiet);
            const double e = off (tails, loud, 20000);
            CHECK (e <= 1.0e-4, "no room, the quietest %s: %.3g off the others' sum (limit 1e-4)", quietIsNew ? "the new one" : "an old one", e);
        }

        // Nothing is taken that does not decay, is not finite or is silent; clear() drops all.
        {
            FilterTails tails;
            const double nan = std::numeric_limits<double>::quiet_NaN(), inf = std::numeric_limits<double>::infinity();
            tails.add (0.0, 1.0, 0.5, 0.5);
            tails.add (-2.1, 1.05, 0.5, 0.5);
            tails.add (-1.8, 0.9, nan, 0.5);
            tails.add (-1.8, 0.9, 0.5, inf);
            tails.add (nan, 0.9, 0.5, 0.5);
            tails.add (-1.8, 0.9, 1.0e-9, 1.0e-9);
            const double none = off (tails, {}, 2000);
            CHECK (tails.empty() && juce::exactlyEqual (none, 0.0), "nothing to take, but %.3g is drawn", none);
            add (tails, ring (300.0, 2.0, 0.5, 0.5));
            CHECK (! tails.empty(), "a tail to draw, but there is none");
            tails.clear();
            const double e = off (tails, {}, 2000);
            CHECK (juce::exactlyEqual (e, 0.0), "nothing to draw, but %.3g is drawn", e);
        }
        std::printf ("7. tails: one is at most %.3g off the filter's ringing\n", worst);
    }

    // ---- 8. the cutoff falls from near half the sample rate --------------------------
    {
        const auto anyG = [&] (double lo) { return LfoSvf::fromGK (std::exp (uni (std::log (lo), std::log (std::tan (pi * 0.49)))), std::exp (uni (std::log (0.1), std::log (10.0)))); };
        double off = 0.0;
        for (int t = 0; t < 4000; ++t)
        {
            const auto c = anyG (1.0);
            const double to = std::exp (uni (0.0, std::log (c.g)));
            LfoSvf s;
            for (int i = 0; i < 20; ++i)
                s.process (c, (float) uni (-1.0, 1.0));
            const float x = (float) uni (-1.0, 1.0);
            const double a1 = 1.0 / (1.0 + c.g * (c.g + c.k)), v1 = a1 * s.ic1 + c.g * a1 * (x - s.ic2), v2 = s.ic2 + c.g * v1;   // the integrators' outputs
            const float y = s.process (c, x);
            const double size = std::hypot ((double) s.ic1, (double) s.ic2) + 1.0;
            s.fall (c.g, to, y);
            off = std::max (off, std::max (std::abs (s.ic1 - (v1 + to * (x - c.k * v1 - v2))), std::abs (s.ic2 - (v2 + to * v1))) / size);
        }
        CHECK (off <= 1.0e-5, "fall: %.3g of the state off what the lower g gives (limit 1e-5)", off);

        double norm = 0.0;
        for (int t = 0; t < 120; ++t)
        {
            LfoSvf s;
            s.ic1 = (float) uni (-1.0, 1.0); s.ic2 = (float) uni (-1.0, 1.0);
            const double n0 = std::hypot ((double) s.ic1, (double) s.ic2);
            const double lo = (t % 2) == 0 ? std::tan (pi * 20.0 / 192000.0) : 0.5;   // over the whole range, and mostly above 1
            auto c = anyG (lo);
            for (int i = 0; i < 10000; ++i)
            {
                const float y = s.process (c, 0.0f);
                norm = std::max (norm, std::hypot ((double) s.ic1, (double) s.ic2) / n0);
                if (i % (t % 3 == 0 ? 1 : 8) != 0)
                    continue;
                const auto next = anyG (lo);
                if (c.g > 1.0 && next.g < c.g)
                    s.fall (c.g, std::max (1.0, next.g), y);
                norm = std::max (norm, std::hypot ((double) s.ic1, (double) s.ic2) / n0);
                c = next;
            }
        }
        CHECK (norm <= 1.0 + 1.0e-6, "fall, zero input: the state grew to %.9g of its start (limit 1 + 1e-6)", norm);

        double left[2] = { 0.0, 0.0 }, most = 0.0;   // without and with fall()
        for (const double sr : rates)
            for (int t = 0; t < 100; ++t)
            {
                const auto high = LfoSvf::fromFQ (0.49 * sr, 10.0, sr), low = LfoSvf::fromFQ (500.0, 10.0, sr);
                LfoSvf s;
                float y = 0.0f;
                for (int i = 0; i < 2000; ++i)
                    most = std::max (most, (double) std::abs (y = s.process (high, (float) uni (-1.0, 1.0))));
                for (const bool with : { false, true })
                {
                    LfoSvf r = s;
                    if (with)
                        r.fall (high.g, 1.0, y);
                    for (int i = 0; i < (int) (0.01 * sr); ++i)
                        left[with ? 1 : 0] = std::max (left[with ? 1 : 0], (double) std::abs (r.process (low, 0.0f)));
                }
            }
        CHECK (left[0] >= 5.0 * most && left[1] <= 1.5 * most, "white noise, then 500 Hz: the ringing is %.3g of the noise's peak (limit 1.5; without fall %.3g, at least 5)", left[1] / most, left[0] / most);
        std::printf ("8. falling: %.3g of the state off, largest state norm %.9g of the start, %.3g of white noise's peak left (without fall %.3g)\n", off, norm, left[1] / most, left[0] / most);
    }

    std::printf ("%d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
