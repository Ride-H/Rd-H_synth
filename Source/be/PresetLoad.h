/*
  ==============================================================================
    PresetLoad.h
    A preset load (built-in preset, preset file, host state, AI match apply)
    is marked with ScopedPresetLoad for its whole length. The processor then
    switches to the new values at the silent point of a short fade instead of
    in the middle of the sound, and never takes half-written values.
  ==============================================================================
*/
#pragma once

// Implemented by the processor. Both calls may come from the message thread
// or a host thread; loads may nest.
struct PresetLoadTarget
{
    virtual ~PresetLoadTarget() = default;
    virtual void beginPresetLoad() noexcept = 0;
    virtual void endPresetLoad()   noexcept = 0;
};

// Begins the load when made and ends it when destroyed, so an early return or
// an exception cannot leave a load open. A null target does nothing.
class ScopedPresetLoad
{
public:
    explicit ScopedPresetLoad (PresetLoadTarget* t) noexcept : target (t)
    {
        if (target != nullptr)
            target->beginPresetLoad();
    }
    ~ScopedPresetLoad()
    {
        if (target != nullptr)
            target->endPresetLoad();
    }
    ScopedPresetLoad (const ScopedPresetLoad&) = delete;
    ScopedPresetLoad& operator= (const ScopedPresetLoad&) = delete;

private:
    PresetLoadTarget* target;
};
