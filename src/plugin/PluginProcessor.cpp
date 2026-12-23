// SPDX-License-Identifier: AGPL-3.0-or-later
#include "PluginProcessor.h"
#include "PluginEditor.h"
#include "Trace.h"
#include "state/Fst.h"

#include <fstream>
#include <iterator>

#if FRUITCASE_TRACE
namespace juce { int fruitcaseUndoVariant(); } // Trace.cpp
#endif

namespace fruitcase
{
namespace
{
juce::File toFile (const std::filesystem::path& p) { return juce::File (juce::String (p.wstring().c_str())); }
} // namespace

juce::AudioProcessor::BusesProperties FruitcaseProcessor::makeBuses()
{
    using BP = juce::AudioProcessor::BusesProperties;
    if constexpr (FruitcaseProcessor::isInstrument())
        return BP().withOutput ("Output", juce::AudioChannelSet::stereo(), true);
    else
        return BP().withInput ("Input", juce::AudioChannelSet::stereo(), true)
                   .withOutput ("Output", juce::AudioChannelSet::stereo(), true);
}

FruitcaseProcessor::FruitcaseProcessor() : AudioProcessor (makeBuses())
{
    for (int i = 0; i < kNumSlots; ++i)
    {
        auto p = std::make_unique<SlotParameter> (i);
        slots[(size_t) i] = p.get();
        slotParam[(size_t) i] = -1;
        addParameter (p.release());
    }

    flDir = flhost::findFlInstall();
    if (flDir)
        for (auto& e : flhost::scanPlugins (*flDir))
        {
            if (e.generator != isInstrument() || ! e.restorable) continue;
            if (e.unsupportedReason.empty()) available.push_back (e);
            restorable.push_back (std::move (e));
        }

    loadTestPluginFromEnvironment();
    startTimerHz (30);
}

// Test hook for validators such as pluginval, which always start from a fresh instance: when the
// environment variable FRUITCASE_TEST_PLUGIN names an FL plugin id (e.g. "Sytrus"), that plugin is
// loaded at construction, as if picked in the editor. Unset (the normal case) it does nothing.
// It changes nothing in the saved state: a later setStateInformation replaces the plugin as usual.
void FruitcaseProcessor::loadTestPluginFromEnvironment()
{
    const auto id = juce::SystemStats::getEnvironmentVariable ("FRUITCASE_TEST_PLUGIN", {}).trim();
    if (id.isEmpty() || ! juce::MessageManager::existsAndIsCurrentThread()) return;
    for (const auto& e : available)
        if (id.equalsIgnoreCase (juce::String (e.id)))
        {
            loadPlugin (e);
            return;
        }
    lastError = "FRUITCASE_TEST_PLUGIN: no FL plugin '" + id + "'";
}

FruitcaseProcessor::~FruitcaseProcessor()
{
    stopTimer();
    unloadPlugin();
}

bool FruitcaseProcessor::isBusesLayoutSupported (const BusesLayout& layouts) const
{
    const auto& out = layouts.getMainOutputChannelSet();
    if (out != juce::AudioChannelSet::stereo() && out != juce::AudioChannelSet::mono())
        return false;
    if constexpr (! isInstrument())
        return layouts.getMainInputChannelSet() == out;
    return true;
}

// --- hosting -----------------------------------------------------------------------------------

flhost::HostCallbacks FruitcaseProcessor::makeCallbacks()
{
    flhost::HostCallbacks cb;
    cb.log = [] (const std::string& s) { juce::ignoreUnused (s); DBG ("[flhost] " << s); };
    cb.paramChangedByPlugin = [this] (int index) {
        if (index >= 0 && index < kMaxFlParams) changedByPlugin[(size_t) index] = true;
    };
    cb.paramNamesChanged = [this] { namesChanged = true; };
    cb.editorResized = [this] (int w, int h) {
        juce::MessageManager::callAsync ([this, w, h] { if (onHostedEditorResized) onHostedEditorResized (w, h); });
    };
    cb.crashed = [this] (const std::string& what) {
        juce::MessageManager::callAsync ([this, msg = juce::String (what)] {
            lastError = "The FL plugin crashed and was switched off to protect your session (" + msg
                      + "). Save your project, then pick the plugin again to reload it.";
            sendChangeMessage();
        });
    };
    cb.latencyChanged = [this] (int) { juce::MessageManager::callAsync ([this] { setLatencySamples (hostedLatency()); }); };
    return cb;
}

bool FruitcaseProcessor::loadPlugin (const flhost::FlPluginEntry& entry, const state::Bytes* stateToRestore)
{
    jassert (juce::MessageManager::existsAndIsCurrentThread());
    if (! flDir) { lastError = "FL Studio installation not found"; sendChangeMessage(); return false; }

    trace::text (this, "loadPlugin", juce::String (entry.id) + (stateToRestore != nullptr ? " (restore)" : " (new)"));
    std::string err;
    auto p = flhost::HostedPlugin::load (entry.dll, *flDir, makeCallbacks(), &err);
    if (! p)
    {
        lastError = "Could not load " + juce::String (entry.id) + ": " + juce::String (err);
        sendChangeMessage();
        return false;
    }

    p->setOffline (isNonRealtime());
    p->prepare (currentSampleRate, currentBlockSize);
    if (stateToRestore != nullptr)
    {
        if (! stateToRestore->empty()) p->restoreState (*stateToRestore);
    }
    else if (auto def = flhost::newInstancePreset (*flDir, entry))
    {
        // Freshly picked (not restored from a project): start from FL's own default, as FL does.
        // A missing or unreadable file just leaves the plugin empty.
        std::ifstream f (*def, std::ios::binary);
        state::Bytes file { std::istreambuf_iterator<char> (f), {} };
        if (auto preset = state::readFst (file)) p->restoreState (preset->pluginData);
    }

    {
        const juce::ScopedLock sl (hostLock);
        std::swap (hosted, p);
        hostedEntry = entry;
        // A restored state brings its slot map; a fresh pick starts with every slot empty.
        for (size_t i = 0; i < (size_t) kNumSlots; ++i)
            slotParam[i] = stateToRestore != nullptr && i < pendingMap.size() ? (int) pendingMap[i] : -1;
        presetName.clear();
        carriedChunks.clear(); // setStateInformation sets them again for a restored state
    }
    p.reset(); // destroy the previous plugin outside the lock

    savedBlob.reset(); // the loaded plugin is the source of truth now
    presets = flhost::listPresets (*flDir, entry);
    currentPreset = -1;
    lastError.clear();
    pendingMap.clear();
    refreshSlots (true);
    setLatencySamples (hostedLatency());
    sendChangeMessage();
    return true;
}

void FruitcaseProcessor::unloadPlugin()
{
    std::unique_ptr<flhost::HostedPlugin> old;
    {
        const juce::ScopedLock sl (hostLock);
        std::swap (old, hosted);
        hostedEntry.reset();
        presetName.clear();
        carriedChunks.clear();
    }
    old.reset();
    presets.clear();
    currentPreset = -1;
    refreshSlots (true);
    sendChangeMessage();
}

// newValues: a plugin or preset was loaded, so each assigned slot's start value becomes the knob's value now.
// Otherwise (the plugin renamed its parameters) start values stay, so undo still finds a knob's first value.
void FruitcaseProcessor::refreshSlots (bool newValues)
{
    endAllGestures();
    const int n = hosted ? std::min (kMaxFlParams, hosted->numParams()) : 0;
    trace::event (this, "refreshSlots", -1, 0.0, n);
    lastKnown.assign ((size_t) n, -1.0f);
    for (int p = 0; p < n; ++p) lastKnown[(size_t) p] = hosted->paramNormalized (p);
    paramSlot.assign ((size_t) n, -1);

    for (int i = 0; i < kNumSlots; ++i)
    {
        auto* s = slots[(size_t) i];
        int p = slotParam[(size_t) i];
        if (p < 0 || p >= n || paramSlot[(size_t) p] >= 0) p = -1; // unknown or duplicate: empty
        slotParam[(size_t) i] = p;
        s->setActive (p >= 0);
        s->setDisplayName (p >= 0 ? juce::String (flhost::displayParamName (hosted->paramName (p))) : juce::String());
        if (p >= 0)
        {
            paramSlot[(size_t) p] = i;
            const float v = lastKnown[(size_t) p];
            if (v >= 0.0f && newValues) { s->setValue (v); s->setStartValue (v); }
            else if (v >= 0.0f && v != s->resolve (s->getValue())) s->setValue (v);
            if constexpr (trace::enabled)
                trace::text (this, "slot", juce::String (i) + " = FL " + juce::String (p) + " " + juce::String (s->getValue(), 6)
                                               + " '" + s->getName (64) + "'");
        }
        else
            s->setValue (SlotParameter::kUntouched);
        lastSent[(size_t) i] = s->getValue();
    }
    updateHostDisplay (ChangeDetails().withParameterInfoChanged (true));
}

// The first move of an FL knob that has no slot yet: it takes the next free one. The slot stays at the marker
// value, which the DAW already knows; the knob's value before the move becomes the slot's start value, so an
// undo back to the marker goes back there. Returns -1 when all slots are taken.
int FruitcaseProcessor::assignSlot (int p, float valueBefore)
{
    int slot = -1;
    for (int i = 0; i < kNumSlots && slot < 0; ++i)
        if (slotParam[(size_t) i] < 0) slot = i;
    if (slot < 0)
    {
        trace::event (this, "assignSlot(full)", p);
        return -1;
    }
    auto* s = slots[(size_t) slot];
    const float v = juce::jlimit (0.0f, 1.0f, valueBefore);
    s->setDisplayName (juce::String (flhost::displayParamName (hosted->paramName (p))));
    s->setStartValue (v);
    s->setValue (SlotParameter::kUntouched);
    s->setActive (true);
    lastSent[(size_t) slot] = SlotParameter::kUntouched;
    slotParam[(size_t) slot] = p;
    paramSlot[(size_t) p] = slot;
    trace::text (this, "assignSlot", juce::String (slot) + " = FL " + juce::String (p) + " " + juce::String (v, 6) + " '" + s->getName (64) + "'");
    updateHostDisplay (ChangeDetails().withParameterInfoChanged (true));
    return slot;
}

bool FruitcaseProcessor::loadPreset (int index)
{
    jassert (juce::MessageManager::existsAndIsCurrentThread());
    if (! hosted || index < 0 || index >= (int) presets.size()) return false;

    const auto& preset = presets[(size_t) index];
    std::ifstream f (preset.file, std::ios::binary);
    state::Bytes file { std::istreambuf_iterator<char> (f), {} };
    std::string err;
    std::optional<state::FstPreset> p;
    if (! preset.native) p = state::readFst (file, &err);
    else if (file.empty()) err = "the file is missing or empty";
    if (! p && ! (preset.native && err.empty()))
    {
        lastError = "Could not read preset: " + juce::String (err);
        sendChangeMessage();
        return false;
    }
    {
        const juce::ScopedLock sl (hostLock); // the audio thread outputs silence meanwhile
        if (preset.native) hosted->loadFile (preset.file.string());
        else hosted->restoreState (p->pluginData);
        presetName = toFile (preset.file).getFileNameWithoutExtension();
    }
    trace::text (this, "loadPreset", presetName);
    currentPreset = index;
    lastError.clear();
    refreshSlots (true);
    sendChangeMessage();
    return true;
}

juce::File FruitcaseProcessor::getUserPresetFolder() const
{
    if (! hostedEntry) return {};
    if (auto dir = flhost::userPresetDir (*hostedEntry)) return toFile (*dir);
    return {};
}

void FruitcaseProcessor::selectPresetByName (const juce::String& name, const juce::File& file)
{
    {
        const juce::ScopedLock sl (hostLock);
        presetName = name;
    }
    currentPreset = -1;
    for (size_t i = 0; i < presets.size() && currentPreset < 0; ++i) // the file itself, if given
        if (file != juce::File() && toFile (presets[i].file) == file)
            currentPreset = (int) i;
    // By name only when no file is given (a restored state): a file saved outside the preset folders
    // keeps its name shown but must not tick a different preset that happens to share it.
    for (size_t i = 0; i < presets.size() && currentPreset < 0 && name.isNotEmpty() && file == juce::File(); ++i)
        if (toFile (presets[i].file).getFileNameWithoutExtension() == name) currentPreset = (int) i; // first with that name
}

bool FruitcaseProcessor::savePreset (const juce::File& file)
{
    jassert (juce::MessageManager::existsAndIsCurrentThread());
    if (! hosted || ! hostedEntry || ! flDir || hosted->isCrashed()) return false;

    state::FstPreset p;
    p.pluginName = flhost::presetPluginName (*hostedEntry, hosted->info().longName);
    p.flVersion = flhost::flVersionString (*flDir);
    p.pluginInfo = state::fstPluginInfo (isInstrument());
    p.pluginData = hosted->saveState();
    const auto bytes = state::writeFst (p);

    file.getParentDirectory().createDirectory();
    if (! file.replaceWithData (bytes.data(), bytes.size()))
    {
        lastError = "Could not save the preset to " + file.getFullPathName();
        sendChangeMessage();
        return false;
    }
    presets = flhost::listPresets (*flDir, *hostedEntry); // the new file shows up in the browser
    selectPresetByName (file.getFileNameWithoutExtension(), file);
    lastError.clear();
    sendChangeMessage();
    return true;
}

int FruitcaseProcessor::hostedLatency() const
{
    return hosted ? hosted->latencySamples() : 0;
}

void FruitcaseProcessor::timerCallback()
{
    if (! hosted) return;
    hosted->idle();

    if (namesChanged.exchange (false)) refreshSlots (false);

    // Knobs moved inside the FL editor: reflect them in the DAW, as one gesture per drag.
    constexpr juce::uint32 kEchoMs = 250;
    constexpr int kGestureEndTicks = 10; // ~330 ms without movement ends the drag
    const auto now = juce::Time::getMillisecondCounter();

    for (int i = 0; i < kNumSlots; ++i)
        if (hostOverrodeDrag[(size_t) i].exchange (false) && gestureTicks[(size_t) i] > 0)
        {
            // The DAW set a real value mid-drag (e.g. Ctrl+Z right after letting go): the drag is over, and
            // the DAW's value stands (it was already sent to the plugin).
            gestureTicks[(size_t) i] = 0;
            trace::event (this, "drag.endedByHost", i, slots[(size_t) i]->getValue());
            slots[(size_t) i]->endChangeGesture();
        }

    const bool leftButtonDown = juce::ModifierKeys::getCurrentModifiersRealtime().isLeftButtonDown();
    std::array<bool, kNumSlots> moved {};
    for (int p = 0; p < (int) paramSlot.size(); ++p)
    {
        if (! changedByPlugin[(size_t) p].exchange (false)) continue;
        const float v = hosted->paramNormalized (p);
        if (v < 0.0f) continue;
        const float before = std::exchange (lastKnown[(size_t) p], v);
        int i = paramSlot[(size_t) p];
        if (i < 0)
        {
            if (v == before) continue;
            i = assignSlot (p, before);
            if (i < 0) continue; // all slots taken: the knob works but isn't automatable
        }
        const auto idx = (size_t) i;
        // Within kEchoMs of the DAW setting this slot, a report from the plugin is our own echo,
        // unless a drag is open: then it is the user (the DAW's echoes of the drag keep hostSetMs fresh).
        if (! dragging[idx] && now - hostSetMs[idx].load() < kEchoMs)
        {
            trace::event (this, "fl.knobMoved(echoIgnored)", i, v);
            continue;
        }
        if (v == slots[idx]->resolve (slots[idx]->getValue())) continue;
        if (gestureTicks[idx] == 0)
        {
            // One mouse drags one knob: a drag on another knob is over. Ableton mixes up undo steps
            // when two gestures overlap (trace, 2026-12-07).
            for (int j = 0; j < kNumSlots; ++j)
                if (j != i && gestureTicks[(size_t) j] > 0) { gestureTicks[(size_t) j] = 0; endGesture (j); }
            rememberReported (i, slots[idx]->getValue()); // the DAW echoes the value before the drag too
            dragging[idx] = true;
            mouseGesture[idx] = leftButtonDown;
            slots[idx]->beginChangeGesture();
        }
        gestureTicks[idx] = kGestureEndTicks;
        moved[idx] = true;
        rememberReported (i, v);
        lastSent[idx] = v; // don't echo it back to the plugin
        trace::event (this, "fl.knobMoved", i, v);
        slots[idx]->setValueNotifyingHost (v);
    }

    // A mouse drag ends when the button is let go (each drag its own undo step, like Ableton's devices);
    // other changes (mouse wheel, keys) end after kGestureEndTicks without movement.
    for (int i = 0; i < kNumSlots; ++i)
    {
        const auto idx = (size_t) i;
        if (moved[idx] || gestureTicks[idx] == 0) continue;
        if (mouseGesture[idx] && ! leftButtonDown)
        {
            gestureTicks[idx] = 0;
            trace::event (this, "drag.mouseUp", i, slots[idx]->getValue());
            endGesture (i);
        }
        else if (--gestureTicks[idx] == 0)
            endGesture (i);
    }
}

void FruitcaseProcessor::endAllGestures()
{
    for (size_t i = 0; i < gestureTicks.size(); ++i)
        if (gestureTicks[i] > 0) { gestureTicks[i] = 0; endGesture ((int) i); }
}

// Ends a drag. The DAW's echoes may have left a stale value in the slot: the FL plugin's value is the
// truth, so it goes to the DAW as the drag's last value.
void FruitcaseProcessor::endGesture (int i)
{
    const auto idx = (size_t) i;
    if (hosted != nullptr && slotParam[idx] >= 0)
    {
        const float v = hosted->paramNormalized (slotParam[idx]);
        if (v >= 0.0f && v != slots[idx]->resolve (slots[idx]->getValue()))
        {
            lastSent[idx] = v;
            trace::event (this, "fl.knobMoved(dragEnd)", i, v);
            slots[idx]->setValueNotifyingHost (v);
        }
    }
    slots[idx]->endChangeGesture();
    dragging[idx] = false;
}

void FruitcaseProcessor::rememberReported (int i, float v)
{
    auto& r = reported[(size_t) i][(size_t) reportedNext[(size_t) i]];
    r.value = v;
    r.ms = juce::Time::getMillisecondCounter();
    reportedNext[(size_t) i] = (reportedNext[(size_t) i] + 1) % kReportedHistory;
}

bool FruitcaseProcessor::isDragEcho (int i, float v) const
{
    constexpr juce::uint32 kDragEchoMs = 120; // Ableton's echoes arrived within 72 ms (trace, 2026-12-07)
    const auto now = juce::Time::getMillisecondCounter();
    for (const auto& r : reported[(size_t) i])
        if (r.value.load() == v && now - r.ms.load() < kDragEchoMs) return true;
    return false;
}

// --- audio ---------------------------------------------------------------------------------------

void FruitcaseProcessor::prepareToPlay (double sampleRate, int maxBlockSize)
{
    currentSampleRate = sampleRate;
    currentBlockSize = std::max (1, maxBlockSize);
    const juce::ScopedLock sl (hostLock);
    missedMidi.prepare();
    if (hosted)
    {
        hosted->setOffline (isNonRealtime());
        hosted->prepare (currentSampleRate, currentBlockSize);
    }
}

void FruitcaseProcessor::handleMidi (const juce::MidiMessage& m)
{
    const int ch = m.getChannel() - 1;
    if (ch < 0 || ch >= 16) return;
    const auto c = (size_t) ch;
    if (m.isNoteOn())
    {
        const auto n = (size_t) m.getNoteNumber();
        if (sustainHeld[c][n]) { sustainHeld[c][n] = false; hosted->noteOff ((int) n, ch); } // struck again: the old one ends
        hosted->noteOn (m.getNoteNumber(), m.getFloatVelocity(), ch);
    }
    else if (m.isNoteOff())
    {
        // The sustain pedal is handled here, as FL does for its plugins: releases wait until it is lifted.
        if (sustainDown[c]) sustainHeld[c][(size_t) m.getNoteNumber()] = true;
        else hosted->noteOff (m.getNoteNumber(), ch);
    }
    else if (m.isPitchWheel())
        hosted->pitchBend ((float) (m.getPitchWheelValue() - 8192) / 8192.0f * 200.0f); // +-2 semitones

    // Controllers, aftertouch and program changes also go to plugins that want raw MIDI.
    if (m.isController() || m.isAftertouch() || m.isChannelPressure() || m.isProgramChange())
    {
        const auto* d = m.getRawData();
        hosted->midiIn (d[0], m.getRawDataSize() > 1 ? d[1] : 0, m.getRawDataSize() > 2 ? d[2] : 0);
    }

    if (m.isSustainPedalOn())
        sustainDown[c] = true;
    else if (m.isSustainPedalOff() || m.isResetAllControllers())
    {
        sustainDown[c] = false;
        for (int n = 0; n < 128; ++n)
            if (std::exchange (sustainHeld[c][(size_t) n], false)) hosted->noteOff (n, ch);
    }
    else if (m.isAllNotesOff() || m.isAllSoundOff())
    {
        resetSustain();
        hosted->allNotesOff();
    }
}

void FruitcaseProcessor::resetSustain()
{
    sustainDown.fill (false);
    for (auto& chan : sustainHeld) chan.fill (false);
}

void FruitcaseProcessor::renderSegment (juce::AudioBuffer<float>& buffer, int start, int length)
{
    if (length <= 0) return;
    const int numCh = std::min (2, buffer.getNumChannels());
    const float* in[2] {};
    float* out[2] {};
    for (int c = 0; c < numCh; ++c)
    {
        out[c] = buffer.getWritePointer (c, start);
        in[c] = out[c]; // effects process in place; the host copies the input first
    }
    hosted->process (isInstrument() ? nullptr : in, out, numCh, length);

    // A NaN or infinity from the FL plugin would poison the DAW's mix bus downstream: silence it.
    for (int c = 0; c < numCh; ++c)
        for (int i = 0; i < length; ++i)
            if (! std::isfinite (out[c][i])) out[c][i] = 0.0f;
}

// DAW automation -> hosted plugin (only values that changed). Call with hostLock held and a plugin loaded.
void FruitcaseProcessor::sendSlotValues()
{
    for (int i = 0; i < kNumSlots; ++i)
    {
        const int p = slotParam[(size_t) i];
        if (p < 0) continue; // empty slot: nothing to drive
        const float v = slots[(size_t) i]->getValue();
        if (v != lastSent[(size_t) i])
        {
            if (dragging[(size_t) i])
            {
                if (isDragEcho (i, v)) // the DAW repeating a value of the drag: stale, keep the plugin's value
                {
                    lastSent[(size_t) i] = v;
                    trace::event (this, "fl.setParam(echoDuringDrag)", i, v);
                    continue;
                }
                dragging[(size_t) i] = false; // a real value from the DAW: it wins, the timer closes the drag
                hostOverrodeDrag[(size_t) i] = true;
            }
            lastSent[(size_t) i] = v;
            hostSetMs[(size_t) i] = juce::Time::getMillisecondCounter();
            trace::event (this, "fl.setParam", i, v);
            hosted->setParamNormalized (p, slots[(size_t) i]->resolve (v)); // the marker means the start value
        }
    }
}

void FruitcaseProcessor::processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi)
{
    juce::ScopedNoDenormals noDenormals;
    const int n = buffer.getNumSamples();

    for (int ch = getTotalNumInputChannels(); ch < getTotalNumOutputChannels(); ++ch)
        buffer.clear (ch, 0, n);

    // Live, never wait for the plugin: skip the block, but keep its MIDI for the next one. An export can wait.
    std::optional<juce::ScopedLock> wait;
    if (isNonRealtime()) wait.emplace (hostLock);
    const juce::ScopedTryLock tl (hostLock); // re-entrant, so it succeeds after a wait
    if (! tl.isLocked() || ! hosted)
    {
        if (tl.isLocked()) missedMidi.clear();
        else missedMidi.keep (midi, n);
        if constexpr (isInstrument()) buffer.clear(); // effect: audio passes through untouched
        midi.clear();
        return;
    }

    if (! hosted->waitUntilReady (n)) // the plugin itself asked for a pause, and it's a long one
    {
        missedMidi.keep (midi, n);
        if constexpr (isInstrument()) buffer.clear();
        midi.clear();
        return;
    }

    if (auto* ph = getPlayHead())
        if (auto pos = ph->getPosition())
        {
            if (auto bpm = pos->getBpm()) transport.tempo = *bpm;
            if (auto ppq = pos->getPpqPosition()) transport.ppqPosition = *ppq;
            transport.playing = pos->getIsPlaying();
            if (auto ts = pos->getTimeSignature()) { transport.numerator = ts->numerator; transport.denominator = ts->denominator; }
        }
    hosted->setTransport (transport);

    sendSlotValues();

    // Sample-accurate MIDI: render up to each event, then apply it.
    int pos = 0;
    for (const auto meta : missedMidi.take (midi, n, (int) (currentSampleRate * 0.1)))
    {
        const int at = juce::jlimit (0, n, meta.samplePosition);
        renderSegment (buffer, pos, at - pos);
        pos = at;
        handleMidi (meta.getMessage());
    }
    renderSegment (buffer, pos, n - pos);

    if (getTotalNumOutputChannels() > 2)
        for (int ch = 2; ch < getTotalNumOutputChannels(); ++ch) buffer.clear (ch, 0, n);
    midi.clear();
}

// --- state -----------------------------------------------------------------------------------------

void FruitcaseProcessor::getStateInformation (juce::MemoryBlock& dest)
{
    // Snapshot under hostLock: DAWs may call this off the message thread. The lock is held only for the
    // copies; saveState runs outside it, because holding it would silence the audio thread (which only
    // try-locks) for the whole save.
    flhost::HostedPlugin* plugin = nullptr;
    state::PluginState ps;
    {
        const juce::ScopedLock sl (hostLock);
        if (hosted && hostedEntry)
        {
            sendSlotValues(); // values the DAW set while no audio ran (e.g. CLAP params flush) belong in the save
            plugin = hosted.get();
            ps.pluginId = hostedEntry->id;
            ps.relPath = hostedEntry->relPath;
            ps.absPath = hostedEntry->dll.string();
            ps.presetName = presetName.toStdString();
            ps.unknownChunks = carriedChunks; // chunks from a newer Fruitcase survive a resave
        }
    }
    if (plugin == nullptr)
    {
        dest = savedBlob; // whatever we couldn't load, byte for byte (empty if nothing was ever loaded)
        return;
    }

    ps.platform = state::currentPlatform();
    for (int i = 0; i < kNumSlots; ++i) ps.paramMap.push_back (slotParam[(size_t) i]);
    ps.data = plugin->saveState();
    const auto bytes = state::write (ps);
    dest.replaceAll (bytes.data(), bytes.size());
    trace::event (this, "proc.getState", -1, 0.0, (int) bytes.size());
}

void FruitcaseProcessor::keepUnloaded (const juce::String& why)
{
    unloadPlugin(); // getState returns savedBlob only while nothing is hosted
    lastError = why + " Its settings are kept and will be saved unchanged.";
    sendChangeMessage();
}

void FruitcaseProcessor::setStateInformation (const void* data, int size)
{
    trace::event (this, "proc.setState", -1, 0.0, size);
    const juce::MemoryBlock blob (data, (size_t) juce::jmax (0, size));
    std::string err;
    auto s = state::read (static_cast<const std::uint8_t*> (blob.getData()), blob.getSize(), &err);
    savedBlob = blob; // loadPlugin clears it once the plugin is restored
    if (! s)
        return keepUnloaded ("Could not read the saved Fruitcase state (" + juce::String (err)
                             + "); it may come from a newer Fruitcase.");

    const juce::String id (s->pluginId);
    if (! flDir)
        return keepUnloaded ("FL plugin '" + id + "' not found: FL Studio was not found on this computer.");

    auto entry = flhost::resolvePlugin (restorable, s->pluginId, s->relPath);
    if (! entry)
        return keepUnloaded ("FL plugin '" + id + "' not found. Is FL Studio installed?");

    // Slot map: only one from this slot layout. Older saves (256 slots, slot i = FL parameter i) start empty.
    // Up to 0.1.2 there were 64; they mean the same, and the rest start empty.
    const auto savedSlots = s->paramMap.size();
    pendingMap = savedSlots == 64 || savedSlots == (size_t) kNumSlots ? s->paramMap : std::vector<std::int32_t> {};
    if (! loadPlugin (*entry, &s->data))
        return keepUnloaded (lastError + ".");
    {
        const juce::ScopedLock sl (hostLock);
        carriedChunks = std::move (s->unknownChunks);
    }
    if (! s->presetName.empty())
    {
        selectPresetByName (juce::String (s->presetName));
        sendChangeMessage();
    }
}

juce::String FruitcaseProcessor::getStatusText() const
{
    if constexpr (trace::enabled)
        if (lastError.isEmpty()) return "TRACE BUILD (not for release) - " + juce::String (hosted ? hosted->info().longName : "");
    if (lastError.isNotEmpty()) return lastError;
    if (! flDir) return "FL Studio installation not found";
    if (hosted)
    {
        juce::String s = juce::String (hosted->info().longName) + " - " + juce::String (hosted->numParams()) + " parameters";
        if (hosted->info().isDemo) s << " - plugin reports demo mode";
        return s;
    }
    return juce::String ((int) available.size()) + (isInstrument() ? " FL generators" : " FL effects") + " available";
}

juce::AudioProcessorEditor* FruitcaseProcessor::createEditor()
{
    return new FruitcaseEditor (*this);
}

} // namespace fruitcase

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new fruitcase::FruitcaseProcessor();
}
