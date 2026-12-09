/*
  ==============================================================================
    PresetManager.h
    Preset save/load for Rd-H Synth.
    - Default directory: platform-specific user data folder (REQ-COMPAT-023)
    - File extension: .rdhs (new) + .mss2 (v1.x read-only compatibility)
    - Migration: FM/Noise forced disabled when loading v1.x presets (REQ-COMPAT-002)
    - Backup: *.bak created before overwriting (REQ-COMPAT-003)

    Fixes applied:
      B-2: loadPresetDialog now applies v1.x migration (FM/Noise disable) directly,
           not only via PluginProcessor::setStateInformation.
      B-3: async lambda captures a weak_ptr<bool> alive flag so a dangling `this`
           after destructor is harmless.
  ==============================================================================
*/

#pragma once
#include <JuceHeader.h>
#include <functional>
#include <memory>
#include "PresetLoad.h"

//==============================================================================
class PresetManager
{
public:
    // target: the processor, so every load here is marked (PresetLoad.h).
    PresetManager (juce::AudioProcessorValueTreeState& apvts, PresetLoadTarget* target);
    ~PresetManager() { *alive = false; }

    static int          getNumBuiltinPresets() { return getBuiltinPresetNames().size(); }
    static juce::String getBuiltinPresetName (int index);
    static const juce::StringArray& getBuiltinPresetNames();
    void loadBuiltinPreset (int index);

    // A user preset keeps the current MPE settings (mpe_enable 956,
    // mpe_bend_range 957): the tree's values are replaced by the current ones
    // (added if missing) before it goes to replaceState, so they never change
    // and the audio thread never sees another value. Shared by the preset
    // dialog and the offline renderer. Host project loads
    // (setStateInformation) keep the saved values instead.
    static void keepMpeSettings (const juce::AudioProcessorValueTreeState& apvts, juce::ValueTree& tree);

    // The body of every state load: replaceState, then the v1.x migration (FM
    // and noise forced off when the tree has no version). keepMpe: a preset
    // file (dialog, renderer) keeps the current MPE settings; a host project
    // (setStateInformation) takes the saved ones. The caller marks the load.
    static void applyStateTree (juce::AudioProcessorValueTreeState& apvts, juce::ValueTree tree, bool keepMpe);

   #if RDH_TEST_HOOKS
    // Renderer diagnostics: when set, every parameter a built-in preset
    // writes is appended here in order.
    static inline juce::StringArray* writeLog = nullptr;
   #endif

    void savePresetDialog();
    void loadPresetDialog();

    // Fired (on the message thread) after a file preset is successfully loaded,
    // with the preset's display name. Lets the editor refresh the TopBar (D-1).
    std::function<void (const juce::String& presetName)> onPresetLoaded;

private:
    juce::AudioProcessorValueTreeState& apvts;
    PresetLoadTarget*                   loadTarget = nullptr;
    std::shared_ptr<juce::FileChooser>  fileChooser;

    // B-3: alive flag — set to false in destructor, checked in async lambdas.
    std::shared_ptr<bool> alive { std::make_shared<bool> (true) };

    void applyParam (const juce::StringRef& id, float rawVal);
    void applyDefault (const juce::String& id);
    void writeSlots (int index);
    static void applyMigration (juce::AudioProcessorValueTreeState&);   // forces FM/Noise off for v1.x presets
    juce::File getDefaultDirectory() const;
    static void writeBackup (const juce::File& file);
};

//==============================================================================
inline PresetManager::PresetManager (juce::AudioProcessorValueTreeState& a, PresetLoadTarget* target)
    : apvts (a), loadTarget (target) {}

//==============================================================================
inline const juce::StringArray& PresetManager::getBuiltinPresetNames()
{
    static const juce::StringArray names {
        "Default Lead", "Soft Pad", "Deep Bass", "Pluck", "Bright Lead", "MPE Expressive"
    };
    return names;
}

inline juce::String PresetManager::getBuiltinPresetName (int i)
{
    const auto& names = getBuiltinPresetNames();
    return names[juce::jlimit (0, names.size() - 1, i)];
}

//==============================================================================
inline void PresetManager::applyParam (const juce::StringRef& id, float rawVal)
{
   #if RDH_TEST_HOOKS
    if (writeLog != nullptr)
        writeLog->add (juce::String (id) + "=" + juce::String (rawVal));
   #endif
    if (auto* p = apvts.getParameter (id))
        p->setValueNotifyingHost (p->convertTo0to1 (rawVal));
}

inline void PresetManager::applyDefault (const juce::String& id)
{
   #if RDH_TEST_HOOKS
    if (writeLog != nullptr)
        writeLog->add (id + "=default");
   #endif
    if (auto* p = apvts.getParameter (id))
        p->setValueNotifyingHost (p->getDefaultValue());
}

// Every built-in writes all 16 Mod Matrix slots: per slot the
// enable goes to 0 first, then the other fields, then the enable, so no
// half-written combination modulates. Only "MPE Expressive" (5) sets slots.
inline void PresetManager::writeSlots (int index)
{
    struct SlotValues { float source, dest, amount, curve, enable; };
    for (int s = 0; s < 16; ++s)
    {
        const juce::String id = "mod_slot" + juce::String (s) + "_";
        applyParam (id + "enable", 0.0f);
        const bool mpeSlot = index == 5 && s < 2;
        if (mpeSlot)
        {
            // slot 0: Note Pressure -> Master Volume +0.8 (0.2 at pressure 0, 1.0 at full)
            // slot 1: Note Slide -> Filter Cutoff +0.5
            const SlotValues v = s == 0 ? SlotValues { 5.0f, 4.0f, 0.8f, 0.0f, 1.0f }
                                        : SlotValues { 6.0f, 1.0f, 0.5f, 0.0f, 1.0f };
            applyParam (id + "source", v.source);
            applyParam (id + "dest",   v.dest);
            applyParam (id + "amount", v.amount);
            applyParam (id + "curve",  v.curve);
            applyParam (id + "enable", v.enable);
        }
        else
        {
            for (const char* field : { "source", "dest", "amount", "curve" })
                applyDefault (id + field);
            applyDefault (id + "enable");
        }
    }
}

inline void PresetManager::keepMpeSettings (const juce::AudioProcessorValueTreeState& apvts, juce::ValueTree& tree)
{
    for (const char* id : { "mpe_enable", "mpe_bend_range" })
    {
        const auto* p = apvts.getParameter (id);
        if (p == nullptr)
            continue;
        const auto current = p->convertFrom0to1 (p->getValue());
        bool found = false;
        for (auto child : tree)   // every child with the id: JUCE applies them all, the last one wins
            if (child.getProperty ("id").toString() == id)
            {
                child.setProperty ("value", current, nullptr);
                found = true;
            }
        if (! found)
        {
            juce::ValueTree child ("PARAM");
            child.setProperty ("id", id, nullptr);
            child.setProperty ("value", current, nullptr);
            tree.appendChild (child, nullptr);
        }
    }
}

// Shared migration logic (every state load goes through applyStateTree).
inline void PresetManager::applyMigration (juce::AudioProcessorValueTreeState& apvts)
{
    for (const char* id : { "fm_enable", "noise_enable" })
        if (auto* p = apvts.getParameter (id))
            p->setValueNotifyingHost (0.0f);
}

inline void PresetManager::applyStateTree (juce::AudioProcessorValueTreeState& apvts, juce::ValueTree tree, bool keepMpe)
{
    const bool hasVersionTag = tree.hasProperty ("rdh_version");
    if (keepMpe)
        keepMpeSettings (apvts, tree);
    apvts.replaceState (tree);
    if (! hasVersionTag)
        applyMigration (apvts);
}

inline void PresetManager::loadBuiltinPreset (int index)
{
    // "MPE Expressive" (5) is "Default Lead" plus two Mod Matrix slots. No
    // built-in touches mpe_enable / mpe_bend_range.
    const bool known = index >= 0 && index < getNumBuiltinPresets();
    const ScopedPresetLoad load (loadTarget);   // every write below, the schema removal included
    // Force FM/Noise disabled for all built-in v1.x-style presets
    applyParam ("fm_enable",    0.0f);
    applyParam ("noise_enable", 0.0f);

    // Built-ins use the original FM algorithm set: drop the DX7 schema a
    // previously loaded preset may have left on the state.
    apvts.state.removeProperty ("fmAlgoSchema", nullptr);

    switch (index == 5 ? 0 : index)
    {
        case 0: // Default Lead (and MPE Expressive)
            applyParam ("waveType", 1.f);   applyParam ("attack",  0.005f);
            applyParam ("decay",    0.2f);  applyParam ("sustain", 0.6f);
            applyParam ("release",  0.3f);  applyParam ("filterCutoff",    8000.f);
            applyParam ("filterResonance", 1.5f);
            applyParam ("unisonVoices", 1.f); applyParam ("unisonDetune", 0.f);
            applyParam ("pitchEnvAmount", 0.f); applyParam ("volume", 0.7f);
            break;

        case 1: // Soft Pad
            applyParam ("waveType", 0.f);   applyParam ("attack",  0.8f);
            applyParam ("decay",    0.5f);  applyParam ("sustain", 0.8f);
            applyParam ("release",  1.2f);  applyParam ("filterCutoff",    2500.f);
            applyParam ("filterResonance", 0.5f);
            applyParam ("unisonVoices", 3.f); applyParam ("unisonDetune", 8.f);
            applyParam ("pitchEnvAmount", 0.f); applyParam ("volume", 0.65f);
            break;

        case 2: // Deep Bass
            applyParam ("waveType", 2.f);   applyParam ("attack",  0.001f);
            applyParam ("decay",    0.3f);  applyParam ("sustain", 0.7f);
            applyParam ("release",  0.2f);  applyParam ("filterCutoff",    600.f);
            applyParam ("filterResonance", 2.0f);
            applyParam ("unisonVoices", 1.f); applyParam ("unisonDetune", 0.f);
            applyParam ("pitchEnvAmount", -2.f); applyParam ("volume", 0.75f);
            break;

        case 3: // Pluck
            applyParam ("waveType", 3.f);   applyParam ("attack",  0.001f);
            applyParam ("decay",    0.4f);  applyParam ("sustain", 0.0f);
            applyParam ("release",  0.15f); applyParam ("filterCutoff",    5000.f);
            applyParam ("filterResonance", 3.0f);
            applyParam ("unisonVoices", 1.f); applyParam ("unisonDetune", 0.f);
            applyParam ("pitchEnvAmount", 2.f); applyParam ("volume", 0.7f);
            break;

        case 4: // Bright Lead
            applyParam ("waveType", 1.f);   applyParam ("attack",  0.003f);
            applyParam ("decay",    0.15f); applyParam ("sustain", 0.5f);
            applyParam ("release",  0.25f); applyParam ("filterCutoff",    12000.f);
            applyParam ("filterResonance", 4.0f);
            applyParam ("unisonVoices", 2.f); applyParam ("unisonDetune", 12.f);
            applyParam ("pitchEnvAmount", 0.f); applyParam ("volume", 0.65f);
            break;

        default: break;
    }

    if (known)
        writeSlots (index);
}

//==============================================================================
// REQ-COMPAT-023: platform-specific user data directory
inline juce::File PresetManager::getDefaultDirectory() const
{
   #if JUCE_MAC
    return juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory)
               .getChildFile ("RdH/Synth/Presets");
   #elif JUCE_WINDOWS
    return juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory)
               .getChildFile ("RdH\\Synth\\Presets");
   #else // Linux
    return juce::File::getSpecialLocation (juce::File::userHomeDirectory)
               .getChildFile (".config/RdH/Synth/Presets");
   #endif
}

// REQ-COMPAT-003: backup file before overwrite
inline void PresetManager::writeBackup (const juce::File& file)
{
    if (file.existsAsFile())
        file.copyFileTo (file.withFileExtension (".rdhs.bak"));
}

//==============================================================================
inline void PresetManager::savePresetDialog()
{
    auto dir = getDefaultDirectory();
    dir.createDirectory();

    fileChooser = std::make_shared<juce::FileChooser> (
        "Save preset...", dir.getChildFile ("MyPreset.rdhs"), "*.rdhs");

    std::weak_ptr<bool> weakAlive = alive; // B-3

    fileChooser->launchAsync (
        juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::canSelectFiles,
        [this, weakAlive] (const juce::FileChooser& fc)
        {
            auto a = weakAlive.lock();      // B-3: bail if PresetManager is gone
            if (!a || !*a) return;

            const auto file = fc.getResult();
            if (file == juce::File{}) return;

            writeBackup (file);
            auto state = apvts.copyState();
            state.setProperty ("rdh_version", "2.0", nullptr);
            std::unique_ptr<juce::XmlElement> xml (state.createXml());
            if (xml != nullptr)
            {
                if (! xml->writeTo (file))
                    juce::AlertWindow::showMessageBoxAsync (
                        juce::AlertWindow::WarningIcon, "Save Failed",
                        "Could not write preset file.\n"
                        "Check disk space and write permissions.");
            }
        });
}

//==============================================================================
inline void PresetManager::loadPresetDialog()
{
    fileChooser = std::make_shared<juce::FileChooser> (
        "Load preset...", getDefaultDirectory(), "*.rdhs;*.mss2");

    std::weak_ptr<bool> weakAlive = alive; // B-3

    fileChooser->launchAsync (
        juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
        [this, weakAlive] (const juce::FileChooser& fc)
        {
            auto a = weakAlive.lock();      // B-3
            if (!a || !*a) return;

            const auto file = fc.getResult();
            if (file == juce::File{}) return;

            std::unique_ptr<juce::XmlElement> xml (juce::XmlDocument::parse (file));
            if (xml == nullptr || !xml->hasTagName (apvts.state.getType())) return;

            {
                const ScopedPresetLoad load (loadTarget);
                applyStateTree (apvts, juce::ValueTree::fromXml (*xml), true);   // with the v1.x migration
            }

            // D-1: notify the editor so the TopBar can show the loaded name.
            if (onPresetLoaded)
                onPresetLoaded (file.getFileNameWithoutExtension());
        });
}
