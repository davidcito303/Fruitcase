// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_events/juce_events.h>
#include "MissedMidi.h"
#include "SlotParameter.h"
#include "flhost/FlInstall.h"
#include "flhost/HostedPlugin.h"
#include "state/Flbr.h"
#include "update/UpdateChecker.h"

namespace fruitcase
{

// Automation slots offered to the DAW. More than 64, so Ableton doesn't fill its device panel with empty slots:
// the panel starts empty and only the knobs the user moves show up (with "Configure" they stay in the panel).
// Up to 0.1.2 there were 64, all shown at once. Ableton's undo only works properly for parameters shown in the panel.
// Slots start empty, at SlotParameter::kUntouched; the first time an FL knob is moved it takes the next free
// slot (slotParam).
constexpr int kNumSlots = 128;
constexpr int kMaxFlParams = 8192; // FL parameters tracked for "moved in the FL editor"

class FruitcaseProcessor final : public juce::AudioProcessor,
                                 public juce::ChangeBroadcaster,
                                 private juce::Timer
{
public:
    FruitcaseProcessor();
    ~FruitcaseProcessor() override;

    static constexpr bool isInstrument() { return FRUITCASE_IS_INSTRUMENT != 0; }

    // juce::AudioProcessor
    const juce::String getName() const override { return JucePlugin_Name; }
    bool isBusesLayoutSupported (const BusesLayout&) const override;
    void prepareToPlay (double sampleRate, int maxBlockSize) override;
    void releaseResources() override {}
    void processBlock (juce::AudioBuffer<float>&, juce::MidiBuffer&) override;

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }

    bool acceptsMidi() const override  { return isInstrument(); }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    double getTailLengthSeconds() const override { return isInstrument() ? 0.0 : 2.0; }
    int hostedLatency() const;   // latency the hosted plugin reports

    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return "Default"; } // the VST3 validator wants a name
    void changeProgramName (int, const juce::String&) override {}

    void getStateInformation (juce::MemoryBlock&) override;
    void setStateInformation (const void* data, int size) override;

    // --- message thread API (used by the editor)
    const std::vector<flhost::FlPluginEntry>& getAvailablePlugins() const { return available; }
    bool loadPlugin (const flhost::FlPluginEntry&, const state::Bytes* stateToRestore = nullptr);
    void unloadPlugin();
    flhost::HostedPlugin* getHosted() const { return hosted.get(); }
    juce::String getLoadedId() const { return hostedEntry ? juce::String (hostedEntry->id) : juce::String(); }
    juce::String getStatusText() const;

    // Presets of the loaded plugin (FL's .fst files, for some plugins also their own format).
    const std::vector<flhost::PresetEntry>& getPresets() const { return presets; }
    int getCurrentPreset() const { return currentPreset; }
    bool loadPreset (int index);
    // Name of the last loaded or saved preset ("" = none); saved in Fruitcase's state.
    juce::String getPresetName() const { return presetName; } // written on this thread only
    // Saves the current sound as an FL preset (.fst). Returns false and sets the status text on failure.
    bool savePreset (const juce::File& file);
    // The user's FL preset folder for the loaded plugin (may not exist yet); invalid if unknown.
    juce::File getUserPresetFolder() const;
    std::function<void (int w, int h)> onHostedEditorResized; // set by the editor

    // Held here, not by the editor, so a download goes on when the window is closed.
    update::UpdateChecker& getUpdates() { return *updates; }

private:
    juce::SharedResourcePointer<update::UpdateChecker> updates;
    static BusesProperties makeBuses();
    void timerCallback() override;
    void refreshSlots (bool newValues);
    void sendSlotValues();
    int assignSlot (int flParam, float valueBefore); // next free slot for an FL parameter, -1 if full
    void renderSegment (juce::AudioBuffer<float>&, int start, int length);
    void handleMidi (const juce::MidiMessage&);
    void resetSustain();
    MissedMidi missedMidi; // MIDI of blocks skipped because hostLock was taken (audio thread)
    // Sustain pedal per MIDI channel, and the notes whose release waits for it (audio thread).
    std::array<bool, 16> sustainDown {};
    std::array<std::array<bool, 128>, 16> sustainHeld {};
    flhost::HostCallbacks makeCallbacks();
    void loadTestPluginFromEnvironment();

    std::array<SlotParameter*, kNumSlots> slots {};
    void endAllGestures();
    void endGesture (int slot);

    std::array<std::atomic<float>, kNumSlots> lastSent {};   // last value exchanged with the FL plugin
    std::array<std::atomic<bool>, kMaxFlParams> changedByPlugin {}; // by FL parameter index
    // Slot -> FL parameter (-1 = empty). Read by the audio thread; changed on the message thread (under
    // hostLock when the plugin is swapped). paramSlot is the reverse map, message thread only.
    std::array<std::atomic<int>, kNumSlots> slotParam {};
    std::vector<int> paramSlot;
    std::vector<float> lastKnown;           // last value seen per FL parameter (the value before a first move)
    std::vector<std::int32_t> pendingMap;   // slot map of a state being restored, applied by loadPlugin
    // When the DAW last sent each slot to the plugin (ms counter). The plugin then reports that
    // parameter as changed; within kEchoMs that is our own echo, not the user, and must not go back
    // to the DAW (it would add an undo step for every undo/automation move).
    std::array<std::atomic<juce::uint32>, kNumSlots> hostSetMs {};
    // Ticks left in an open change gesture per slot (0 = none). Knob drags in the FL editor become one
    // begin/end gesture, so the DAW makes one undo step per drag.
    std::array<int, kNumSlots> gestureTicks {};
    std::array<bool, kNumSlots> mouseGesture {}; // the open gesture is a mouse drag: it ends on button up
    // Set while a drag in the FL editor is open (gestureTicks > 0). Ableton echoes each value back a few ms
    // later, so during a drag values from the DAW are stale copies and are not sent to the FL plugin.
    std::array<std::atomic<bool>, kNumSlots> dragging {};
    // Values reported to the DAW during a drag, with their time: a DAW value matching one of them within
    // kDragEchoMs is an echo (Ableton's arrive within ~70 ms); any other value is real (undo, automation)
    // and ends the drag at once. Written on the message thread, read on the audio thread.
    struct Reported { std::atomic<float> value { -1.0f }; std::atomic<juce::uint32> ms { 0 }; };
    static constexpr int kReportedHistory = 8;
    std::array<std::array<Reported, kReportedHistory>, kNumSlots> reported {};
    std::array<int, kNumSlots> reportedNext {};
    std::array<std::atomic<bool>, kNumSlots> hostOverrodeDrag {}; // set by the audio thread, handled by the timer
    void rememberReported (int slot, float v);
    bool isDragEcho (int slot, float v) const;
    std::atomic<bool> namesChanged { false };

    std::optional<std::filesystem::path> flDir;
    std::vector<flhost::FlPluginEntry> available;  // shown in the picker
    std::vector<flhost::FlPluginEntry> restorable; // may be loaded from a saved project (includes hidden ones)

    juce::CriticalSection hostLock; // guards `hosted` against the audio thread
    std::unique_ptr<flhost::HostedPlugin> hosted;
    std::optional<flhost::FlPluginEntry> hostedEntry;
    std::vector<flhost::PresetEntry> presets;
    int currentPreset = -1;
    // Written on the message thread under hostLock, so getStateInformation (any thread) can snapshot them.
    juce::String presetName;
    std::vector<state::Chunk> carriedChunks; // unknown chunks of the restored state, written back on save
    void selectPresetByName (const juce::String& name, const juce::File& file = {});
    flhost::Transport transport;
    double currentSampleRate = 44100.0;
    int currentBlockSize = 512;

    // Kept verbatim even when the plugin it belongs to can't be loaded here,
    // so opening a project on a machine without that plugin never destroys it. savedBlob is the state exactly as the DAW gave it; it is returned byte for byte while nothing is
    // loaded (a v2 blob or one from a newer Fruitcase would otherwise be rewritten or dropped).
    juce::MemoryBlock savedBlob;
    void keepUnloaded (const juce::String& why);
    juce::String lastError;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (FruitcaseProcessor)
};

} // namespace fruitcase
