/*
  ==============================================================================
    OfflineRenderer.cpp
    Rd-H Synth — headless preset → WAV renderer.

    Purpose: render a .rdhs preset to a WAV file with no GUI/host, so the DSP
    can be measured objectively (THD, noise spectral slope, regression and CI
    smoke checks). Reuses the real RdhSynthAudioProcessor signal path.

    Usage:
        RdhRender <preset.rdhs> <out.wav> [--note N] [--secs S] [--sr SR] [--vel V]
                  [--preload <preset>] [--dump-params]

    Defaults: note=60 (C4 / MIDI 60), secs=3.0, sr=44100, vel=100.
    The note is held for 60% of the duration, then released, so the tail
    (release stage of every active envelope) is captured.

    --preload <preset> : load this preset first, then the main one — reproduces a
                         running plugin loading presets in sequence (state-
                         pollution check; missing IDs must resolve to defaults).
    --midload <preset> : load this preset while the note is held (at 30% of the
                         duration), then load the main preset again after the
                         note-off (at 80%). Exercises state changes on sounding
                         and released voices.
    --dump-params      : after loading, print "PARAM <id>=<value>" for the
                         compatibility-relevant IDs and exit (no render / WAV).
    --dump-dx7         : print the compiled DX7 algorithm table, one line per
                         algorithm, and exit (no preset needed). Lets a script
                         compare the table with an independent reference.
    --list-params      : print "DEFAULT <id>=<value> hint=<n>" for every parameter
                         of a fresh processor (n = AU version hint) and exit.
    --raw-f32 <path>   : also write the output as interleaved little-endian
                         float32 (stereo) — exact samples for hashing, without
                         24-bit quantisation.
    --notes N --stagger S [--hold H]
                       : instead of the chord, play N notes (note + 3i, clamped
                         to 0..127), note i starting at i*S seconds. Each note
                         is released H seconds after it starts, or at 60% of
                         the duration without --hold. More than 16 held notes
                         make the synthesiser steal voices.
    --state-check      : after loading, save the state, restore it into a fresh
                         processor and compare every parameter and the schema
                         property; prints the saved size and exits (3 = mismatch).
    --dump-voices      : after rendering, print one line per voice: whether a
                         note is assigned, whether any envelope still rings,
                         and every FM operator's ADSR / 4-time-4-level state.
    --event <frac> <id> <value>   (repeatable)
                       : at the start of the block containing sample
                         floor(frac * length), set one parameter (real value)
                         or the state property fmAlgoSchema ("-" removes it).
                         Nothing else is reloaded. Resolution is one block.
                         Special ids (auto reduce tests):
                           simLoad <v>            simulated load of every window
                                                  (negative: off)
                           simLoadByStage <v0,..,v4>  load while stage s is
                                                  applied (takes precedence)
                           reprepare -            prepareToPlay again at the
                                                  same sample rate and block size
    --realtime         : render as a real-time host would. By default the
                         renderer tells the processor it renders offline
                         (setNonRealtime), where auto reduce never acts. With
                         --realtime the simulated load starts at 0, so the
                         machine's own load never reaches the detector.
    --trace-stage      : after every block print "TRACE b=<block> pos=<sample>"
                         and the auto reduce state, each voice's oversampling
                         ratio and note, and fades that began / ended
                         (fadestart=v<voice>@<offset in the block>).
    --midi <frac> noteon|noteoff <note> <vel> / --midi <frac> cc <num> <value>
                       : (repeatable) one MIDI event on channel 1 at sample
                         floor(frac * length). Without --notes the default
                         chord is not played.
  ==============================================================================
*/

#include <JuceHeader.h>
#include "PluginProcessor.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <vector>

namespace
{
    int getIntArg (const juce::ArgumentList& args, juce::StringRef flag, int fallback)
    {
        const int i = args.indexOfOption (flag);
        if (i < 0 || i + 1 >= args.size()) return fallback;
        return args[i + 1].text.getIntValue();
    }

    double getDoubleArg (const juce::ArgumentList& args, juce::StringRef flag, double fallback)
    {
        const int i = args.indexOfOption (flag);
        if (i < 0 || i + 1 >= args.size()) return fallback;
        return args[i + 1].text.getDoubleValue();
    }

    // Load a plain-XML .rdhs/.mss2 into the processor's APVTS, faithfully
    // mirroring PresetManager::loadPresetDialog / setStateInformation:
    //   replaceState(tree)  +  (no rdh_version → force FM/Noise OFF, as the plugin does for v1.x presets).
    // IDs absent from the tree go back to their defaults: JUCE adds a child for
    // each missing ID, and a child without a value takes the default.
    bool loadPreset (RdhSynthAudioProcessor& proc, const juce::File& file)
    {
        std::unique_ptr<juce::XmlElement> xml (juce::XmlDocument::parse (file));
        if (xml == nullptr || ! xml->hasTagName (proc.apvts.state.getType()))
            return false;

        auto tree = juce::ValueTree::fromXml (*xml);
        const bool hasVersionTag = tree.hasProperty ("rdh_version");
        proc.apvts.replaceState (tree);

        if (! hasVersionTag)   // v1.x presets: FM/Noise forced off, as in the plugin
        {
            for (const char* id : { "fm_enable", "noise_enable" })
                if (auto* p = proc.apvts.getParameter (id))
                    p->setValueNotifyingHost (0.0f);
        }
        return true;
    }

    void dumpParams (RdhSynthAudioProcessor& proc)
    {
        // Compatibility-relevant IDs: Phase-2 additions + the v1.x-migration toggles.
        for (const char* id : { "fm_enable", "fm_algorithm", "fm_feedback",
                                "fm_op3_level", "fm_op4_level",
                                "fm_op5_level", "fm_op6_level",
                                "noise_enable", "noise_type",
                                "waveType", "attack", "perf_auto_reduce" })
            std::cout << "PARAM " << id << "="
                      << *proc.apvts.getRawParameterValue (id) << "\n";
        std::cout << "STATE fmAlgoSchema="
                  << proc.apvts.state.getProperty (RdhSynthAudioProcessor::FM_ALGO_SCHEMA_KEY, "(absent)").toString()
                  << "\n";

        // Host save → load into a fresh instance (project save / reopen path).
        juce::MemoryBlock saved;
        proc.getStateInformation (saved);
        RdhSynthAudioProcessor reopened;
        reopened.setStateInformation (saved.getData(), (int) saved.getSize());
        std::cout << "REOPENED fmAlgoSchema="
                  << reopened.apvts.state.getProperty (RdhSynthAudioProcessor::FM_ALGO_SCHEMA_KEY, "(absent)").toString()
                  << " fm_algorithm=" << *reopened.apvts.getRawParameterValue ("fm_algorithm")
                  << " fm_op6_level=" << *reopened.apvts.getRawParameterValue ("fm_op6_level") << "\n";
    }

    // "DX7 <n> edges=<m>><t>,... carriers=<c>,... fb=<op> src=<op>" with 1-based
    // operators (src = the operator whose output is fed back to fb).
    void dumpDx7Table()
    {
        using namespace rdh::synth;
        for (int n = 0; n < NUM_DX7_ALGORITHMS; ++n)
        {
            const auto& a = DX7_ALGORITHMS[n];
            juce::StringArray edges, carriers;
            for (int m = 5; m >= 0; --m)
                for (int t = 5; t >= 0; --t)
                    if (a.modulates (m, t))
                        edges.add (juce::String (m + 1) + ">" + juce::String (t + 1));
            for (int c = 0; c < 6; ++c)
                if (a.isCarrier (c))
                    carriers.add (juce::String (c + 1));
            std::cout << "DX7 " << (n + 1)
                      << " edges="    << edges.joinIntoString (",")
                      << " carriers=" << carriers.joinIntoString (",")
                      << " fb="       << (int) a.feedbackOp + 1
                      << " src="      << a.feedbackSource() + 1 << "\n";
        }
    }
}

namespace
{
    struct NoteEvent { int sample; bool on; int note; };

    struct ParamEvent
    {
        int          sample;
        juce::String id;
        juce::String value;
    };

    // Applies one --event. Parameters take a real (denormalised) value, the
    // schema property a string; "-" removes the property.
    bool isSpecialEventId (const juce::String& id)
    {
        return id == "simLoad" || id == "simLoadByStage" || id == "reprepare";
    }

    bool applyEvent (RdhSynthAudioProcessor& proc, const ParamEvent& e, double sr, int block)
    {
        if (e.id == "reprepare")
        {
            proc.prepareToPlay (sr, block);
            return true;
        }
        if (e.id == "simLoad" || e.id == "simLoadByStage")
        {
           #if RDH_TEST_HOOKS
            if (e.id == "simLoad")
            {
                proc.setSimulatedLoadForTesting (e.value.getDoubleValue());
                return true;
            }
            juce::StringArray parts;
            parts.addTokens (e.value, ",", {});
            if (parts.size() != rdh::synth::AutoReduceController::kNumStages)
            {
                std::cerr << "--event simLoadByStage needs 5 comma-separated values\n";
                return false;
            }
            double v[rdh::synth::AutoReduceController::kNumStages];
            for (int s = 0; s < parts.size(); ++s)
                v[s] = parts[s].getDoubleValue();
            proc.setSimulatedLoadByStageForTesting (v);
            return true;
           #else
            std::cerr << "--event " << e.id << ": this build has no test hooks\n";
            return false;
           #endif
        }
        if (e.id == RdhSynthAudioProcessor::FM_ALGO_SCHEMA_KEY)
        {
            if (e.value == "-")
                proc.apvts.state.removeProperty (RdhSynthAudioProcessor::FM_ALGO_SCHEMA_KEY, nullptr);
            else
                proc.apvts.state.setProperty (RdhSynthAudioProcessor::FM_ALGO_SCHEMA_KEY, e.value, nullptr);
            return true;
        }
        if (auto* p = proc.apvts.getParameter (e.id))
        {
            p->setValueNotifyingHost (p->convertTo0to1 (e.value.getFloatValue()));
            return true;
        }
        std::cerr << "--event: unknown parameter " << e.id << "\n";
        return false;
    }

    bool writeRawFloat32 (const juce::AudioBuffer<float>& buf, const juce::File& file)
    {
        file.deleteFile();
        std::unique_ptr<juce::FileOutputStream> s (file.createOutputStream());
        if (s == nullptr) return false;
        for (int i = 0; i < buf.getNumSamples(); ++i)
            for (int ch = 0; ch < buf.getNumChannels(); ++ch)
                if (! s->writeFloat (buf.getSample (ch, i)))   // little-endian
                    return false;
        s->flush();
        return true;
    }
}

int main (int argc, char* argv[])
{
    juce::ScopedJuceInitialiser_GUI juceInit; // message manager for AudioProcessor

    const juce::ArgumentList args (argc, argv);
    if (args.containsOption ("--dump-dx7"))
    {
        dumpDx7Table();
        return 0;
    }
    if (args.containsOption ("--list-params"))
    {
        RdhSynthAudioProcessor fresh;
        for (auto* p : fresh.getParameters())
            if (auto* rp = dynamic_cast<juce::RangedAudioParameter*> (p))
                std::cout << "DEFAULT " << rp->getParameterID() << "="
                          << juce::String (rp->convertFrom0to1 (rp->getDefaultValue()), 9)
                          << " hint=" << rp->getVersionHint() << "\n";
        return 0;
    }
    if (args.size() < 2)
    {
        std::cerr << "Usage: RdhRender <preset.rdhs> <out.wav> "
                     "[--note N] [--secs S] [--sr SR] [--vel V]\n"
                     "       RdhRender --dump-dx7\n";
        return 1;
    }

    const juce::File presetFile (args[0].resolveAsExistingFile());
    const juce::File outFile    (args[1].resolveAsFile());

    const int    note  = juce::jlimit (0, 127, getIntArg    (args, "--note", 60));
    const int    vel   = juce::jlimit (1, 127, getIntArg    (args, "--vel",  100));
    const double secs  = juce::jmax   (0.1,    getDoubleArg (args, "--secs", 3.0));
    const double sr    = juce::jmax   (8000.0, getDoubleArg (args, "--sr",   44100.0));
    const int    block = juce::jlimit (16, 8192, getIntArg  (args, "--block", 512));
    const int    poly  = juce::jlimit (1, 16,    getIntArg  (args, "--poly",  1)); // polyphonic chord
    const bool   bench = args.containsOption ("--bench");                          // CPU benchmark timing
    const bool   realtime = args.containsOption ("--realtime");
    const bool   trace    = args.containsOption ("--trace-stage");

    if (! presetFile.existsAsFile())
    {
        std::cerr << "Preset not found: " << presetFile.getFullPathName() << "\n";
        return 1;
    }

    RdhSynthAudioProcessor proc;

    // prepareToPlay first so the sample rate is set before the preset load
    // fires parameter updates (ADSR::setParameters asserts sampleRate > 0).
    proc.setPlayConfigDetails (0, 2, sr, block);
    proc.setNonRealtime (! realtime);
    proc.prepareToPlay (sr, block);
   #if RDH_TEST_HOOKS
    if (realtime)
        proc.setSimulatedLoadForTesting (0.0);
   #endif

    // --preload: load a preset first (running-plugin sequence, compatibility check).
    const int   plIdx    = args.indexOfOption ("--preload");
    if (plIdx >= 0 && plIdx + 1 < args.size())
    {
        const juce::File pre (args[plIdx + 1].resolveAsExistingFile());
        if (! loadPreset (proc, pre))
        {
            std::cerr << "Failed to parse --preload preset: "
                      << pre.getFullPathName() << "\n";
            return 1;
        }
    }

    if (! loadPreset (proc, presetFile))
    {
        std::cerr << "Failed to parse preset (root tag must be '"
                  << proc.apvts.state.getType().toString() << "'): "
                  << presetFile.getFullPathName() << "\n";
        return 1;
    }

    if (args.containsOption ("--dump-params"))
    {
        dumpParams (proc);
        proc.releaseResources();
        return 0;
    }

    // --state-check: save the loaded state, restore it into a fresh processor,
    // and compare every parameter and the schema property exactly.
    if (args.containsOption ("--state-check"))
    {
        juce::MemoryBlock saved;
        proc.getStateInformation (saved);
        RdhSynthAudioProcessor reopened;
        reopened.setStateInformation (saved.getData(), (int) saved.getSize());

        int mismatches = 0, count = 0;
        for (auto* p : proc.getParameters())
            if (auto* rp = dynamic_cast<juce::RangedAudioParameter*> (p))
            {
                ++count;
                auto* other = reopened.apvts.getParameter (rp->getParameterID());
                if (other == nullptr || ! juce::exactlyEqual (other->getValue(), rp->getValue()))
                {
                    ++mismatches;
                    std::cout << "MISMATCH " << rp->getParameterID() << "\n";
                }
            }
        const auto schemaA = proc.apvts.state.getProperty (RdhSynthAudioProcessor::FM_ALGO_SCHEMA_KEY, "(absent)").toString();
        const auto schemaB = reopened.apvts.state.getProperty (RdhSynthAudioProcessor::FM_ALGO_SCHEMA_KEY, "(absent)").toString();
        if (schemaA != schemaB) ++mismatches;
        std::cout << "STATE size=" << (int) saved.getSize() << " params=" << count
                  << " mismatches=" << mismatches << " schema=" << schemaB << "\n";
        return mismatches == 0 ? 0 : 3;
    }

    const int totalSamples   = (int) (secs * sr);
    const int noteOffSample  = (int) (totalSamples * 0.6);

    juce::AudioBuffer<float> out (2, totalSamples);
    out.clear();

    // Chord of `poly` distinct notes (spread by 3 semitones), all noteOn at
    // sample 0, all noteOff at 60% — exercises polyphony for the CPU benchmark.
    auto chordNote = [note] (int i) { return juce::jlimit (0, 127, note + i * 3); };

    // --notes: staggered notes replace the chord.
    std::vector<NoteEvent> noteEvents;
    const bool staggered = args.containsOption ("--notes");
    if (staggered)
    {
        const int    count   = juce::jlimit (1, 128, getIntArg (args, "--notes", 1));
        const double stagger = juce::jmax (0.0, getDoubleArg (args, "--stagger", 0.0));
        const bool   hasHold = args.containsOption ("--hold");
        const double hold    = getDoubleArg (args, "--hold", 0.0);
        for (int i = 0; i < count; ++i)
        {
            const int on  = (int) std::llround (i * stagger * sr);
            const int off = hasHold ? on + (int) std::llround (hold * sr) : noteOffSample;
            if (on >= off || on >= totalSamples)
            {
                std::cerr << "--notes: note " << i << " would start at or after its release\n";
                return 1;
            }
            noteEvents.push_back ({ on,  true,  chordNote (i) });
            noteEvents.push_back ({ off, false, chordNote (i) });
        }
        std::stable_sort (noteEvents.begin(), noteEvents.end(),
                          [] (const NoteEvent& a, const NoteEvent& b) { return a.sample < b.sample; });
    }

    // --event: parameter / schema changes at block starts, in time order.
    std::vector<ParamEvent> paramEvents;
    for (int i = 0; i < args.size(); ++i)
        if (args[i] == "--event")
        {
            if (i + 3 >= args.size()) { std::cerr << "--event needs <frac> <id> <value>\n"; return 1; }
            const auto   fracText = args[i + 1].text.trim();
            const double frac     = fracText.getDoubleValue();
            if (fracText.isEmpty() || ! fracText.containsOnly ("0123456789.") || frac < 0.0 || frac >= 1.0)
            {
                std::cerr << "--event: position must be a number in [0, 1), got \"" << fracText << "\"\n";
                return 1;
            }
            if (proc.apvts.getParameter (args[i + 2].text) == nullptr
                && args[i + 2].text != RdhSynthAudioProcessor::FM_ALGO_SCHEMA_KEY
                && ! isSpecialEventId (args[i + 2].text))
            {
                std::cerr << "--event: unknown parameter " << args[i + 2].text << "\n";
                return 1;
            }
            paramEvents.push_back ({ (int) std::floor (frac * totalSamples),
                                     args[i + 2].text, args[i + 3].text });
            i += 3;
        }
    std::stable_sort (paramEvents.begin(), paramEvents.end(),
                      [] (const ParamEvent& a, const ParamEvent& b) { return a.sample < b.sample; });
    size_t nextParamEvent = 0;

    // --midi: single MIDI events at exact sample positions.
    struct MidiEvent { int sample; juce::MidiMessage msg; };
    std::vector<MidiEvent> midiEvents;
    for (int i = 0; i < args.size(); ++i)
        if (args[i] == "--midi")
        {
            if (i + 4 >= args.size()) { std::cerr << "--midi needs <frac> <kind> <a> <b>\n"; return 1; }
            const auto   fracText = args[i + 1].text.trim();
            const double frac     = fracText.getDoubleValue();
            if (fracText.isEmpty() || ! fracText.containsOnly ("0123456789.") || frac < 0.0 || frac >= 1.0)
            {
                std::cerr << "--midi: position must be a number in [0, 1), got \"" << fracText << "\"\n";
                return 1;
            }
            const auto kind = args[i + 2].text;
            const int  a    = juce::jlimit (0, 127, args[i + 3].text.getIntValue());
            const int  b    = juce::jlimit (0, 127, args[i + 4].text.getIntValue());
            juce::MidiMessage m;
            if      (kind == "noteon")  m = juce::MidiMessage::noteOn  (1, a, (juce::uint8) juce::jmax (1, b));
            else if (kind == "noteoff") m = juce::MidiMessage::noteOff (1, a);
            else if (kind == "cc")      m = juce::MidiMessage::controllerEvent (1, a, b);
            else { std::cerr << "--midi: kind must be noteon, noteoff or cc\n"; return 1; }
            midiEvents.push_back ({ (int) std::floor (frac * totalSamples), m });
            i += 4;
        }
    std::stable_sort (midiEvents.begin(), midiEvents.end(),
                      [] (const MidiEvent& a, const MidiEvent& b) { return a.sample < b.sample; });
    const bool chord = ! staggered && midiEvents.empty();

    // --midload: swap presets between blocks, as a host or the preset dialog would.
    juce::File midFile;
    if (const int i = args.indexOfOption ("--midload"); i >= 0 && i + 1 < args.size())
        midFile = args[i + 1].resolveAsExistingFile();
    const int midLoadSample = (int) (totalSamples * 0.3);
    const int reloadSample  = (int) (totalSamples * 0.8);
    bool midLoaded = false, reloaded = false;

    int  pos = 0;
    int  blockIndex = 0;
    bool noteOnSent = false, noteOffSent = false;

    const auto t0 = std::chrono::steady_clock::now();
    while (pos < totalSamples)
    {
        const int n = juce::jmin (block, totalSamples - pos);

        if (midFile.existsAsFile())
        {
            if (! midLoaded && pos >= midLoadSample)
            {
                if (! loadPreset (proc, midFile)) { std::cerr << "Failed to parse --midload preset\n"; return 1; }
                midLoaded = true;
            }
            if (! reloaded && pos >= reloadSample)
            {
                loadPreset (proc, presetFile);
                reloaded = true;
            }
        }

        while (nextParamEvent < paramEvents.size() && paramEvents[nextParamEvent].sample < pos + n)
            if (! applyEvent (proc, paramEvents[nextParamEvent++], sr, block))
                return 1;

        juce::AudioBuffer<float> buf (2, n);
        buf.clear();

        juce::MidiBuffer midi;
        if (staggered)
        {
            for (const auto& e : noteEvents)
                if (e.sample >= pos && e.sample < pos + n)
                    midi.addEvent (e.on ? juce::MidiMessage::noteOn  (1, e.note, (juce::uint8) vel)
                                        : juce::MidiMessage::noteOff (1, e.note),
                                   e.sample - pos);
        }
        for (const auto& e : midiEvents)
            if (e.sample >= pos && e.sample < pos + n)
                midi.addEvent (e.msg, e.sample - pos);
        if (chord)
        {
            if (! noteOnSent)
            {
                for (int i = 0; i < poly; ++i)
                    midi.addEvent (juce::MidiMessage::noteOn (1, chordNote (i), (juce::uint8) vel), 0);
                noteOnSent = true;
            }
            if (! noteOffSent && pos + n > noteOffSample)
            {
                const int off = juce::jlimit (0, n - 1, noteOffSample - pos);
                for (int i = 0; i < poly; ++i)
                    midi.addEvent (juce::MidiMessage::noteOff (1, chordNote (i)), off);
                noteOffSent = true;
            }
        }

        proc.processBlock (buf, midi);

       #if RDH_TEST_HOOKS
        if (trace)
            std::cout << "TRACE b=" << blockIndex << " pos=" << pos << " " << proc.traceAutoReduce() << "\n";
       #endif
        ++blockIndex;

        for (int ch = 0; ch < 2; ++ch)
            out.copyFrom (ch, pos, buf, ch, 0, n);

        pos += n;
    }
    const auto t1 = std::chrono::steady_clock::now();

    // Taken before releaseResources(), which returns auto reduce to stage 0.
    const auto voiceLines = proc.describeVoices();

    proc.releaseResources();

    // A NaN/Inf would be written as an arbitrary integer and pass a peak check.
    for (int ch = 0; ch < out.getNumChannels(); ++ch)
    {
        const float* d = out.getReadPointer (ch);
        for (int i = 0; i < totalSamples; ++i)
            if (! std::isfinite (d[i]))
            {
                std::cerr << "Non-finite sample at " << i << " (channel " << ch << ")\n";
                return 2;
            }
    }

    if (args.containsOption ("--dump-voices"))
        for (const auto& line : voiceLines)
            std::cout << line << "\n";

    if (const int i = args.indexOfOption ("--raw-f32"); i >= 0 && i + 1 < args.size())
        if (! writeRawFloat32 (out, args[i + 1].resolveAsFile()))
        {
            std::cerr << "Cannot write --raw-f32 output\n";
            return 1;
        }

    if (bench)
    {
        const double renderS = std::chrono::duration<double> (t1 - t0).count();
        const double rt      = renderS / secs;                 // <1 = faster than realtime
        // BENCH: realtime factor and equiv. single-core CPU% for this voice count.
        std::cout << "BENCH voices=" << poly
                  << " sr=" << (int) sr << " block=" << block
                  << " audio_s=" << secs
                  << " render_s=" << renderS
                  << " rt_factor=" << rt
                  << " cpu1core_pct=" << (rt * 100.0) << "\n";
        return 0;   // skip WAV write in bench mode
    }

    // --- Write 24-bit WAV ---
    outFile.deleteFile();
    if (const auto r = outFile.getParentDirectory().createDirectory(); r.failed())
    {
        std::cerr << "Cannot create output directory: " << r.getErrorMessage() << "\n";
        return 1;
    }

    juce::WavAudioFormat wav;
    std::unique_ptr<juce::OutputStream> stream (outFile.createOutputStream());
    if (stream == nullptr)
    {
        std::cerr << "Cannot open output file: " << outFile.getFullPathName() << "\n";
        return 1;
    }

    const auto wavOpts = juce::AudioFormatWriterOptions{}
                             .withSampleRate    (sr)
                             .withNumChannels   (2)
                             .withBitsPerSample (24);

    std::unique_ptr<juce::AudioFormatWriter> writer (wav.createWriterFor (stream, wavOpts));
    if (writer == nullptr)
    {
        std::cerr << "Cannot create WAV writer.\n";
        return 1;
    }
    writer->writeFromAudioSampleBuffer (out, 0, out.getNumSamples());
    writer.reset();   // flush

    std::cout << "Rendered " << presetFile.getFileName()
              << " -> " << outFile.getFullPathName()
              << "  (note " << note << ", " << secs << "s @ " << (int) sr << "Hz)\n";
    return 0;
}
