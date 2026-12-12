cmake_minimum_required(VERSION 3.22)
project(RdhSynth VERSION 2.0.0)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# ==============================================================================
# JUCE — uses a local install if present, otherwise fetched automatically
# (keeps local builds fast and CI runners self-contained)
# ==============================================================================
if(EXISTS "/Applications/JUCE/CMakeLists.txt")
    add_subdirectory(/Applications/JUCE juce)
else()
    include(FetchContent)
    FetchContent_Declare(JUCE
        GIT_REPOSITORY https://github.com/juce-framework/JUCE.git
        GIT_TAG        8.0.12
        GIT_SHALLOW    TRUE)
    FetchContent_MakeAvailable(JUCE)
endif()

# ==============================================================================
# Plugin definition
# ==============================================================================
juce_add_plugin(RdhSynth
    COMPANY_NAME             "RdH"
    BUNDLE_ID                "com.rdh.synth"
    PLUGIN_MANUFACTURER_CODE RdHS
    PLUGIN_CODE              Hpq8
    FORMATS                  VST3 AU Standalone
    IS_SYNTH                 TRUE
    NEEDS_MIDI_INPUT         TRUE
    NEEDS_MIDI_OUTPUT        TRUE
    PRODUCT_NAME             "Rd-H Synth"
    VST3_CATEGORIES          "Instrument" "Synth"
)

juce_generate_juce_header(RdhSynth)

# ==============================================================================
# Source files
# ==============================================================================
target_sources(RdhSynth
    PRIVATE
        Source/PluginProcessor.cpp
        Source/PluginEditor.cpp
        Source/be/AudioAnalyzer.cpp
        Source/fe/CoolUiSkin.cpp
        Source/fe/SpectrumAnalyzerComponent.cpp
        Source/fe/AIMatchPanel.cpp
)

# ==============================================================================
# Compile definitions
# ==============================================================================
target_compile_definitions(RdhSynth
    PUBLIC
        JUCE_WEB_BROWSER=0
        JUCE_USE_CURL=0
        JUCE_VST3_CAN_REPLACE_VST2=0
        JUCE_DISPLAY_SPLASH_SCREEN=0
)

# ==============================================================================
# JUCE modules
# juce_audio_utils includes: audio_basics, audio_formats, audio_processors,
#   gui_basics, gui_extra (includes MidiKeyboardComponent)
# juce_audio_basics provides juce::FFT used by AudioAnalyzer and
#   SpectrumAnalyzerComponent without requiring juce_dsp.
# ==============================================================================
target_link_libraries(RdhSynth
    PRIVATE
        juce::juce_audio_utils
        juce::juce_dsp
    PUBLIC
        juce::juce_recommended_config_flags
        juce::juce_recommended_lto_flags
        juce::juce_recommended_warning_flags
)

# ==============================================================================
# Offline render console app
# Headless preset(.rdhs) -> WAV renderer for objective DSP measurement
# (e.g. wavetable THD, noise spectral slope, CI smoke). Recompiles the same
# plugin sources so it exercises the real signal path. The JucePlugin_* macros
# (normally emitted by juce_add_plugin) are defined explicitly here, matching
# the juce_add_plugin(RdhSynth ...) settings above, since PluginProcessor.cpp
# references them and juce_add_console_app does not generate them.
# ==============================================================================
juce_add_console_app(RdhRender PRODUCT_NAME "RdhRender")
juce_generate_juce_header(RdhRender)

target_sources(RdhRender
    PRIVATE
        render/OfflineRenderer.cpp
        Source/PluginProcessor.cpp
        Source/PluginEditor.cpp
        Source/be/AudioAnalyzer.cpp
        Source/fe/CoolUiSkin.cpp
        Source/fe/SpectrumAnalyzerComponent.cpp
        Source/fe/AIMatchPanel.cpp
)

target_include_directories(RdhRender PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)

target_compile_definitions(RdhRender
    PUBLIC
        JUCE_WEB_BROWSER=0
        JUCE_USE_CURL=0
        JUCE_VST3_CAN_REPLACE_VST2=0
        JUCE_DISPLAY_SPLASH_SCREEN=0
        JUCE_STANDALONE_APPLICATION=1
        # --- mirror juce_add_plugin(RdhSynth) settings ---
        JucePlugin_Name="Rd-H Synth"
        JucePlugin_IsSynth=1
        JucePlugin_IsMidiEffect=0
        JucePlugin_WantsMidiInput=1
        JucePlugin_ProducesMidiOutput=1
        # simulated-load entry points for the auto reduce tests (renderer only;
        # PluginProcessor.h stops a plugin build that defines it)
        RDH_TEST_HOOKS=1
)

target_link_libraries(RdhRender
    PRIVATE
        juce::juce_audio_utils
        juce::juce_dsp
    PUBLIC
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags
)

# ==============================================================================
# Unit test for the DX7-set operator envelope (plain C++17, no JUCE)
# ==============================================================================
add_executable(RdhRateLevelEGTest render/RateLevelEGTest.cpp)
target_include_directories(RdhRateLevelEGTest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source/be/dsp)
target_compile_features(RdhRateLevelEGTest PRIVATE cxx_std_17)

# ==============================================================================
# Unit test for the ADSR envelope (rdh::synth::Envelope against juce::ADSR)
# ==============================================================================
juce_add_console_app(RdhEnvelopeTest PRODUCT_NAME "RdhEnvelopeTest")
juce_generate_juce_header(RdhEnvelopeTest)
target_sources(RdhEnvelopeTest PRIVATE render/EnvelopeTest.cpp)
target_include_directories(RdhEnvelopeTest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source/be/dsp)
target_compile_definitions(RdhEnvelopeTest PRIVATE JUCE_STANDALONE_APPLICATION=1)
target_link_libraries(RdhEnvelopeTest
    PRIVATE
        juce::juce_audio_basics
    PUBLIC
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags
)

# ==============================================================================
# Unit test for the low-pass of an LFO on the filter (rdh::synth::LfoSvf)
# ==============================================================================
juce_add_console_app(RdhLfoFilterTest PRODUCT_NAME "RdhLfoFilterTest")
juce_generate_juce_header(RdhLfoFilterTest)
target_sources(RdhLfoFilterTest PRIVATE render/LfoFilterTest.cpp)
target_include_directories(RdhLfoFilterTest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source/be/dsp)
target_compile_definitions(RdhLfoFilterTest PRIVATE JUCE_STANDALONE_APPLICATION=1)
target_link_libraries(RdhLfoFilterTest
    PRIVATE
        juce::juce_audio_basics
    PUBLIC
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags
)

# ==============================================================================
# Unit test for the CPU auto reduce logic (plain C++17, no JUCE)
# ==============================================================================
add_executable(RdhAutoReduceTest render/AutoReduceTest.cpp)
target_include_directories(RdhAutoReduceTest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source/be)
target_compile_features(RdhAutoReduceTest PRIVATE cxx_std_17)

# ==============================================================================
# Engine test for the auto reduce oversampling cap and the sample-rate change
# fix (FMEngine only). RDH_ENGINE_PROBES exposes envelope values, processed
# sample counts and phases; PluginProcessor.h stops a plugin build that
# defines it.
# ==============================================================================
juce_add_console_app(RdhEngineTest PRODUCT_NAME "RdhEngineTest")
juce_generate_juce_header(RdhEngineTest)
target_sources(RdhEngineTest PRIVATE render/EngineTest.cpp)
target_include_directories(RdhEngineTest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
target_compile_definitions(RdhEngineTest PRIVATE RDH_ENGINE_PROBES=1 JUCE_STANDALONE_APPLICATION=1)
target_link_libraries(RdhEngineTest
    PRIVATE
        juce::juce_audio_basics
    PUBLIC
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags
)

# ==============================================================================
# MPE pitch-bend test (RdhSynthesiser and voices driven with MIDI, no
# processor). RDH_ENGINE_PROBES logs each voice's segments and exposes the FM
# engine; PluginProcessor.h stops a plugin build that defines it.
# ==============================================================================
juce_add_console_app(RdhMpeTest PRODUCT_NAME "RdhMpeTest")
juce_generate_juce_header(RdhMpeTest)
target_sources(RdhMpeTest PRIVATE render/MpeTest.cpp)
target_include_directories(RdhMpeTest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
target_compile_definitions(RdhMpeTest PRIVATE RDH_ENGINE_PROBES=1 JUCE_STANDALONE_APPLICATION=1)
target_link_libraries(RdhMpeTest
    PRIVATE
        juce::juce_audio_basics
    PUBLIC
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags
)
