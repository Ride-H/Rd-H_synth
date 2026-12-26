/*
  ==============================================================================
    PluginProcessor.cpp
    Rd-H Synth v2.0

    Notes:
      - voiceCache is built in the constructor: processBlock uses a raw pointer
        loop, no dynamic_cast on the audio thread.
      - volumeSmoothed is reset in prepareToPlay; a LinearSmoothedValue instead
        of applyGain prevents automation clicks.
      - Spectrum FIFO pushes are batched (not sample by sample).
  ==============================================================================
*/

#include "PluginProcessor.h"
#include "PluginEditor.h"
#include "be/PresetManager.h"

//==============================================================================
RdhSynthAudioProcessor::RdhSynthAudioProcessor()
    : AudioProcessor (BusesProperties()
                     #if ! JucePlugin_IsMidiEffect
                      #if ! JucePlugin_IsSynth
                       .withInput  ("Input",  juce::AudioChannelSet::stereo(), true)
                      #endif
                       .withOutput ("Output", juce::AudioChannelSet::stereo(), true)
                     #endif
                       ),
      apvts (*this, nullptr, "Parameters", createParameterLayout())
{
    synth.addSound (new RdhSynthSound());

    voiceCache.reserve (NUM_VOICES);
    for (int i = 0; i < NUM_VOICES; ++i)
    {
        auto* v = new RdhSynthVoice();
        synth.addVoice (v);
        voiceCache.push_back (v); // cache the raw pointer; the synth owns its lifetime
    }
    synth.attachMpe();
    synth.attachFilterTails();
    for (auto* v : voiceCache)
    {
        v->setNoteMatrixContext (&noteCtx);
        v->setBlockContextSource (&voiceCtx);
    }

    resolveParamPtrs(); // one-time string-ID resolution (never on audio thread)

    apvts.state.addListener (this);
    refreshFmAlgoSet();
}

//==============================================================================
// "v<N>" with no leading zero (or "v0") and at most 9 digits; N >= 21 selects
// the DX7 set, so presets from later versions with a higher N still load in
// the closest set this build knows. Anything else is the original set.
static bool isDx7Schema (const juce::String& s)
{
    if (s.length() < 2 || s.length() > 10 || s[0] != 'v')
        return false;
    const auto digits = s.substring (1);
    if (! digits.containsOnly ("0123456789") || (digits.length() > 1 && digits[0] == '0'))
        return false;
    return digits.getIntValue() >= 21;
}

void RdhSynthAudioProcessor::refreshFmAlgoSet()
{
    const auto value = apvts.state.getProperty (FM_ALGO_SCHEMA_KEY).toString();
    const bool dx7   = isDx7Schema (value);
    if (! dx7 && value.isNotEmpty() && value != "v20")
        DBG ("fmAlgoSchema \"" << value << "\" not recognised: using the original algorithm set");
    fmAlgoSet.store (dx7 ? (int) rdh::synth::FMEngine::AlgoSet::Dx7V21
                         : (int) rdh::synth::FMEngine::AlgoSet::LegacyV20);
}

void RdhSynthAudioProcessor::valueTreeRedirected (juce::ValueTree& tree)
{
    if (tree == apvts.state)
        refreshFmAlgoSet();
}

void RdhSynthAudioProcessor::valueTreePropertyChanged (juce::ValueTree& tree, const juce::Identifier& property)
{
    if (tree == apvts.state && property == juce::Identifier (FM_ALGO_SCHEMA_KEY))
        refreshFmAlgoSet();
}

//==============================================================================
void RdhSynthAudioProcessor::resolveParamPtrs()
{
    auto p = [this] (const juce::String& id)
    {
        auto* raw = apvts.getRawParameterValue (id);
        jassert (raw != nullptr); // every ID below must exist in createParameterLayout()
        return raw;
    };

    pp.waveType        = p ("waveType");
    pp.waveType2       = p ("waveType2");
    pp.osc2Enable      = p ("osc2Enable");
    pp.waveType3       = p ("waveType3");
    pp.osc3Enable      = p ("osc3Enable");
    pp.attack          = p ("attack");
    pp.decay           = p ("decay");
    pp.sustain         = p ("sustain");
    pp.release         = p ("release");
    pp.filterCutoff    = p ("filterCutoff");
    pp.filterResonance = p ("filterResonance");
    pp.unisonVoices    = p ("unisonVoices");
    pp.unisonDetune    = p ("unisonDetune");
    pp.pitchEnvAmount  = p ("pitchEnvAmount");
    pp.pitchEnvAttack  = p ("pitchEnvAttack");
    pp.volume          = p ("volume");

    pp.fmEnable        = p ("fm_enable");
    pp.fmOutputLevel   = p ("fm_output_level");
    pp.fmAlgorithm     = p ("fm_algorithm");
    pp.fmFeedback      = p ("fm_feedback");

    static const char* opFields[9] = { "ratio", "detune", "level", "attack", "decay",
                                       "sustain", "release", "vel_sens", "key_scale" };
    for (int o = 0; o < rdh::synth::FMEngine::MAX_OPERATORS; ++o)
        for (int f = 0; f < 9; ++f)
            pp.fmOp[o][f] = p ("fm_op" + juce::String (o + 1) + "_" + opFields[f]);

    static const char* egFields[4] = { "level1", "time2", "level2", "level4" };
    for (int o = 0; o < rdh::synth::FMEngine::MAX_OPERATORS; ++o)
        for (int f = 0; f < 4; ++f)
            pp.fmOpEg[o][f] = p ("fm_op" + juce::String (o + 1) + "_eg_" + egFields[f]);
    for (int o = 0; o < rdh::synth::FMEngine::MAX_OPERATORS; ++o)
        pp.fmOpFb[o] = p ("fm_op" + juce::String (o + 1) + "_feedback");

    pp.noiseEnable     = p ("noise_enable");
    pp.noiseType       = p ("noise_type");
    pp.noiseLevel      = p ("noise_level");
    pp.noiseFilterSend = p ("noise_filter_send");
    pp.noiseDirectOut  = p ("noise_direct_out");
    pp.noiseEgAttack   = p ("noise_eg_attack");
    pp.noiseEgDecay    = p ("noise_eg_decay");
    pp.noiseEgSustain  = p ("noise_eg_sustain");
    pp.noiseEgRelease  = p ("noise_eg_release");

    // Modulation system
    pp.filterEnvAttack  = p ("filter_env_attack");
    pp.filterEnvDecay   = p ("filter_env_decay");
    pp.filterEnvSustain = p ("filter_env_sustain");
    pp.filterEnvRelease = p ("filter_env_release");
    pp.filterEnvAmount  = p ("filter_env_amount");

    pp.perfAutoReduce   = p ("perf_auto_reduce");
    pp.mpeEnable        = p ("mpe_enable");
    pp.mpeBendRange     = p ("mpe_bend_range");

    static const char* lfoFields[6] = { "rate", "depth", "wave", "phase", "sync", "retrig" };
    for (int i = 0; i < 2; ++i)
    {
        for (int f = 0; f < 6; ++f)
            pp.lfoP[i][f] = p ("lfo" + juce::String (i + 1) + "_" + lfoFields[f]);
        lfoRateParam[i] = apvts.getParameter ("lfo" + juce::String (i + 1) + "_rate");
        jassert (lfoRateParam[i] != nullptr);
    }

    static const char* slotFields[5] = { "source", "dest", "amount", "curve", "enable" };
    for (int s = 0; s < rdh::synth::ModMatrix::NUM_SLOTS; ++s)
        for (int f = 0; f < 5; ++f)
            pp.modSlot[s][f] = p ("mod_slot" + juce::String (s) + "_" + slotFields[f]);
}

RdhSynthAudioProcessor::~RdhSynthAudioProcessor()
{
    apvts.state.removeListener (this);
}

//==============================================================================
// Audio Unit hosts such as Logic identify parameters by their index, and JUCE
// orders AU parameters by version hint, then by ID hash. Every parameter that
// exists in the first public release carries hint 1; parameters added in a
// later release must use a higher hint (2, 3, ...) so the indices of existing
// parameters never change and saved automation keeps working.
namespace
{
    constexpr int kFirstReleaseVersionHint = 1;
    juce::ParameterID pid (const juce::String& id) { return { id, kFirstReleaseVersionHint }; }
}

//==============================================================================
juce::AudioProcessorValueTreeState::ParameterLayout
RdhSynthAudioProcessor::createParameterLayout()
{
    juce::AudioProcessorValueTreeState::ParameterLayout layout;

    // ======== Existing parameters (IDs 0–999, backwards-compatible) ========

    // Oscillators
    layout.add (std::make_unique<juce::AudioParameterChoice> (
        pid ("waveType"),  "Wave Type",
        juce::StringArray { "Sine", "Saw", "Square", "Triangle" }, 1));
    layout.add (std::make_unique<juce::AudioParameterChoice> (
        pid ("waveType2"), "Wave Type 2",
        juce::StringArray { "Sine", "Saw", "Square", "Triangle" }, 1));
    layout.add (std::make_unique<juce::AudioParameterBool>   (pid ("osc2Enable"), "OSC 2 Enable", false));
    layout.add (std::make_unique<juce::AudioParameterChoice> (
        pid ("waveType3"), "Wave Type 3",
        juce::StringArray { "Sine", "Saw", "Square", "Triangle" }, 2));
    layout.add (std::make_unique<juce::AudioParameterBool>   (pid ("osc3Enable"), "OSC 3 Enable", false));

    // Amp ADSR
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("attack"),  "Attack",  juce::NormalisableRange<float> (0.001f,  3.0f, 0.001f, 0.4f), 0.005f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("decay"),   "Decay",   juce::NormalisableRange<float> (0.001f,  3.0f, 0.001f, 0.4f), 0.2f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("sustain"), "Sustain", juce::NormalisableRange<float> (0.0f,    1.0f, 0.001f),        0.6f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("release"), "Release", juce::NormalisableRange<float> (0.001f,  5.0f, 0.001f, 0.4f), 0.3f));

    // Filter
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("filterCutoff"),    "Filter Cutoff",
        juce::NormalisableRange<float> (20.0f, 20000.0f, 1.0f, 0.25f), 8000.0f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("filterResonance"), "Filter Resonance",
        juce::NormalisableRange<float> (0.1f, 10.0f, 0.01f, 0.5f),    1.0f));

    // Unison
    layout.add (std::make_unique<juce::AudioParameterInt> (
        pid ("unisonVoices"), "Unison Voices", 1, RdhSynthVoice::MAX_UNISON_VOICES, 1));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("unisonDetune"), "Unison Detune",
        juce::NormalisableRange<float> (0.0f, 50.0f, 0.1f), 0.0f));

    // Pitch Envelope
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("pitchEnvAmount"), "Pitch Env Amount",
        juce::NormalisableRange<float> (-24.0f, 24.0f, 0.1f), 0.0f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("pitchEnvAttack"), "Pitch Env Attack",
        juce::NormalisableRange<float> (0.001f, 2.0f, 0.001f, 0.4f), 0.01f));

    // Master volume
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("volume"), "Volume",
        juce::NormalisableRange<float> (0.0f, 1.0f, 0.001f), 0.7f));

    // ======== FM Section (IDs 1000–1999) ========

    layout.add (std::make_unique<juce::AudioParameterBool>  (pid ("fm_enable"),       "FM Enable",       false));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_output_level"), "FM Output Level",
        juce::NormalisableRange<float> (0.0f, 1.0f, 0.001f), 0.5f));
    // Algorithm index. The original set uses 0–3 (OP4 feedback); the DX7 set
    // (state property fmAlgoSchema="v21") uses 0–31. Saved values keep their
    // meaning; defaults reproduce the original 2-OP behaviour.
    layout.add (std::make_unique<juce::AudioParameterInt>   (pid ("fm_algorithm"), "FM Algorithm", 0, 31, 0));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_feedback"),     "FM Feedback",
        juce::NormalisableRange<float> (0.0f, 1.0f, 0.001f), 0.0f));

    // OP1 (carrier)
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op1_ratio"),    "OP1 Ratio",
        juce::NormalisableRange<float> (0.5f, 32.0f, 0.01f, 0.4f), 1.0f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op1_detune"),   "OP1 Detune",
        juce::NormalisableRange<float> (-100.0f, 100.0f, 0.1f),    0.0f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op1_level"),    "OP1 Level",
        juce::NormalisableRange<float> (0.0f, 1.0f, 0.001f),       0.7f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op1_attack"),   "OP1 Attack",
        juce::NormalisableRange<float> (0.001f, 10.0f, 0.001f, 0.4f), 0.001f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op1_decay"),    "OP1 Decay",
        juce::NormalisableRange<float> (0.001f, 10.0f, 0.001f, 0.4f), 0.2f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op1_sustain"),  "OP1 Sustain",
        juce::NormalisableRange<float> (0.0f, 1.0f, 0.001f),       0.7f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op1_release"),  "OP1 Release",
        juce::NormalisableRange<float> (0.001f, 10.0f, 0.001f, 0.4f), 0.3f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op1_vel_sens"), "OP1 Vel Sens",
        juce::NormalisableRange<float> (0.0f, 1.0f, 0.001f),       0.5f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op1_key_scale"), "OP1 Key Scale",
        juce::NormalisableRange<float> (0.0f, 1.0f, 0.001f),       0.0f));

    // OP2 (modulator)
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op2_ratio"),    "OP2 Ratio",
        juce::NormalisableRange<float> (0.5f, 32.0f, 0.01f, 0.4f), 2.0f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op2_detune"),   "OP2 Detune",
        juce::NormalisableRange<float> (-100.0f, 100.0f, 0.1f),    0.0f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op2_level"),    "OP2 Level",
        juce::NormalisableRange<float> (0.0f, 1.0f, 0.001f),       0.5f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op2_attack"),   "OP2 Attack",
        juce::NormalisableRange<float> (0.001f, 10.0f, 0.001f, 0.4f), 0.001f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op2_decay"),    "OP2 Decay",
        juce::NormalisableRange<float> (0.001f, 10.0f, 0.001f, 0.4f), 0.3f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op2_sustain"),  "OP2 Sustain",
        juce::NormalisableRange<float> (0.0f, 1.0f, 0.001f),       0.5f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op2_release"),  "OP2 Release",
        juce::NormalisableRange<float> (0.001f, 10.0f, 0.001f, 0.4f), 0.4f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op2_vel_sens"), "OP2 Vel Sens",
        juce::NormalisableRange<float> (0.0f, 1.0f, 0.001f),       0.5f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op2_key_scale"), "OP2 Key Scale",
        juce::NormalisableRange<float> (0.0f, 1.0f, 0.001f),       0.0f));

    // OP3 — default level 0 so existing 2-OP presets are unchanged
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op3_ratio"),    "OP3 Ratio",
        juce::NormalisableRange<float> (0.5f, 32.0f, 0.01f, 0.4f), 1.0f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op3_detune"),   "OP3 Detune",
        juce::NormalisableRange<float> (-100.0f, 100.0f, 0.1f),    0.0f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op3_level"),    "OP3 Level",
        juce::NormalisableRange<float> (0.0f, 1.0f, 0.001f),       0.0f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op3_attack"),   "OP3 Attack",
        juce::NormalisableRange<float> (0.001f, 10.0f, 0.001f, 0.4f), 0.001f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op3_decay"),    "OP3 Decay",
        juce::NormalisableRange<float> (0.001f, 10.0f, 0.001f, 0.4f), 0.2f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op3_sustain"),  "OP3 Sustain",
        juce::NormalisableRange<float> (0.0f, 1.0f, 0.001f),       0.7f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op3_release"),  "OP3 Release",
        juce::NormalisableRange<float> (0.001f, 10.0f, 0.001f, 0.4f), 0.3f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op3_vel_sens"), "OP3 Vel Sens",
        juce::NormalisableRange<float> (0.0f, 1.0f, 0.001f),       0.5f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op3_key_scale"), "OP3 Key Scale",
        juce::NormalisableRange<float> (0.0f, 1.0f, 0.001f),       0.0f));

    // OP4 — carries the feedback loop; default level 0
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op4_ratio"),    "OP4 Ratio",
        juce::NormalisableRange<float> (0.5f, 32.0f, 0.01f, 0.4f), 1.0f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op4_detune"),   "OP4 Detune",
        juce::NormalisableRange<float> (-100.0f, 100.0f, 0.1f),    0.0f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op4_level"),    "OP4 Level",
        juce::NormalisableRange<float> (0.0f, 1.0f, 0.001f),       0.0f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op4_attack"),   "OP4 Attack",
        juce::NormalisableRange<float> (0.001f, 10.0f, 0.001f, 0.4f), 0.001f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op4_decay"),    "OP4 Decay",
        juce::NormalisableRange<float> (0.001f, 10.0f, 0.001f, 0.4f), 0.3f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op4_sustain"),  "OP4 Sustain",
        juce::NormalisableRange<float> (0.0f, 1.0f, 0.001f),       0.5f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op4_release"),  "OP4 Release",
        juce::NormalisableRange<float> (0.001f, 10.0f, 0.001f, 0.4f), 0.4f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op4_vel_sens"), "OP4 Vel Sens",
        juce::NormalisableRange<float> (0.0f, 1.0f, 0.001f),       0.5f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("fm_op4_key_scale"), "OP4 Key Scale",
        juce::NormalisableRange<float> (0.0f, 1.0f, 0.001f),       0.0f));

    // ======== Noise Section (IDs 2000–2099) ========

    layout.add (std::make_unique<juce::AudioParameterBool>  (pid ("noise_enable"),      "Noise Enable",      false));
    layout.add (std::make_unique<juce::AudioParameterChoice> (
        pid ("noise_type"), "Noise Type", juce::StringArray { "White", "Pink", "Brown" }, 0));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("noise_level"),       "Noise Level",
        juce::NormalisableRange<float> (0.0f, 1.0f, 0.001f), 0.5f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("noise_filter_send"), "Noise Filter Send",
        juce::NormalisableRange<float> (0.0f, 1.0f, 0.001f), 1.0f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("noise_direct_out"),  "Noise Direct Out",
        juce::NormalisableRange<float> (0.0f, 1.0f, 0.001f), 0.0f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("noise_eg_attack"),   "Noise EG Attack",
        juce::NormalisableRange<float> (0.0f, 10.0f, 0.001f, 0.4f), 0.001f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("noise_eg_decay"),    "Noise EG Decay",
        juce::NormalisableRange<float> (0.0f, 10.0f, 0.001f, 0.4f), 0.1f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("noise_eg_sustain"),  "Noise EG Sustain",
        juce::NormalisableRange<float> (0.0f, 1.0f, 0.001f),        0.0f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("noise_eg_release"),  "Noise EG Release",
        juce::NormalisableRange<float> (0.0f, 10.0f, 0.001f, 0.4f), 0.2f));

    // ======== Modulation system (LFO x2 / Mod Matrix / Filter Env) ========
    // Defaults keep every path bypassed: amount 0, enable off → output identical
    // to the build before the modulation system existed.

    // Filter Env (numeric IDs 950–954)
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("filter_env_attack"),  "Filter Env Attack",
        juce::NormalisableRange<float> (0.001f, 3.0f, 0.001f, 0.4f), 0.005f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("filter_env_decay"),   "Filter Env Decay",
        juce::NormalisableRange<float> (0.001f, 3.0f, 0.001f, 0.4f), 0.2f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("filter_env_sustain"), "Filter Env Sustain",
        juce::NormalisableRange<float> (0.0f, 1.0f, 0.001f),         0.6f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("filter_env_release"), "Filter Env Release",
        juce::NormalisableRange<float> (0.001f, 5.0f, 0.001f, 0.4f), 0.3f));
    layout.add (std::make_unique<juce::AudioParameterFloat> (
        pid ("filter_env_amount"),  "Filter Env Amount",
        juce::NormalisableRange<float> (-1.0f, 1.0f, 0.001f),        0.0f));

    // LFO 1/2 (numeric IDs 2200–2205 / 2210–2215)
    for (int i = 1; i <= 2; ++i)
    {
        const auto n = juce::String (i);
        layout.add (std::make_unique<juce::AudioParameterFloat> (
            pid ("lfo" + n + "_rate"), "LFO" + n + " Rate",
            juce::NormalisableRange<float> (0.01f, 50.0f, 0.001f, 0.35f), 1.0f));
        layout.add (std::make_unique<juce::AudioParameterFloat> (
            pid ("lfo" + n + "_depth"), "LFO" + n + " Depth",
            juce::NormalisableRange<float> (0.0f, 1.0f, 0.001f), 1.0f));
        layout.add (std::make_unique<juce::AudioParameterChoice> (
            pid ("lfo" + n + "_wave"), "LFO" + n + " Wave",
            juce::StringArray { "Sine", "Tri", "Saw", "Square", "S&H" }, 0));
        layout.add (std::make_unique<juce::AudioParameterFloat> (
            pid ("lfo" + n + "_phase"), "LFO" + n + " Phase",
            juce::NormalisableRange<float> (0.0f, 360.0f, 1.0f), 0.0f));
        layout.add (std::make_unique<juce::AudioParameterBool> (
            pid ("lfo" + n + "_sync"),   "LFO" + n + " Sync",   false));
        layout.add (std::make_unique<juce::AudioParameterBool> (
            pid ("lfo" + n + "_retrig"), "LFO" + n + " Retrig", false));
    }

    // Mod Matrix slots 0–15 (numeric IDs 2100+5s+{0..4}).
    // Host labels use the short "Mod S{n} …" form (80 params in host lists).
    const juce::StringArray modSources { "LFO1", "LFO2", "Velocity", "AfterTouch", "ModWheel",
                                         "Note Pressure", "Note Slide" };
    const juce::StringArray modDests   { "Off", "Filter Cutoff", "Filter Reso", "Pitch",
                                         "Master Volume",
                                         "FM OP1 Level", "FM OP2 Level", "FM OP3 Level", "FM OP4 Level",
                                         "FM OP1 Ratio", "FM OP2 Ratio", "FM OP3 Ratio", "FM OP4 Ratio" };
    const juce::StringArray modCurves  { "Linear", "Exp", "Log" };
    for (int s = 0; s < rdh::synth::ModMatrix::NUM_SLOTS; ++s)
    {
        const auto id  = "mod_slot" + juce::String (s);
        const auto lbl = "Mod S" + juce::String (s + 1);
        layout.add (std::make_unique<juce::AudioParameterChoice> (pid (id + "_source"), lbl + " Source", modSources, 0));
        layout.add (std::make_unique<juce::AudioParameterChoice> (pid (id + "_dest"),   lbl + " Dest",   modDests,   0));
        layout.add (std::make_unique<juce::AudioParameterFloat>  (pid (id + "_amount"), lbl + " Amount",
            juce::NormalisableRange<float> (-1.0f, 1.0f, 0.001f), 0.0f));
        layout.add (std::make_unique<juce::AudioParameterChoice> (pid (id + "_curve"),  lbl + " Curve",  modCurves,  0));
        layout.add (std::make_unique<juce::AudioParameterBool>   (pid (id + "_enable"), lbl + " On",     false));
    }

    // ======== FM OP5 / OP6 (numeric IDs 1050–1069) ========
    // Used by the DX7 algorithm set only. Appended after every existing
    // parameter; default level 0 keeps them silent until a preset sets them.
    for (int o = 5; o <= 6; ++o)
    {
        const auto id  = "fm_op" + juce::String (o);
        const auto lbl = "OP" + juce::String (o);
        const juce::NormalisableRange<float> timeRange (0.001f, 10.0f, 0.001f, 0.4f);
        const juce::NormalisableRange<float> unitRange (0.0f, 1.0f, 0.001f);
        layout.add (std::make_unique<juce::AudioParameterFloat> (pid (id + "_ratio"),     lbl + " Ratio",
            juce::NormalisableRange<float> (0.5f, 32.0f, 0.01f, 0.4f), 1.0f));
        layout.add (std::make_unique<juce::AudioParameterFloat> (pid (id + "_detune"),    lbl + " Detune",
            juce::NormalisableRange<float> (-100.0f, 100.0f, 0.1f),    0.0f));
        layout.add (std::make_unique<juce::AudioParameterFloat> (pid (id + "_level"),     lbl + " Level",     unitRange, 0.0f));
        layout.add (std::make_unique<juce::AudioParameterFloat> (pid (id + "_attack"),    lbl + " Attack",    timeRange, 0.001f));
        layout.add (std::make_unique<juce::AudioParameterFloat> (pid (id + "_decay"),     lbl + " Decay",     timeRange, 0.2f));
        layout.add (std::make_unique<juce::AudioParameterFloat> (pid (id + "_sustain"),   lbl + " Sustain",   unitRange, 0.7f));
        layout.add (std::make_unique<juce::AudioParameterFloat> (pid (id + "_release"),   lbl + " Release",   timeRange, 0.3f));
        layout.add (std::make_unique<juce::AudioParameterFloat> (pid (id + "_vel_sens"),  lbl + " Vel Sens",  unitRange, 0.5f));
        layout.add (std::make_unique<juce::AudioParameterFloat> (pid (id + "_key_scale"), lbl + " Key Scale", unitRange, 0.0f));
    }

    // ======== FM operator EG for the DX7 set (numeric IDs 1200–1259) ========
    // With the DX7 algorithm set each operator's envelope has 4 times and 4
    // levels. attack / decay / sustain / release keep their meaning (T1, T3,
    // L3, T4); these add the peak level, a break point and the start/end
    // level. The defaults give the ADSR shape. Ignored by the original set.
    for (int o = 1; o <= 6; ++o)
    {
        const auto id  = "fm_op" + juce::String (o) + "_eg_";
        const auto lbl = "OP" + juce::String (o) + " EG ";
        const juce::NormalisableRange<float> unitRange (0.0f, 1.0f, 0.001f);
        layout.add (std::make_unique<juce::AudioParameterFloat> (pid (id + "level1"), lbl + "Level 1", unitRange, 1.0f));
        layout.add (std::make_unique<juce::AudioParameterFloat> (pid (id + "time2"),  lbl + "Time 2",
            juce::NormalisableRange<float> (0.001f, 10.0f, 0.001f, 0.4f), 0.001f));
        layout.add (std::make_unique<juce::AudioParameterFloat> (pid (id + "level2"), lbl + "Level 2", unitRange, 1.0f));
        layout.add (std::make_unique<juce::AudioParameterFloat> (pid (id + "level4"), lbl + "Level 4", unitRange, 0.0f));
    }

    // ======== FM operator self-feedback for the DX7 set (numeric IDs 1110–1115) ========
    // Each operator's own feedback, added to the algorithm's feedback
    // (fm_feedback). Same range as fm_feedback: the two must map a value to the
    // same float. Ignored by the original set.
    for (int o = 1; o <= 6; ++o)
        layout.add (std::make_unique<juce::AudioParameterFloat> (
            pid ("fm_op" + juce::String (o) + "_feedback"), "OP" + juce::String (o) + " Feedback",
            juce::NormalisableRange<float> (0.0f, 1.0f, 0.001f), 0.0f));

    // ======== CPU auto reduce (numeric ID 955) ========
    // Off by default. When on, an overloaded processor lowers the FM
    // oversampling ratio and then the voice limit, and recovers when the load
    // stays low. Never applied while the host renders offline.
    layout.add (std::make_unique<juce::AudioParameterBool> (pid ("perf_auto_reduce"), "CPU Auto Reduce", false));

    // ======== MPE (numeric IDs 956, 957) ========
    // Off by default. The per-note pitch-bend range is in semitones (the MPE
    // default is 48). Loading a user preset keeps both values.
    layout.add (std::make_unique<juce::AudioParameterBool> (pid ("mpe_enable"), "MPE", false));
    layout.add (std::make_unique<juce::AudioParameterInt>  (pid ("mpe_bend_range"), "MPE Bend Range", 0, 96, 48));

    return layout;
}

//==============================================================================
void RdhSynthAudioProcessor::prepareToPlay (double sampleRate, int samplesPerBlock)
{
    const bool newRate = ! juce::exactlyEqual (cachedSampleRate, sampleRate);
    cachedSampleRate = sampleRate;
    synth.setCurrentPlaybackSampleRate (sampleRate);

    arSampleRate = sampleRate;
    overloadDetector.prepare (sampleRate, rdh::synth::OverloadDetector::windowSamplesFor (sampleRate, samplesPerBlock));
    autoReduce.prepare (sampleRate, rdh::synth::FMEngine::naturalOsRatioFor (sampleRate));
    arSmoothedLoad = 0.0;
    arWindowsSeen  = 0;
    cpuUsagePercent.store (0.0f);
    resetAutoReduce();

    // A new rate has stopped every voice (the synthesiser does), and what notes
    // left in their filters stops too. If anything still sounds, the host
    // prepares again at the same rate, for example for a new block size:
    // coefficients, glides, positions, the volume and a preset switch under way
    // do not depend on it and go on untouched (only auto reduce, above, starts
    // over, and with it the FM oversampling ratio). The same while all that is
    // left is what still rang at a preset load: a switch under way may be fading
    // it out, and starting over here would be a step.
    if (newRate)
        synth.clearFilterTails();
    if (anythingSounds() || synth.looseTailsRing())
        return;

    for (auto& l : lfo)   // sample-rate change: phase-increment conversion
        l.prepare (sampleRate);

    // Reset the smoother; a 5 ms ramp avoids volume-automation clicks.
    volumeSmoothed.reset (sampleRate, 0.005);
    volumeSmoothed.setCurrentAndTargetValue (
        *apvts.getRawParameterValue ("volume"));
    volumeGlide.setTiming (0.0025, sampleRate, 1.0e-5);
    volumeGlide.stop();
    legacyMove.f.setTiming (0.006, sampleRate / 16.0, 1.0e-4);
    legacyMove.q.setTiming (0.006, sampleRate / 16.0, 1.0e-4);
    legacyMove.f.stop();
    legacyMove.q.stop();
    runPos = 0;

    // Limited as in processBlock: above half the rate the filter is unstable.
    const auto coeffs = juce::IIRCoefficients::makeLowPass (
                            sampleRate, juce::jlimit (20.0, sampleRate * 0.49, (double) cachedCutoff),
                            (double) juce::jlimit (0.1f, 10.0f, cachedResonance));
    legacyMove.target = coeffs;
    for (auto* v : voiceCache) // no dynamic_cast
    {
        v->finishRampsKeepingState();   // the synthesiser does not reach the voices at an unchanged rate
        if (newRate || ! filterPathWasActive)   // on the voice filter path these are not the voices'
            v->setFilterCoefficients (coeffs);
    }

    // Preset switching: 10 ms fades, 200 ms wait limit. A fade-out or hold in
    // progress commits the loaded values now and fades back in (no jump to 1);
    // the next block does the zero-point work (FM set, filter state, volume).
    // A fade-in in progress keeps its place on the new rate's fade length.
    const int newFadeLength = juce::jmax (1, (int) std::lround (0.010 * sampleRate));
    if (switchState == SwitchState::FadeIn)
        fadePos = (int) ((juce::int64) fadePos * newFadeLength / fadeLength);
    fadeLength  = newFadeLength;
    waitLimit   = juce::jmax (1, (int) std::lround (0.200 * sampleRate));
    waitSamples = 0;
    if (switchState == SwitchState::FadeOut || switchState == SwitchState::Hold)
    {
        readBlockParams (blockParams[committedParams ^ 1]);
        committedParams ^= 1;
        committedGen      = loadGen.load();
        switchState       = SwitchState::FadeIn;
        fadePos           = 0;
        zeroSwitchPending = true;
    }
}

bool RdhSynthAudioProcessor::anyVoiceActive() const noexcept
{
    for (auto* v : voiceCache)   // a voice fading out (auto reduce) still has its note
        if (v->isVoiceActive())
            return true;
    return false;
}

bool RdhSynthAudioProcessor::anythingSounds() const noexcept
{
    return anyVoiceActive() || synth.filterTailsRing();
}

void RdhSynthAudioProcessor::applyPresetSwitchGain (juce::AudioBuffer<float>& buffer, SwitchState state) noexcept
{
    constexpr float pi = juce::MathConstants<float>::pi;
    const int n = buffer.getNumSamples(), numCh = buffer.getNumChannels();
    for (int i = 0; i < n; ++i)
    {
        float g = 0.0f;   // hold
        if (state == SwitchState::FadeOut)
            g = fadePos < fadeLength ? 0.5f * (1.0f + std::cos (pi * (float) fadePos / (float) fadeLength)) : 0.0f;
        else if (state == SwitchState::FadeIn)
            g = fadePos < fadeLength ? 0.5f * (1.0f - std::cos (pi * (float) fadePos / (float) fadeLength)) : 1.0f;
        if (state != SwitchState::Hold)
            ++fadePos;
       #if RDH_TEST_HOOKS
        if (presetSwitchGainLog != nullptr)
            presetSwitchGainLog->push_back (g);
        if (presetSwitchGainOff)
            continue;
       #endif
        for (int c = 0; c < numCh; ++c)
            buffer.getWritePointer (c)[i] *= g;
    }
    if (state == SwitchState::FadeOut && fadePos >= fadeLength)
    {
        switchState = SwitchState::Hold;
        waitSamples = 0;
    }
    else if (state == SwitchState::FadeIn && fadePos >= fadeLength)
    {
        switchState = SwitchState::Normal;
    }
}

void RdhSynthAudioProcessor::releaseResources()
{
    resetAutoReduce();
}

#ifndef JucePlugin_PreferredChannelConfigurations
bool RdhSynthAudioProcessor::isBusesLayoutSupported (const BusesLayout& layouts) const
{
  #if JucePlugin_IsMidiEffect
    juce::ignoreUnused (layouts);
    return true;
  #else
    if (layouts.getMainOutputChannelSet() != juce::AudioChannelSet::mono()
     && layouts.getMainOutputChannelSet() != juce::AudioChannelSet::stereo())
        return false;
   #if ! JucePlugin_IsSynth
    if (layouts.getMainOutputChannelSet() != layouts.getMainInputChannelSet())
        return false;
   #endif
    return true;
  #endif
}
#endif

//==============================================================================
void RdhSynthAudioProcessor::processBlock (juce::AudioBuffer<float>& buffer,
                                            juce::MidiBuffer& midiMessages)
{
    // The load is measured over the whole call, including the auto reduce
    // bookkeeping at its start.
    const bool   realtime = ! isNonRealtime();
    const bool   enabled  = *pp.perfAutoReduce > 0.5f;
    const double t0       = realtime ? juce::Time::getMillisecondCounterHiRes() : 0.0;

    beginAutoReduceBlock (realtime, enabled);
    renderBlock (buffer, midiMessages);

    if (realtime)
        endAutoReduceBlock ((juce::Time::getMillisecondCounterHiRes() - t0) * 1.0e-3,
                            buffer.getNumSamples(), enabled);
}

void RdhSynthAudioProcessor::readBlockParams (BlockParams& b) const noexcept
{
    b.waveType  = (int) *pp.waveType;
    b.waveType2 = (int) *pp.waveType2;
    b.osc2On    = *pp.osc2Enable > 0.5f;
    b.waveType3 = (int) *pp.waveType3;
    b.osc3On    = *pp.osc3Enable > 0.5f;
    b.unisonN   = (int) *pp.unisonVoices;
    b.unisonDet = *pp.unisonDetune;
    b.pitchAmt  = *pp.pitchEnvAmount;
    b.pitchAtk  = *pp.pitchEnvAttack;

   #if RDH_TEST_HOOKS
    if (presetSwitchMidReadHook)   // renderer: a load begins in the middle of the read
        presetSwitchMidReadHook();
   #endif

    b.cutoff    = *pp.filterCutoff;
    b.resonance = *pp.filterResonance;
    b.volume    = *pp.volume;

    b.adsr.attack  = *pp.attack;
    b.adsr.decay   = *pp.decay;
    b.adsr.sustain = *pp.sustain;
    b.adsr.release = *pp.release;

    b.fmEnable   = *pp.fmEnable > 0.5f;
    b.fmOutLevel = *pp.fmOutputLevel;
    b.fmAlgo     = (int) *pp.fmAlgorithm;
    b.fmFeedback = *pp.fmFeedback;
    b.fmSet      = (rdh::synth::FMEngine::AlgoSet) fmAlgoSet.load (std::memory_order_relaxed);

    constexpr int numOps = rdh::synth::FMEngine::MAX_OPERATORS;
    if (b.fmSet == rdh::synth::FMEngine::AlgoSet::Dx7V21)
        for (int o = 0; o < numOps; ++o)
        {
            b.egx[o].level1 = *pp.fmOpEg[o][0];
            b.egx[o].time2  = *pp.fmOpEg[o][1];
            b.egx[o].level2 = *pp.fmOpEg[o][2];
            b.egx[o].level4 = *pp.fmOpEg[o][3];
            b.opFb[o]       = *pp.fmOpFb[o];
        }
    for (int o = 0; o < numOps; ++o)
    {
        auto& d = b.opp[o];
        d.ratio    = *pp.fmOp[o][0];
        d.detune   = *pp.fmOp[o][1];
        d.level    = *pp.fmOp[o][2];
        d.attack   = *pp.fmOp[o][3];
        d.decay    = *pp.fmOp[o][4];
        d.sustain  = *pp.fmOp[o][5];
        d.release  = *pp.fmOp[o][6];
        d.velSens  = *pp.fmOp[o][7];
        d.keyScale = *pp.fmOp[o][8];
    }

    b.noiseEnable  = *pp.noiseEnable > 0.5f;
    b.noiseType    = (int) *pp.noiseType;
    b.noiseLevel   = *pp.noiseLevel;
    b.noiseFltSend = *pp.noiseFilterSend;
    b.noiseDirOut  = *pp.noiseDirectOut;
    b.noiseEGAtk   = *pp.noiseEgAttack;
    b.noiseEGDec   = *pp.noiseEgDecay;
    b.noiseEGSus   = *pp.noiseEgSustain;
    b.noiseEGRel   = *pp.noiseEgRelease;

    b.fenv.attack  = *pp.filterEnvAttack;
    b.fenv.decay   = *pp.filterEnvDecay;
    b.fenv.sustain = *pp.filterEnvSustain;
    b.fenv.release = *pp.filterEnvRelease;
    b.fenvAmount   = *pp.filterEnvAmount;

    b.slotActive = false;
    for (int s = 0; s < rdh::synth::ModMatrix::NUM_SLOTS && ! b.slotActive; ++s)
        b.slotActive = *pp.modSlot[s][4] > 0.5f;
    if (b.slotActive)
    {
        for (int i = 0; i < 2; ++i)
            for (int f = 0; f < 5; ++f)
                b.lfo[i][f] = *pp.lfoP[i][f];
        for (int s = 0; s < rdh::synth::ModMatrix::NUM_SLOTS; ++s)
            for (int f = 0; f < 5; ++f)
                b.slot[s][f] = *pp.modSlot[s][f];
    }
    for (int i = 0; i < 2; ++i)
        b.lfoRetrig[i] = *pp.lfoP[i][5] > 0.5f;

    b.mpeOn    = *pp.mpeEnable > 0.5f;
    b.mpeRange = juce::roundToInt (pp.mpeBendRange->load());
}

bool RdhSynthAudioProcessor::switchesSound (const BlockParams& o, const BlockParams& n) noexcept
{
    if (o.waveType != n.waveType || o.osc2On != n.osc2On || o.osc3On != n.osc3On || o.unisonN != n.unisonN
        || o.fmEnable != n.fmEnable || o.noiseEnable != n.noiseEnable)
        return true;
    // Changes that a sound does not use do not count: the waveform of an
    // oscillator that is off before and after, the FM algorithm with FM off,
    // the noise type with noise off. The algorithm counts within one set
    // only (the set changes with loads and has its own fade); the original
    // set plays 4-31 as 0.
    if ((o.osc2On || n.osc2On) && o.waveType2 != n.waveType2)
        return true;
    if ((o.osc3On || n.osc3On) && o.waveType3 != n.waveType3)
        return true;
    if ((o.fmEnable || n.fmEnable) && o.fmSet == n.fmSet)
    {
        const auto played = [] (const BlockParams& p)
        {
            return (p.fmSet == rdh::synth::FMEngine::AlgoSet::Dx7V21 || (p.fmAlgo >= 1 && p.fmAlgo <= 3)) ? p.fmAlgo : 0;
        };
        if (played (o) != played (n))
            return true;
    }
    return (o.noiseEnable || n.noiseEnable) && o.noiseType != n.noiseType;
}

void RdhSynthAudioProcessor::renderBlock (juce::AudioBuffer<float>& buffer,
                                           juce::MidiBuffer& midiMessages)
{
    juce::ScopedNoDenormals noDenormals;
    buffer.clear();

    // --- Preset switching: read -> check -> commit. A preset load
    //     while voices sound fades the output out on the old values, switches
    //     at zero and fades back in; while none does it switches as soon as the
    //     load has ended (what notes left in their filters rings on, below).
    //     Everything below uses the committed values only.
    const int numSamples = buffer.getNumSamples();
    const std::uint32_t g1 = loadGen.load();
    const int           d1 = loadDepth.load();
    bool ignoreDepth = timedOutSet && g1 == timedOutGen;   // this load waited too long
    const bool pending = ! ignoreDepth && (d1 > 0 || g1 != committedGen);
    const SwitchState stateAtStart = switchState;
    bool tryCommit = false, toFadeIn = false;
    auto timeOut = [&]
    {
        timedOutGen = g1;
        timedOutSet = true;
        ignoreDepth = true;
    };

    switch (switchState)
    {
        case SwitchState::Normal:
            if (! pending)
                tryCommit = true;
            else if (! anyVoiceActive())
            {
                if (d1 == 0)
                    tryCommit = true;
                else if (waitSamples >= waitLimit)   // waited the limit already
                {
                    timeOut();
                    tryCommit = true;
                }
                else
                {
                    waitSamples += numSamples;
                }
            }
            else
            {
                switchState = SwitchState::FadeOut;
                fadePos     = 0;
                waitSamples = 0;
            }
            break;

        case SwitchState::FadeOut:
            break;

        case SwitchState::Hold:
            if (d1 == 0 || ignoreDepth)
                tryCommit = toFadeIn = true;
            else if (waitSamples >= waitLimit)   // held the limit already
            {
                timeOut();
                tryCommit = toFadeIn = true;
            }
            else
            {
                waitSamples += numSamples;
            }
            break;

        case SwitchState::FadeIn:
            tryCommit = ! pending;   // a newer load waits for the fade-in to end
            break;
    }

    bool committed = false;
    std::uint32_t g2 = g1;
    int d2 = d1;
    if (tryCommit)
    {
        readBlockParams (blockParams[committedParams ^ 1]);
        std::atomic_thread_fence (std::memory_order_acquire);
        g2 = loadGen.load();
        d2 = loadDepth.load();
        const bool readOk = g2 == g1 && (ignoreDepth || d2 == 0);
        // A single parameter change that switches the sound's structure while
        // voices sound is not taken in the normal state or during a fade-in:
        // the normal state fades out first and switches at zero; a fade-in
        // keeps the old values until it ends.
        const bool holdForSwitch = readOk && ! toFadeIn
                                && (stateAtStart == SwitchState::Normal || stateAtStart == SwitchState::FadeIn)
                                && switchesSound (blockParams[committedParams], blockParams[committedParams ^ 1])
                                && anyVoiceActive();
        if (holdForSwitch)
        {
            if (stateAtStart == SwitchState::Normal)
            {
                switchState = SwitchState::FadeOut;
                fadePos     = 0;
                waitSamples = 0;
            }
        }
        else if (readOk)
        {
            committedParams ^= 1;
            committedGen = g1;
            committed    = true;
            waitSamples  = 0;
            if (toFadeIn)
            {
                switchState = SwitchState::FadeIn;
                fadePos     = 0;
            }
        }
        else if (switchState == SwitchState::Normal && anyVoiceActive())
        {
            switchState = SwitchState::FadeOut;   // a load began during the read
            fadePos     = 0;
            waitSamples = 0;
        }
    }
    const bool switchedAtZero = (committed && stateAtStart == SwitchState::Hold) || zeroSwitchPending;
    const bool loadedInSilence = committed && pending && stateAtStart == SwitchState::Normal;
    zeroSwitchPending = false;
    // The values committed before this block's (when this block committed): a
    // change between them, made while voices sound, is moved smoothly.
    const BlockParams* prevP = committed ? &blockParams[committedParams ^ 1] : nullptr;
   #if RDH_TEST_HOOKS
    switchTrace = { stateAtStart, fadePos, g1, g2, d1, d2, tryCommit, committed, switchedAtZero };
   #endif
    const BlockParams& P = blockParams[committedParams];

    // MPE on/off and the per-note bend range take effect at the block start
    // (switching releases every note).
    synth.setMpe (P.mpeOn, P.mpeRange);

    keyboardState.processNextMidiBuffer (midiMessages, 0, buffer.getNumSamples(), true);

    // --- Modulation-source scan (after keyboardState → host + UI keys).
    //     Read-only pass; audio-path MIDI handling stays in synth.renderNextBlock.
    for (const auto meta : midiMessages)
    {
        const auto msg = meta.getMessage();
        if (msg.isNoteOn())
        {
            lastNoteVelocity = msg.getFloatVelocity();

            // Retrig: reset phase only when this noteOn breaks silence.
            if (P.lfoRetrig[0] || P.lfoRetrig[1])
            {
                bool anyActive = false;
                for (auto* v : voiceCache)
                    if (v->isVoiceActive()) { anyActive = true; break; }
                if (! anyActive)
                    for (int i = 0; i < 2; ++i)
                        if (P.lfoRetrig[i])
                            lfo[i].resetPhase();
            }
        }
        else if (msg.isController() && msg.getControllerNumber() == 1)
            modWheelVal = (float) msg.getControllerValue() / 127.0f;
        else if (msg.isChannelPressure()
                 && (! synth.isMpeOn()   // MPE on: member channels' pressure is per-note
                     || synth.getMpeState().locate (msg.getChannel()).role != rdh::synth::MpeRole::Member))
            aftertouchVal = (float) msg.getChannelPressureValue() / 127.0f;
    }

    // --- This block's committed parameter values ---
    const int   waveType  = P.waveType;
    const int   waveType2 = P.waveType2;
    const bool  osc2On    = P.osc2On;
    const int   waveType3 = P.waveType3;
    const bool  osc3On    = P.osc3On;
    const int   unisonN   = P.unisonN;
    const float unisonDet = P.unisonDet;
    // The amount goes in steps of 0.1: nearer to 0 than half a step is 0. The raw
    // default is 3.6e-7, and the voices skip the pitch envelope only at 0.
    const float pitchAmt  = std::abs (P.pitchAmt) < 0.05f ? 0.0f : P.pitchAmt;
    const float pitchAtk  = P.pitchAtk;
    const float cutoff    = P.cutoff;
    const float resonance = P.resonance;
    const float volume    = P.volume;
    const juce::ADSR::Parameters adsrParams = P.adsr;

    // FM parameters
    const bool  fmEnable   = P.fmEnable;
    const float fmOutLevel = P.fmOutLevel;
    const int   fmAlgo     = P.fmAlgo;
    const float fmFeedback = P.fmFeedback;

    constexpr int numOps = rdh::synth::FMEngine::MAX_OPERATORS;
    const auto fmSet = P.fmSet;

    rdh::synth::OperatorParams opp[numOps];   // levels are modulated below
    for (int o = 0; o < numOps; ++o)
        opp[o] = P.opp[o];
    const auto& egx  = P.egx;    // DX7 set only
    const auto& opFb = P.opFb;   // DX7 set only

    // Noise parameters
    const bool  noiseEnable  = P.noiseEnable;
    const int   noiseType    = P.noiseType;
    const float noiseLevel   = P.noiseLevel;
    const float noiseFltSend = P.noiseFltSend;
    const float noiseDirOut  = P.noiseDirOut;
    const float noiseEGAtk   = P.noiseEGAtk;
    const float noiseEGDec   = P.noiseEGDec;
    const float noiseEGSus   = P.noiseEGSus;
    const float noiseEGRel   = P.noiseEGRel;

    // Filter Env parameters
    const juce::ADSR::Parameters fenvParams = P.fenv;
    const float fenvAmount = P.fenvAmount;

    // Effective-zero detent: with NormalisableRange(-1..1,
    // interval 0.001) the *raw* default is ≈ 4.7e-8, not 0 (float error in
    // -1 + 0.001f*1000). Anything below half a grid step counts as the 0
    // detent — otherwise the bypass-when-unused rule never engages.
    const bool fenvOn = std::abs (fenvAmount) >= 1.0e-4f;

    // --- Block-rate modulation. Defaults (no slot enabled, amount 0)
    //     skip everything below → legacy-identical path (zero cost when unused).
    const bool slotActive = P.slotActive;
    const bool modActive = slotActive || fenvOn;

    float cutoffEff = cutoff, resoEff = resonance, volumeEff = volume;
    float pitchFactor = 1.0f;
    float ratioFactor[numOps] = { 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f };
    bool  voiceFilterPath = fenvOn;
    noteCtx.active = false;
    lfoCtx.active  = false;

    if (slotActive)
    {
        double bpm = 120.0; // fallback: no host transport
        if (auto* ph = getPlayHead())
            if (auto position = ph->getPosition())
                if (auto b = position->getBpm())
                    bpm = *b;

        rdh::synth::ModSources src;
        rdh::synth::LfoFilterContext::Lfo lfoNow[2];   // before advancing (an LFO on the filter)
        for (int i = 0; i < 2; ++i)
        {
            const float rate = P.lfo[i][0];
            lfo[i].setDepth              (P.lfo[i][1]);
            lfo[i].setWave               ((int) P.lfo[i][2]);
            lfo[i].setPhaseOffsetDegrees (P.lfo[i][3]);

            double hz = rate;
            if (P.lfo[i][4] > 0.5f) // sync: normalized rate → division table
            {
                static constexpr double bars[8] = { 4.0, 2.0, 1.0, 0.5, 0.25, 0.125, 0.0625, 0.03125 };
                const int idx = juce::jlimit (0, 7,
                    (int) (lfoRateParam[i]->convertTo0to1 (rate) * 8.0f));
                hz = bpm / (240.0 * bars[idx]); // 1 bar (4/4) = 240/bpm seconds
            }
            lfoNow[i] = { lfo[i].getPhase(), hz / lfo[i].getSampleRate(), lfo[i].getPhaseOffset(),
                          lfo[i].getWave(), lfo[i].getDepth(), lfo[i].getHold() };
           #if RDH_TEST_HOOKS
            lfoTraceHz[i] = hz;
           #endif
            const float v = lfo[i].advanceBlock (buffer.getNumSamples(), hz);
            (i == 0 ? src.lfo1 : src.lfo2) = v;
        }
        src.velocity   = lastNoteVelocity;
        src.aftertouch = aftertouchVal;
        src.modWheel   = modWheelVal;

        for (int s = 0; s < rdh::synth::ModMatrix::NUM_SLOTS; ++s)
        {
            auto& sl  = modMatrix.slots[s];
            sl.source = (int) P.slot[s][0];
            sl.dest   = (int) P.slot[s][1];
            sl.amount = P.slot[s][2];
            sl.curve  = (int) P.slot[s][3];
            sl.enable = P.slot[s][4] > 0.5f;
        }

        if (modMatrix.usesNoteSources())
        {
            // Per-note evaluation: Master Volume's instance part stays
            // here; each voice evaluates the rest with its own note values.
            noteCtx.active    = true;
            noteCtx.gain      = modMatrix.usesNoteGain();
            noteCtx.matrix    = &modMatrix;
            noteCtx.instance  = modMatrix.instanceSum (src);
            noteCtx.cutoff    = cutoff;
            noteCtx.resonance = resonance;
            noteCtx.cutoffMax = (float) (cachedSampleRate * 0.49);
            for (int o = 0; o < 4; ++o)
                noteCtx.opLevel[o] = opp[o].level;
            const auto inst = rdh::synth::ModMatrix::finalize (noteCtx.instance);
            volumeEff       = juce::jlimit (0.0f, 1.0f, volume * inst.volScale);
            voiceFilterPath = voiceFilterPath || modMatrix.touchesFilter();
        }
        else
        {
            const auto mod = modMatrix.evaluate (src);
            cutoffEff   = cutoff * std::exp2f (mod.cutoffOct);
            resoEff     = juce::jlimit (0.1f, 10.0f, resonance + mod.resoAdd);
            volumeEff   = juce::jlimit (0.0f, 1.0f, volume * mod.volScale); // saturates at 1.0
            pitchFactor = std::exp2f (mod.pitchSemis / 12.0f);
            for (int o = 0; o < 4; ++o)
            {
                opp[o].level   = juce::jlimit (0.0f, 1.0f, opp[o].level + mod.opLevelAdd[o]);
                ratioFactor[o] = std::exp2f (mod.opRatioOct[o]);
            }
            voiceFilterPath = voiceFilterPath || mod.filterActive;
        }

        // An LFO on the filter: a live slot with source LFO 1 / 2 on Cutoff or
        // Reso whose LFO's depth is not 0. The voices then evaluate the filter
        // part at every 16th sample of the running position from this context.
        {
            using M = rdh::synth::ModMatrix;
            auto& c = lfoCtx;
            c.numTerms = 0;
            bool used[2] = { false, false };
            bool moving  = false;
            for (const auto& s : modMatrix.slots)
            {
                if (! M::isLive (s) || M::isNoteSource (s.source) || (s.dest != M::DstCutoff && s.dest != M::DstReso))
                    continue;
                auto& tm  = c.terms[c.numTerms++];
                tm.dest   = s.dest;
                tm.curve  = s.curve;
                tm.amount = s.amount;
                tm.lfo    = s.source == M::SrcLFO1 ? 0 : (s.source == M::SrcLFO2 ? 1 : -1);
                tm.value  = 0.0f;
                if (tm.lfo >= 0)
                {
                    used[tm.lfo] = true;
                    moving = moving || ! juce::exactlyEqual (lfoNow[tm.lfo].depth, 0.0f);
                }
                else
                {
                    tm.value = M::applyCurve (M::sourceValue (src, s.source), s.curve);
                }
            }
            c.active = moving;
            if (moving)
            {
                for (int i = 0; i < 2; ++i)
                {
                    c.lfo[i] = used[i] ? lfoNow[i] : rdh::synth::LfoFilterContext::Lfo {};
                    c.lfo[i].phase = lfoNow[i].phase;   // both LFOs: a join evaluates the old terms on them
                    c.lfo[i].inc   = lfoNow[i].inc;
                }
                c.notePath  = noteCtx.active;
                c.start     = runPos;
                c.grid      = (runPos + 15) & ~(std::int64_t) 15;
                c.cutoff    = cutoff;
                c.resonance = resonance;
                c.cutoffMax = (float) (cachedSampleRate * 0.49);
            }
        }
       #if RDH_TEST_HOOKS
        if (lfoTraceOn)
        {
            // Every value with the digits that give it back exactly (float 9, double 17).
            auto g = [] (double x, int digits) { char buf[40]; std::snprintf (buf, sizeof (buf), "%.*g", digits, x); return juce::String (buf); };
            lfoTrace << "LFB pos=" << juce::String ((juce::int64) runPos) << " n=" << buffer.getNumSamples()
                     << " active=" << (lfoCtx.active ? 1 : 0) << " np=" << (noteCtx.active ? 1 : 0);
            for (int i = 0; i < 2; ++i)
                lfoTrace << " l" << i << "=" << g (lfoNow[i].depth, 9) << "," << g (lfoTraceHz[i], 17) << ","
                         << lfoNow[i].wave << "," << g (lfoNow[i].offset, 17) << "," << g (lfoNow[i].phase, 17) << ","
                         << g (lfoNow[i].inc, 17) << "," << g (lfoNow[i].hold, 9);
            lfoTrace << " src=" << g (src.velocity, 9) << "," << g (src.aftertouch, 9) << "," << g (src.modWheel, 9)
                     << " cut=" << g (cutoff, 9) << " res=" << g (resonance, 9) << " sr=" << g (cachedSampleRate, 17)
                     << " slots=";
            for (const auto& s : modMatrix.slots)
                lfoTrace << s.source << ":" << s.dest << ":" << g (s.amount, 9) << ":" << s.curve << ":" << (s.enable ? 1 : 0) << ";";
            lfoTrace << "\n";
        }
       #endif
    }
   #if RDH_TEST_HOOKS
    else if (lfoTraceOn)
        lfoTrace << "LFB pos=" << juce::String ((juce::int64) runPos) << " n=" << buffer.getNumSamples() << " active=0 np=0 slots=\n";
   #endif
    cutoffEff = juce::jlimit (20.0f, (float) (cachedSampleRate * 0.49), cutoffEff);

    // Transition guard: when the voice filter path releases the filter, force
    // one legacy coefficient resync so voices return to the parameter cutoff.
    const bool pathWas = filterPathWasActive;
    if (filterPathWasActive && ! voiceFilterPath)
        cachedCutoff = -1.0e9f;
    filterPathWasActive = voiceFilterPath;
    const bool leavingVoicePath  = pathWas && ! voiceFilterPath;
    const bool enteringVoicePath = voiceFilterPath && ! pathWas;

    // Filter coefficient update (guarded to avoid per-block IIR recomputation).
    // Quiet while the per-voice filter path owns the coefficients.
    const bool filterChanged = ! voiceFilterPath
                            && (std::abs (cutoff    - cachedCutoff)    > 1.0f
                             || std::abs (resonance - cachedResonance) > 0.01f);
    juce::IIRCoefficients filterCoeffs;
    bool filterGlide = false;   // the legacy coefficients move to the new ones (voices sound)
    if (filterChanged)
    {
        const double oldF = juce::jlimit (20.0, cachedSampleRate * 0.49, (double) cachedCutoff);
        const double oldQ = (double) juce::jlimit (0.1f, 10.0f, cachedResonance);
        const double newF = juce::jlimit (20.0, cachedSampleRate * 0.49, (double) cutoff);
        const double newQ = (double) juce::jlimit (0.1f, 10.0f, resonance);
        cachedCutoff    = cutoff;
        cachedResonance = resonance;
        filterCoeffs    = juce::IIRCoefficients::makeLowPass (cachedSampleRate, newF, newQ);
        legacyMove.target = filterCoeffs;
        filterGlide = ! switchedAtZero && ! leavingVoicePath && prevP != nullptr && anyVoiceActive();
        if (filterGlide)
        {
            legacyMove.f.moveTo (std::log2 (oldF), std::log2 (newF));
            legacyMove.q.moveTo (std::log2 (oldQ), std::log2 (newQ));
        }
        else
        {
            legacyMove.f.target = std::log2 (newF);
            legacyMove.q.target = std::log2 (newQ);
            legacyMove.f.stop();
            legacyMove.q.stop();
        }
    }
    if (voiceFilterPath || switchedAtZero)   // the legacy move no longer applies
    {
        legacyMove.f.stop();
        legacyMove.q.stop();
    }
    // A filter parameter change on the voice filter path (or the path
    // beginning) while voices sound: each voice moves by its own correction.
    const bool cutoffParamChanged = prevP != nullptr && ! juce::exactlyEqual (prevP->cutoff, cutoff);
    const bool voiceFilterMove = voiceFilterPath && ! switchedAtZero
                              && (enteringVoicePath || cutoffParamChanged
                                  || (prevP != nullptr && (! juce::exactlyEqual (prevP->resonance, resonance)
                                                           || (! fenvOn && ! juce::exactlyEqual (prevP->fenvAmount, fenvAmount)))));   // only when the amount goes to 0: otherwise setFilterEnvAmount moves the amount itself
    const bool egStarts = enteringVoicePath && fenvOn && prevP != nullptr && std::abs (prevP->fenvAmount) < 1.0e-4f;

    voiceCtx.rampsAllowed = ! switchedAtZero;
    voiceCtx.pos          = runPos;
    voiceCtx.legacy       = voiceFilterPath ? nullptr : &legacyMove;
    voiceCtx.legacyMoving = ! voiceFilterPath && legacyMove.active();
    voiceCtx.lfo          = lfoCtx.active ? &lfoCtx : nullptr;
    voiceCtx.filterEnvOn  = fenvOn;
    const bool lfoFilterBlock = lfoCtx.active || lfoCtxWasActive;   // the voices enter, join or leave
    // A sustain change (amp or filter envelope) is checked once here; only
    // then do the voices look for a correction.
    const bool ampSustainChanged  = prevP != nullptr && ! juce::exactlyEqual (prevP->adsr.sustain, adsrParams.sustain);
    const bool fenvSustainChanged = prevP != nullptr && ! juce::exactlyEqual (prevP->fenv.sustain, fenvParams.sustain);

   #if RDH_TEST_HOOKS
    if (releaseTraceOn)
        for (auto* v : voiceCache)
            v->snapshotReleaseStages();   // before this block's parameters (an envelope they stop is reported)
    if (lfoTraceOn)   // what puts a voice on the filter envelope's path, and the instance's cutoff
        lfoTrace << "LFP famt=" << juce::String::toDecimalStringWithSignificantFigures (fenvAmount, 9) << " path=" << (voiceFilterPath ? 1 : 0)
                 << " zero=" << (switchedAtZero ? 1 : 0) << " cut=" << juce::String::toDecimalStringWithSignificantFigures (cutoffEff, 9) << "\n";
   #endif
    // Apply all params to voices — raw pointer loop, no dynamic_cast.
    for (auto* v : voiceCache)
    {
        v->setOscillators    (waveType, waveType2, osc2On, waveType3, osc3On);
        if (ampSustainChanged)
            v->setADSRParametersSustainChanged (adsrParams);
        else
            v->setADSRParameters (adsrParams);
        v->setNumUnison      (unisonN);
        v->setUnisonDetune   (unisonDet);
        v->setPitchEnvAmount (pitchAmt);
        v->setPitchEnvAttack (pitchAtk);
        if (filterChanged)
            v->setLegacyCoefficients (filterCoeffs, filterGlide, leavingVoicePath);

        // Modulation distribution. pitchFactor is 1.0 and
        // voiceFilterPath false in the default state → bit-exact legacy path.
        if (fenvSustainChanged)
            v->setFilterEnvParamsSustainChanged (fenvParams, voiceFilterPath);
        else
            v->setFilterEnvParams (fenvParams);
        v->setFilterEnvAmount (fenvAmount, voiceFilterPath);
        if (! noteCtx.active)   // per-note evaluation sets each voice's own below
            v->setFilterTarget (cutoffEff, resoEff, voiceFilterPath);
        v->setPitchModFactor  ((double) pitchFactor);
        if (modActive || modWasActive)   // ...WasActive: restore factors to 1 once
            v->setFMPitchRatioFactors (pitchFactor, ratioFactor);

        v->setFMOsRatioCap     (arOsCap);   // auto reduce: no-op at stage 0
        v->setFMEnabled        (fmEnable);
        v->setFMOutputLevel    (fmOutLevel);
        v->setFMAlgorithmSet   (fmSet);
        v->setFMAlgorithm      (fmAlgo);
        v->setFMFeedback       (fmFeedback);
        for (int o = 0; o < numOps; ++o)
            v->setFMOperatorParams (o, opp[o]);
        if (fmSet == rdh::synth::FMEngine::AlgoSet::Dx7V21)
            for (int o = 0; o < numOps; ++o)
            {
                v->setFMOperatorEg       (o, egx[o]);
                v->setFMOperatorFeedback (o, opFb[o]);
            }

        v->setNoiseEnabled    (noiseEnable);
        v->setNoiseType       (noiseType);
        v->setNoiseLevel      (noiseLevel);
        v->setNoiseFilterSend (noiseFltSend);
        v->setNoiseDirectOut  (noiseDirOut);
        v->setNoiseEGParams   (noiseEGAtk, noiseEGDec, noiseEGSus, noiseEGRel);

        // Per-note evaluation replaces the instance filter target, pitch / FM
        // factors and operator levels 1-4 set above with the voice's own.
        if (noteCtx.active)
            v->applyNoteMatrix (voiceFilterPath);
        else
            v->noteMatrixOff();
        v->applyFmAndNoiseSettings();
        if (voiceFilterPath)   // before the two below: an LFO that stops leaves the voice to the envelope
            v->filterEnvBlock (egStarts);
        if (lfoFilterBlock)   // before the move below (it re-anchors from what this does)
            v->lfoFilterBlock();
        // A knob, or without an LFO (whose voices join a change in
        // lfoFilterBlock) a matrix source or slot.
        const bool targetMove = ! lfoFilterBlock && v->isFilterTargetMoved();
        if (voiceFilterMove)
            v->beginVoiceFilterMove (cutoffParamChanged || enteringVoicePath || targetMove, egStarts);
        else if (targetMove)
            v->joinFilterTarget();
    }
    modWasActive = modActive;
    lfoCtxWasActive = lfoCtx.active;

    if (switchedAtZero)   // the output is 0: finish an algorithm-set switch, clear the filter state
    {
        synth.clearFilterTails();
        for (auto* v : voiceCache)
        {
            v->settleFMAlgorithmSetSwitch();
            v->resetFilterState();
            v->endRamps();
            if (lfoCtx.active || fenvOn)
                v->restartSvfFilter();
        }
    }

    // A load taken while no voice sounds: what notes left in their filters rings
    // out as loud as it is, past the volume, which is the new preset's at once.
    if (loadedInSilence && (synth.filterTailsRing() || synth.looseTailsRing()))
    {
        synth.loosenFilterTails (volumeGlide.active ? volumeGlide.s2 : (double) volumeSmoothed.getCurrentValue());
        volumeGlide.stop();
        volumeSmoothed.setCurrentAndTargetValue (volumeEff);
    }

    // Volume: a change while anything sounds (judged before this block's MIDI),
    // of the knob or of the matrix, moves by the glide; otherwise as before.
    const bool volumeGlideStarts = ! switchedAtZero && ! volumeGlide.active
                                && prevP != nullptr && ! juce::exactlyEqual (volumeSmoothed.getTargetValue(), volumeEff)
                                && anythingSounds();

   #if RDH_TEST_HOOKS
    if (releaseTraceOn)
        for (size_t i = 0; i < voiceCache.size(); ++i)
        {
            voiceCache[i]->setReleaseTraceSink (&releaseTrace, (int) i);
            releaseTrace << voiceCache[i]->describeReleaseBlock();
        }
   #endif
    synth.renderNextBlock (buffer, midiMessages, 0, buffer.getNumSamples());
    arActiveVoices.store (synth.countSoundingVoices(), std::memory_order_relaxed);
   #if RDH_TEST_HOOKS
    if (lfoTraceOn)   // each voice at the block end: sounding, on the LFO path, on the filter envelope's, in a held start
        for (size_t i = 0; i < voiceCache.size(); ++i)
            lfoTrace << "LFV v=" << (int) i << " act=" << (voiceCache[i]->isVoiceActive() ? 1 : 0)
                     << " on=" << (voiceCache[i]->isOnLfoPath() ? 1 : 0)
                     << " fe=" << (voiceCache[i]->isOnFilterEnvPath() ? 1 : 0)
                     << " he=" << (voiceCache[i]->isOnHeldStart() ? 1 : 0) << "\n";
   #endif
    // The legacy move advances on this block's multiples of 16 of the running
    // position, as the voices' copies did.
    if (legacyMove.active())
        for (std::int64_t p = (runPos + 15) & ~(std::int64_t) 15; p < runPos + buffer.getNumSamples(); p += 16)
        {
            if (legacyMove.f.active) legacyMove.f.step();
            if (legacyMove.q.active) legacyMove.q.step();
        }
    runPos += buffer.getNumSamples();
    publishMpeStatus();

    // Smoothed gain ramp instead of an instantaneous applyGain.
    if (switchedAtZero)
        volumeGlide.stop();
    if (volumeGlideStarts || volumeGlide.active)
    {
        volumeGlide.moveTo ((double) volumeSmoothed.getCurrentValue(), (double) volumeEff);
        const int n = buffer.getNumSamples(), numCh = buffer.getNumChannels();
        for (int i = 0; i < n; ++i)
        {
            const float g = (float) volumeGlide.step();
            for (int ch = 0; ch < numCh; ++ch)
                buffer.getWritePointer (ch)[i] *= g;
            if (! volumeGlide.active)   // landed on the target: the rest as one gain
            {
                for (int ch = 0; ch < numCh; ++ch)
                    juce::FloatVectorOperations::multiply (buffer.getWritePointer (ch, i + 1), (float) volumeGlide.target, n - i - 1);
                break;
            }
        }
        if (! volumeGlide.active)
            volumeSmoothed.setCurrentAndTargetValue (volumeEff);
    }
    else
    {
        if (switchedAtZero)
            volumeSmoothed.setCurrentAndTargetValue (volumeEff);   // switched at zero: no ramp
        else
            volumeSmoothed.setTargetValue (volumeEff); // == volume when matrix off
        volumeSmoothed.applyGain (buffer, buffer.getNumSamples());
    }

    synth.renderLooseTails (buffer);

    // The preset-switch fade. Not applied in the normal state.
    if (switchState != SwitchState::Normal)
        applyPresetSwitchGain (buffer, switchState);
   #if RDH_TEST_HOOKS
    else if (presetSwitchGainLog != nullptr)
        presetSwitchGainLog->insert (presetSwitchGainLog->end(), (size_t) buffer.getNumSamples(), 1.0f);
   #endif

    // Push to spectrum FIFO (lock-free, batched)
    pushSamplesToSpectrumFifo (buffer.getReadPointer (0), buffer.getNumSamples());
}

//==============================================================================
// CPU auto reduce
//==============================================================================
RdhSynthAudioProcessor::AutoReduceStatus RdhSynthAudioProcessor::getAutoReduceStatus() const noexcept
{
    AutoReduceStatus s;
    s.warning         = arWarning.load (std::memory_order_relaxed);
    s.overloaded      = arOverloaded.load (std::memory_order_relaxed);
    s.recoveryStopped = arRecoveryStopped.load (std::memory_order_relaxed);
    s.stage           = arStage.load (std::memory_order_relaxed);
    s.activeVoices    = arActiveVoices.load (std::memory_order_relaxed);
    s.voiceLimit      = arVoiceLimit.load (std::memory_order_relaxed);
    s.overloadEvents  = arEvents.load (std::memory_order_relaxed);
    return s;
}

void RdhSynthAudioProcessor::publishMpeStatus() noexcept
{
    const auto& s = synth.getMpeState();
    const auto& lo = s.zones[(size_t) rdh::synth::MpeState::kLower];
    const auto& up = s.zones[(size_t) rdh::synth::MpeState::kUpper];
    mpeStEnabled      .store (synth.isMpeOn(),   std::memory_order_relaxed);
    mpeStLowerMembers .store (lo.members,        std::memory_order_relaxed);
    mpeStUpperMembers .store (up.members,        std::memory_order_relaxed);
    mpeStLowerPerNote .store (s.perNoteRange (rdh::synth::MpeState::kLower), std::memory_order_relaxed);
    mpeStUpperPerNote .store (s.perNoteRange (rdh::synth::MpeState::kUpper), std::memory_order_relaxed);
    mpeStLowerMaster  .store (lo.masterRange,    std::memory_order_relaxed);
    mpeStUpperMaster  .store (up.masterRange,    std::memory_order_relaxed);
    mpeStLowerOverride.store (lo.perNoteOverride, std::memory_order_relaxed);
    mpeStUpperOverride.store (up.perNoteOverride, std::memory_order_relaxed);
    mpeStMcm          .store (s.mcmReceived,     std::memory_order_relaxed);
}

RdhSynthAudioProcessor::MpeStatus RdhSynthAudioProcessor::getMpeStatus() const noexcept
{
    MpeStatus m;
    m.enabled           = mpeStEnabled.load (std::memory_order_relaxed);
    m.lowerMembers      = mpeStLowerMembers.load (std::memory_order_relaxed);
    m.upperMembers      = mpeStUpperMembers.load (std::memory_order_relaxed);
    m.lowerPerNoteRange = mpeStLowerPerNote.load (std::memory_order_relaxed);
    m.upperPerNoteRange = mpeStUpperPerNote.load (std::memory_order_relaxed);
    m.lowerMasterRange  = mpeStLowerMaster.load (std::memory_order_relaxed);
    m.upperMasterRange  = mpeStUpperMaster.load (std::memory_order_relaxed);
    m.lowerOverride     = mpeStLowerOverride.load (std::memory_order_relaxed);
    m.upperOverride     = mpeStUpperOverride.load (std::memory_order_relaxed);
    m.mcmReceived       = mpeStMcm.load (std::memory_order_relaxed);
    return m;
}

// Stage 0 with nothing pending and the back-off forgotten. The voices take
// the full ratio and voice limit at the start of the next block.
void RdhSynthAudioProcessor::resetAutoReduce() noexcept
{
    autoReduce.reset();
    overloadDetector.reset();
    arLimitFadeMask  = 0;
    arCompletedStage = 0;
    arStageThisBlock = 0;
    arOsCap          = autoReduce.effective().osCap;
    arStage.store (0, std::memory_order_relaxed);
    arRecoveryStopped.store (false, std::memory_order_relaxed);
    arWarning.store (false, std::memory_order_relaxed);
    arOverloaded.store (false, std::memory_order_relaxed);
    arVoiceLimit.store (NUM_VOICES, std::memory_order_relaxed);
}

// Block start: offline or disabled means stage 0; then the stage in effect is
// applied (oversampling cap in renderBlock's voice loop, voice limit here) and
// a pending stage is reported applied once nothing it started is still fading.
void RdhSynthAudioProcessor::beginAutoReduceBlock (bool realtime, bool enabled) noexcept
{
    if (! realtime)
    {
        if (! autoReduce.isAtRest() || arWarning.load (std::memory_order_relaxed)
            || arOverloaded.load (std::memory_order_relaxed))
            resetAutoReduce();
    }
    else if (! enabled && ! autoReduce.isAtRest())
    {
        autoReduce.reset();
        overloadDetector.clear();
        arLimitFadeMask  = 0;
        arCompletedStage = 0;
    }
    // Turned on: count afresh, so that an overload that began while the setting
    // was off raises its event 10 windows later (the event only comes on
    // entering the overloaded state).
    if (realtime && enabled && ! arWasEnabled)
        overloadDetector.clear();
    arWasEnabled = enabled;

    const auto cfg = autoReduce.effective();
    arOsCap          = cfg.osCap;
    arStageThisBlock = autoReduce.getStage();
    arLimitFadeMask |= synth.setVoiceLimit (cfg.voiceLimit);

    if (autoReduce.isPending())
    {
        bool fading = false;
        for (size_t i = 0; i < voiceCache.size(); ++i)
            if ((arLimitFadeMask >> i) & 1u)
                fading = fading || voiceCache[i]->isFadingOut();
        if (! fading)
        {
            autoReduce.markApplied();
            overloadDetector.clear();
            arLimitFadeMask  = 0;
            arCompletedStage = autoReduce.getStage();
        }
    }

    arStage.store (arStageThisBlock, std::memory_order_relaxed);
    arVoiceLimit.store (cfg.voiceLimit, std::memory_order_relaxed);
    arRecoveryStopped.store (autoReduce.isRecoveryStopped(), std::memory_order_relaxed);
}

void RdhSynthAudioProcessor::endAutoReduceBlock (double seconds, int numSamples, bool enabled) noexcept
{
   #if RDH_TEST_HOOKS
    {
        double sim = simLoad.load (std::memory_order_relaxed);
        if (simLoadByStageOn.load (std::memory_order_relaxed))
            sim = simLoadByStage[(size_t) arCompletedStage].load (std::memory_order_relaxed);
        if (sim >= 0.0)
            seconds = sim * (double) numSamples / arSampleRate;
    }
   #endif

    const bool event = overloadDetector.addCall (seconds, numSamples);
    if (event)
        arEvents.fetch_add (1, std::memory_order_relaxed);

    if (enabled)
        autoReduce.onBlockEnd (numSamples, event, overloadDetector.getLowLoadSamples());

    if (overloadDetector.getWindowCount() != arWindowsSeen)
    {
        arWindowsSeen  = overloadDetector.getWindowCount();
        arSmoothedLoad = 0.8 * arSmoothedLoad + 0.2 * overloadDetector.getLastLoad();
        cpuUsagePercent.store ((float) (100.0 * arSmoothedLoad), std::memory_order_relaxed);
    }
    arWarning.store (overloadDetector.isWarning(), std::memory_order_relaxed);
    arOverloaded.store (overloadDetector.isOverloaded(), std::memory_order_relaxed);
    arRecoveryStopped.store (autoReduce.isRecoveryStopped(), std::memory_order_relaxed);
}

#if RDH_TEST_HOOKS
void RdhSynthAudioProcessor::setSimulatedLoadForTesting (double load) noexcept
{
    simLoad.store (load);
}

void RdhSynthAudioProcessor::setSimulatedLoadByStageForTesting (const double* perStage) noexcept
{
    if (perStage != nullptr)
        for (size_t s = 0; s < simLoadByStage.size(); ++s)
            simLoadByStage[s].store (perStage[s]);
    simLoadByStageOn.store (perStage != nullptr);
}

juce::String RdhSynthAudioProcessor::traceAutoReduce()
{
    const auto s = getAutoReduceStatus();
    juce::String os, notes, fades;
    for (size_t i = 0; i < voiceCache.size(); ++i)
    {
        auto* v = voiceCache[i];
        os << v->getFMOsRatio();
        notes << (i ? "," : "") << v->getCurrentlyPlayingNote();
        for (const auto& f : v->takeFadeEvents())
            fades << " fade" << (f.start ? "start" : "end") << "=v" << (int) i << "@" << f.offset;
    }
    return juce::String ("stage=") + juce::String (s.stage)
         + " pend=" + (autoReduce.isPending() ? "1" : "0")
         + " warn=" + (s.warning ? "1" : "0")
         + " over=" + (s.overloaded ? "1" : "0")
         + " events=" + juce::String ((int) s.overloadEvents)
         + " stopped=" + (s.recoveryStopped ? "1" : "0")
         + " voices=" + juce::String (s.activeVoices)
         + " limit=" + juce::String (s.voiceLimit)
         + " os=" + os + " notes=" + notes + fades;
}

void RdhSynthAudioProcessor::setMpeForceSegments (bool on)
{
    for (auto* v : voiceCache)
        v->setMpeForceSegments (on);
}

juce::String RdhSynthAudioProcessor::traceMpe()
{
    const auto st = getMpeStatus();
    juce::String s = synth.describeMpe();
    s << " status=" << (st.enabled ? 1 : 0) << "/" << st.lowerMembers << "/" << st.upperMembers
      << "/n" << st.lowerPerNoteRange << "," << st.upperPerNoteRange
      << "/m" << st.lowerMasterRange << "," << st.upperMasterRange
      << "/o" << (st.lowerOverride ? 1 : 0) << (st.upperOverride ? 1 : 0)
      << "/mcm" << (st.mcmReceived ? 1 : 0);
    for (size_t i = 0; i < voiceCache.size(); ++i)
        s << " | v" << (int) i << " note=" << voiceCache[i]->getCurrentlyPlayingNote()
          << " " << voiceCache[i]->describeMpe();
    return s;
}
#endif

//==============================================================================
void RdhSynthAudioProcessor::pushSamplesToSpectrumFifo (const float* data,
                                                         int numSamples) noexcept
{
    int start1, size1, start2, size2;
    const int toWrite = juce::jmin (numSamples, spectrumFifo.getFreeSpace());
    if (toWrite <= 0) return;

    spectrumFifo.prepareToWrite (toWrite, start1, size1, start2, size2);
    if (size1 > 0) std::memcpy (spectrumFifoBuffer.data() + start1, data,          (size_t) size1 * sizeof (float));
    if (size2 > 0) std::memcpy (spectrumFifoBuffer.data() + start2, data + size1,  (size_t) size2 * sizeof (float));
    spectrumFifo.finishedWrite (size1 + size2);
}

//==============================================================================
bool RdhSynthAudioProcessor::hasEditor() const { return true; }

juce::AudioProcessorEditor* RdhSynthAudioProcessor::createEditor()
{
    return new RdhSynthAudioProcessorEditor (*this);
}

//==============================================================================
const juce::String RdhSynthAudioProcessor::getName() const { return JucePlugin_Name; }

bool RdhSynthAudioProcessor::acceptsMidi() const
{
   #if JucePlugin_WantsMidiInput
    return true;
   #else
    return false;
   #endif
}
bool RdhSynthAudioProcessor::producesMidi() const
{
   #if JucePlugin_ProducesMidiOutput
    return true;
   #else
    return false;
   #endif
}
bool RdhSynthAudioProcessor::isMidiEffect() const
{
   #if JucePlugin_IsMidiEffect
    return true;
   #else
    return false;
   #endif
}
double RdhSynthAudioProcessor::getTailLengthSeconds() const { return 0.5; }

//==============================================================================
int  RdhSynthAudioProcessor::getNumPrograms()                    { return 1; }
int  RdhSynthAudioProcessor::getCurrentProgram()                 { return 0; }
void RdhSynthAudioProcessor::setCurrentProgram (int)             {}
const juce::String RdhSynthAudioProcessor::getProgramName (int)  { return {}; }
void RdhSynthAudioProcessor::changeProgramName (int, const juce::String&) {}

//==============================================================================
void RdhSynthAudioProcessor::getStateInformation (juce::MemoryBlock& destData)
{
    auto state = apvts.copyState();
    state.setProperty (PRESET_VERSION_KEY, PRESET_VERSION_VALUE, nullptr);
    std::unique_ptr<juce::XmlElement> xml (state.createXml());
    copyXmlToBinary (*xml, destData);
}

void RdhSynthAudioProcessor::setStateInformation (const void* data, int sizeInBytes)
{
    std::unique_ptr<juce::XmlElement> xmlState (getXmlFromBinary (data, sizeInBytes));
    if (xmlState == nullptr) return;
    if (!xmlState->hasTagName (apvts.state.getType())) return;

    // A host project takes the saved MPE settings (no keepMpeSettings). The
    // v1.x migration (FM and noise off without a version) is in the loader.
    const ScopedPresetLoad load (this);
    PresetManager::applyStateTree (apvts, juce::ValueTree::fromXml (*xmlState), false);
}

#if RDH_TEST_HOOKS
//==============================================================================
void RdhSynthAudioProcessor::setPresetSwitchGainOffForTesting (bool off) noexcept               { presetSwitchGainOff = off; }
void RdhSynthAudioProcessor::setPresetSwitchGainLogForTesting (std::vector<float>* log) noexcept { presetSwitchGainLog = log; }

void RdhSynthAudioProcessor::setReleaseTraceForTesting (bool on) noexcept { releaseTraceOn = on; }

void RdhSynthAudioProcessor::setLfoTraceForTesting (bool on) noexcept
{
    lfoTraceOn = on;
    for (size_t i = 0; i < voiceCache.size(); ++i)
        voiceCache[i]->setLfoTraceSink (on ? &lfoTrace : nullptr, (int) i);
}

juce::String RdhSynthAudioProcessor::traceLfoFilter()
{
    juce::String s;
    std::swap (s, lfoTrace);
    return s;
}

juce::String RdhSynthAudioProcessor::traceRelease()
{
    juce::String s;
    std::swap (s, releaseTrace);
    return s;
}

juce::String RdhSynthAudioProcessor::traceRamps() const
{
    juce::String s = juce::String ("vol=") + (volumeGlide.active ? "1:" : "0:") + juce::String (volumeGlide.s2, 6)
                   + " leg=" + (legacyMove.active() ? "1:" : "0:") + juce::String (legacyMove.f.s2, 5) + "," + juce::String (legacyMove.q.s2, 5);
    for (size_t i = 0; i < voiceCache.size(); ++i)
    {
        const auto d = voiceCache[i]->describeRamps();
        if (d.isNotEmpty())
            s << " v" << (int) i << "[" << d << "]";
    }
    return s;
}

juce::String RdhSynthAudioProcessor::tracePresetSwitch() const
{
    static const char* const names[] = { "normal", "fadeout", "hold", "fadein" };
    const auto& s = switchTrace;
    return juce::String ("state=") + names[(int) s.state] + " pos=" + juce::String (s.fadePos)
         + " g1=" + juce::String ((juce::int64) s.g1) + " d1=" + juce::String (s.d1)
         + " g2=" + juce::String ((juce::int64) s.g2) + " d2=" + juce::String (s.d2)
         + " tried=" + (s.tried ? "1" : "0") + " commit=" + (s.committed ? "1" : "0")
         + " atzero=" + (s.atZero ? "1" : "0") + " next=" + names[(int) switchState];
}

juce::StringArray RdhSynthAudioProcessor::describeVoiceSettings() const
{
    juce::StringArray lines;
    for (size_t i = 0; i < voiceCache.size(); ++i)
        lines.add ("VSET " + juce::String ((int) i) + " " + voiceCache[i]->describeSettings());
    return lines;
}

void RdhSynthAudioProcessor::seedNoiseForTesting (std::uint64_t seed) noexcept
{
    for (size_t i = 0; i < voiceCache.size(); ++i)
        voiceCache[i]->seedNoiseForTesting (seed + i);
}
#endif

//==============================================================================
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new RdhSynthAudioProcessor();
}
