// Engine test for the CPU auto reduce oversampling cap and the sample-rate
// change fix (FMEngine driven directly, no processor). Built with
// RDH_ENGINE_PROBES, which exposes the operators' envelope values, processed
// sample counts and phases; PluginProcessor.h stops a plugin build that
// defines it. Exit code 0 = all checks passed.
//
//   (i)   a sounding note capped 4 -> 2 (and 4 -> 1, and back to 4): the
//         envelope values equal an uncapped engine's at every base sample,
//         2 (or 1) processed samples per base sample, phase within 1e-9
//         cycles over 10 s; with and without pitch / ratio modulation; both
//         algorithm sets.
//   (ii)  a note started after the cap equals, in float32, the same note in an
//         engine capped from the start (both sets, modulation, after a set
//         switch, a second note).
//   (iii) a well-conditioned operating point: after the switch + 2 ms the
//         output matches the "ratio 2 from the start" render within tau; the
//         transient stays within the steady ratio-4 / ratio-2 difference.
//         tau = max(3 * control, one float32 ulp at the signal peak), where
//         control is the difference made by nudging every operator phase by
//         1e-12 cycles; tau above 1e-6 fails (operating point not usable).
//         A strong-feedback point is printed only.
//   (sr)  prepare(44100) -> params -> prepare(48000) -> same params -> note
//         equals a fresh prepare(48000) in float32 (original set, ADSR).
//   (set) a setting that changes while a note sounds moves without a step and
//         lands on its value; at once while nothing sounds, and after a new
//         sample rate during a move (GlidedValues).

#include <JuceHeader.h>
#include "be/dsp/FMEngine.h"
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
            p.release = 0.2f;
            e.setOperatorParams (i, p);
            if (s.dx7)
            {
                FMEngine::OperatorEgExtras x;
                x.level1 = 1.0f; x.time2 = 0.05f; x.level2 = 0.8f; x.level4 = 0.0f;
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
        std::array<std::uint64_t, 6> lastA {}, lastB {};
        for (int n = 0; n < total; ++n)
        {
            if (n % block == 0 && mod) { modulate (a, n / block); modulate (b, n / block); }
            if (n == switchAt) a.setOsRatioCap (cap);
            if (recover && n == backAt) a.setOsRatioCap (4);
            if (n == offAt) { a.noteOff(); b.noteOff(); }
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
                if (oa.probeCalls - lastA[(size_t) i] != (std::uint64_t) want) countsOk = false;
                if (ob.probeCalls - lastB[(size_t) i] != 4u) countsOk = false;
                lastA[(size_t) i] = oa.probeCalls;
                lastB[(size_t) i] = ob.probeCalls;
                maxPhase = std::max (maxPhase, wrapDiff (oa.getPhase(), ob.getPhase()));
                // The step itself as well: one that is off by 1 / ratio of a cycle adds up to whole
                // cycles in a base sample, which the phases above cannot show.
                maxStep = std::max (maxStep, wrapDiff (oa.getPhaseInc(), ob.getPhaseInc() * 4.0 / want));
                for (double p : { oa.getPhase(), ob.getPhase() })
                    inRange = inRange && p >= 0.0 && p < 1.0;
            }
        }
        const auto tag = s.name + (mod ? " mod" : "") + " cap" + juce::String (cap) + (recover ? " +back" : "");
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
        const int len = (int) (0.6 * 44100.0), sw = (int) (0.25 * 44100.0), settle = sw + (int) (0.002 * 44100.0);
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
              + " tau " + sci (tau) + " after-2ms " + sci (after)
              + " transient " + sci (transient) + " steady(4 vs 2) " + sci (steady));
        if (! judged)
            return;
        check (tau <= 1.0e-6, "(iii) " + s.name + ": tau <= 1e-6 (operating point usable)");
        check (after <= tau, "(iii) " + s.name + ": after switch + 2 ms within tau");
        check (transient <= steady, "(iii) " + s.name + ": transient within the steady ratio-4/ratio-2 difference");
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

    testSampleRateChange();
    testSettings();

    std::printf ("%s %d/%d\n", failures == 0 ? "PASS" : "FAILED", checks - failures, checks);
    return failures == 0 ? 0 : 1;
}
