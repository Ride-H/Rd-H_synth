// Unit test for rdh::synth::Envelope against juce::ADSR. Built as the CMake
// target RdhEnvelopeTest; exits 1 on any failure.
//
// 1. Driven like the voices (setParameters at every block start, note-offs
//    and note-ons between samples), every call sequence that does not hit the
//    release rule (a release from the sustain stage, release-time changes and
//    a second note-off during the release, note-ons from the release, release
//    time 0) gives the same values as juce::ADSR, bit for bit, at every sample.
// 2. The rule: released before the sustain stage, the envelope falls from the
//    value at the note-off to 0 in the release time whatever the block size
//    (juce::ADSR stops at the next block with sustain 0, or nearly stalls with
//    a small sustain); sustain changes during the release have no effect; a
//    release-time change gives value at the note-off / (new time x sr); a
//    second note-off computes from the current value until the next block.
// 3. stageEndsWithin (n) is true at every sample from which the attack, decay
//    or release ends within the next n samples, and not much earlier.
#include <JuceHeader.h>
#include "Envelope.h"
#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

using rdh::synth::Envelope;
using P = juce::ADSR::Parameters;

static int checks = 0, failures = 0;
#define CHECK(cond, ...) do { ++checks; if (! (cond)) { ++failures; std::printf ("FAIL %s:%d: ", __FILE__, __LINE__); std::printf (__VA_ARGS__); std::printf ("\n"); } } while (0)

static bool sameBits (float a, float b) { return std::memcmp (&a, &b, sizeof (float)) == 0; }

// The values from the note-on, with setParameters (p) at every block start
// when `perBlock` (block positions counted from sample 0), a note-off before
// sample offAt; stops one sample after the envelope is idle after the note-off.
template <typename Env>
static std::vector<float> run (Env& e, const P& p, double sr, int block, int offAt, int maxLen, bool perBlock)
{
    std::vector<float> v;
    e.setSampleRate (sr);
    e.setParameters (p);
    e.noteOn();
    for (int i = 0; i < offAt + maxLen; ++i)
    {
        if (perBlock && i % block == 0)
            e.setParameters (p);
        if (i == offAt)
            e.noteOff();
        v.push_back (e.getNextSample());
        if (i >= offAt && ! e.isActive())
            break;
    }
    return v;
}

static bool sameSeq (const std::vector<float>& a, const std::vector<float>& b)
{
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (! sameBits (a[i], b[i])) return false;
    return true;
}

int main()
{
    // ---- 1. identical to juce::ADSR outside the rule ----------------------
    {
        std::mt19937 rng (20261210);
        auto uni = [&] (double a, double b) { return std::uniform_real_distribution<double> (a, b) (rng); };
        auto pick = [&] (int n) { return std::uniform_int_distribution<int> (0, n - 1) (rng); };
        const double rates[] = { 44100.0, 48000.0, 88200.0, 96000.0, 176400.0, 192000.0 };
        const int blocks[] = { 1, 7, 33, 64, 256, 512 };
        long long samples = 0;
        int firstBad = -1;
        for (int run = 0; run < 3000; ++run)
        {
            const double sr = rates[pick (6)];
            const int block = blocks[pick (6)];
            auto randomParams = [&]
            {
                P p;
                p.attack  = (float) (pick (8) == 0 ? 0.0 : std::exp (uni (std::log (0.001), std::log (2.0))));
                p.decay   = (float) (pick (8) == 0 ? 0.0 : std::exp (uni (std::log (0.001), std::log (2.0))));
                p.sustain = (float) (pick (6) == 0 ? 0.0 : (pick (6) == 0 ? 1.0 : uni (0.0, 1.0)));
                p.release = (float) (pick (12) == 0 ? 0.0 : std::exp (uni (std::log (0.001), std::log (2.0))));
                return p;
            };
            P p = randomParams();
            juce::ADSR ref;
            Envelope env;
            ref.setSampleRate (sr); env.setSampleRate (sr);
            ref.setParameters (p);  env.setParameters (p);
            const int len = (int) (sr * uni (0.05, 1.5));
            for (int i = 0; i < len; ++i)
            {
                if (i % block == 0)
                {
                    if (pick (40) == 0)
                    {
                        P q = randomParams();
                        if (env.isReleasing())
                            q.sustain = p.sustain;       // a sustain change during the release is the rule
                        p = q;
                    }
                    ref.setParameters (p); env.setParameters (p);
                }
                const int ev = pick (200);
                if (ev == 0)
                {
                    ref.noteOn(); env.noteOn();
                }
                else if (ev == 1 && env.isActive())
                {
                    // a first note-off only from the sustain stage with the value at the sustain (after a sustain
                    // change the value is the old sustain until the next sample: the rule's case 3)
                    if (env.isReleasing() || (env.getStage() == 3 && juce::exactlyEqual (env.getValue(), p.sustain)))
                    {
                        ref.noteOff(); env.noteOff();
                    }
                }
                const float a = ref.getNextSample();
                const float b = env.getNextSample();
                if ((! sameBits (a, b) || ref.isActive() != env.isActive()) && firstBad < 0)
                {
                    firstBad = run;
                    std::printf ("  run %d sample %d: juce %.9g envelope %.9g (sr %.0f block %d)\n", run, i, (double) a, (double) b, sr, block);
                }
                ++samples;
            }
        }
        CHECK (firstBad < 0, "same values as juce::ADSR outside the rule (first difference in run %d)", firstBad);
        std::printf ("1. %lld samples in 3000 random runs compared with juce::ADSR\n", samples);
    }

    // ---- 2. the rule ------------------------------------------------------
    // Reference: juce::ADSR given the parameters once (the note-off rate is kept
    // to the end, as juce::ADSR intends). The envelope given them at every block
    // must give the same values; juce::ADSR given them at every block does not.
    for (const double sr : { 44100.0, 96000.0 })
    {
        for (const int block : { 1, 7, 64, 256, 512 })
        {
            const int offAt = (int) (0.2 * sr) + 3;
            const int R = (int) std::lround (0.5 * sr);
            struct Case { const char* name; P p; };
            for (const Case& c : { Case { "decay release, sustain 0", P (0.005f, 1.0f, 0.0f, 0.5f) },
                                   Case { "decay release, sustain 0.001", P (0.005f, 1.0f, 0.001f, 0.5f) },
                                   Case { "attack release below the sustain", P (1.0f, 0.05f, 1.0f, 0.5f) } })
            {
                juce::ADSR jOnce, jBlock;
                Envelope e;
                const auto ref = run (jOnce, c.p, sr, block, offAt, 4 * R, false);
                const auto env = run (e, c.p, sr, block, offAt, 4 * R, true);
                const auto bad = run (jBlock, c.p, sr, block, offAt, 4 * R, true);
                const int len = (int) ref.size() - offAt;
                CHECK (sameSeq (env, ref), "%s, sr %.0f block %d: the envelope given the parameters every block = juce::ADSR given them once (%d / %d samples)",
                       c.name, sr, block, (int) env.size(), (int) ref.size());
                CHECK (std::abs (len - R) <= R / 1000, "%s, sr %.0f: release %d samples, release time %d", c.name, sr, len, R);
                CHECK (! sameSeq (bad, ref), "%s, sr %.0f block %d: juce::ADSR given them every block differs (the reported fault)", c.name, sr, block);
            }
        }
    }
    {   // sustain changes during the release: no effect; release-time change: value at the note-off / (new time x sr)
        const double sr = 48000.0;
        P p (0.005f, 1.0f, 0.0f, 0.5f);
        Envelope a, b;
        for (auto* e : { &a, &b }) { e->setSampleRate (sr); e->setParameters (p); e->noteOn(); }
        bool same = true;
        for (int i = 0; i < 48000; ++i)
        {
            if (i % 64 == 0)
            {
                a.setParameters (p);
                P q = p; q.sustain = (i / 64) % 2 ? 0.7f : 0.2f; q.attack = 0.3f; q.decay = 0.01f;
                b.setParameters (i > 9600 ? q : p);
            }
            if (i == 9600) { a.noteOff(); b.noteOff(); }
            same = same && sameBits (a.getNextSample(), b.getNextSample());
        }
        CHECK (same, "sustain, attack and decay changes during the release change nothing");
        Envelope c; c.setSampleRate (sr); c.setParameters (p); c.noteOn();
        for (int i = 0; i < 9600; ++i) c.getNextSample();
        const float v = c.getValue();
        c.noteOff();
        for (int i = 0; i < 100; ++i) c.getNextSample();
        P q = p; q.release = 0.1f;
        c.setParameters (q);
        CHECK (sameBits (c.getReleaseRate(), (float) (v / (0.1f * sr))), "release-time change: rate %.9g, expected %.9g",
               (double) c.getReleaseRate(), (double) (float) (v / (0.1f * sr)));
        // second note-off: from the current value until the next setParameters, then from the value at the note-off again
        for (int i = 0; i < 1000; ++i) c.getNextSample();
        const float now = c.getValue();
        c.noteOff();
        CHECK (sameBits (c.getReleaseRate(), (float) (now / (0.1f * sr))), "second note-off: rate from the current value");
        CHECK (sameBits (c.getReleaseStart(), v), "second note-off keeps the value at the note-off");
        c.setParameters (q);
        CHECK (sameBits (c.getReleaseRate(), (float) (v / (0.1f * sr))), "next setParameters: rate from the value at the note-off");
    }
    {   // a release from value 0 stops at the next setParameters (as juce::ADSR with sustain 0)
        Envelope e; e.setSampleRate (44100.0); P p (0.01f, 0.1f, 0.6f, 0.3f); e.setParameters (p); e.noteOn();
        e.noteOff();   // value still 0
        CHECK (e.isReleasing(), "released at value 0");
        e.setParameters (p);
        CHECK (! e.isActive(), "a release from value 0 stops at setParameters");
    }
    // ---- 3. stageEndsWithin -------------------------------------------------
    {
        std::mt19937 rng (31);
        long long ends = 0;
        int missed = 0, early = 0;
        for (int run = 0; run < 2000; ++run)
        {
            auto pick = [&] (int k) { return (int) (rng() % (unsigned) k); };
            auto time = [&] { return 0.0005f * std::pow (1000.0f, (float) pick (1000) / 1000.0f); };   // 0.5 ms .. 0.5 s
            const double sr = std::vector<double> { 44100.0, 48000.0, 96000.0, 192000.0 }[(size_t) pick (4)];
            const int n = std::vector<int> { 1, 4, 17, 64 }[(size_t) pick (4)];
            Envelope e;
            e.setSampleRate (sr);
            e.setParameters (P (time(), time(), (float) pick (5) / 4.0f, time()));
            e.noteOn();
            const int offAt = pick ((int) (0.3 * sr));
            int since = 0;   // samples for which it has been true in this stage
            for (int i = 0; i < (int) (0.6 * sr) && e.isActive(); ++i)
            {
                if (i == offAt) { e.noteOff(); since = 0; }
                if (! e.isMoving()) { e.getNextSample(); continue; }
                const int stage = e.getStage();
                since = e.stageEndsWithin (n) ? since + 1 : 0;
                // the stage with n more samples drawn, from a copy (only where the answer is no, or just turned to yes)
                if (since == 0 && i % 7 == 0)
                {
                    Envelope c = e;
                    for (int k = 0; k < n; ++k) c.getNextSample();
                    missed += c.getStage() != stage;
                }
                e.getNextSample();
                if (e.getStage() != stage)
                {
                    ++ends;
                    missed += since == 0;
                    early += since > n + 2 + (int) (0.001 * sr);   // a float step more at most near the end of long stages
                    since = 0;
                }
            }
        }
        CHECK (missed == 0, "stageEndsWithin: %d ends not announced", missed);
        CHECK (early == 0, "stageEndsWithin: %d ends announced too early", early);
        CHECK (ends > 3000, "stageEndsWithin: %lld ends of stages seen", ends);
        std::printf ("3. %lld ends of stages\n", ends);
    }
    std::printf ("%d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
