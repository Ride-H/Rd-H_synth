/*
  ==============================================================================
    OfflineRenderer.cpp
    Rd-H Synth — headless preset → WAV renderer.

    Purpose: render a .rdhs preset to a WAV file with no GUI/host, so the DSP
    can be measured objectively (THD, noise spectral slope, regression and CI
    smoke checks). Reuses the real RdhSynthAudioProcessor signal path.

    Usage:
        RdhRender <preset.rdhs> <out.wav> [--note N] [--secs S] [--sr SR] [--vel V]
                  [--preload <preset>] [--set <id> <value>]... [--builtin <n>]
                  [--dump-params]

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
    --set <id> <value> : (repeatable) after the preset file, set one parameter
                         (real value, inside its range) directly. The MPE
                         settings are not kept here: --set changes them like
                         any other parameter. --set and --builtin act once,
                         after the first load: the reloads of --midload replace
                         them (except mpe_enable / mpe_bend_range, kept).
    --builtin <n>      : after the file and --set, load built-in preset n (as
                         the FACTORY cards do) and print "BUILTIN <n> <name>".
                         IDs the built-in does not write keep the file's values.
                         A number outside the list stops with an error, before
                         any output.
    --dump-params      : after loading (file, --set, --builtin), print
                         "PARAM <id>=<value>" for the IDs that compatibility
                         and the built-in presets touch (the Phase-2 additions,
                         the v1.x migration toggles, perf_auto_reduce, the MPE
                         settings and the 80 Mod Matrix slot fields) and exit
                         (no render / WAV).
    --trace-builtin    : (test builds) print every parameter --builtin writes,
                         in order ("BUILTINWRITE <id>=<value>").
    --dump-dx7         : print the compiled DX7 algorithm table, one line per
                         algorithm, and exit (no preset needed). Lets a script
                         compare the table with an independent reference.
    --list-params      : print "DEFAULT <id>=<value> hint=<n>" for every parameter,
                         then "CHOICES <id>=<a>|<b>|..." for every choice
                         parameter and "SUPPORTS_MPE <0|1>",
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
                           reprepare <rate>:<block>  prepareToPlay for another
                                                  rate or block size (the file
                                                  and the blocks drawn keep the
                                                  command's)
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
    --midi2 <pos> <ch> noteon|noteoff|cc|pb|cp|pat <a> <b>
                       : (repeatable) one MIDI event on channel <ch> (1-16).
                         <pos> is @<sample> or a fraction in [0, 1).
                         noteon/noteoff: note, velocity. cc: number, value.
                         pb: 14-bit value 0-16383 (<b> ignored). cp: channel
                         pressure (<b> ignored). pat: note, pressure.
    --rpn <pos> <ch> <number> <msb> <lsb|->
    --nrpn <pos> <ch> <number> <msb> <lsb|->
                       : (repeatable) a registered / non-registered parameter
                         change: CC101/100 (or 99/98) selecting <number>
                         (0-16383), then CC6 = <msb> and, unless "-", CC38 =
                         <lsb>.
                         --midi, --midi2, --rpn and --nrpn events at the same
                         sample keep their command-line order (after --notes
                         events at that sample).
    --pb-sweep <every> <first-ch> <last-ch>
                       : a pitch bend on each channel first-ch..last-ch at
                         every <every>-th sample (from sample <every>), value
                         8192 + int (4000 * ((k mod 64) / 32 - 1)) for the k-th
                         time (k from 0), made block by block (CPU measurement
                         of dense bends without a long event list). Without
                         --notes the default chord is not played.
    --force-segments   : (test builds) every voice draws in segments even with a
                         constant pitch factor (the bit-exact check of that path).
    --trace-mpe        : (test builds) after every block print "MPE b=<block>
                         pos=<sample>", the MPE zones and channel table, and
                         each voice's MPE state.
    --count-alloc      : (test builds) print "ALLOC process_block=<n>", the
                         number of heap allocations (malloc / calloc / realloc /
                         new, via the default malloc zone) made inside
                         processBlock.
    Preset switching (test builds). --preload and --midload are marked as
    preset loads, as the plugin's preset dialog does. The loads below happen
    at the first block from 30% of the length (as --midload, without the reload):
    --midbuiltin <n>   : the built-in preset n, by the plugin's FACTORY path.
    --midstate <file>  : the preset file as a host state (setStateInformation:
                         the saved MPE settings are taken, not kept).
    --midaimatch <wave> <cutoff> <reso> <attack> <decay> <sustain> <release>
                       : AI MATCH's apply of these seven values.
    --midload-split <preset> <ms>
                       : begin a load, write the first half of the preset's
                         parameters, then after <ms> write the rest and end it.
    --load-during-read <preset> <ms>
                       : begin a load inside the parameter read (after the
                         oscillators and the pitch envelope, before the cutoff,
                         the volume and the amp envelope) and write all the
                         preset's parameters there; end it after <ms>.
    --load-begin-only <preset>
                       : begin a load and write the parameters, never end it
                         (with --load-end-at <ms>: end it after <ms>).
    --trace-fade       : after every block print "FADE b=<block> pos=<sample>"
                         and the switch state (state at the block start, fade
                         position, generation / load count read twice, commit),
                         and "LOADTIME <kind> us=<n>" for each load made
                         between blocks (wall time of the load call).
    --fade-gain-off    : compute the fade but do not apply it.
    --fade-gain-f32 <file>
                       : write every sample's fade gain (1 outside fades) as
                         raw float32.
    --trace-voice-params : after the render print "VSET <i> ..." per voice: the
                         settings each voice holds.
    --noise-seed <n>   : seed voice i's noise generator with n + i.
    --test-load-at <ms>: start the test load above <ms> after 30% of the length
                         (its <ms> end times count from there).
    --prepare-at <ms>  : call prepareToPlay again (same rate and block) at the
                         first block from <ms> after 30% of the length.
    --ramp <id> <from> <to> <t0> <t1>
                       : at every block start from <t0> to <t1> seconds, set the
                         parameter to the straight line from <from> to <to>
                         (the last value once after <t1>; repeatable).
    --block-pattern <n,n,...>
                       : the block lengths cycle through the list (1..8192;
                         prepared with the longest).
    --trace-ramp       : after every block print "RAMP b=<block> pos=<sample>"
                         and the parameter-change moves (volume glide, legacy
                         filter move, each voice's corrections and filter move).
    --trace-release    : after every block print "RELB b=<block> pos=<sample>",
                         then each voice's envelopes that are not idle after
                         the block's parameters ("REL ..."), those the block's
                         parameters stopped ("RELSTOP ..."), what decides
                         whether they are heard ("AUD ...") and the note-offs
                         in the block ("RELOFF pos=<sample> ...": the end of the
                         part of the block drawn before the note-off, which is
                         the event's sample unless JUCE drew events closer
                         than its minimum sub-block together).
    --trace-lfo-filter : after every block print "LFT b=<block> pos=<sample>",
                         then what decides whether an LFO moves the filter
                         ("LFB ...": each LFO before it advances as depth, Hz,
                         wave, phase offset, phase, increment per sample and
                         held value; the instance sources; cutoff, resonance
                         and sample rate; every slot as source:dest:amount:
                         curve:enable), each voice's entries and exits ("LFE
                         v=<voice> pos=<block start> start | enter | exit" for
                         the LFO, "fstart | fenter | fexit" for the filter
                         envelope, "fhold" where its amount left 0 on a
                         sounding note and "hsvf | hdf1" where such a start
                         changes to the state-variable filter and back (pos: the
                         sample), "first": the note's first sample there,
                         "landed": back on the normal path within the call that
                         ends at pos), a base cutoff set at a note start ("LFN
                         from= to="), a filter envelope reset at the end of a
                         voice ("LFX st=<stage> val="), what puts a voice on the
                         envelope's filter ("LFP famt=<amount> path=<voice
                         filter path on> zero=<switched at zero> cut=<cutoff>"),
                         joins at a block boundary ("LFC v=<voice> pos=<grid>
                         dF=<log2> dQ=<log2>"), the values looked ahead at each
                         multiple of 16 for the point 16 samples on, the values
                         at an entry, at a rate change and every 4 samples while
                         the filter envelope starts or moves fast ("LFG v=<voice>
                         pos=<point> f=<cutoff> q=<resonance> fq=<with the
                         envelope and corrections> qq=<...> fine=<sum of 1: the
                         envelope starts, 2: it moves fast, 4: every 2 samples>"),
                         the midpoint coefficients ("LFM v=<voice> pos=<sample>
                         g= k= a1= a2= a3="), then each voice at the
                         block end ("LFV v=<voice> act=<sounding> on=<on the LFO
                         path> fe=<on the filter envelope's> he=<in a start
                         from amount 0>").
  ==============================================================================
*/

#include <JuceHeader.h>
#include "PluginProcessor.h"
#include "be/PresetManager.h"
#include "ParameterMapper.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <vector>

#if RDH_TEST_HOOKS
 #include <atomic>
 #include <cstdint>
 #include <malloc/malloc.h>
 #include <sys/mman.h>
 #include <unistd.h>

// --count-alloc: wraps the default malloc zone, through which malloc, calloc,
// realloc, operator new and JUCE's HeapBlock all allocate. Only allocations
// made while a CountScope is alive (inside processBlock) are counted.
namespace rdh_alloc
{
    std::atomic<long long> count { 0 };
    thread_local bool counting = false;
    malloc_zone_t original {};

    inline void note() noexcept
    {
        if (counting)
            count.fetch_add (1, std::memory_order_relaxed);
    }

    static void* zoneMalloc   (malloc_zone_t* z, size_t n)                    { note(); return original.malloc (z, n); }
    static void* zoneCalloc   (malloc_zone_t* z, size_t num, size_t n)        { note(); return original.calloc (z, num, n); }
    static void* zoneValloc   (malloc_zone_t* z, size_t n)                    { note(); return original.valloc (z, n); }
    static void* zoneRealloc  (malloc_zone_t* z, void* p, size_t n)           { note(); return original.realloc (z, p, n); }
    static void* zoneMemalign (malloc_zone_t* z, size_t align, size_t n)      { note(); return original.memalign (z, align, n); }
    static unsigned zoneBatchMalloc (malloc_zone_t* z, size_t n, void** out, unsigned num)
    {
        note();
        return original.batch_malloc (z, n, out, num);
    }

    // Swaps the default zone's allocation functions for counting wrappers
    // (the zone structure is read-only, so its page is made writable for the
    // swap). Returns false if that fails; then nothing is counted.
    static bool install() noexcept
    {
        auto* zone = malloc_default_zone();
        if (zone == nullptr || zone->malloc == nullptr)
            return false;
        original = *zone;
        const auto page  = (std::uintptr_t) sysconf (_SC_PAGESIZE);
        const auto first = (std::uintptr_t) zone & ~(page - 1);
        const auto last  = ((std::uintptr_t) zone + sizeof (malloc_zone_t) + page - 1) & ~(page - 1);
        if (mprotect ((void*) first, last - first, PROT_READ | PROT_WRITE) != 0)
            return false;
        zone->malloc  = zoneMalloc;
        zone->calloc  = zoneCalloc;
        zone->valloc  = zoneValloc;
        zone->realloc = zoneRealloc;
        if (zone->version >= 5 && original.memalign != nullptr)
            zone->memalign = zoneMemalign;
        if (original.batch_malloc != nullptr)
            zone->batch_malloc = zoneBatchMalloc;
        mprotect ((void*) first, last - first, PROT_READ);
        return true;
    }

    struct CountScope
    {
        explicit CountScope (bool on) noexcept : active (on) { if (active) counting = true; }
        ~CountScope() { if (active) counting = false; }
        bool active;
    };
}
#endif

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

        // As the plugin's preset dialog: one marked load through the shared
        // loader (MPE settings kept, v1.x migration).
        const ScopedPresetLoad load (&proc);
        PresetManager::applyStateTree (proc.apvts, juce::ValueTree::fromXml (*xml), true);
        return true;
    }

    // The PARAM children of a preset file, in file order (test loads that
    // write parameters one by one instead of replacing the state).
    struct ParamValue { juce::String id; float value; };
   #if RDH_TEST_HOOKS
    std::vector<ParamValue> readPresetParams (const juce::File& file)
    {
        std::vector<ParamValue> v;
        if (std::unique_ptr<juce::XmlElement> xml (juce::XmlDocument::parse (file)); xml != nullptr)
            for (auto* c : xml->getChildWithTagNameIterator ("PARAM"))
                v.push_back ({ c->getStringAttribute ("id"), (float) c->getDoubleAttribute ("value") });
        return v;
    }

    void writeParams (RdhSynthAudioProcessor& proc, const std::vector<ParamValue>& v, size_t from, size_t to)
    {
        for (size_t i = from; i < to && i < v.size(); ++i)
            if (auto* p = proc.apvts.getParameter (v[i].id))
                p->setValueNotifyingHost (p->convertTo0to1 (v[i].value));
    }
   #endif

    void dumpParams (RdhSynthAudioProcessor& proc)
    {
        // Compatibility-relevant IDs: Phase-2 additions + the v1.x-migration toggles.
        juce::StringArray ids { "fm_enable", "fm_algorithm", "fm_feedback",
                                "fm_op3_level", "fm_op4_level",
                                "fm_op5_level", "fm_op6_level",
                                "noise_enable", "noise_type",
                                "waveType", "attack", "perf_auto_reduce",
                                "mpe_enable", "mpe_bend_range" };
        for (int s = 0; s < 16; ++s)
            for (const char* field : { "source", "dest", "amount", "curve", "enable" })
                ids.add ("mod_slot" + juce::String (s) + "_" + field);
        for (const auto& id : ids)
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
            if (e.value != "-")
            {
                sr    = e.value.upToFirstOccurrenceOf (":", false, false).getDoubleValue();
                block = e.value.fromFirstOccurrenceOf (":", false, false).getIntValue();
                if (sr < 1000.0 || block < 1)
                {
                    std::cerr << "--event reprepare needs - or <rate>:<block>\n";
                    return false;
                }
            }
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
        for (auto* p : fresh.getParameters())
            if (auto* cp = dynamic_cast<juce::AudioParameterChoice*> (p))
                std::cout << "CHOICES " << cp->getParameterID() << "=" << cp->choices.joinIntoString ("|") << "\n";
        std::cout << "SUPPORTS_MPE " << (fresh.supportsMPE() ? 1 : 0) << "\n";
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
    std::vector<int> blockPattern;   // --block-pattern (test builds)
   #if RDH_TEST_HOOKS
    for (int i = 0; i + 1 < args.size(); ++i)
    {
        if (args[i] != "--block-pattern")
            continue;
        juce::StringArray parts;
        parts.addTokens (args[i + 1].text, ",", {});
        for (const auto& s : parts)
        {
            const int v = s.trim().getIntValue();
            if (v < 1 || v > 8192) { std::cerr << "--block-pattern: lengths must be 1..8192\n"; return 1; }
            blockPattern.push_back (v);
        }
        if (blockPattern.empty()) { std::cerr << "--block-pattern needs lengths\n"; return 1; }
    }
   #endif
    const int prepBlock = blockPattern.empty() ? block : *std::max_element (blockPattern.begin(), blockPattern.end());
    const int    poly  = juce::jlimit (1, 16,    getIntArg  (args, "--poly",  1)); // polyphonic chord
    const bool   bench = args.containsOption ("--bench");                          // CPU benchmark timing
    const bool   realtime = args.containsOption ("--realtime");
    const bool   trace    = args.containsOption ("--trace-stage");
    const bool   traceMpe = args.containsOption ("--trace-mpe");
    const bool   forceSegments = args.containsOption ("--force-segments");
    const bool   countAlloc = args.containsOption ("--count-alloc");
   #if RDH_TEST_HOOKS
    if (countAlloc && ! rdh_alloc::install()) { std::cerr << "--count-alloc: cannot wrap the default malloc zone\n"; return 1; }
   #else
    if (countAlloc) { std::cerr << "--count-alloc needs a test build (RDH_TEST_HOOKS)\n"; return 1; }
    if (forceSegments) { std::cerr << "--force-segments needs a test build (RDH_TEST_HOOKS)\n"; return 1; }
    juce::ignoreUnused (trace, traceMpe);
   #endif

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
    proc.prepareToPlay (sr, prepBlock);
   #if RDH_TEST_HOOKS
    if (realtime)
        proc.setSimulatedLoadForTesting (0.0);
    if (forceSegments)
        proc.setMpeForceSegments (true);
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

    // --set: parameters set directly after the file (repeatable).
    for (int i = 0; i < args.size(); ++i)
        if (args[i] == "--set")
        {
            if (i + 2 >= args.size()) { std::cerr << "--set needs <id> <value>\n"; return 1; }
            const auto id = args[i + 1].text;
            const auto valueText = args[i + 2].text.trim();
            auto* p = proc.apvts.getParameter (id);
            if (p == nullptr) { std::cerr << "--set: unknown parameter " << id << "\n"; return 1; }
            // A plain decimal number inside the parameter's range: nothing is clamped silently.
            const auto body = valueText.startsWithChar ('-') ? valueText.substring (1) : valueText;
            const bool numeric = body.isNotEmpty() && body.containsOnly ("0123456789.") && body.containsAnyOf ("0123456789")
                              && body.indexOfChar ('.') == body.lastIndexOfChar ('.') && body.length() <= 12;
            const auto range = p->getNormalisableRange();
            const float value = valueText.getFloatValue();
            if (! numeric || value < range.start || value > range.end)
            {
                std::cerr << "--set: " << id << " needs a number in [" << range.start << ", " << range.end << "], got \"" << valueText << "\"\n";
                return 1;
            }
            p->setValueNotifyingHost (p->convertTo0to1 (value));
            i += 2;
        }

    // --builtin: a built-in preset after the file and --set.
    if (const int bi = args.indexOfOption ("--builtin"); bi >= 0)
    {
        const auto text = bi + 1 < args.size() ? args[bi + 1].text.trim() : juce::String();
        const int n = text.getIntValue();
        if (text.isEmpty() || ! text.containsOnly ("0123456789") || text.length() > 2
            || n < 0 || n >= PresetManager::getNumBuiltinPresets())
        {
            std::cerr << "--builtin: number must be 0-" << (PresetManager::getNumBuiltinPresets() - 1) << ", got \"" << text << "\"\n";
            return 1;
        }
        PresetManager pm (proc.apvts, &proc);
       #if RDH_TEST_HOOKS
        juce::StringArray writes;
        if (args.containsOption ("--trace-builtin"))
            PresetManager::writeLog = &writes;
       #endif
        pm.loadBuiltinPreset (n);
       #if RDH_TEST_HOOKS
        PresetManager::writeLog = nullptr;
        for (const auto& w : writes)
            std::cout << "BUILTINWRITE " << w << "\n";
       #endif
        std::cout << "BUILTIN " << n << " " << PresetManager::getBuiltinPresetName (n) << "\n";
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

    // --ramp (test builds): a parameter moved along a straight line, set at
    // every block start in [t0, t1] and once more after t1.
    struct Ramp { juce::String id; float from, to; int s0, s1; bool done = false; };
    std::vector<Ramp> ramps;
   #if RDH_TEST_HOOKS
    for (int i = 0; i < args.size(); ++i)
        if (args[i] == "--ramp")
        {
            if (i + 5 >= args.size()) { std::cerr << "--ramp needs <id> <from> <to> <t0> <t1>\n"; return 1; }
            if (proc.apvts.getParameter (args[i + 1].text) == nullptr) { std::cerr << "--ramp: unknown parameter " << args[i + 1].text << "\n"; return 1; }
            Ramp r { args[i + 1].text, args[i + 2].text.getFloatValue(), args[i + 3].text.getFloatValue(),
                     (int) std::floor (args[i + 4].text.getDoubleValue() * sr), (int) std::floor (args[i + 5].text.getDoubleValue() * sr) };
            if (r.s1 <= r.s0) { std::cerr << "--ramp: <t1> must be after <t0>\n"; return 1; }
            ramps.push_back (r);
            i += 5;
        }
   #endif

    // --midi / --midi2 / --rpn / --nrpn: single MIDI events at exact sample
    // positions, kept in command-line order within a sample.
    struct MidiEvent { int sample; juce::MidiMessage msg; };
    std::vector<MidiEvent> midiEvents;

    // <pos> of --midi2/--rpn/--nrpn: "@<sample>" (0 <= sample < length) or a fraction in [0, 1).
    auto parsePos = [totalSamples] (const juce::String& text, const char* opt, int& sample) -> bool
    {
        const auto t = text.trim();
        if (t.startsWithChar ('@'))
        {
            const auto digits = t.substring (1);
            if (digits.isEmpty() || ! digits.containsOnly ("0123456789") || digits.length() > 9
                || digits.getIntValue() >= totalSamples)
            {
                std::cerr << opt << ": position @<sample> must be in [0, " << totalSamples << "), got \"" << t << "\"\n";
                return false;
            }
            sample = digits.getIntValue();
            return true;
        }
        const double frac = t.getDoubleValue();
        if (t.isEmpty() || ! t.containsOnly ("0123456789.") || frac < 0.0 || frac >= 1.0)
        {
            std::cerr << opt << ": position must be @<sample> or a number in [0, 1), got \"" << t << "\"\n";
            return false;
        }
        sample = (int) std::floor (frac * totalSamples);
        return true;
    };
    // Integer argument in [lo, hi]; anything else is an error (no silent clamping).
    auto parseInt = [] (const juce::String& text, int lo, int hi, const char* opt, const char* what, int& value) -> bool
    {
        const auto t = text.trim();
        if (t.isEmpty() || ! t.containsOnly ("0123456789") || t.length() > 9
            || t.getIntValue() < lo || t.getIntValue() > hi)
        {
            std::cerr << opt << ": " << what << " must be an integer in [" << lo << ", " << hi << "], got \"" << t << "\"\n";
            return false;
        }
        value = t.getIntValue();
        return true;
    };

    for (int i = 0; i < args.size(); ++i)
    {
        if (args[i] == "--midi2")
        {
            if (i + 5 >= args.size()) { std::cerr << "--midi2 needs <pos> <ch> <kind> <a> <b>\n"; return 1; }
            int sample = 0, ch = 0, a = 0, b = 0;
            const auto kind = args[i + 3].text;
            const int aMax = (kind == "pb") ? 16383 : 127;
            if (! parsePos (args[i + 1].text, "--midi2", sample)
                || ! parseInt (args[i + 2].text, 1, 16, "--midi2", "channel", ch)
                || ! parseInt (args[i + 4].text, 0, aMax, "--midi2", "first value", a)
                || ! parseInt (args[i + 5].text, 0, 127, "--midi2", "second value", b))
                return 1;
            juce::MidiMessage m;
            if      (kind == "noteon")  m = juce::MidiMessage::noteOn  (ch, a, (juce::uint8) juce::jmax (1, b));
            else if (kind == "noteoff") m = juce::MidiMessage::noteOff (ch, a, (juce::uint8) b);
            else if (kind == "cc")      m = juce::MidiMessage::controllerEvent (ch, a, b);
            else if (kind == "pb")      m = juce::MidiMessage::pitchWheel (ch, a);
            else if (kind == "cp")      m = juce::MidiMessage::channelPressureChange (ch, a);
            else if (kind == "pat")     m = juce::MidiMessage::aftertouchChange (ch, a, b);
            else { std::cerr << "--midi2: kind must be noteon, noteoff, cc, pb, cp or pat\n"; return 1; }
            midiEvents.push_back ({ sample, m });
            i += 5;
            continue;
        }
        if (args[i] == "--rpn" || args[i] == "--nrpn")
        {
            const bool nrpn = args[i] == "--nrpn";
            const char* opt = nrpn ? "--nrpn" : "--rpn";
            if (i + 5 >= args.size()) { std::cerr << opt << " needs <pos> <ch> <number> <msb> <lsb|->\n"; return 1; }
            int sample = 0, ch = 0, number = 0, msb = 0, lsb = -1;
            if (! parsePos (args[i + 1].text, opt, sample)
                || ! parseInt (args[i + 2].text, 1, 16, opt, "channel", ch)
                || ! parseInt (args[i + 3].text, 0, 16383, opt, "number", number)
                || ! parseInt (args[i + 4].text, 0, 127, opt, "msb", msb))
                return 1;
            if (args[i + 5].text.trim() != "-" && ! parseInt (args[i + 5].text, 0, 127, opt, "lsb", lsb))
                return 1;
            midiEvents.push_back ({ sample, juce::MidiMessage::controllerEvent (ch, nrpn ? 99 : 101, number >> 7) });
            midiEvents.push_back ({ sample, juce::MidiMessage::controllerEvent (ch, nrpn ? 98 : 100, number & 127) });
            midiEvents.push_back ({ sample, juce::MidiMessage::controllerEvent (ch, 6, msb) });
            if (lsb >= 0)
                midiEvents.push_back ({ sample, juce::MidiMessage::controllerEvent (ch, 38, lsb) });
            i += 5;
            continue;
        }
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
    }
    std::stable_sort (midiEvents.begin(), midiEvents.end(),
                      [] (const MidiEvent& a, const MidiEvent& b) { return a.sample < b.sample; });
    int sweepEvery = 0, sweepFirst = 0, sweepLast = 0;
    if (const int i = args.indexOfOption ("--pb-sweep"); i >= 0)
    {
        if (i + 3 >= args.size()
            || ! parseInt (args[i + 1].text, 1, 1000000, "--pb-sweep", "every", sweepEvery)
            || ! parseInt (args[i + 2].text, 1, 16, "--pb-sweep", "first channel", sweepFirst)
            || ! parseInt (args[i + 3].text, sweepFirst, 16, "--pb-sweep", "last channel", sweepLast))
        {
            std::cerr << "--pb-sweep needs <every> <first-ch> <last-ch>\n";
            return 1;
        }
    }
    const bool chord = ! staggered && midiEvents.empty() && sweepEvery == 0;

    // --midload: swap presets between blocks, as a host or the preset dialog would.
    juce::File midFile;
    if (const int i = args.indexOfOption ("--midload"); i >= 0 && i + 1 < args.size())
        midFile = args[i + 1].resolveAsExistingFile();
    const int midLoadSample = (int) (totalSamples * 0.3);
    const int reloadSample  = (int) (totalSamples * 0.8);
    bool midLoaded = false, reloaded = false;

    // Preset-switch test loads (test builds), at the first block from midLoadSample.
    enum class TestLoad { none, builtin, state, aimatch, split, duringRead, beginOnly };
    TestLoad testLoad = TestLoad::none;
    std::vector<ParamValue> testParams;
    juce::File testFile;
    int  testBuiltin = 0, testEndSample = -1;
    MappedParameters testMatch {};
    bool testBegun = false, testEnded = false, hookFired = false, prepared = false;
    int  testStartSample = midLoadSample, prepareSample = -1;
    std::vector<float> fadeGains;
    const bool traceFade = args.containsOption ("--trace-fade");
   #if RDH_TEST_HOOKS
    const bool traceRamp = args.containsOption ("--trace-ramp");
    const bool traceRelease = args.containsOption ("--trace-release");
    if (traceRelease)
        proc.setReleaseTraceForTesting (true);
    const bool traceLfoFilter = args.containsOption ("--trace-lfo-filter");
    if (traceLfoFilter)
        proc.setLfoTraceForTesting (true);
   #endif
   #if RDH_TEST_HOOKS
    if (const int i = args.indexOfOption ("--test-load-at"); i >= 0 && i + 1 < args.size())
        testStartSample = midLoadSample + (int) std::lround (args[i + 1].text.getDoubleValue() * sr / 1000.0);
    if (const int i = args.indexOfOption ("--prepare-at"); i >= 0 && i + 1 < args.size())
        prepareSample = midLoadSample + (int) std::lround (args[i + 1].text.getDoubleValue() * sr / 1000.0);
    auto msArg = [&] (int i) { return testStartSample + (int) std::lround (args[i].text.getDoubleValue() * sr / 1000.0); };
    if (const int i = args.indexOfOption ("--midbuiltin"); i >= 0 && i + 1 < args.size())
        { testLoad = TestLoad::builtin; testBuiltin = args[i + 1].text.getIntValue(); }
    if (const int i = args.indexOfOption ("--midstate"); i >= 0 && i + 1 < args.size())
        { testLoad = TestLoad::state; testFile = args[i + 1].resolveAsExistingFile(); }
    if (const int i = args.indexOfOption ("--midaimatch"); i >= 0 && i + 7 < args.size())
    {
        testLoad = TestLoad::aimatch;
        testMatch = { args[i + 1].text.getIntValue(), (float) args[i + 2].text.getDoubleValue(), (float) args[i + 3].text.getDoubleValue(),
                      (float) args[i + 4].text.getDoubleValue(), (float) args[i + 5].text.getDoubleValue(),
                      (float) args[i + 6].text.getDoubleValue(), (float) args[i + 7].text.getDoubleValue(), 60 };
    }
    if (const int i = args.indexOfOption ("--midload-split"); i >= 0 && i + 2 < args.size())
        { testLoad = TestLoad::split; testParams = readPresetParams (args[i + 1].resolveAsExistingFile()); testEndSample = msArg (i + 2); }
    if (const int i = args.indexOfOption ("--load-during-read"); i >= 0 && i + 2 < args.size())
        { testLoad = TestLoad::duringRead; testParams = readPresetParams (args[i + 1].resolveAsExistingFile()); testEndSample = msArg (i + 2); }
    if (const int i = args.indexOfOption ("--load-begin-only"); i >= 0 && i + 1 < args.size())
    {
        testLoad = TestLoad::beginOnly;
        testParams = readPresetParams (args[i + 1].resolveAsExistingFile());
        if (const int e = args.indexOfOption ("--load-end-at"); e >= 0 && e + 1 < args.size())
            testEndSample = msArg (e + 1);
    }
    if (args.containsOption ("--fade-gain-off"))
        proc.setPresetSwitchGainOffForTesting (true);
    if (args.indexOfOption ("--fade-gain-f32") >= 0)
        proc.setPresetSwitchGainLogForTesting (&fadeGains);
    if (const int i = args.indexOfOption ("--noise-seed"); i >= 0 && i + 1 < args.size())
        proc.seedNoiseForTesting ((std::uint64_t) args[i + 1].text.getLargeIntValue());
    PresetManager testPresets (proc.apvts, &proc);
   #else
    if (traceFade || args.containsOption ("--fade-gain-off") || args.indexOfOption ("--fade-gain-f32") >= 0
        || args.containsOption ("--midbuiltin") || args.containsOption ("--midstate") || args.containsOption ("--midaimatch")
        || args.containsOption ("--midload-split") || args.containsOption ("--load-during-read")
        || args.containsOption ("--load-begin-only") || args.containsOption ("--trace-voice-params") || args.containsOption ("--noise-seed")
        || args.containsOption ("--test-load-at") || args.containsOption ("--prepare-at")
        || args.containsOption ("--ramp") || args.containsOption ("--block-pattern") || args.containsOption ("--trace-ramp")
        || args.containsOption ("--trace-release") || args.containsOption ("--trace-lfo-filter"))
    {
        std::cerr << "the preset-switch options need a test build (RDH_TEST_HOOKS)\n";
        return 1;
    }
    juce::ignoreUnused (testLoad, testBuiltin, testEndSample, testMatch, testBegun, testEnded, hookFired, prepared, testStartSample, prepareSample);
   #endif

    int  pos = 0;
    int  blockIndex = 0;
    bool noteOnSent = false, noteOffSent = false;

    const auto t0 = std::chrono::steady_clock::now();
    while (pos < totalSamples)
    {
        const int len = blockPattern.empty() ? block : blockPattern[(size_t) blockIndex % blockPattern.size()];
        const int n = juce::jmin (len, totalSamples - pos);

        // Wall time of a load call made between blocks (--trace-fade).
        auto timed = [&] (const char* kind, auto&& load)
        {
            const auto l0 = std::chrono::steady_clock::now();
            const bool ok = load();
            if (traceFade)
                std::cout << "LOADTIME " << kind << " us="
                          << std::chrono::duration_cast<std::chrono::microseconds> (std::chrono::steady_clock::now() - l0).count() << "\n";
            return ok;
        };
        if (midFile.existsAsFile())
        {
            if (! midLoaded && pos >= midLoadSample)
            {
                if (! timed ("file", [&] { return loadPreset (proc, midFile); })) { std::cerr << "Failed to parse --midload preset\n"; return 1; }
                midLoaded = true;
            }
            if (! reloaded && pos >= reloadSample)
            {
                timed ("file", [&] { return loadPreset (proc, presetFile); });
                reloaded = true;
            }
        }

       #if RDH_TEST_HOOKS
        if (prepareSample >= 0 && ! prepared && pos >= prepareSample)
        {
            prepared = true;
            proc.prepareToPlay (sr, prepBlock);
        }
        if (testLoad != TestLoad::none && ! testBegun && pos >= testStartSample)
        {
            testBegun = true;
            switch (testLoad)
            {
                case TestLoad::builtin: timed ("builtin", [&] { testPresets.loadBuiltinPreset (testBuiltin); return true; }); break;
                case TestLoad::state:
                {
                    std::unique_ptr<juce::XmlElement> xml (juce::XmlDocument::parse (testFile));
                    if (xml == nullptr) { std::cerr << "Failed to parse --midstate file\n"; return 1; }
                    juce::MemoryBlock data;
                    juce::AudioProcessor::copyXmlToBinary (*xml, data);
                    timed ("state", [&] { proc.setStateInformation (data.getData(), (int) data.getSize()); return true; });
                    break;
                }
                case TestLoad::aimatch: timed ("aimatch", [&] { ParameterMapper::applyToState (proc.apvts, testMatch, &proc); return true; }); break;
                case TestLoad::split:
                    proc.beginPresetLoad();
                    writeParams (proc, testParams, 0, testParams.size() / 2);
                    break;
                case TestLoad::duringRead:
                    proc.presetSwitchMidReadHook = [&]
                    {
                        if (hookFired) return;
                        hookFired = true;
                        proc.beginPresetLoad();
                        writeParams (proc, testParams, 0, testParams.size());
                    };
                    break;
                case TestLoad::beginOnly:
                    proc.beginPresetLoad();
                    writeParams (proc, testParams, 0, testParams.size());
                    break;
                case TestLoad::none: break;
            }
        }
        if (testBegun && ! testEnded && testEndSample >= 0 && pos >= testEndSample
            && (testLoad != TestLoad::duringRead || hookFired))   // end only after the begin inside the read happened
        {
            testEnded = true;
            if (testLoad == TestLoad::split)
                writeParams (proc, testParams, testParams.size() / 2, testParams.size());
            if (testLoad == TestLoad::split || testLoad == TestLoad::duringRead || testLoad == TestLoad::beginOnly)
                proc.endPresetLoad();
        }
       #endif

        for (auto& r : ramps)
            if (! r.done && pos >= r.s0)
            {
                const float t = juce::jlimit (0.0f, 1.0f, (float) (pos - r.s0) / (float) (r.s1 - r.s0));
                if (auto* p = proc.apvts.getParameter (r.id))
                    p->setValueNotifyingHost (p->convertTo0to1 (r.from + (r.to - r.from) * t));
                r.done = pos > r.s1;
            }
        while (nextParamEvent < paramEvents.size() && paramEvents[nextParamEvent].sample < pos + n)
            if (! applyEvent (proc, paramEvents[nextParamEvent++], sr, prepBlock))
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
        if (sweepEvery > 0)
            for (int s = juce::jmax (sweepEvery, (pos + sweepEvery - 1) / sweepEvery * sweepEvery); s < pos + n; s += sweepEvery)
            {
                const int k = s / sweepEvery - 1;
                const int v = 8192 + (int) (4000.0 * ((double) (k % 64) / 32.0 - 1.0));
                for (int ch = sweepFirst; ch <= sweepLast; ++ch)
                    midi.addEvent (juce::MidiMessage::pitchWheel (ch, v), s - pos);
            }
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

        {
           #if RDH_TEST_HOOKS
            const rdh_alloc::CountScope countScope (countAlloc);
           #endif
            proc.processBlock (buf, midi);
        }

       #if RDH_TEST_HOOKS
        if (hookFired && proc.presetSwitchMidReadHook)
            proc.presetSwitchMidReadHook = nullptr;   // fired once, inside the block just rendered
        if (traceFade)
            std::cout << "FADE b=" << blockIndex << " pos=" << pos << " " << proc.tracePresetSwitch() << "\n";
        if (traceRamp)
            std::cout << "RAMP b=" << blockIndex << " pos=" << pos << " " << proc.traceRamps() << "\n";
        if (traceRelease)
            std::cout << "RELB b=" << blockIndex << " pos=" << pos << "\n" << proc.traceRelease();
        if (traceLfoFilter)
            std::cout << "LFT b=" << blockIndex << " pos=" << pos << "\n" << proc.traceLfoFilter();
        if (trace)
            std::cout << "TRACE b=" << blockIndex << " pos=" << pos << " " << proc.traceAutoReduce() << "\n";
        if (traceMpe)
            std::cout << "MPE b=" << blockIndex << " pos=" << pos << " " << proc.traceMpe() << "\n";
       #endif
        ++blockIndex;

        for (int ch = 0; ch < 2; ++ch)
            out.copyFrom (ch, pos, buf, ch, 0, n);

        pos += n;
    }
    const auto t1 = std::chrono::steady_clock::now();

    // Taken before releaseResources(), which returns auto reduce to stage 0.
    const auto voiceLines = proc.describeVoices();
   #if RDH_TEST_HOOKS
    if (args.containsOption ("--trace-voice-params"))
        for (const auto& line : proc.describeVoiceSettings())
            std::cout << line << "\n";
    if (const int i = args.indexOfOption ("--fade-gain-f32"); i >= 0 && i + 1 < args.size())
    {
        juce::FileOutputStream s (args[i + 1].resolveAsFile());
        if (! s.openedOk()) { std::cerr << "Cannot write --fade-gain-f32\n"; return 1; }
        s.setPosition (0);
        s.truncate();
        s.write (fadeGains.data(), fadeGains.size() * sizeof (float));
    }
   #endif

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

   #if RDH_TEST_HOOKS
    if (countAlloc)
        std::cout << "ALLOC process_block=" << rdh_alloc::count.load() << "\n";
   #endif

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
