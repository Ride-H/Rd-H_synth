// Unit test for RateLevelEG (no JUCE): segment shapes, no accumulated error
// over long segments, re-planning on parameter changes (no jumps, always
// terminates), note-off rules, L4 onset/tail glides, Hold-level glide and
// input sanitising. Built as the CMake target RdhRateLevelEGTest; exits 1 on
// any failure.
#include "RateLevelEG.h"
#include <cstdio>
#include <cmath>
#include <vector>
#include <functional>

using rdh::synth::RateLevelEG;
using Stage = RateLevelEG::Stage;

static int failures = 0;
#define CHECK(cond, ...) do { if (!(cond)) { ++failures; std::printf ("FAIL %s:%d: ", __FILE__, __LINE__); std::printf (__VA_ARGS__); std::printf ("\n"); } } while (0)

struct Run { std::vector<float> v; std::vector<Stage> st; };

// Runs the EG for `total` samples; `hook(i, eg)` is called before sample i.
static Run run (RateLevelEG& eg, int total, const std::function<void (int, RateLevelEG&)>& hook)
{
    Run r;
    r.v.reserve ((size_t) total);
    for (int i = 0; i < total; ++i)
    {
        hook (i, eg);
        r.v.push_back (eg.getNextSample());
        r.st.push_back (eg.getStage());
    }
    return r;
}

static int firstIndexOf (const Run& r, Stage s) { for (size_t i = 0; i < r.st.size(); ++i) if (r.st[i] == s) return (int) i; return -1; }
static float maxStep (const Run& r, int from, int to) { float m = 0; for (int i = std::max (1, from); i < to; ++i) m = std::max (m, std::fabs (r.v[(size_t) i] - r.v[(size_t) i - 1])); return m; }

int main()
{
    const double rate = 176400.0;              // 44.1 kHz x4
    const int    nMin = (int) std::lround (0.001 * rate);

    // 1. Default parameters: ADSR shape + 1 ms flat at the peak.
    {
        RateLevelEG eg; eg.prepare (rate);
        RateLevelEG::Params p; p.time[0] = 0.01f; p.time[2] = 0.2f; p.level[2] = 0.5f; p.time[3] = 0.3f;
        eg.setParams (p);
        const int nA = (int) std::lround (0.01 * rate), nD = (int) std::lround (0.2 * rate), nR = (int) std::lround (0.3 * rate);
        const int off = nA + nMin + nD + 1000;
        Run r = run (eg, off + nR + 100, [&] (int i, RateLevelEG& e) { if (i == 0) e.noteOn(); if (i == off) e.noteOff(); });
        CHECK (std::fabs (r.v[0] - 1.0f / nA) < 1e-7f, "first attack sample %g", r.v[0]);
        CHECK (r.v[(size_t) nA - 1] == 1.0f, "peak at end of attack");
        for (int i = nA; i < nA + nMin; ++i) CHECK (r.v[(size_t) i] == 1.0f, "flat 1 ms at peak (i=%d v=%g)", i, r.v[(size_t) i]);
        const int dEnd = nA + nMin + nD - 1;
        CHECK (r.v[(size_t) dEnd] == 0.5f && r.st[(size_t) dEnd] == Stage::Hold, "decay ends at sustain");
        const float mid = r.v[(size_t) (nA + nMin + nD / 2 - 1)];
        CHECK (std::fabs (mid - 0.75f) < 1e-4f, "decay midpoint %g", mid);
        CHECK (r.v[(size_t) off + nR - 1] == 0.0f && r.st[(size_t) off + nR - 1] == Stage::Idle, "release ends at 0 and Idle");
        CHECK (std::fabs (r.v[(size_t) off + nR / 2 - 1] - 0.25f) < 1e-4f, "release midpoint");
    }

    // 2. Long segment: no accumulated drift (10 s, 192 kHz, 1.0 -> 0.5).
    {
        RateLevelEG eg; eg.prepare (192000.0);
        RateLevelEG::Params p; p.time[0] = 0.001f; p.level[0] = 1.0f; p.level[1] = 1.0f; p.time[2] = 10.0f; p.level[2] = 0.5f;
        eg.setParams (p);
        const int total = (int) (10.1 * 192000);
        Run r = run (eg, total, [&] (int i, RateLevelEG& e) { if (i == 0) e.noteOn(); });
        const int h = firstIndexOf (r, Stage::Hold);
        const float legit = 0.5f / (float) std::lround (10.0 * 192000);
        const float endStep = std::fabs (r.v[(size_t) h] - r.v[(size_t) h - 1]);
        CHECK (endStep <= legit * 1.001f + 1e-7f, "end step %g vs per-sample %g", endStep, legit);
        bool mono = true; for (int i = h - 1920000 + 1; i < h; ++i) if (r.v[(size_t) i] > r.v[(size_t) i - 1]) mono = false;
        CHECK (mono, "decay monotone");
    }

    // 3. Own-target jitter every 32 samples: Seg1 still ends within T1 + 1 ms.
    for (double rr : { 192000.0, 176400.0, 44100.0 })
    {
        RateLevelEG eg; eg.prepare (rr);
        RateLevelEG::Params p; p.time[0] = 0.5f; p.level[0] = 0.8f;
        eg.setParams (p);
        Run r = run (eg, (int) (0.6 * rr), [&] (int i, RateLevelEG& e) {
            if (i == 0) e.noteOn();
            if (i > 0 && i % 32 == 0) { p.level[0] = (i / 32) % 2 ? 0.801f : 0.799f; e.setParams (p); } });
        const int s2 = firstIndexOf (r, Stage::Seg2);
        CHECK (s2 >= 0 && s2 <= (int) std::lround (0.501 * rr), "Seg1 ended at %d (limit %ld) rate %g", s2, std::lround (0.501 * rr), rr);
        CHECK (maxStep (r, 1, s2) < 2.0f / (0.5f * (float) rr) + 0.0021f, "no jump during jitter (max step %g)", maxStep (r, 1, s2));
    }

    // 4. Unrelated change (T4/L4 every block during Seg1): output identical to no change.
    {
        RateLevelEG a, b; a.prepare (rate); b.prepare (rate);
        RateLevelEG::Params p; p.time[0] = 0.2f; a.setParams (p); b.setParams (p);
        Run ra = run (a, 30000, [&] (int i, RateLevelEG& e) { if (i == 0) e.noteOn(); });
        Run rb = run (b, 30000, [&] (int i, RateLevelEG& e) {
            if (i == 0) e.noteOn();
            if (i % 64 == 0) { RateLevelEG::Params q = p; q.level[3] = 0.001f * (float) (i % 7); q.time[3] = 0.1f + 0.01f * (float) (i % 5); e.setParams (q); } });
        CHECK (ra.v == rb.v, "unrelated parameter changes altered Seg1");
    }

    // 5. Shorten T1 below the elapsed time: no jump, rest takes (1 - p) of the new time.
    {
        RateLevelEG eg; eg.prepare (rate);
        RateLevelEG::Params p; p.time[0] = 5.0f; eg.setParams (p);
        const int at = (int) (2.0 * rate);
        Run r = run (eg, (int) (3.0 * rate), [&] (int i, RateLevelEG& e) {
            if (i == 0) e.noteOn();
            if (i == at) { RateLevelEG::Params q = p; q.time[0] = 0.5f; e.setParams (q); } });
        const int s2 = firstIndexOf (r, Stage::Seg2);
        const int expect = at + (int) std::lround (0.5 * rate * 0.6);
        CHECK (std::abs (s2 - expect) <= 2, "Seg1 end %d expected %d", s2, expect);
        const float slope = (1.0f - 0.4f) / (float) (expect - at);
        CHECK (maxStep (r, at - 2, s2) <= slope * 1.01f, "step after shortening %g > %g", maxStep (r, at - 2, s2), slope);
    }

    // 6. noteOff in Idle / Release / Tail does nothing.
    {
        RateLevelEG eg; eg.prepare (rate);
        RateLevelEG::Params p; p.level[3] = 0.5f; p.time[3] = 0.05f; eg.setParams (p);
        eg.noteOff();
        CHECK (eg.getStage() == Stage::Idle && eg.getNextSample() == 0.0f, "noteOff in Idle");
        eg.noteOn();
        for (int i = 0; i < 5000; ++i) eg.getNextSample();
        eg.noteOff();
        CHECK (eg.getStage() == Stage::Release, "release");
        float before = 0; for (int i = 0; i < 100; ++i) before = eg.getNextSample();
        eg.noteOff();
        const float after = eg.getNextSample();
        CHECK (eg.getStage() == Stage::Release && std::fabs (after - before) < 1e-3f, "noteOff in Release ignored");
        while (eg.getStage() == Stage::Release) eg.getNextSample();
        CHECK (eg.getStage() == Stage::Tail, "tail after release when L4 > 0");
        eg.noteOff();
        CHECK (eg.getStage() == Stage::Tail, "noteOff in Tail ignored");
    }

    // 7. Tail ignores L4 changes; Onset and Tail are 5 ms glides; voice ends Idle.
    {
        RateLevelEG eg; eg.prepare (rate);
        RateLevelEG::Params p; p.level[3] = 0.4f; p.time[0] = 0.01f; p.time[3] = 0.02f; eg.setParams (p);
        const int g = (int) std::lround (0.005 * rate);
        Run r = run (eg, 40000, [&] (int i, RateLevelEG& e) {
            if (i == 0) e.noteOn();
            if (i == 10000) e.noteOff(); });
        CHECK (r.st[(size_t) g - 1] == Stage::Seg1 && r.v[(size_t) g - 1] == 0.4f, "onset reaches L4 after G");
        CHECK (std::fabs (r.v[0] - 0.4f / g) < 1e-6f, "onset first sample");
        const int t = firstIndexOf (r, Stage::Tail);
        const int idle = (int) [&] { for (size_t i = (size_t) t; i < r.st.size(); ++i) if (r.st[i] == Stage::Idle) return i; return (size_t) 0; }();
        CHECK (idle - t == g, "tail lasts G (%d vs %d)", idle - t, g);
        CHECK (maxStep (r, t - 1, idle + 1) <= 0.4f / g * 1.01f, "tail without step");

        RateLevelEG e2; e2.prepare (rate); e2.setParams (p); e2.noteOn();
        for (int i = 0; i < 9000; ++i) e2.getNextSample();
        e2.noteOff();
        while (e2.getStage() != Stage::Tail) e2.getNextSample();
        float atChange = e2.getNextSample();
        RateLevelEG::Params q = p; q.level[3] = 1.0f; e2.setParams (q);
        float last = 1, prev = atChange; int cnt = 0; bool down = true;
        while (e2.isActive()) { last = e2.getNextSample(); if (last > prev + 1e-7f) down = false; prev = last; ++cnt; }
        CHECK (down && last == 0.0f && cnt <= g, "tail keeps falling to 0 after an L4 change (monotone=%d, n=%d)", (int) down, cnt);
    }

    // 8. Hold: L3 change glides over 5 ms.
    {
        RateLevelEG eg; eg.prepare (rate);
        RateLevelEG::Params p; p.time[0] = 0.001f; p.time[2] = 0.001f; p.level[2] = 0.5f; eg.setParams (p);
        eg.noteOn();
        for (int i = 0; i < 2000; ++i) eg.getNextSample();
        CHECK (eg.getStage() == Stage::Hold, "in hold");
        RateLevelEG::Params q = p; q.level[2] = 0.9f; eg.setParams (q);
        const int g = (int) std::lround (0.005 * rate);
        float prev = 0.5f, mx = 0, v = 0;
        for (int i = 0; i < g; ++i) { v = eg.getNextSample(); mx = std::max (mx, std::fabs (v - prev)); prev = v; }
        CHECK (v == 0.9f && mx <= 0.4f / g * 1.01f, "hold glide (end %g, max step %g)", v, mx);
    }

    // 9. Non-finite input is replaced; output stays finite.
    {
        RateLevelEG eg; eg.prepare (rate);
        RateLevelEG::Params p; p.time[0] = NAN; p.level[0] = INFINITY; p.time[2] = NAN; p.level[2] = NAN;
        eg.setParams (p);
        Run r = run (eg, 200000, [&] (int i, RateLevelEG& e) { if (i == 0) e.noteOn(); });
        bool finite = true; for (float v : r.v) if (! std::isfinite (v)) finite = false;
        CHECK (finite, "non-finite output");
        // NaN times / levels fall back to the defaults: T3 = 0.2 s, L1 = 1.0, L3 = 0.7.
        const int s3 = firstIndexOf (r, Stage::Seg3), h = firstIndexOf (r, Stage::Hold);
        CHECK (h - s3 == (int) std::lround (0.2 * rate), "NaN T3 uses the default 0.2 s (got %d samples)", h - s3);
        CHECK (r.v[(size_t) h] == 0.7f, "NaN L3 uses the default 0.7 (got %g)", r.v[(size_t) h]);
        CHECK (r.v[(size_t) firstIndexOf (r, Stage::Seg2)] == 1.0f, "infinite L1 falls back to the default 1.0");
        // Replaced, not clamped: an infinite T2 uses the default 1 ms (a clamp would give 10 s).
        RateLevelEG e2; e2.prepare (rate);
        RateLevelEG::Params q; q.time[1] = INFINITY; e2.setParams (q);
        Run r2 = run (e2, 20000, [&] (int i, RateLevelEG& e) { if (i == 0) e.noteOn(); });
        CHECK (firstIndexOf (r2, Stage::Seg3) - firstIndexOf (r2, Stage::Seg2) == nMin, "infinite T2 uses the default 1 ms");
    }

    // 10. Release automated longer every block: still ends within 10 s * B / (B - 0.5).
    {
        RateLevelEG eg; eg.prepare (rate);
        RateLevelEG::Params p; p.time[3] = 0.01f; eg.setParams (p); eg.noteOn();
        for (int i = 0; i < 20000; ++i) eg.getNextSample();
        eg.noteOff();
        int i = 0; float t = 0.01f;
        while (eg.isActive() && i < (int) (25.0 * rate))
        {
            if (i % 32 == 0) { t = std::min (10.0f, t * 1.05f); RateLevelEG::Params q = p; q.time[3] = t; eg.setParams (q); }
            eg.getNextSample(); ++i;
        }
        CHECK (! eg.isActive() && i <= (int) (10.0 * rate * 32.0 / 31.5) + 2, "release ended after %d samples", i);
    }

    // 11. noteOn while not Idle starts Seg1 from the current value (no jump).
    {
        RateLevelEG eg; eg.prepare (rate);
        RateLevelEG::Params p; p.time[0] = 0.02f; p.time[2] = 0.05f; p.level[2] = 0.4f; p.time[3] = 0.5f; eg.setParams (p);
        Run r = run (eg, 40000, [&] (int i, RateLevelEG& e) {
            if (i == 0) e.noteOn();
            if (i == 20000) e.noteOff();
            if (i == 30000) e.noteOn(); });
        const float step = std::fabs (r.v[30000] - r.v[29999]);
        CHECK (r.st[30000] == Stage::Seg1 && step < 0.001f, "retrigger from Release is continuous (step %g)", step);
    }

    // 12. prepare() keeps the parameters and returns to Idle.
    {
        RateLevelEG eg; eg.prepare (rate);
        RateLevelEG::Params p; p.time[0] = 0.01f; p.level[0] = 0.6f; eg.setParams (p);
        eg.noteOn(); for (int i = 0; i < 100; ++i) eg.getNextSample();
        eg.prepare (96000.0);
        CHECK (eg.getStage() == Stage::Idle && eg.getNextSample() == 0.0f, "prepare returns to Idle");
        eg.noteOn();
        const int n1 = (int) std::lround (0.01 * 96000.0);
        float v = 0; for (int i = 0; i < n1; ++i) v = eg.getNextSample();
        CHECK (v == 0.6f, "parameters kept across prepare (L1 %g after T1 at the new rate)", v);
    }

    // 13. L4 change during Onset re-targets it; during Release it re-targets the release.
    {
        RateLevelEG eg; eg.prepare (rate);
        RateLevelEG::Params p; p.level[3] = 0.3f; p.time[3] = 0.05f; eg.setParams (p);
        eg.noteOn();
        for (int i = 0; i < 200; ++i) eg.getNextSample();
        RateLevelEG::Params q = p; q.level[3] = 0.6f; eg.setParams (q);
        float v = 0; while (eg.getStage() == Stage::Onset) v = eg.getNextSample();
        CHECK (v == 0.6f, "onset reaches the new L4 (%g)", v);
        for (int i = 0; i < 5000; ++i) eg.getNextSample();
        eg.noteOff();
        for (int i = 0; i < 1000; ++i) eg.getNextSample();
        RateLevelEG::Params q2 = q; q2.level[3] = 0.1f; eg.setParams (q2);
        while (eg.getStage() == Stage::Release) v = eg.getNextSample();
        CHECK (v == 0.1f && eg.getStage() == Stage::Tail, "release reaches the new L4 (%g)", v);
    }

    std::printf ("RESULT: %s (%d failures)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
