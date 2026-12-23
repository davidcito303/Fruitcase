// Fruitcase — framework-free host for Image-Line FL plugins. See docs/ARCHITECTURE.md, docs/SDK.md.
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace fruitcase::flhost
{

struct PluginInfo
{
    std::string longName, shortName;
    int  flags = 0;          // raw FPF_* flags
    int  numParams = 0;
    bool isGenerator = false;
    bool isDemo = false;     // plugin reports FPF_DemoVersion: shown to the user, never altered
};

struct Transport
{
    double tempo = 120.0;    // BPM
    double ppqPosition = 0.0; // position in quarter notes
    bool   playing = false;
    int    numerator = 4, denominator = 4;
};

// Callbacks from the hosted plugin. All optional. May be called from any thread.
struct HostCallbacks
{
    std::function<void (const std::string&)> log;                 // diagnostics
    std::function<void (int index)> paramChangedByPlugin;         // user moved a knob in the FL editor
    std::function<void()> paramNamesChanged;
    std::function<void (int w, int h)> editorResized;
    std::function<void (int samples)> latencyChanged;
    std::function<void (const std::string& what)> crashed; // plugin faulted and has been disabled
    // A message box the plugin wants to show ("Title|Message"). Return a Win32 MB result (IDOK...).
    // Default: shows a real message box. Licence/demo notices must reach the user unaltered.
    std::function<int (const std::string& title, const std::string& text, int flags)> messageBox;
};

// An FL voice has two pitches, in cents. The initial one says which key was pressed, counted from MIDI note 0 (drum
// plugins pick their pad from it). The final one says how it sounds, counted from middle C (note 60, FL's C5).
constexpr float voiceKeyCents (int midiNote) { return (float) (midiNote * 100); }
constexpr float voicePitchCents (int midiNote) { return (float) ((midiNote - 60) * 100); }

class HostedPlugin
{
public:
    virtual ~HostedPlugin() = default;

    // Loads an FL plugin DLL. `flInstallDir` is the FL Studio folder (for the plugin's data files).
    // Call from the GUI/message thread. Returns nullptr and sets `error` on failure.
    static std::unique_ptr<HostedPlugin> load (const std::filesystem::path& dll,
                                               const std::filesystem::path& flInstallDir,
                                               HostCallbacks callbacks,
                                               std::string* error = nullptr);

    virtual const PluginInfo& info() const = 0;

    // --- setup (GUI thread, not while processing)
    virtual void prepare (double sampleRate, int maxBlockSize) = 0;
    virtual void setOffline (bool isRenderingOffline) = 0;

    // --- realtime (audio thread)
    virtual void setTransport (const Transport&) = 0;
    virtual void noteOn (int note, float velocity01, int channel) = 0;
    virtual void noteOff (int note, int channel) = 0;
    virtual void pitchBend (float cents) = 0;
    // A raw MIDI message (controllers, aftertouch, ...), passed on only to plugins that asked for MIDI input
    // (FHD_WantMIDIInput: Fruity LSD, Pitcher, ...), as FL does. Notes and pitch bend go through the calls above.
    virtual void midiIn (int status, int data1, int data2) = 0;
    // As if the file (ANSI path) had been dropped on the plugin; how plugins with their own preset format load one.
    virtual void loadFile (const std::string&) {}
    virtual int songJumpsSent() const { return 0; } // diagnostics: how often the plugin was told the song position jumped
    virtual void allNotesOff() = 0;
    // Call at the start of each block, before anything else on the audio thread. A plugin being edited may ask for a
    // short pause: waits for it, at most 2 ms. False if it's still paused: skip the block and keep its MIDI.
    virtual bool waitUntilReady (int /*numSamples*/) { return true; }
    // Generators: fills out (adds nothing; output is replaced). Effects: in -> out (may alias).
    virtual void process (const float* const* in, float* const* out, int numChannels, int numSamples) = 0;

    // --- parameters (any thread)
    virtual int  numParams() const = 0;
    virtual std::string paramName (int index) const = 0;
    virtual std::string paramText (int index) const = 0;
    virtual void setParamNormalized (int index, float value01) = 0;
    virtual bool paramIsFloat (int index) const = 0;
    virtual std::int32_t paramRawValue (int index) const = 0;
    // Current value as 0..1 (derived from the plugin's own 0..65536 translation). -1 if unknown.
    virtual float paramNormalized (int index) const = 0;

    // --- state (GUI thread)
    virtual std::vector<std::uint8_t> saveState() = 0;
    virtual bool restoreState (const std::vector<std::uint8_t>&) = 0;

    // --- editor (GUI thread). parent is a native window handle (HWND on Windows).
    virtual bool openEditor (void* parent) = 0;
    virtual void closeEditor() = 0;
    virtual bool editorSize (int& width, int& height) const = 0;     // physical pixels
    virtual void moveEditor (int x, int y) = 0;                        // within the parent, physical pixels
    virtual void idle() = 0; // call regularly (~30 Hz) from the GUI thread

    virtual int latencySamples() const = 0;

    // True once the plugin has faulted. It's then never called again; process() outputs silence.
    virtual bool isCrashed() const = 0;
};

} // namespace fruitcase::flhost
