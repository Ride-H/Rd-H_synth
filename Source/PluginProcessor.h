/*
  ==============================================================================
    PluginProcessor.h
    Rd-H Synth v2.0 – 16-voice polyphonic synthesizer.
    FM Section (2-OP) + White Noise + AI MATCH + real-time spectrum.

    Notes:
      - voiceCache holds raw RdhSynthVoice* so the audio thread's processBlock
        loop needs no dynamic_cast.
      - volumeSmoothed (LinearSmoothedValue) prevents clicks on volume automation.
  ==============================================================================
*/

#pragma once
#include <JuceHeader.h>
#include "be/SynthVoice.h"
#include "be/RdhSynthesiser.h"
#include "be/AudioAnalyzer.h"
#include "be/dsp/LFO.h"
#include "be/dsp/ModMatrix.h"
#include "be/AutoReduce.h"
#include <array>

// The simulated-load entry points exist only for the offline renderer. The
// plugin targets define the JucePlugin_Build_* macros (to 0 or 1), the
// renderer does not.
#if (defined (RDH_TEST_HOOKS) || defined (RDH_ENGINE_PROBES)) \
    && (defined (JucePlugin_Build_VST3) || defined (JucePlugin_Build_AU) || defined (JucePlugin_Build_Standalone))
 #error "RDH_TEST_HOOKS / RDH_ENGINE_PROBES must not be defined for a plugin build"
#endif

//==============================================================================
class RdhSynthAudioProcessor : public juce::AudioProcessor,
                               private juce::ValueTree::Listener
{
public:
    //==========================================================================
    RdhSynthAudioProcessor();
    ~RdhSynthAudioProcessor() override;

    //==========================================================================
    void prepareToPlay  (double sampleRate, int samplesPerBlock) override;
    void releaseResources() override;

   #ifndef JucePlugin_PreferredChannelConfigurations
    bool isBusesLayoutSupported (const BusesLayout& layouts) const override;
   #endif

    void processBlock (juce::AudioBuffer<float>&, juce::MidiBuffer&) override;

    //==========================================================================
    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override;

    //==========================================================================
    const juce::String getName()             const override;
    bool   acceptsMidi()                     const override;
    bool   producesMidi()                    const override;
    bool   isMidiEffect()                    const override;
    double getTailLengthSeconds()            const override;

    //==========================================================================
    int  getNumPrograms()                         override;
    int  getCurrentProgram()                      override;
    void setCurrentProgram (int index)            override;
    const juce::String getProgramName (int index) override;
    void changeProgramName (int, const juce::String&) override;

    //==========================================================================
    void getStateInformation (juce::MemoryBlock& destData)              override;
    void setStateInformation (const void* data, int sizeInBytes)        override;

    // Persist the current preset name in the processor (apvts state)
    // so the editor can restore the displayed name on reopen (the name otherwise
    // lives only in the editor's TopBar and is lost when the editor is recreated).
    // Stored as a non-parameter property → also survives project save/load.
    void setCurrentPresetName (const juce::String& n) { apvts.state.setProperty ("presetName", n, nullptr); }
    juce::String getCurrentPresetName() const { return apvts.state.getProperty ("presetName", {}).toString(); }

    // Offline diagnostics (read-only, message thread, not while processing):
    // one line per voice from RdhSynthVoice::describe().
    juce::StringArray describeVoices() const
    {
        juce::StringArray lines;
        for (size_t i = 0; i < voiceCache.size(); ++i)
            lines.add ("VOICE " + juce::String ((int) i) + " " + voiceCache[i]->describe());
        return lines;
    }

    //==========================================================================
    // Public for UI components
    juce::AudioProcessorValueTreeState apvts;
    juce::MidiKeyboardState            keyboardState;
    AudioAnalyzer                      analyzer;

    // Lock-free spectrum FIFO for SpectrumAnalyzerComponent
    static constexpr int SPECTRUM_FIFO_SIZE = 2048;
    juce::AbstractFifo                        spectrumFifo { SPECTRUM_FIFO_SIZE };
    std::array<float, SPECTRUM_FIFO_SIZE>     spectrumFifoBuffer {};

    // CPU usage estimate (updated each processBlock, read by GUI at 30 fps).
    // Smoothed load of the auto reduce windows, in percent; real-time only.
    std::atomic<float> cpuUsagePercent { 0.0f };

    // CPU auto reduce, read-only for the UI (any thread; single-value atomics).
    // stage is the stage in effect during the last block (0 = none, up to 4;
    // a stage with no effect at this sample rate is never used).
    struct AutoReduceStatus
    {
        bool         warning         = false;   // the last window was above 0.8
        bool         overloaded      = false;   // 10 consecutive warning windows
        bool         recoveryStopped = false;   // automatic recovery has stopped
        int          stage           = 0;
        int          activeVoices    = 0;       // sounding voices, fading ones excluded
        int          voiceLimit      = 16;
        juce::uint32 overloadEvents  = 0;
    };
    AutoReduceStatus getAutoReduceStatus() const noexcept;

    // MPE, read-only for the UI (any thread; single-value atomics, written at
    // the end of each block). With MPE off the zones show their defaults.
    struct MpeStatus
    {
        bool enabled           = false;
        int  lowerMembers      = 15, upperMembers = 0;       // 0: zone off
        int  lowerPerNoteRange = 48, upperPerNoteRange = 48; // effective (RPN 0 or mpe_bend_range)
        int  lowerMasterRange  = 2,  upperMasterRange  = 2;
        bool lowerOverride     = false, upperOverride = false; // a member RPN 0 set the per-note range
        bool mcmReceived       = false;                       // cleared when MPE is switched on
    };
    MpeStatus getMpeStatus() const noexcept;

   #if RDH_TEST_HOOKS
    // Renderer diagnostics (message thread, not while processing): the auto
    // reduce state, each voice's oversampling ratio and note, and the fades
    // that began or ended since the last call.
    juce::String traceAutoReduce();

    // Renderer diagnostics: the MPE zones and channel table, then each voice's
    // MPE state (" | v<i> ...").
    juce::String traceMpe();

    // Test builds: every voice takes the segmented path even with a constant factor (bit-exact check of that path).
    void setMpeForceSegments (bool on);

    // Replaces the measured load of each window (renderer only). A negative
    // value turns it off. The per-stage form returns perStage[s] while stage s
    // is applied and takes precedence; nullptr turns it off.
    // Defined out of line so a plugin binary can be checked for their symbols.
    void setSimulatedLoadForTesting (double load) noexcept;
    void setSimulatedLoadByStageForTesting (const double* perStage) noexcept;
   #endif

    //==========================================================================
    // Preset version tagging (for v1.x migration)
    static constexpr const char* PRESET_VERSION_KEY   = "rdh_version";
    static constexpr const char* PRESET_VERSION_VALUE = "2.0";

    // FM algorithm-set schema: a non-parameter state property. Absent or "v20"
    // selects the original 4 algorithms (every existing preset); "v21" (or a
    // later "v<N>") selects the 6-operator DX7 set with its four-time /
    // four-level envelopes. Saved with the state like any other property.
    static constexpr const char* FM_ALGO_SCHEMA_KEY = "fmAlgoSchema";

private:
    //==========================================================================
    static constexpr int NUM_VOICES = 16;

    //==========================================================================
    // Every APVTS raw-value pointer is resolved once in the
    // constructor — processBlock then does plain atomic loads, eliminating the
    // per-block string-ID lookups (a measured in-host overhead). Pointers stay
    // valid for the processor's lifetime (APVTS parameters are never removed).
    struct ParamPtrs
    {
        std::atomic<float> *waveType = nullptr, *waveType2 = nullptr, *osc2Enable = nullptr,
                           *waveType3 = nullptr, *osc3Enable = nullptr,
                           *attack = nullptr, *decay = nullptr, *sustain = nullptr, *release = nullptr,
                           *filterCutoff = nullptr, *filterResonance = nullptr,
                           *unisonVoices = nullptr, *unisonDetune = nullptr,
                           *pitchEnvAmount = nullptr, *pitchEnvAttack = nullptr, *volume = nullptr,
                           *fmEnable = nullptr, *fmOutputLevel = nullptr, *fmAlgorithm = nullptr,
                           *fmFeedback = nullptr,
                           *noiseEnable = nullptr, *noiseType = nullptr, *noiseLevel = nullptr,
                           *noiseFilterSend = nullptr, *noiseDirectOut = nullptr,
                           *noiseEgAttack = nullptr, *noiseEgDecay = nullptr,
                           *noiseEgSustain = nullptr, *noiseEgRelease = nullptr;

        // [op][field]: ratio, detune, level, attack, decay, sustain, release,
        //              vel_sens, key_scale — same order as OperatorParams fields.
        std::atomic<float>* fmOp[rdh::synth::FMEngine::MAX_OPERATORS][9] = {};

        // [op][field]: eg_level1, eg_time2, eg_level2, eg_level4 (DX7 set only).
        std::atomic<float>* fmOpEg[rdh::synth::FMEngine::MAX_OPERATORS][4] = {};

        // [op]: fm_op{n}_feedback, the operator's own feedback (DX7 set only).
        std::atomic<float>* fmOpFb[rdh::synth::FMEngine::MAX_OPERATORS] = {};

        // Modulation system: [lfo][rate,depth,wave,phase,sync,retrig],
        // [slot][source,dest,amount,curve,enable].
        std::atomic<float>* lfoP[2][6]     = {};
        std::atomic<float>* modSlot[16][5] = {};
        std::atomic<float> *filterEnvAttack = nullptr, *filterEnvDecay = nullptr,
                           *filterEnvSustain = nullptr, *filterEnvRelease = nullptr,
                           *filterEnvAmount = nullptr;

        std::atomic<float>* perfAutoReduce = nullptr;
        std::atomic<float> *mpeEnable = nullptr, *mpeBendRange = nullptr;
    };
    ParamPtrs pp;
    void resolveParamPtrs();

    // The schema property is mirrored into an atomic so the audio thread never
    // reads the state tree. Listening on the tree covers every load path
    // (host state, preset file dialog, offline renderer) with one implementation.
    std::atomic<int> fmAlgoSet { 0 };   // rdh::synth::FMEngine::AlgoSet
    void refreshFmAlgoSet();
    void valueTreeRedirected (juce::ValueTree&) override;
    void valueTreePropertyChanged (juce::ValueTree&, const juce::Identifier&) override;

    //==========================================================================
    // Instance-level modulation, evaluated once per
    // block in processBlock. Fully bypassed (zero cost, bit-exact) while no
    // slot is enabled and filter_env_amount == 0 (zero cost when unused).
    rdh::synth::LFO       lfo[2];
    rdh::synth::ModMatrix modMatrix;
    rdh::synth::NoteMatrixContext noteCtx;   // per-note evaluation of this block (voices read it)
    juce::RangedAudioParameter* lfoRateParam[2] = {}; // normalized rate → sync division
    float lastNoteVelocity = 0.0f;   // matrix source: last-note velocity (documented limitation)
    float aftertouchVal    = 0.0f;   // channel pressure
    float modWheelVal      = 0.0f;   // CC1
    bool  modWasActive     = false;  // transition guard: restore FM factors once
    bool  filterPathWasActive = false; // transition guard: legacy coefficient resync

    RdhSynthesiser synth;

    // Raw pointer cache — built once in the constructor, avoids dynamic_cast
    // on the audio thread.
    std::vector<RdhSynthVoice*> voiceCache;

    //==========================================================================
    // CPU auto reduce (audio thread). The whole processBlock is timed; the
    // stage decided at the end of a block is applied at the start of the next.
    rdh::synth::OverloadDetector     overloadDetector;
    rdh::synth::AutoReduceController autoReduce;
    double        arSampleRate     = 44100.0;
    double        arSmoothedLoad   = 0.0;
    std::uint64_t arWindowsSeen    = 0;
    int           arOsCap          = 4;            // in effect for this block
    int           arStageThisBlock = 0;
    int           arCompletedStage = 0;            // last stage reported applied
    std::uint32_t arLimitFadeMask  = 0;            // voices fading out because the limit was lowered
    bool          arWasEnabled     = false;        // setting in the previous block

    std::atomic<bool>         arWarning { false }, arOverloaded { false }, arRecoveryStopped { false };
    std::atomic<int>          arStage { 0 }, arActiveVoices { 0 }, arVoiceLimit { NUM_VOICES };
    std::atomic<juce::uint32> arEvents { 0 };

    std::atomic<bool> mpeStEnabled { false }, mpeStLowerOverride { false }, mpeStUpperOverride { false }, mpeStMcm { false };
    std::atomic<int>  mpeStLowerMembers { 15 }, mpeStUpperMembers { 0 },
                      mpeStLowerPerNote { 48 }, mpeStUpperPerNote { 48 },
                      mpeStLowerMaster { 2 }, mpeStUpperMaster { 2 };
    void publishMpeStatus() noexcept;

    void resetAutoReduce() noexcept;
    void beginAutoReduceBlock (bool realtime, bool enabled) noexcept;
    void endAutoReduceBlock (double seconds, int numSamples, bool enabled) noexcept;
    void renderBlock (juce::AudioBuffer<float>&, juce::MidiBuffer&);

   #if RDH_TEST_HOOKS
    std::atomic<double>                                   simLoad { -1.0 };
    std::array<std::atomic<double>, rdh::synth::AutoReduceController::kNumStages> simLoadByStage {};
    std::atomic<bool>                                     simLoadByStageOn { false };
   #endif

    // Filter coefficient cache (recomputed only when params change)
    double cachedSampleRate    = 44100.0;
    float  cachedCutoff        = 20000.0f;
    float  cachedResonance     = 0.707f;

    // Smoothed master volume — prevents clicks on automation step changes.
    juce::LinearSmoothedValue<float> volumeSmoothed { 0.7f };

    void pushSamplesToSpectrumFifo (const float* data, int numSamples) noexcept;

    static juce::AudioProcessorValueTreeState::ParameterLayout createParameterLayout();

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (RdhSynthAudioProcessor)
};
