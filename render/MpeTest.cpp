// MPE pitch-bend test: the synthesiser and its voices driven directly with
// MIDI (no processor). Built with RDH_ENGINE_PROBES, which logs every
// renderSamples call of a voice (position, length, bend in semitones, factor)
// and exposes the FM engine; PluginProcessor.h stops a plugin build that
// defines it. Exit code 0 = all checks passed.
//
//   ramp    the bend of a voice, sample by sample, equals the closed form
//           computed here: from a target change at n0 (the start of the
//           piece of the render in which JUCE handled the event), sample n
//           has k = floor ((n - n0) / 16) + 1 and the value
//           start + (target - start) * min (1, 16 k / L), start = the value
//           just before n0, L = lround (0.005 sr). Exact in double. Cases:
//           L not a multiple of 16, a new target during the ramp, a render
//           split by another channel's event, an event handled early (less
//           than 32 samples after a split), an event at position 0 of a call
//           with the bend at position 8, the same value sent again, a
//           note-off during the ramp, a master bend, RPN 0, a new
//           mpe_bend_range (held voices follow, released ones keep their
//           semitones), a sample-rate change before the note, an MCM (a voice
//           leaving the zone keeps the values from before it), a newer note on
//           the same channel (the older keeps its semitones), master CC121,
//           MPE switched off during a ramp, a steal while every voice ramps.
//   start   a bend sent before the note applies from its first sample
//           (no ramp), to the oscillators and the FM operators.
//   fm      every FM operator's phase increment = baseInc x float (factor).
//   dense   a bend every 1 ms: how far the bend lags its target (printed,
//           material for tuning).
//   oscap   the FM oversampling ratio going 4 -> 2 (an auto reduce stage)
//           during a bend ramp: every operator's phase stays within 1e-9
//           cycles of a voice that keeps ratio 4.
//   oscphase the oscillator phase, sample by sample, for increments below,
//           at and above 1 (up to 1000): always in [0, 1) and equal to
//           s - floor (s) of the previous phase plus the increment; below 1
//           also equal to the old "subtract 1 once". An increment of exactly
//           1.0 from the phase 1 - 2^-53 is the one point where the two
//           differ (the old formula left 1.0).
//   high    bends of very high notes (with its pitch envelope the first passes
//           half the sample rate, the second goes far past it): note 120 with pitch
//           EG +24 and note 127 with the widest bends (+96 of its own and +96
//           of the master) at 44.1 kHz, held and then moving: every segment is
//           drawn with the bend's own factor, the FM operators get it too, the
//           phase stays in [0, 1), and the output is heard, finite and at most
//           0.5.

#include <JuceHeader.h>
#include "be/RdhSynthesiser.h"
#include <cmath>
#include <cstdio>
#include <limits>
#include <utility>
#include <vector>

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

    using Events = std::vector<std::pair<int, juce::MidiMessage>>;   // (position in the call, message)

    juce::MidiMessage pb (int ch, int v)        { return juce::MidiMessage::pitchWheel (ch, v); }
    juce::MidiMessage on (int ch, int note)     { return juce::MidiMessage::noteOn (ch, note, (juce::uint8) 100); }
    juce::MidiMessage off (int ch, int note)    { return juce::MidiMessage::noteOff (ch, note, (juce::uint8) 0); }
    juce::MidiMessage cc (int ch, int n, int v) { return juce::MidiMessage::controllerEvent (ch, n, v); }

    double unit (int bend14) { return bend14 < 8192 ? (bend14 - 8192) / 8192.0 : (bend14 - 8192) / 8191.0; }

    struct Rig
    {
        double sr;
        int    L;
        RdhSynthesiser synth;
        std::vector<RdhSynthVoice*> voices;
        int pos = 0;
        std::vector<std::vector<double>> semi;   // [voice][absolute sample], NaN where not drawn
        juce::AudioBuffer<float> buf { 2, 8192 };

        Rig (double rate, int total, bool fm = false) : sr (rate), L ((int) std::lround (0.005 * rate))
        {
            synth.addSound (new RdhSynthSound());
            for (int i = 0; i < 16; ++i)
            {
                auto* v = new RdhSynthVoice();
                synth.addVoice (v);
                voices.push_back (v);
            }
            synth.setCurrentPlaybackSampleRate (sr);
            synth.attachMpe();
            synth.setMpe (true, 48);
            semi.assign (16, std::vector<double> ((size_t) total, std::numeric_limits<double>::quiet_NaN()));
            const juce::ADSR::Parameters adsr { 0.001f, 0.1f, 1.0f, 2.0f };
            for (auto* v : voices)
            {
                v->setOscillators (0, 0, false, 0, false);
                v->setADSRParameters (adsr);
                v->setNumUnison (1);
                v->setUnisonDetune (0.0f);
                v->setPitchEnvAmount (0.0f);
                v->setFMEnabled (fm);
                if (fm)
                {
                    v->setFMAlgorithmSet (rdh::synth::FMEngine::AlgoSet::LegacyV20);
                    v->setFMAlgorithm (0);
                    v->setFMOutputLevel (0.02f);
                    const float ratios[] = { 1.0f, 2.0f, 3.0f, 1.5f };
                    for (int o = 0; o < 4; ++o)
                    {
                        rdh::synth::OperatorParams p;
                        p.ratio = ratios[o];
                        p.sustain = 1.0f;
                        v->setFMOperatorParams (o, p);
                    }
                }
            }
        }

        void resize (int total)
        {
            for (auto& s : semi)
                s.assign ((size_t) total, std::numeric_limits<double>::quiet_NaN());
        }

        void call (int n, const Events& ev = {})
        {
            juce::MidiBuffer mb;
            for (const auto& e : ev)
                mb.addEvent (e.second, e.first);
            buf.clear();
            synth.renderNextBlock (buf, mb, 0, n);
            for (size_t i = 0; i < voices.size(); ++i)
                for (const auto& s : voices[i]->probeTakeSegments())
                    for (int k = 0; k < s.length; ++k)
                        if ((size_t) (pos + s.start + k) < semi[i].size())
                            semi[i][(size_t) (pos + s.start + k)] = s.semitones;
            pos += n;
        }

        // Calls of the given size up to sample `until`, with events at absolute positions.
        void run (int until, int block, const std::vector<std::pair<int, juce::MidiMessage>>& absEvents)
        {
            while (pos < until)
            {
                const int n = std::min (block, until - pos);
                Events ev;
                for (const auto& e : absEvents)
                    if (e.first >= pos && e.first < pos + n)
                        ev.push_back ({ e.first - pos, e.second });
                call (n, ev);
            }
        }

        int voiceOf (int note) const
        {
            for (size_t i = 0; i < voices.size(); ++i)
                if (voices[i]->getCurrentlyPlayingNote() == note)
                    return (int) i;
            return -1;
        }
    };

    // The closed form: value v0 until the first change; target changes (n0, target).
    std::vector<double> expected (double v0, const std::vector<std::pair<int, double>>& changes, int L, int total)
    {
        std::vector<double> out ((size_t) total, v0);
        double start = v0, target = v0;
        int n0 = -1;
        size_t j = 0;
        for (int n = 0; n < total; ++n)
        {
            if (j < changes.size() && changes[j].first == n)
            {
                start  = n > 0 ? out[(size_t) n - 1] : v0;
                target = changes[j].second;
                n0     = n;
                ++j;
            }
            if (n0 >= 0)
            {
                const int k = (n - n0) / 16 + 1;
                out[(size_t) n] = start + (target - start) * std::min (1.0, 16.0 * (double) k / (double) L);
            }
        }
        return out;
    }

    // Compares a voice's bend with the closed form over [from, to). Returns the first mismatch or -1.
    int firstMismatch (const std::vector<double>& got, const std::vector<double>& want, int from, int to)
    {
        for (int n = from; n < to; ++n)
            if (! juce::exactlyEqual (got[(size_t) n], want[(size_t) n]))
                return n;
        return -1;
    }

    juce::String at (const std::vector<double>& got, const std::vector<double>& want, int n)
    {
        return " at " + juce::String (n) + ": got " + juce::String (got[(size_t) n], 12) + ", want " + juce::String (want[(size_t) n], 12);
    }

    //==========================================================================
    void rampCases()
    {
        // (1) 44.1 kHz (L = 221): bend at 1000 (split), another channel's CC74 at 1060 (split, the
        // segment carries over), a new target at 1100 during the ramp, the same value again at 1150
        // and a note-off at 1200, both during the second ramp (it continues).
        {
            const int total = 4096;
            Rig r (44100.0, total);
            const std::vector<std::pair<int, juce::MidiMessage>> ev {
                { 0, on (2, 60) }, { 1000, pb (2, 12000) }, { 1060, cc (3, 74, 90) }, { 1100, pb (2, 2000) },
                { 1150, pb (2, 2000) }, { 1200, off (2, 60) } };
            r.run (total, 512, ev);
            const int v = 0;
            const auto want = expected (0.0, { { 1000, unit (12000) * 48 }, { 1100, unit (2000) * 48 } }, r.L, total);
            const int m = firstMismatch (r.semi[(size_t) v], want, 0, total);
            check (r.L == 221 && m < 0, "ramp 44.1k: split by another channel, new target mid-ramp, resend, note-off" + (m >= 0 ? at (r.semi[(size_t) v], want, m) : juce::String()));
            check (r.voices[(size_t) v]->isMpeFrozen() && ! r.voices[(size_t) v]->probeMpeRamping(), "ramp 44.1k: the voice is frozen and the ramp ended at its target");
        }
        // (2) 22.05 kHz (L = 110, not a multiple of 16), block 333.
        {
            const int total = 2000;
            Rig r (22050.0, total);
            r.run (total, 333, { { 5, on (5, 64) }, { 700, pb (5, 0) } });
            const auto want = expected (0.0, { { 700, -48.0 } }, r.L, total);
            const int m = firstMismatch (r.semi[0], want, 5, total);
            check (r.L == 110 && m < 0, "ramp 22.05k (L 110)" + (m >= 0 ? at (r.semi[0], want, m) : juce::String()));
        }
        // (3) Early handling: an event at 100 splits the call, a bend at 110 is handled at 100 (n0 = 100).
        {
            const int total = 1024;
            Rig r (44100.0, total);
            r.call (64, { { 0, on (2, 60) } });
            r.call (512, { { 100 - 64, cc (4, 74, 10) }, { 110 - 64, pb (2, 16383) } });
            r.call (448);
            const auto want = expected (0.0, { { 100, 48.0 } }, r.L, total);
            const int m = firstMismatch (r.semi[0], want, 0, total);
            check (m < 0, "ramp: a bend 10 samples after a split is handled at the split (n0 = 100)" + (m >= 0 ? at (r.semi[0], want, m) : juce::String()));
        }
        // (4) An event at position 0 of a call does not split; a bend at position 8 does (n0 = 8 in the call).
        {
            const int total = 1024;
            Rig r (44100.0, total);
            r.call (256, { { 0, on (2, 60) } });
            r.call (512, { { 0, cc (4, 74, 10) }, { 8, pb (2, 4096) } });
            r.call (256);
            const auto want = expected (0.0, { { 256 + 8, unit (4096) * 48 } }, r.L, total);
            const int m = firstMismatch (r.semi[0], want, 0, total);
            check (m < 0, "ramp: event at call position 0, bend at 8 -> n0 = call + 8" + (m >= 0 ? at (r.semi[0], want, m) : juce::String()));
        }
        // (5) Master bend (zone master ch1, range 2) on top of a member bend; a note on the master
        // channel gets the master term only. RPN 0 = 12 on a member channel.
        {
            const int total = 3072;
            Rig r (44100.0, total);
            r.run (total, 256, { { 0, pb (2, 16383) }, { 0, on (2, 60) }, { 0, on (1, 72) }, { 600, pb (1, 0) },
                                 { 1500, cc (3, 101, 0) }, { 1500, cc (3, 100, 0) }, { 1500, cc (3, 6, 12) } });
            const int vm = r.voiceOf (60), vM = r.voiceOf (72);
            const auto wantMember = expected (48.0, { { 600, 46.0 }, { 1500, 12.0 - 2.0 } }, r.L, total);
            const auto wantMaster = expected (0.0, { { 600, -2.0 } }, r.L, total);
            const int m1 = firstMismatch (r.semi[(size_t) vm], wantMember, 0, total);
            const int m2 = firstMismatch (r.semi[(size_t) vM], wantMaster, 0, total);
            check (m1 < 0, "member: bend before the note from sample 0, master -2 at 600, RPN 0 = 12 at 1500" + (m1 >= 0 ? at (r.semi[(size_t) vm], wantMember, m1) : juce::String()));
            check (m2 < 0, "master-channel note: master bend only" + (m2 >= 0 ? at (r.semi[(size_t) vM], wantMaster, m2) : juce::String()));
        }
        // (6) mpe_bend_range 48 -> 24 at block 4: the held voice ramps to half, the released one keeps its semitones.
        {
            const int total = 2048;
            Rig r (44100.0, total);
            r.call (256, { { 0, pb (2, 16383) }, { 0, on (2, 60) }, { 0, pb (3, 0) }, { 0, on (3, 64) }, { 200, off (3, 64) } });
            r.call (256); r.call (256); r.call (256);
            r.synth.setMpe (true, 24);
            r.call (256); r.call (256); r.call (256); r.call (256);
            const int vh = r.voiceOf (60), vr = r.voiceOf (64);
            const auto wantHeld = expected (48.0, { { 1024, 24.0 } }, r.L, total);
            const int m1 = firstMismatch (r.semi[(size_t) vh], wantHeld, 0, total);
            bool keep = vr >= 0;
            for (int n = 0; keep && n < total; ++n)
                keep = std::isnan (r.semi[(size_t) vr][(size_t) n]) || juce::exactlyEqual (r.semi[(size_t) vr][(size_t) n], -48.0);
            check (m1 < 0, "range 48 -> 24: held voice ramps to 24" + (m1 >= 0 ? at (r.semi[(size_t) vh], wantHeld, m1) : juce::String()));
            check (keep, "range 48 -> 24: released voice keeps -48");
        }
        // (7) Sample-rate change 44.1k -> 48k before the note: L = 240 (JUCE stops every voice
        // on a rate change, so no ramp crosses one).
        {
            const int total = 1024;
            Rig r (44100.0, total);
            r.synth.setCurrentPlaybackSampleRate (48000.0);
            r.L = 240;
            r.run (total, 512, { { 0, on (2, 60) }, { 300, pb (2, 10000) } });
            const auto want = expected (0.0, { { 300, unit (10000) * 48 } }, r.L, total);
            const int m = firstMismatch (r.semi[0], want, 0, total);
            check (m < 0, "ramp after a sample-rate change to 48k (L 240)" + (m >= 0 ? at (r.semi[0], want, m) : juce::String()));
        }
        {
            const int total = 2048;
            Rig r (44100.0, total);
            r.synth.setCurrentPlaybackSampleRate (96000.0);
            r.L = 480;
            r.run (total, 512, { { 0, on (2, 60) }, { 300, pb (2, 10000) } });
            const auto want = expected (0.0, { { 300, unit (10000) * 48 } }, r.L, total);
            const int m = firstMismatch (r.semi[0], want, 0, total);
            check (m < 0, "ramp after a sample-rate change to 96k (L 480)" + (m >= 0 ? at (r.semi[0], want, m) : juce::String()));
        }
        // (8) MCM: member RPN 0 = 2, master RPN 0 = 12 and master bend +1; notes on ch10 and ch3
        // with bend +1 (2 + 12 = 14). MCM lower 7 at 1000: ch10 leaves the zone and keeps 14
        // (values from before the MCM); ch3 stays and ramps to 48 + 2 = 50.
        {
            const int total = 2048;
            Rig r (44100.0, total);
            r.run (total, 512, { { 0, cc (2, 101, 0) }, { 0, cc (2, 100, 0) }, { 0, cc (2, 6, 2) },
                                 { 0, cc (1, 101, 0) }, { 0, cc (1, 100, 0) }, { 0, cc (1, 6, 12) },
                                 { 0, pb (1, 16383) }, { 0, pb (10, 16383) }, { 0, on (10, 60) }, { 0, pb (3, 16383) }, { 0, on (3, 64) },
                                 { 1000, cc (1, 101, 0) }, { 1000, cc (1, 100, 6) }, { 1000, cc (1, 6, 7) } });
            const int vOut = r.voiceOf (60), vIn = r.voiceOf (64);
            const auto wantOut = expected (14.0, {}, r.L, total);
            const auto wantIn  = expected (14.0, { { 1000, 50.0 } }, r.L, total);
            const int m1 = firstMismatch (r.semi[(size_t) vOut], wantOut, 0, total);
            const int m2 = firstMismatch (r.semi[(size_t) vIn], wantIn, 0, total);
            check (m1 < 0, "MCM: the voice whose channel left the zone keeps 14 (ranges from before the MCM)" + (m1 >= 0 ? at (r.semi[(size_t) vOut], wantOut, m1) : juce::String()));
            check (m2 < 0, "MCM: the voice still in the zone ramps to the new ranges (50)" + (m2 >= 0 ? at (r.semi[(size_t) vIn], wantIn, m2) : juce::String()));
        }
        // (9) A newer note on the same channel: the older one keeps its semitones when the range
        // changes (48 -> 24 at 1024), the newer one ramps; polyphonic aftertouch still reaches the older.
        {
            const int total = 2048;
            Rig r (44100.0, total);
            const double s48 = unit (12288) * 48;
            r.run (1024, 512, { { 0, pb (2, 12288) }, { 0, on (2, 60) }, { 500, on (2, 64) } });
            r.synth.setMpe (true, 24);
            r.run (total, 512, { { 1500, juce::MidiMessage::aftertouchChange (2, 60, 100) } });
            const int vOld = r.voiceOf (60), vNew = r.voiceOf (64);
            const auto wantOld = expected (s48, {}, r.L, total);
            const auto wantNew = expected (s48, { { 1024, unit (12288) * 24 } }, r.L, total);
            const int m1 = firstMismatch (r.semi[(size_t) vOld], wantOld, 0, total);
            const int m2 = firstMismatch (r.semi[(size_t) vNew], wantNew, 500, total);
            check (m1 < 0, "older note on the channel keeps its semitones after a range change" + (m1 >= 0 ? at (r.semi[(size_t) vOld], wantOld, m1) : juce::String()));
            check (m2 < 0, "newer note on the channel follows the range change" + (m2 >= 0 ? at (r.semi[(size_t) vNew], wantNew, m2) : juce::String()));
            check (r.voices[(size_t) vOld]->describeMpe().contains ("pres=0.7874"), "polyphonic aftertouch reaches the older note");
        }
        // (10) Master CC121 at 800: member bend +48 and master -2 go back to the centre with a ramp.
        {
            const int total = 2048;
            Rig r (44100.0, total);
            r.run (total, 512, { { 0, pb (1, 0) }, { 0, pb (2, 16383) }, { 0, on (2, 60) }, { 800, cc (1, 121, 0) } });
            const auto want = expected (46.0, { { 800, 0.0 } }, r.L, total);
            const int m = firstMismatch (r.semi[0], want, 0, total);
            check (m < 0, "master CC121 ramps the voice back to the centre" + (m >= 0 ? at (r.semi[0], want, m) : juce::String()));
        }
        // (11) MPE switched off at 1024 while the bend ramps (from 1000): the voice is released and
        // finishes the ramp to its target; a later bend (MPE off) does not move it.
        {
            const int total = 2048;
            Rig r (44100.0, total);
            r.run (1024, 512, { { 0, on (2, 60) }, { 1000, pb (2, 16383) } });
            r.synth.setMpe (false, 48);
            r.run (total, 512, { { 1300, pb (2, 0) } });
            const auto want = expected (0.0, { { 1000, 48.0 } }, r.L, total);
            const int m = firstMismatch (r.semi[0], want, 0, total);
            check (m < 0 && r.voices[0]->isMpeFrozen(), "switching off mid-ramp: the released voice finishes its ramp" + (m >= 0 ? at (r.semi[0], want, m) : juce::String()));
        }
        // (12) A steal while every voice ramps: the new note starts at its own initial value.
        {
            const int total = 2048;
            Rig r (44100.0, total);
            std::vector<std::pair<int, juce::MidiMessage>> ev;
            for (int ch = 2; ch <= 16; ++ch)
                ev.push_back ({ 0, on (ch, 40 + ch) });
            ev.push_back ({ 0, on (2, 90) });
            for (int ch = 2; ch <= 16; ++ch)
                ev.push_back ({ 1000, pb (ch, 16383) });
            ev.push_back ({ 1100, on (3, 100) });
            r.run (total, 512, ev);
            const int v = r.voiceOf (100);
            const auto want = expected (48.0, {}, r.L, total);
            const int m = v >= 0 ? firstMismatch (r.semi[(size_t) v], want, 1100, total) : 0;
            check (v >= 0 && m < 0, "steal mid-ramp: the new note has its initial value from its first sample" + (v >= 0 && m >= 0 ? at (r.semi[(size_t) v], want, m) : juce::String()));
        }
    }

    //==========================================================================
    void fmCases()
    {
        // A bend sent before the note: the FM operators start at baseInc x float (factor) on the
        // first sample (checked right after the first 1-sample call); after a ramp, the same with
        // the new factor.
        Rig r (44100.0, 4096, true);
        r.call (16, { { 0, pb (2, 12288) }, { 0, on (2, 60) } });
        const auto& fm = r.voices[0]->probeFmEngine();
        const double s0 = unit (12288) * 48;
        const double f0 = std::exp2 (s0 / 12.0);
        bool ok = juce::exactlyEqual (r.semi[0][0], s0);
        for (int o = 0; o < 4; ++o)
            ok = ok && juce::exactlyEqual (fm.probeOperator (o).getPhaseInc(), fm.probeBaseInc (o) * (double) (float) f0 * 1.0);
        check (ok, "start: bend before the note -> semitones and FM increments from the first sample");
        r.run (2048, 512, { { 1000, pb (2, 4000) } });
        const double s1 = unit (4000) * 48;
        const double s1Exact = s0 + (s1 - s0) * 1.0;
        const double f1 = std::exp2 (s1Exact / 12.0);
        ok = ! r.voices[0]->probeMpeRamping() && juce::exactlyEqual (r.semi[0][2047], s1Exact);
        for (int o = 0; o < 4; ++o)
            ok = ok && juce::exactlyEqual (fm.probeOperator (o).getPhaseInc(), fm.probeBaseInc (o) * (double) (float) f1 * 1.0);
        check (ok, "fm: after the ramp every operator's increment = baseInc x float (factor)");

        // Back to the centre: factor 1, the operators back at baseInc exactly.
        r.run (4096, 512, { { 2500, pb (2, 8192) } });
        ok = juce::exactlyEqual (r.semi[0][4095], 0.0);
        for (int o = 0; o < 4; ++o)
            ok = ok && juce::exactlyEqual (fm.probeOperator (o).getPhaseInc(), fm.probeBaseInc (o));
        check (ok, "fm: bend back to the centre -> increments back to baseInc");
    }

    //==========================================================================
    void osCapCase()
    {
        auto wrapDiff = [] (double x, double y) { const double d = x - y; return std::abs (d - std::round (d)); };
        Rig a (44100.0, 8192, true), b (44100.0, 8192, true);
        const std::vector<std::pair<int, juce::MidiMessage>> ev { { 0, on (2, 60) }, { 1000, pb (2, 16383) }, { 3000, pb (2, 4000) } };
        a.run (1100, 100, ev);
        b.run (1100, 100, ev);
        const int before = b.voices[0]->getFMOsRatio();
        b.voices[0]->setFMOsRatioCap (2);
        a.run (8192, 100, ev);
        b.run (8192, 100, ev);
        double worst = 0.0;
        for (int o = 0; o < 4; ++o)
            worst = std::max (worst, wrapDiff (a.voices[0]->probeFmEngine().probeOperator (o).getPhase(),
                                               b.voices[0]->probeFmEngine().probeOperator (o).getPhase()));
        check (before == 4 && b.voices[0]->getFMOsRatio() == 2 && a.voices[0]->getFMOsRatio() == 4 && worst <= 1.0e-9,
               "oscap: ratio 4 -> 2 at 1100 during the ramp: phase difference " + juce::String (worst, 3) + " cycles (<= 1e-9)");
    }

    //==========================================================================
    void oscPhaseCases()
    {
        struct Case { double sr, factor, startPhase; const char* name; };
        const double justBelow1 = std::nextafter (1.0, 0.0), justAbove1 = std::nextafter (1.0, 2.0);
        // At 44 kHz the factors next to 100 give increments exactly next to 1 (checked below), so the
        // sum 2 - 2^-52 (from 1 - 2^-53, the largest that stays below 2) is reached.
        const double factorBelow = std::nextafter (100.0, 0.0), factorAbove = std::nextafter (100.0, 200.0);
        check (juce::exactlyEqual ((440.0 * factorBelow * 1.0) / 44000.0, justBelow1)
                   && juce::exactlyEqual ((440.0 * factorAbove * 1.0) / 44000.0, justAbove1),
               "oscphase: the factors next to 100 at 44 kHz give increments exactly nextafter (1, 0) and nextafter (1, 2)");
        const std::vector<Case> cases {
            { 44100.0, 0.3 * 44100.0 / 440.0, 0.0, "0.3" },
            { 44100.0, 0.99 * 44100.0 / 440.0, justBelow1, "0.99 from 1 - 2^-53" },
            { 44000.0, factorBelow, justBelow1, "nextafter (1, 0) from 1 - 2^-53" },
            { 44000.0, 100.0, 0.0, "exactly 1.0" },
            { 44000.0, factorAbove, 0.0, "nextafter (1, 2)" },
            { 44100.0, 1.5 * 44100.0 / 440.0, 0.25, "1.5" },
            { 44100.0, 2.0 * 44100.0 / 440.0, 0.0, "2.0" },
            { 44100.0, 4.684 * 44100.0 / 440.0, 0.0, "4.684" },
            { 44100.0, 1000.0 * 44100.0 / 440.0, 0.1, "1000" } };
        for (const auto& c : cases)
        {
            Rig r (c.sr, 10001);
            r.synth.noteOn (1, 69, 0.8f);
            auto* voice = r.voices[(size_t) r.voiceOf (69)];
            voice->setPitchModFactor (c.factor);
            voice->probeSetOscPhase (0, 0, c.startPhase);
            const double inc = (440.0 * c.factor * 1.0) / c.sr;   // the voice's order: base x factor x detune / sr
            double ref = c.startPhase, old = c.startPhase;
            bool same = true, inRange = true, sameAsOld = true;
            for (int n = 0; n < 10000; ++n)
            {
                r.call (1);
                const double s = ref + inc;
                ref = s - std::floor (s);
                double so = old + inc;
                if (so >= 1.0)
                    so -= 1.0;
                old = so;
                const double p = voice->probeOscPhase (0, 0);
                same      = same && juce::exactlyEqual (p, ref);
                inRange   = inRange && p >= 0.0 && p < 1.0;
                sameAsOld = sameAsOld && juce::exactlyEqual (p, old);
            }
            check (same && inRange && (inc >= 1.0 || sameAsOld),
                   juce::String ("oscphase: increment ") + c.name + " (" + juce::String (inc, 17) + "): s - floor (s) every sample"
                       + (inc < 1.0 ? ", and the old formula" : "") + ", always in [0, 1)");
        }
        Rig r (44000.0, 4);
        r.synth.noteOn (1, 69, 0.8f);
        auto* voice = r.voices[(size_t) r.voiceOf (69)];
        voice->setPitchModFactor (100.0);
        voice->probeSetOscPhase (0, 0, justBelow1);
        r.call (1);
        check (juce::exactlyEqual (voice->probeOscPhase (0, 0), 0.0) && juce::exactlyEqual (justBelow1 + 1.0, 2.0),
               "oscphase: increment exactly 1.0 from 1 - 2^-53 gives 0 (the sum rounds to 2.0; the old formula left 1.0)");
    }

    //==========================================================================
    void highBendCase()
    {
        // The voices get a filter here: without coefficients their output is silent.
        struct Case { int note, value; double range; };
        for (const auto& c : { Case { 120, 8300, 48.0 }, Case { 127, 16383, 96.0 } })
        {
            Rig r (44100.0, 2048, true);
            for (auto* v : r.voices)
            {
                v->setPitchEnvAmount (24.0f);
                v->setFilterCoefficients (juce::IIRCoefficients::makeLowPass (44100.0, 18000.0, 0.7));
            }
            juce::MidiBuffer mb;
            if (c.range > 48.0)
                for (int ch : { 1, 2 })
                {
                    mb.addEvent (cc (ch, 101, 0), 0);
                    mb.addEvent (cc (ch, 100, 0), 0);
                    mb.addEvent (cc (ch, 6, 96), 0);
                }
            mb.addEvent (pb (2, c.value), 0);
            if (c.range > 48.0)
                mb.addEvent (pb (1, c.value), 0);
            mb.addEvent (on (2, c.note), 0);

            // The bend held from the start, then moving to half its way while the note sounds.
            float peak = 0.0f, quiet = 1.0f;
            bool own = true, fmOwn = true, inRange = true;
            RdhSynthVoice* voice = nullptr;
            const double whole = unit (c.value) * c.range * (c.range > 48.0 ? 2.0 : 1.0);
            const int    half  = 8192 + (c.value - 8192) / 2;
            const double less  = whole - (unit (c.value) - unit (half)) * c.range;
            for (int k = 0; k < 4; ++k)
            {
                if (k == 2)
                    mb.addEvent (pb (2, half), 0);
                r.buf.clear();
                r.synth.renderNextBlock (r.buf, mb, 0, 512);
                mb.clear();
                voice = r.voices[(size_t) r.voiceOf (c.note)];
                const auto segments = voice->probeTakeSegments();
                own = own && ! segments.empty() && (k != 2 || segments.size() > 2);
                for (const auto& s : segments)
                    own = own && juce::exactlyEqual (s.ratio, std::exp2 (s.semitones / 12.0));
                own = own && std::abs (segments.back().semitones - (k < 2 ? whole : less)) < 1.0e-9;
                const auto& fm = voice->probeFmEngine();
                for (int o = 0; o < 4; ++o)
                {
                    const double inc = fm.probeBaseInc (o) * (double) (float) segments.back().ratio * 1.0;
                    fmOwn = fmOwn && juce::exactlyEqual (fm.probeOperator (o).getPhaseInc(), inc - std::floor (inc));
                }
                const double phase = voice->probeOscPhase (0, 0);
                inRange = inRange && phase >= 0.0 && phase < 1.0;
                const float p = r.buf.getMagnitude (0, 512);
                peak  = std::isfinite (p) ? std::max (peak, p) : std::numeric_limits<float>::infinity();
                quiet = std::min (quiet, p);
            }
            const juce::String what = "high: note " + juce::String (c.note) + ", pitch EG +24, " + juce::String (whole, 2) + " semitones up, then " + juce::String (less, 2) + ": ";
            check (own && inRange, what + "the bend's own factor in every segment, the phase in [0, 1)");
            check (fmOwn, what + "every FM operator's increment = the fraction of baseInc x float (factor)");
            check (quiet > 0.001f && peak <= 0.5f, what + "peak in a block of 512 from " + juce::String (quiet, 4) + " to " + juce::String (peak, 4) + " (heard, and at most 0.5)");
        }
    }

    //==========================================================================
    void denseCase()
    {
        // A bend every 1 ms (44 samples), a 2 Hz sine of +-12 semitones: the largest lag of the
        // bend behind its latest target (printed only).
        const int total = 44100;
        Rig r (44100.0, total);
        std::vector<std::pair<int, juce::MidiMessage>> ev { { 0, on (2, 60) } };
        std::vector<std::pair<int, double>> targets;
        for (int n = 44; n < total; n += 44)
        {
            const int v = 8192 + (int) std::lround (2048.0 * std::sin (2.0 * juce::MathConstants<double>::pi * 2.0 * n / 44100.0));
            ev.push_back ({ n, pb (2, v) });
            targets.push_back ({ n, unit (v) * 48 });
        }
        r.run (total, 512, ev);
        double worst = 0.0;
        size_t j = 0;
        double target = 0.0;
        for (int n = 0; n < total; ++n)
        {
            while (j < targets.size() && targets[j].first <= n)
                target = targets[j++].second;
            if (! std::isnan (r.semi[0][(size_t) n]))
                worst = std::max (worst, std::abs (r.semi[0][(size_t) n] - target));
        }
        info ("dense: bend every 1 ms, 2 Hz +-12 semitones: largest lag behind the latest target " + juce::String (worst, 4) + " semitones");
    }
}

int main()
{
    rampCases();
    fmCases();
    osCapCase();
    oscPhaseCases();
    highBendCase();
    denseCase();
    std::printf ("%d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
