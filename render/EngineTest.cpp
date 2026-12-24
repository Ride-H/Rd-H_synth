// Engine test for the CPU auto reduce oversampling cap and the sample-rate
// change fix (FMEngine driven directly, no processor). Built with
// RDH_ENGINE_PROBES, which exposes the operators' envelope values, processed
// sample counts and phases; PluginProcessor.h stops a plugin build that
// defines it. Exit code 0 = all checks passed.
//
//   (i)   a sounding note capped 4 -> 2 (and 4 -> 1, and back to 4): the
//         envelope values equal an uncapped engine's at every base sample,
//         2 (or 1) processed samples per base sample from 5 ms after the cap
//         (4 until then), phase within 1e-9 cycles over 10 s; with and without
//         pitch / ratio modulation; both algorithm sets.
//   (ii)  a note started after the cap equals, in float32, the same note in an
//         engine capped from the start (both sets, modulation, after a set
//         switch, a second note).
//   (iii) a well-conditioned operating point: after the switch + 6 ms the
//         output matches the "ratio 2 from the start" render within tau; the
//         transient stays within the steady ratio-4 / ratio-2 difference.
//         tau = max(3 * control, one float32 ulp at the signal peak), where
//         control is the difference made by nudging every operator phase by
//         1e-12 cycles; tau above 1e-6 fails (operating point not usable).
//         A strong-feedback point is printed only.
//   (iv)  the filter from the oversampled rate: what would fold below 20 kHz is
//         at least 88 dB down, and up to 20 kHz the level is within 0.4 dB of
//         the plain average's; the same place in time (low frequencies).
//   (v)   caps that come and go every 0.5 to 20 ms: the output stays within the
//         steady filter / average difference of an uncapped engine's, and is
//         the uncapped one's again 20 ms after the last cap was lifted.
//   (vi)  switched off while a note sounds and on again with the operators'
//         levels at 0: silence at once (nothing left in the filter).
//   (vii) a note after a reset equals a fresh engine's; over a sounding note
//         its first sample has nothing of the last one.
//   (viii) the way from the filter to the average and back, against the same
//         made from the oversampled samples one by one: a straight line over
//         5 ms, to 5 % of the difference of the two ends; at the ends, 1e-5.
//   (ix)  the end of a note, with and without a cap and with one that comes or
//         goes just then: the engine is idle at most 10 ms after its envelopes,
//         nothing above 2e-4 follows, and the end has no step.
//   (x)   4000 ends at random (levels, algorithm, sample rate, release, block
//         size), with caps that come and go around them: as in (ix), idle at
//         most 10 ms and a block after the envelopes, nothing above 2e-4 follows.
//   (xi)  the head start follows the pitch: at once before the note's first
//         sample, after it in parts over 1.5 ms, also when the pitch moves again
//         before they are through, when the ratio changes on the way, and in
//         the next note (an operator's phase, sample by sample).
//   (xii) a value that is no number in the filter does not keep the engine
//         from becoming idle.
//   (sr)  prepare(44100) -> params -> prepare(48000) -> same params -> note
//         equals a fresh prepare(48000) in float32 (original set, ADSR).
//   (set) a setting that changes while a note sounds moves without a step and
//         lands on its value; at once while nothing sounds, and after a new
//         sample rate during a move (GlidedValues).

#include <JuceHeader.h>
#include "be/dsp/FMEngine.h"
#include <complex>
#include <cstdio>
#include <functional>
#include <vector>

using rdh::synth::FMEngine;
using rdh::synth::OperatorParams;

namespace
{
    int failures = 0, checks = 0;

    void check (bool ok, const juce::String& what)
    {
        ++checks;
        if (! ok)
        {
            ++failures;
            std::printf ("FAIL %s\n", what.toRawUTF8());
        }
    }

    void info (const juce::String& s) { std::printf ("  %s\n", s.toRawUTF8()); }

    juce::String sci (double v)
    {
        char buf[32];
        std::snprintf (buf, sizeof (buf), "%.3e", v);
        return buf;
    }

    struct Setup
    {
        bool  dx7  = false;
        int   algo = 0;
        float fb   = 0.1f;
        float out  = 0.5f;
        std::array<float, 6> level { 0.35f, 0.3f, 0.25f, 0.2f, 0.2f, 0.15f };
        std::array<float, 6> ratio { 1.0f, 2.0f, 3.0f, 1.5f, 4.0f, 2.5f };
        float hz   = 261.6256f;
        float release = 0.2f;
        float end  = 0.0f;       // DX7 set: the envelopes' last level
        juce::String name;
    };

    void configure (FMEngine& e, const Setup& s)
    {
        e.setEnabled (true);
        e.setOutputLevel (s.out);
        e.setAlgorithmSet (s.dx7 ? FMEngine::AlgoSet::Dx7V21 : FMEngine::AlgoSet::LegacyV20);
        e.setAlgorithm (s.algo);
        e.setFeedback (s.fb);
        for (int i = 0; i < FMEngine::MAX_OPERATORS; ++i)
        {
            OperatorParams p;
            p.ratio   = s.ratio[(size_t) i];
            p.level   = s.level[(size_t) i];
            p.attack  = 0.01f;
            p.decay   = 0.3f;
            p.sustain = 0.6f;
            p.release = s.release;
            e.setOperatorParams (i, p);
            if (s.dx7)
            {
                FMEngine::OperatorEgExtras x;
                x.level1 = 1.0f; x.time2 = 0.05f; x.level2 = 0.8f; x.level4 = s.end;
                e.setOperatorEg (i, x);
                e.setOperatorFeedback (i, i == 5 ? 0.2f : 0.0f);
            }
        }
    }

    double wrapDiff (double a, double b)
    {
        double d = std::fmod (a - b, 1.0);
        if (d > 0.5)  d -= 1.0;
        if (d < -0.5) d += 1.0;
        return std::abs (d);
    }

    // Per-block modulation used by the "modulation on" variants.
    void modulate (FMEngine& e, int block)
    {
        const float pf = std::exp2 (0.05f * std::sin (0.37f * (float) block));
        float rf[FMEngine::MAX_OPERATORS];
        for (int i = 0; i < FMEngine::MAX_OPERATORS; ++i)
            rf[i] = std::exp2 (0.1f * std::sin (0.21f * (float) block + (float) i));
        e.setPitchRatioFactors (pf, rf);
    }

    //==========================================================================
    // (i) A capped while B is not: envelope values, processed samples, phase.
    void testSwitch (const Setup& s, bool mod, int cap, bool recover)
    {
        const double sr = 44100.0;
        const int    total = (int) (10.0 * sr), switchAt = (int) (0.25 * sr),
                     backAt = (int) (0.5 * sr), offAt = (int) (8.0 * sr), block = 512;
        FMEngine a, b;
        for (auto* e : { &a, &b }) { e->prepare (sr); configure (*e, s); e->noteOn (0.8f, s.hz); }

        const int nOps = s.dx7 ? 6 : 4;
        double maxPhase = 0.0, maxStep = 0.0;
        bool envSame = true, countsOk = true, ratioOk = true, inRange = true;
        int  lastOld = -1;                       // the last base sample still processed at 4 after the cap
        std::array<std::uint64_t, 6> lastA {}, lastB {};
        for (int n = 0; n < total; ++n)
        {
            if (n % block == 0 && mod) { modulate (a, n / block); modulate (b, n / block); }
            if (n == switchAt) a.setOsRatioCap (cap);
            if (recover && n == backAt) a.setOsRatioCap (4);
            if (n == offAt) { a.noteOff(); b.noteOff(); }
            std::array<double, 6> stepA {}, stepB {};   // of this sample: the last one of the way down ends with the new ones
            for (int i = 0; i < nOps; ++i)
            {
                stepA[(size_t) i] = a.probeOperator (i).getPhaseInc();
                stepB[(size_t) i] = b.probeOperator (i).getPhaseInc();
            }
            a.processSample();
            b.processSample();

            const bool capped = n >= switchAt && ! (recover && n >= backAt);
            const int  want   = capped ? cap : 4;
            if (a.getOsRatio() != want) ratioOk = false;
            for (int i = 0; i < nOps; ++i)
            {
                const auto& oa = a.probeOperator (i);
                const auto& ob = b.probeOperator (i);
                if (! juce::exactlyEqual (oa.probeEnv, ob.probeEnv)) envSame = false;
                const auto calls = (int) (oa.probeCalls - lastA[(size_t) i]);
                if (capped && calls == 4 && (lastOld < 0 || lastOld >= n - 1)) lastOld = n;
                else if (calls != want) countsOk = false;
                if (ob.probeCalls - lastB[(size_t) i] != 4u) countsOk = false;
                lastA[(size_t) i] = oa.probeCalls;
                lastB[(size_t) i] = ob.probeCalls;
                maxPhase = std::max (maxPhase, wrapDiff (oa.getPhase(), ob.getPhase()));
                // The step itself as well: one that is off by 1 / ratio of a cycle adds up to whole
                // cycles in a base sample, which the phases above cannot show.
                maxStep = std::max (maxStep, wrapDiff (stepA[(size_t) i], stepB[(size_t) i] * 4.0 / juce::jmax (1, calls)));
                for (double p : { oa.getPhase(), ob.getPhase() })
                    inRange = inRange && p >= 0.0 && p < 1.0;
            }
        }
        const double held = 1000.0 * (lastOld + 1 - switchAt) / sr;   // ms
        const auto tag = s.name + (mod ? " mod" : "") + " cap" + juce::String (cap) + (recover ? " +back" : "");
        check (held > 4.9 && held < 5.1, "(i) " + tag + ": the old ratio for 5 ms (" + juce::String (held, 3) + ")");
        check (envSame,  "(i) " + tag + ": envelope values equal the uncapped engine at every base sample");
        check (countsOk, "(i) " + tag + ": processed samples per base sample = the ratio in use");
        check (ratioOk,  "(i) " + tag + ": ratio in use");
        check (maxPhase <= 1.0e-9, "(i) " + tag + ": phase within 1e-9 cycles (max " + sci (maxPhase) + ")");
        check (inRange,  "(i) " + tag + ": every phase in [0, 1)");
        check (maxStep <= 1.0e-12, "(i) " + tag + ": every step fits the ratio in use (max " + sci (maxStep) + ")");
        info ("(i) " + tag + ": max phase difference " + sci (maxPhase) + " cycles");
    }

    //==========================================================================
    // (ii) A note started after the cap vs an engine capped from the start.
    std::vector<float> renderNote (FMEngine& e, const Setup& s, bool mod, int samples)
    {
        std::vector<float> y ((size_t) samples);
        for (int n = 0; n < samples; ++n)
        {
            if (n % 512 == 0 && mod) modulate (e, n / 512);
            y[(size_t) n] = e.processSample();
        }
        juce::ignoreUnused (s);
        return y;
    }

    void testNewNote (const Setup& before, const Setup& after, bool mod, const juce::String& tag)
    {
        const double sr = 44100.0;
        const int    len = (int) (0.5 * sr);
        FMEngine c, d;
        c.prepare (sr); configure (c, before);
        c.noteOn (0.8f, 220.0f);
        for (int n = 0; n < (int) (0.1 * sr); ++n) c.processSample();
        c.setOsRatioCap (2);
        for (int n = 0; n < (int) (0.05 * sr); ++n) c.processSample();
        c.noteOff();
        int guard = 0;
        while (c.isActive() && guard++ < (int) (5.0 * sr)) c.processSample();
        configure (c, after);                       // may switch the set (silent: commits at once)
        c.noteOn (0.7f, 329.6276f);
        const auto yc = renderNote (c, after, mod, len);

        d.prepare (sr); d.setOsRatioCap (2); configure (d, after);
        d.noteOn (0.7f, 329.6276f);
        const auto yd = renderNote (d, after, mod, len);

        int firstDiff = -1;
        for (int n = 0; n < len && firstDiff < 0; ++n)
            if (! juce::exactlyEqual (yc[(size_t) n], yd[(size_t) n])) firstDiff = n;
        check (firstDiff < 0, "(ii) " + tag + ": new note equals an engine capped from the start"
                              + (firstDiff >= 0 ? " (first difference at " + juce::String (firstDiff) + ")" : juce::String()));
    }

    //==========================================================================
    // (iii) Transient after the switch.
    std::vector<float> renderFor (const Setup& s, int capFromStart, int switchAt, int switchCap,
                                  double nudge, int len)
    {
        FMEngine e;
        e.prepare (44100.0);
        if (capFromStart < 4) e.setOsRatioCap (capFromStart);
        configure (e, s);
        e.noteOn (0.8f, 261.6256f);
        if (nudge != 0.0)
            for (int i = 0; i < FMEngine::MAX_OPERATORS; ++i)
                e.probeNudgePhase (i, nudge);
        std::vector<float> y ((size_t) len);
        for (int n = 0; n < len; ++n)
        {
            if (n == switchAt) e.setOsRatioCap (switchCap);
            y[(size_t) n] = e.processSample();
        }
        return y;
    }

    double maxAbsDiff (const std::vector<float>& x, const std::vector<float>& y, int from, int to)
    {
        double m = 0.0;
        for (int n = from; n < to; ++n)
            m = std::max (m, std::abs ((double) x[(size_t) n] - (double) y[(size_t) n]));
        return m;
    }

    void testTransient (const Setup& s, bool judged)
    {
        const int len = (int) (0.6 * 44100.0), sw = (int) (0.25 * 44100.0), settle = sw + (int) (0.006 * 44100.0);
        const auto e = renderFor (s, 4, sw, 2, 0.0, len);        // switched 4 -> 2
        const auto f = renderFor (s, 2, -1, 2, 0.0, len);        // ratio 2 from the start
        const auto g = renderFor (s, 4, -1, 4, 0.0, len);        // ratio 4 throughout
        const auto f2 = renderFor (s, 2, -1, 2, 1.0e-12, len);   // control: ratio 2, phases nudged

        double pk = 0.0;
        for (float v : f) pk = std::max (pk, (double) std::abs (v));
        const double control   = maxAbsDiff (f, f2, settle, len);
        const double ulp       = pk * std::ldexp (1.0, -23);
        const double tau       = std::max (3.0 * control, ulp);
        const double after     = maxAbsDiff (e, f, settle, len);
        const double transient = maxAbsDiff (e, f, sw, settle);
        const double steady    = maxAbsDiff (g, f, (int) (0.05 * 44100.0), len);
        info ("(iii) " + s.name + ": peak " + sci (pk) + " control " + sci (control)
              + " tau " + sci (tau) + " after-6ms " + sci (after)
              + " transient " + sci (transient) + " steady(4 vs 2) " + sci (steady));
        if (! judged)
            return;
        check (tau <= 1.0e-6, "(iii) " + s.name + ": tau <= 1e-6 (operating point usable)");
        check (after <= tau, "(iii) " + s.name + ": after switch + 6 ms within tau");
        check (transient <= steady, "(iii) " + s.name + ": transient within the steady ratio-4/ratio-2 difference");
    }

    //==========================================================================
    // (iv) The filter by itself: a sine at the oversampled rate in, its level
    // and phase out (a fit over whole periods, after the start has died away).
    std::complex<double> gainOf (int ratio, double cyclesPerSample)
    {
        rdh::synth::FMDecimator d;
        std::complex<double> sum;
        const int skip = 4000, len = 20000;                  // cyclesPerSample is a multiple of 1 / 20000
        for (int n = 0; n < skip + len; ++n)
        {
            float x[4];
            for (int k = 0; k < ratio; ++k)
                x[k] = (float) std::cos (juce::MathConstants<double>::twoPi * cyclesPerSample * (n + (double) k / ratio));
            const double y = d.process (x, ratio);
            if (n >= skip)
                sum += y * std::polar (1.0, -juce::MathConstants<double>::twoPi * cyclesPerSample * n);
        }
        return sum * (2.0 / len);
    }

    void testDecimator()
    {
        for (int ratio : { 4, 2 })
        {
            double level = 0.0, fold = 0.0, place = 0.0;
            for (int i = 1; i <= 90; ++i)                    // 0.005 to 0.45 cycles per sample: 220 Hz to 19.8 kHz at 44.1 kHz
            {
                const double f = i * 0.005, x = juce::MathConstants<double>::pi * f / ratio;
                const double average = std::sin (ratio * x) / (ratio * std::sin (x));
                const auto   g = gainOf (ratio, f);
                level = std::max (level, std::abs (juce::Decibels::gainToDecibels (std::abs (g) / average, -300.0)));
                for (int m = 1; m < ratio; ++m)              // what folds onto f
                    for (double from : { m - f, m + f })
                        if (from < 0.5 * ratio && std::abs (from - 0.5 * ratio) > 1.0e-9)
                            fold = std::max (fold, std::abs (gainOf (ratio, from)));
                if (i <= 4)                                  // the same place in time as the average, with the head start
                {
                    const double want = juce::MathConstants<double>::twoPi * f * (0.5 * (ratio - 1) / ratio - rdh::synth::FMDecimator::headStart (ratio));
                    place = std::max (place, std::abs (std::arg (g * std::polar (1.0, -want))) / (juce::MathConstants<double>::twoPi * f));
                }
            }
            const auto tag = "(iv) " + juce::String (ratio) + " to 1";
            info (tag + ": level within " + juce::String (level, 3) + " dB of the average's, folding " + juce::String (juce::Decibels::gainToDecibels (fold, -300.0), 1)
                  + " dB, place within " + sci (place) + " samples");
            check (level <= 0.4, tag + ": level");
            check (juce::Decibels::gainToDecibels (fold, -300.0) <= -88.0, tag + ": folding");
            check (place <= 0.002, tag + ": place in time");
        }
    }

    juce::int64 slowSamples (const FMEngine& e) { return e.describe().fromFirstOccurrenceOf ("slow=", false, false).getLargeIntValue(); }

    //==========================================================================
    // (v) Caps that come and go while a note sounds.
    void testRestlessCap (const Setup& s)
    {
        const int len = (int) (3.0 * 44100.0), rest = (int) (2.5 * 44100.0);
        std::vector<float> y ((size_t) len);
        FMEngine e;
        e.prepare (44100.0); configure (e, s); e.noteOn (0.8f, 261.6256f);
        juce::Random r (4711);
        int next = 2000;
        juce::int64 slow = 0;
        for (int n = 0; n < len; ++n)
        {
            if (n == next && n < rest)
            {
                static const int caps[] = { 4, 2, 1 };
                e.setOsRatioCap (caps[r.nextInt (3)]);
                next += 22 + r.nextInt (860);
            }
            if (n == rest) e.setOsRatioCap (4);
            y[(size_t) n] = e.processSample();
            if (n == rest + (int) (0.02 * 44100.0)) slow = slowSamples (e);
        }
        if (! s.dx7)
            check (slowSamples (e) == slow, "(v) " + s.name + ": the fast path again after the last cap");
        const auto whole = renderFor (s, 4, -1, 4, 0.0, len);
        const double steady = std::max (maxAbsDiff (renderFor (s, 2, -1, 2, 0.0, len), whole, 2000, len),
                                        maxAbsDiff (renderFor (s, 1, -1, 1, 0.0, len), whole, 2000, len));
        const double during = maxAbsDiff (y, whole, 0, rest), after = maxAbsDiff (y, whole, rest + (int) (0.02 * 44100.0), len);
        info ("(v) " + s.name + ": largest difference from the uncapped engine " + sci (during) + " (steady " + sci (steady) + "), after " + sci (after));
        check (during <= 1.05 * steady, "(v) " + s.name + ": within the steady difference");
        check (after <= 1.0e-6, "(v) " + s.name + ": the uncapped output again");
    }

    //==========================================================================
    // (vi) Nothing of what the filter held comes out when the FM is on again.
    void testSwitchedOff (const Setup& s)
    {
        FMEngine e;
        e.prepare (44100.0); configure (e, s); e.noteOn (0.8f, 261.6256f);
        float before = 0.0f, after = 0.0f;
        for (int n = 0; n < 2000; ++n) before = std::max (before, std::abs (e.processSample()));
        e.setEnabled (false);
        for (int n = 0; n < 100; ++n) after = std::max (after, std::abs (e.processSample()));
        for (int i = 0; i < FMEngine::MAX_OPERATORS; ++i) e.setOperatorLevel (i, 0.0f);
        e.applySettings (false);
        e.setEnabled (true);
        for (int n = 0; n < 100; ++n) after = std::max (after, std::abs (e.processSample()));
        check (before > 0.05f && juce::exactlyEqual (after, 0.0f), "(vi) " + s.name + ": silent after off and on (" + sci (after) + ")");
    }

    //==========================================================================
    // (vii) Nothing of what the filter held comes out in the next note: after a
    // reset, and over a sounding note, the engine plays what a fresh one plays.
    void testNextNote (const Setup& s, bool afterReset)
    {
        for (int skip = 0; skip < 8; ++skip)     // the last note stops at different points of its waves
        {
            FMEngine used, fresh;
            for (auto* e : { &used, &fresh }) { e->prepare (44100.0); configure (*e, s); }
            float loud = 0.0f;
            used.noteOn (0.8f, 261.6256f);
            for (int n = 0; n < 2000 + 37 * skip; ++n) loud = std::max (loud, std::abs (used.processSample()));
            if (afterReset) used.reset();
            used.noteOn (0.8f, 130.8128f);
            fresh.noteOn (0.8f, 130.8128f);
            float first = 0.0f, fromFresh = 0.0f;
            for (int n = 0; n < 2000; ++n)
            {
                const float a = used.processSample(), b = fresh.processSample();
                if (n == 0) { first = std::abs (a); fromFresh = std::abs (b); }
                if (afterReset && ! juce::exactlyEqual (a, b))
                {
                    check (false, "(vii) " + s.name + ": after a reset as a fresh engine (sample " + juce::String (n) + ")");
                    return;
                }
            }
            if (! afterReset && (loud < 0.05f || first > 0.02f * loud + fromFresh))
            {
                check (false, "(vii) " + s.name + ": nothing of the last note at the next one's start (" + sci (first) + ")");
                return;
            }
        }
        check (true, "(vii) " + s.name);
    }

    //==========================================================================
    // (viii) An engine at the oversampled rate (ratio 1: no filter, no head start)
    // gives the oversampled samples one by one. Without feedback and with the
    // envelopes at rest a capped engine's samples are every second (fourth) of
    // them.
    void testTheWay (Setup s, int cap, double sr = 44100.0)
    {
        const int ratio = FMEngine::naturalOsRatioFor (sr);
        const int from = 22050, down = 24000, up = 26000, len = 28000;
        s.fb = 0.0f;
        FMEngine e, raw;
        e.prepare (sr);
        raw.prepare (sr * ratio);
        for (auto* x : { &e, &raw })
        {
            configure (*x, s);
            x->setOperatorFeedback (5, 0.0f);
            x->noteOn (0.8f, 261.6256f);
        }
        for (int i = 0; i < FMEngine::MAX_OPERATORS; ++i)
            raw.probeNudgePhase (i, e.probeOperator (i).getPhase());
        rdh::synth::FMDecimator filter, place;
        float  held[2] {};
        double gap = 0.0, off = 0.0, ends = 0.0;
        for (int n = 0; n < len; ++n)
        {
            if (n == down) e.setOsRatioCap (cap);
            if (n == up)   e.setOsRatioCap (4);
            float x[4] {};
            for (int k = 0; k < ratio; ++k) x[k] = raw.processSample();
            const double filtered = filter.process (x, ratio);
            const double average  = ratio == 4 ? place.align (held[1]) : held[0];      // two samples later (or one), as the head start asks for
            held[1] = held[0];
            held[0] = ratio == 4 && cap == 2 ? 0.5f * (x[0] + x[2]) : x[0];
            const double y = e.processSample();
            if (n < from) continue;
            const double step = 1.0 / (0.005 * sr);
            const double t = n < down ? 1.0 : n < up ? juce::jlimit (0.0, 1.0, 1.0 - (n - down - 2) * step)
                                                     : juce::jlimit (0.0, 1.0, (n - up) * step - 0.3);
            const double d = std::abs (y - (average + t * (filtered - average)));
            gap = std::max (gap, std::abs (filtered - average));
            off = std::max (off, d);
            if (n < down || (n > down + (int) (0.007 * sr) && n < up) || n > up + (int) (0.009 * sr)) ends = std::max (ends, d);
        }
        const auto tag = "(viii) " + s.name + " cap" + juce::String (cap) + " at " + juce::String (sr * 0.001, 1) + " kHz";
        info (tag + ": filter / average " + sci (gap) + ", off the way " + sci (off) + ", at the ends " + sci (ends));
        check (off <= 0.05 * gap + 1.0e-5, tag + ": the way down and up");
        check (ends <= 1.0e-5, tag + ": the filter's and the average's output");
    }

    //==========================================================================
    // (ix) The end of a note (release 1 ms), looked at every 32 samples as a
    // voice does. bend: the largest second difference around the end, where a
    // filter emptied too early would step.
    void testTheEnd (Setup s, int firstCap, int cap, int capAt)
    {
        s.release = 0.001f;
        int early = 1000, late = -1000;
        float left = 0.0f, bend = 0.0f, loud = 0.0f;
        for (int off : { 4000, 4007, 4013, 4029, 4041 })     // the note stops at different points of its waves
        {
            FMEngine e;
            e.prepare (44100.0);
            e.setOsRatioCap (firstCap);
            configure (e, s);
            e.noteOn (0.8f, 261.6256f);
            const int over = off + 45;                       // the envelopes are idle
            int idle = over + 4410;
            float y1 = 0.0f, y2 = 0.0f;
            for (int n = 0; n < idle; ++n)
            {
                if (n == off) e.noteOff();
                if (n == over + capAt) e.setOsRatioCap (cap);
                if (n > off && n % 32 == 0 && ! e.isActive()) idle = n;
                const float y = e.processSample();
                if (n < off) loud = std::max (loud, std::abs (y));
                if (n >= over && n < over + 60) bend = std::max (bend, std::abs (y - 2.0f * y1 + y2));
                y2 = y1;
                y1 = y;
            }
            for (int n = 0; n < 400; ++n) left = std::max (left, std::abs (e.processSample()));
            early = std::min (early, idle - over);
            late  = std::max (late, idle - over);
        }
        const auto tag = "(ix) " + s.name + " cap " + juce::String (firstCap) + " -> " + juce::String (cap) + " at " + juce::String (capAt);
        check (early >= -32 && late <= 441, tag + ": idle in time (" + juce::String (early) + " to " + juce::String (late) + ")");
        check (left <= 2.0e-4f, tag + ": nothing left (" + sci (left) + ")");
        check (loud > 0.05f && bend <= 0.05f * loud, tag + ": no step (" + sci (bend) + " of " + sci (loud) + ")");
    }

    //==========================================================================
    // (x) Ends at random. Each block does what the processor and the voice do:
    // first the cap, then a look at isActive, then the samples.
    void testEndsAtRandom()
    {
        const int caps[] = { 4, 2, 1 };
        const double rates[] = { 44100.0, 48000.0, 88200.0, 96000.0 };
        float left = 0.0f;
        double late = 0.0;
        int leftSeed = -1, lateSeed = -1, changes = 0;
        for (int seed = 0; seed < 4000; ++seed)
        {
            juce::Random r ((juce::int64) seed * 6364136223846793005LL + 1442695040888963407LL);     // seeds in a row would begin alike
            const double sr = rates[r.nextInt (4)];
            Setup s;
            s.dx7  = r.nextBool();
            s.algo = r.nextInt (s.dx7 ? 32 : 4);
            for (auto& v : s.level) v = r.nextFloat();
            for (auto& v : s.ratio) v = r.nextInt (4) == 0 ? 7.0f : (float) (1 + r.nextInt (3));
            s.end = s.dx7 && r.nextInt (3) == 0 ? 0.3f : 0.0f;      // a last level that is not 0 is cut off
            s.release = 0.001f * (float) (1 + r.nextInt (4));
            FMEngine e;
            e.prepare (sr);
            e.setOsRatioCap (caps[r.nextInt (3)]);
            configure (e, s);
            e.noteOn (0.8f, 440.0f * std::exp2 ((float) (r.nextInt (72) - 36) / 12.0f));
            const int block = 8 << r.nextInt (6);
            const int off   = 1500 + r.nextInt (300);
            const int over  = off + (int) std::ceil (s.release * sr) + 2;     // the envelopes are idle
            const int limit = over + (int) (0.05 * sr) + 2 * block;
            int idle = limit;
            for (int n = 0; n < idle; ++n)
            {
                if (n % block == 0)
                {
                    if (n > off - 500 && r.nextInt (3) == 0)
                    {
                        e.setOsRatioCap (caps[r.nextInt (3)]);
                        ++changes;
                    }
                    if (n > off && ! e.isActive()) { idle = n; break; }
                }
                if (n == off) e.noteOff();
                e.processSample();
            }
            float rest = 0.0f;
            for (int n = 0; n < 1000; ++n) rest = std::max (rest, std::abs (e.processSample()));
            if (rest > left) { left = rest; leftSeed = seed; }
            const double ms = 1000.0 * (idle - over - block) / sr;
            if (ms > late) { late = ms; lateSeed = seed; }
        }
        info ("(x) 4000 ends at random, " + juce::String (changes) + " cap changes: left " + sci (left) + " (" + juce::String (leftSeed) + "), latest " + juce::String (late, 2) + " ms and a block after the envelopes (" + juce::String (lateSeed) + ")");
        check (changes > 1000 && late <= 10.0, "(x) ends at random: idle in time");
        check (left <= 2.0e-4f, "(x) ends at random: nothing left (" + sci (left) + ")");
    }

    //==========================================================================
    // (xi) How the head start follows the pitch: the first operator's phase
    // beyond its own steps.
    void testTheHeadStart (double sr, int cap)
    {
        const int parts = (int) std::lround (0.0015 * sr), first = 100, second = first + parts / 2;
        Setup s;
        s.hz = 880.0f;
        FMEngine e;
        e.prepare (sr);
        e.setOsRatioCap (cap);
        configure (e, s);
        e.noteOn (0.8f, s.hz);
        const double whole = (double) s.hz / sr * rdh::synth::FMDecimator::headStart (FMEngine::naturalOsRatioFor (sr));   // cycles, at a factor of 1
        const auto pitch = [&e] (float factor)
        {
            const float same[] { 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f };
            e.setPitchRatioFactors (factor, same);
        };
        pitch (0.7f);
        pitch (1.5f);                                // the matrix and a bend: both before the first sample
        const auto& op = e.probeOperator (0);
        const double begun = wrapDiff (op.getPhase(), 1.5 * whole);
        const auto beyond = [&]                      // one sample: how much further than its own steps
        {
            const double phase = op.getPhase(), step = op.getPhaseInc();
            const auto calls = op.probeCalls;
            e.processSample();
            const double d = op.getPhase() - phase - step * (double) (op.probeCalls - calls);
            return d - std::round (d);
        };
        double moved = 0.0, largest = 0.0, still = 0.0;
        for (int n = 0; n < second + 3 * parts; ++n)
        {
            if (n == first)  pitch (1.0f);
            if (n == second) pitch (2.0f);
            if (n == second + 5) e.setOsRatioCap (4);          // from a cap: the ratio changes on the way
            const double d = beyond();
            moved += d;
            double& most = n >= first && n < second + parts ? largest : still;
            most = std::max (most, std::abs (d));
        }
        const auto tag = "(xi) the head start at " + juce::String (sr * 0.001, 1) + " kHz cap" + juce::String (cap);
        check (begun <= 1.0e-9, tag + ": at once before the first sample (off " + sci (begun) + ")");
        check (std::abs (moved - 0.5 * whole) <= 1.0e-9, tag + ": all of both moves (" + sci (moved) + " of " + sci (0.5 * whole) + " cycles)");
        check (largest <= 0.8 * whole / parts && still <= 1.0e-12, tag + ": in parts over 1.5 ms (at most " + sci (largest) + ", outside " + sci (still) + ")");

        // A new note while a move is still on its way: what the last note was owed is not its own.
        pitch (1.0f);
        for (int n = 0; n < parts / 4; ++n) e.processSample();
        e.noteOn (0.8f, s.hz);
        double next = 0.0;
        for (int n = 0; n < 3 * parts; ++n)
        {
            if (n == 10) pitch (0.5f);
            next += beyond();
        }
        check (std::abs (next + 0.5 * whole) <= 1.0e-9, tag + ": the next note's own move only (" + sci (next) + " of " + sci (-0.5 * whole) + " cycles)");
    }

    //==========================================================================
    // (xii) A value that is no number (a broken preset can bring one): it stays
    // in the filter, but not in the way of the note's end. A level of that kind
    // is not taken at all; a velocity sensitivity is, at the note's start.
    void testNotANumber()
    {
        Setup s;
        s.release = 0.01f;
        FMEngine e;
        e.prepare (44100.0);
        configure (e, s);
        e.noteOn (0.8f, s.hz);
        bool finite = true;
        for (int n = 0; n < 2500; ++n)
        {
            if (n == 1000) e.setOperatorLevel (0, std::numeric_limits<float>::quiet_NaN());
            if (n == 1001) e.setOperatorLevel (0, s.level[0]);
            if (n == 1100) e.noteOff();
            finite = std::isfinite (e.processSample()) && finite;
        }
        check (finite, "(xii) a level that is no number is not taken");
        check (! e.isActive(), "(xii) idle after a level that is no number");

        float last = 0.0f;
        e.noteOn (std::numeric_limits<float>::quiet_NaN(), s.hz);
        for (int n = 0; n < 1500; ++n)
        {
            if (n == 100) e.noteOff();
            last = e.processSample();
        }
        check (! std::isfinite (last), "(xii) the value is in the filter");
        check (! e.isActive(), "(xii) idle all the same");
    }

    //==========================================================================
    // Sample-rate change: the operator ADSRs follow the new rate.
    void testSampleRateChange()
    {
        Setup s;
        s.name = "v20";
        const int len = (int) (1.0 * 48000.0);
        FMEngine p, q;
        p.prepare (44100.0); configure (p, s);
        p.prepare (48000.0); configure (p, s);
        p.noteOn (0.8f, 440.0f);
        q.prepare (48000.0); configure (q, s);
        q.noteOn (0.8f, 440.0f);
        int firstDiff = -1;
        for (int n = 0; n < len; ++n)
        {
            if (n == len / 2) { p.noteOff(); q.noteOff(); }
            if (! juce::exactlyEqual (p.processSample(), q.processSample()) && firstDiff < 0) firstDiff = n;
        }
        check (firstDiff < 0, "(sr) 44.1k -> 48k re-prepare equals a fresh 48k engine"
                              + (firstDiff >= 0 ? " (first difference at " + juce::String (firstDiff) + ")" : juce::String()));
    }

    //==========================================================================
    void testSettings()
    {
        std::array<float, 2> inUse { 0.5f, 1.0f };
        const auto get  = [&] (int k) { return inUse[(size_t) k]; };
        const auto set  = [&] (int k, float v) { inUse[(size_t) k] = v; };
        constexpr bool glide = true, atOnce = false;
        rdh::synth::GlidedValues<2> g (get);
        g.setTiming (0.004, 44100.0, 1.0e-5);
        g.want (0, 0.5f);
        g.apply (glide, get, set);
        check (! g.isMoving(), "(set) the same value again moves nothing");

        g.want (0, 0.2f);
        g.apply (glide, get, set);
        float last = inUse[0], largest = 0.0f;
        int   steps = 0;
        bool  falls = juce::exactlyEqual (last, 0.5f);
        for (; g.isMoving() && steps < 44100; ++steps)
        {
            g.step (set);
            falls   = falls && inUse[0] <= last;
            largest = std::max (largest, last - inUse[0]);
            last    = inUse[0];
        }
        check (falls && largest < 0.002f && steps > 1000 && steps <= 3528 && juce::exactlyEqual (inUse[0], 0.2f) && juce::exactlyEqual (inUse[1], 1.0f),
               "(set) 0.5 -> 0.2 falls without a step and lands on 0.2 (" + juce::String (steps) + " samples, largest step " + juce::String (largest, 5) + ")");

        g.want (1, 0.3f);
        g.apply (atOnce, get, set);
        check (! g.isMoving() && juce::exactlyEqual (inUse[1], 0.3f), "(set) set at once while nothing sounds");

        g.want (0, 0.9f);
        g.apply (glide, get, set);
        for (int i = 0; i < 100; ++i) g.step (set);
        g.setTiming (0.004, 48000.0, 1.0e-5);
        g.want (0, 0.9f);
        g.apply (atOnce, get, set);
        check (juce::exactlyEqual (inUse[0], 0.9f), "(set) a new sample rate during a move does not leave the value half way");

        g.want (0, 0.4f);
        g.want (0, std::numeric_limits<float>::quiet_NaN());
        g.apply (atOnce, get, set);
        check (juce::exactlyEqual (inUse[0], 0.4f), "(set) a value that is not a number is not taken");
    }
}

int main()
{
    Setup v20;  v20.name = "v20 chain";
    Setup v20p; v20p.name = "v20 parallel"; v20p.algo = 1; v20p.fb = 0.3f;
    Setup dx1;  dx1.name = "dx7 algo1"; dx1.dx7 = true; dx1.algo = 0; dx1.fb = 0.2f;
    Setup dx4;  dx4.name = "dx7 algo4 loop"; dx4.dx7 = true; dx4.algo = 3; dx4.fb = 0.3f;

    for (const auto* s : { &v20, &v20p, &dx1, &dx4 })
        for (bool mod : { false, true })
            testSwitch (*s, mod, 2, false);
    testSwitch (v20, false, 1, false);
    testSwitch (dx1, true, 1, false);
    testSwitch (v20, true, 2, true);
    testSwitch (dx4, false, 2, true);

    // Operators that step by 0.9 to 2.3 cycles per oversampled sample (note 127).
    Setup high; high.name = "v20 above the rate"; high.algo = 1; high.hz = 12543.854f;
    high.ratio = { 32.0f, 29.0f, 23.0f, 17.0f, 13.0f, 19.0f };
    Setup highDx = high; highDx.name = "dx7 above the rate"; highDx.dx7 = true;
    for (const auto* s : { &high, &highDx })
        for (bool mod : { false, true })
        {
            testSwitch (*s, mod, 1, false);
            testSwitch (*s, mod, 2, true);
        }

    testNewNote (v20, v20, false, "v20");
    testNewNote (v20, v20, true,  "v20 mod");
    testNewNote (dx1, dx1, false, "dx7");
    testNewNote (dx4, dx4, true,  "dx7 loop mod");
    testNewNote (v20, dx1, false, "v20 -> dx7 set switch");
    testNewNote (dx1, v20p, true, "dx7 -> v20 set switch, mod");

    Setup calm; calm.name = "calm (v20 chain, feedback 0.05)"; calm.fb = 0.05f;
    calm.level = { 0.3f, 0.15f, 0.1f, 0.08f, 0.0f, 0.0f };
    Setup calmDx; calmDx.name = "calm (dx7 algo5, feedback 0.05)"; calmDx.dx7 = true; calmDx.algo = 4; calmDx.fb = 0.05f;
    calmDx.level = { 0.3f, 0.15f, 0.3f, 0.15f, 0.3f, 0.1f };
    Setup hot; hot.name = "strong feedback (v20 chain, feedback 0.9) [recorded only]"; hot.fb = 0.9f;
    hot.level = { 0.5f, 0.6f, 0.6f, 0.7f, 0.0f, 0.0f };
    testTransient (calm, true);
    testTransient (calmDx, true);
    testTransient (hot, false);

    testDecimator();
    testSwitchedOff (v20);
    testSwitchedOff (dx1);
    for (const auto* t : { &v20, &dx1 })
        for (bool afterReset : { true, false })
            testNextNote (*t, afterReset);
    testRestlessCap (calm);
    testRestlessCap (calmDx);
    for (const auto* s : { &v20, &calm, &dx1 })
        for (int cap : { 2, 1 })
            testTheWay (*s, cap);
    for (const auto* s : { &v20, &calm, &dx1 })
        for (double sr : { 88200.0, 96000.0 })
            testTheWay (*s, 1, sr);
    for (const auto* s : { &v20, &dx1 })
        for (const auto& way : { "44", "22", "11", "42", "41", "24", "14" })
            for (int at : { -1000, -200, -40, -8, 0, 8 })
                if (way[0] != way[1] || at == 0)
                    testTheEnd (*s, way[0] - '0', way[1] - '0', at);
    testEndsAtRandom();
    testTheHeadStart (44100.0, 4);
    testTheHeadStart (44100.0, 1);
    testTheHeadStart (96000.0, 4);
    testNotANumber();
    testSampleRateChange();
    testSettings();

    std::printf ("%s %d/%d\n", failures == 0 ? "PASS" : "FAILED", checks - failures, checks);
    return failures == 0 ? 0 : 1;
}
