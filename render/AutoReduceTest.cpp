// Unit test for the CPU auto reduce logic (Source/be/AutoReduce.h).
// Plain C++17. Exit code 0 = all checks passed.
//
// The detector cases use a 65536 Hz rate and 512-sample windows: a window
// then lasts exactly 2^-7 s, so a load built as L * 2^-7 seconds comes back
// as exactly L and the 0.8 / 0.5 boundaries are tested without rounding.

#include "AutoReduce.h"
#include <cstdio>
#include <limits>
#include <vector>

using rdh::synth::AutoReduceController;
using rdh::synth::OverloadDetector;

namespace
{
    int failures = 0, checks = 0;

    void check (bool ok, const char* what)
    {
        ++checks;
        if (! ok)
        {
            ++failures;
            std::printf ("FAIL %s\n", what);
        }
    }

    constexpr double kSr = 65536.0;

    double secondsFor (double load, int n) { return load * (double) n / kSr; }

    // Feeds one window per load; returns the 1-based indices of the windows
    // that raised the overload event.
    std::vector<int> feed (OverloadDetector& d, const std::vector<double>& loads, int n = 512)
    {
        std::vector<int> events;
        for (size_t i = 0; i < loads.size(); ++i)
            if (d.addCall (secondsFor (loads[i], n), n))
                events.push_back ((int) i + 1);
        return events;
    }

    std::vector<double> repeat (double v, int count) { return std::vector<double> ((size_t) count, v); }

    std::vector<double> cat (std::vector<double> a, const std::vector<double>& b)
    {
        a.insert (a.end(), b.begin(), b.end());
        return a;
    }

    void testWindowSize()
    {
        check (OverloadDetector::windowSamplesFor (44100.0, 512)  == 512,  "window 44.1k/512");
        check (OverloadDetector::windowSamplesFor (44100.0, 8192) == 882,  "window 44.1k/8192 capped at 20 ms");
        check (OverloadDetector::windowSamplesFor (44100.0, 16)   == 45,   "window 44.1k/16 raised to 1 ms (ceil 44.1)");
        check (OverloadDetector::windowSamplesFor (48000.0, 16)   == 48,   "window 48k/16 = 48");
        check (OverloadDetector::windowSamplesFor (48000.0, 4096) == 960,  "window 48k/4096 = 960");
        check (OverloadDetector::windowSamplesFor (192000.0, 8192) == 3840, "window 192k/8192 = 3840");
        check (OverloadDetector::windowSamplesFor (96000.0, 1024) == 1024, "window 96k/1024");
    }

    void testDetector()
    {
        OverloadDetector d;

        d.prepare (kSr, 512);
        auto ev = feed (d, cat (cat (repeat (0.81, 9), { 0.5 }), repeat (0.81, 10)));
        check (ev.size() == 1 && ev[0] == 20, "9 warnings, a break, then 10: one event at window 20");

        d.prepare (kSr, 512);
        ev = feed (d, repeat (0.8, 30));
        check (ev.empty() && ! d.isWarning(), "exactly 0.8 never warns");

        d.prepare (kSr, 512);
        ev = feed (d, repeat (0.81, 10));
        check (ev.size() == 1 && ev[0] == 10 && d.isOverloaded() && d.isWarning(), "10 consecutive: event at 10");
        ev = feed (d, repeat (0.81, 15));
        check (ev.empty() && d.isOverloaded(), "no second event while overloaded");
        ev = feed (d, { 0.5 });
        check (ev.empty() && ! d.isOverloaded() && ! d.isWarning(), "a low window leaves the state");
        ev = feed (d, repeat (0.81, 10));
        check (ev.size() == 1 && ev[0] == 10, "re-entering raises a new event");

        // Zero-sample calls are ignored, even with a huge time.
        d.prepare (kSr, 512);
        int events = 0;
        for (int i = 0; i < 10; ++i)
        {
            events += d.addCall (100.0, 0) ? 1 : 0;
            events += d.addCall (secondsFor (0.81, 512), 512) ? 1 : 0;
            events += d.addCall (100.0, -5) ? 1 : 0;
        }
        check (events == 1 && d.getLowLoadSamples() == 0, "zero-sample calls are not counted");

        // Non-finite windows are discarded without breaking the run.
        d.prepare (kSr, 512);
        feed (d, repeat (0.81, 9));
        check (! d.addCall (std::numeric_limits<double>::quiet_NaN(), 512), "NaN window: no event");
        check (! d.addCall (std::numeric_limits<double>::infinity(), 512), "inf window: no event");
        check (d.addCall (secondsFor (0.81, 512), 512), "10th finite warning window raises the event");

        // Calls are summed into windows of the target length.
        d.prepare (kSr, 512);
        int firstEventCall = -1;
        for (int c = 1; c <= 200 && firstEventCall < 0; ++c)
            if (d.addCall (secondsFor (0.81, 64), 64))
                firstEventCall = c;
        check (firstEventCall == 80, "64-sample calls form 512-sample windows: event at call 80");

        // A call longer than the window is one window.
        d.prepare (kSr, 882);
        firstEventCall = -1;
        for (int c = 1; c <= 50 && firstEventCall < 0; ++c)
            if (d.addCall (secondsFor (0.81, 8192), 8192))
                firstEventCall = c;
        check (firstEventCall == 10, "8192-sample calls on an 882 window: event at call 10");

        // clear() restarts the count.
        d.prepare (kSr, 512);
        feed (d, repeat (0.81, 9));
        d.clear();
        ev = feed (d, repeat (0.81, 9));
        check (ev.empty(), "clear: 9 more windows give no event");
        ev = feed (d, { 0.81 });
        check (ev.size() == 1, "clear: the 10th window after it does");
        d.clear();
        check (! d.isOverloaded() && d.getLowLoadSamples() == 0, "clear drops the state and the low-load count");

        // A partly filled window is dropped by clear().
        d.prepare (kSr, 512);
        d.addCall (secondsFor (0.9, 256), 256);
        d.clear();
        d.addCall (secondsFor (0.3, 256), 256);
        check (d.getLowLoadSamples() == 0, "half a window after clear does not complete a window");
        d.addCall (secondsFor (0.3, 256), 256);
        check (d.getLowLoadSamples() == 512 && d.getLastLoad() == 0.3, "the window after clear starts after it");

        // clear() keeps the last window's warning; reset() lowers it too.
        d.prepare (kSr, 512);
        feed (d, { 0.81 });
        d.clear();
        check (d.isWarning(), "clear keeps the warning of the last window");
        d.reset();
        check (! d.isWarning() && ! d.isOverloaded() && d.getLowLoadSamples() == 0, "reset lowers the warning");

        // Low-load samples: <= 0.5 accumulates, above resets.
        d.prepare (kSr, 512);
        feed (d, repeat (0.5, 4));
        check (d.getLowLoadSamples() == 4 * 512, "0.5 counts as low");
        feed (d, { 0.51 });
        check (d.getLowLoadSamples() == 0, "0.51 resets the low count");
        feed (d, repeat (0.2, 3));
        check (d.getLowLoadSamples() == 3 * 512, "low count restarts");
    }

    using Change = AutoReduceController::Change;

    // Applies a requested change at once (as the processor does at the next
    // block start for an oversampling stage).
    Change step (AutoReduceController& c, int n, bool event, std::int64_t low)
    {
        const auto ch = c.onBlockEnd (n, event, low);
        if (ch != Change::None)
            c.markApplied();
        return ch;
    }

    void testStages()
    {
        AutoReduceController c;

        c.prepare (1000.0, 4);
        std::vector<int> seen { c.getStage() };
        while (step (c, 10, true, 0) == Change::Up)
            seen.push_back (c.getStage());
        check (seen == std::vector<int> ({ 0, 1, 2, 3, 4 }), "natural 4: stages 0-1-2-3-4");
        check (c.effective().osCap == 1 && c.effective().voiceLimit == 8, "last stage: OS 1, 8 voices");
        check (step (c, 10, true, 0) == Change::None && c.getStage() == 4, "no stage past the last");

        c.prepare (1000.0, 2);
        seen = { c.getStage() };
        while (step (c, 10, true, 0) == Change::Up)
            seen.push_back (c.getStage());
        check (seen == std::vector<int> ({ 0, 2, 3, 4 }), "natural 2: stage 1 skipped going up");
        seen = { c.getStage() };
        while (step (c, 10, false, 1000000) == Change::Down)
            seen.push_back (c.getStage());
        check (seen == std::vector<int> ({ 4, 3, 2, 0 }), "natural 2: stage 1 skipped going down");

        c.prepare (1000.0, 1);
        seen = { c.getStage() };
        while (step (c, 10, true, 0) == Change::Up)
            seen.push_back (c.getStage());
        check (seen == std::vector<int> ({ 0, 3, 4 }), "natural 1: stages 1 and 2 skipped going up");
        check (c.effectiveOf (0).osCap == 1, "natural 1: stage 0 runs at ratio 1");
        seen = { c.getStage() };
        while (step (c, 10, false, 1000000) == Change::Down)
            seen.push_back (c.getStage());
        check (seen == std::vector<int> ({ 4, 3, 0 }), "natural 1: back to 0 from 3");

        // Pending: nothing else is decided until applied.
        c.prepare (1000.0, 4);
        check (c.onBlockEnd (10, true, 0) == Change::Up && c.isPending(), "up is pending");
        check (c.onBlockEnd (10, true, 0) == Change::None && c.getStage() == 1, "no second change while pending");
        check (c.onBlockEnd (10, false, 1000000) == Change::None, "no recovery while pending");
        c.markApplied();
        check (! c.isPending(), "applied");

        // Recovery boundary: 5 s at 1000 Hz = 5000 samples, inclusive.
        check (step (c, 10, false, 4999) == Change::None, "4999 low samples: no recovery");
        check (step (c, 10, false, 5000) == Change::Down && c.getStage() == 0, "5000 low samples: recovery");
    }

    void testBackoff()
    {
        AutoReduceController c;
        c.prepare (1000.0, 4);

        // Up, then the closed loop the design describes: each recovery is
        // followed by a quick re-escalation.
        check (step (c, 100, true, 0) == Change::Up, "first up (not quick)");
        check (c.getWaitSeconds() == 5.0 && c.getQuickCount() == 0, "first up leaves the back-off alone");

        check (step (c, 100, false, 5000) == Change::Down, "recover after 5 s");
        check (step (c, 1000, true, 0) == Change::Up, "re-escalation 1 s later");
        check (c.getWaitSeconds() == 10.0 && c.getQuickCount() == 1, "quick 1: wait 10 s");
        check (step (c, 100, false, 9999) == Change::None, "9.999 s: not yet");
        check (step (c, 100, false, 10000) == Change::Down, "recover after 10 s");
        check (step (c, 1000, true, 0) == Change::Up, "re-escalation 2");
        check (c.getWaitSeconds() == 20.0 && c.getQuickCount() == 2, "quick 2: wait 20 s");
        check (step (c, 100, false, 20000) == Change::Down, "recover after 20 s");
        check (step (c, 1000, true, 0) == Change::Up, "re-escalation 3");
        check (c.isRecoveryStopped() && c.getQuickCount() == 3, "quick 3: recovery stops");
        check (step (c, 100, false, 100000000) == Change::None, "stopped: no recovery");
        check (step (c, 100, true, 0) == Change::Up, "stopped: going up still works");

        // The quick window is counted from the recovery, inclusive of 30 s.
        c.prepare (1000.0, 4);
        step (c, 100, true, 0);
        step (c, 100, false, 5000);                     // recovery: clock starts at 0
        for (int i = 0; i < 29; ++i) step (c, 1000, false, 0);
        check (step (c, 1000, true, 0) == Change::Up && c.getQuickCount() == 1, "exactly 30 s after recovery: quick");

        c.prepare (1000.0, 4);
        step (c, 100, true, 0);
        step (c, 100, false, 5000);
        for (int i = 0; i < 30; ++i) step (c, 1000, false, 0);
        check (step (c, 1, true, 0) == Change::Up && c.getQuickCount() == 0 && c.getWaitSeconds() == 5.0,
               "30 s + 1 sample after recovery: not quick");

        // 30 s without re-escalation restores the base wait and the count.
        c.prepare (1000.0, 4);
        step (c, 100, true, 0);
        step (c, 100, false, 5000);
        step (c, 100, true, 0);                         // quick 1, wait 10
        step (c, 100, false, 10000);                    // recovery
        for (int i = 0; i < 31; ++i) step (c, 1000, false, 0);
        check (c.getWaitSeconds() == 5.0 && c.getQuickCount() == 0, "30 s quiet: wait 5 s, count 0");

        // The quick count spans stages.
        c.prepare (1000.0, 4);
        step (c, 100, true, 0); step (c, 100, true, 0); // stage 2
        step (c, 100, false, 5000);                     // to 1
        step (c, 100, true, 0);                         // quick 1 (back to 2)
        step (c, 100, false, 10000);                    // to 1
        step (c, 100, false, 10000);                    // to 0 (wait still 10; clock restarts)
        step (c, 100, true, 0);                         // quick 2 (0 -> 1)
        check (c.getQuickCount() == 2 && c.getWaitSeconds() == 20.0, "quick re-escalations count across stages");

        c.reset();
        check (c.isAtRest() && c.getStage() == 0 && ! c.isRecoveryStopped(), "reset forgets everything");
    }
}

int main()
{
    testWindowSize();
    testDetector();
    testStages();
    testBackoff();
    std::printf ("%s %d/%d\n", failures == 0 ? "PASS" : "FAILED", checks - failures, checks);
    return failures == 0 ? 0 : 1;
}
