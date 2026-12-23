// SPDX-License-Identifier: AGPL-3.0-or-later
// Plugin scanning against a fake FL install: the hidden list and missing plugins. No FL Studio needed.
#include "flhost/FlInstall.h"
#include "flhost/HostedPlugin.h"
#include "flhost/PluginPianoNotes.h"
#include "flhost/TransistorBass.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>

namespace fs = std::filesystem;
using namespace fruitcase::flhost;

static int failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (! (cond)) { std::printf ("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); ++failures; } \
    } while (0)

#if defined(_WIN32)
#define PLUGIN_EXT ".dll"
#else
#define PLUGIN_EXT ".dylib"
#endif

static void addPlugin (const fs::path& root, const char* kind, const char* name)
{
    const auto dir = root / "Plugins" / "Fruity" / kind / name;
    fs::create_directories (dir);
    std::ofstream (dir / (std::string (name) + "_x64" PLUGIN_EXT)) << "x";
}

static const FlPluginEntry* find (const std::vector<FlPluginEntry>& v, const char* id)
{
    for (auto& e : v) if (e.id == id) return &e;
    return nullptr;
}

// Notes from the piano in an FL plugin's window come out in order, with the colour removed.
static void testPianoNotes()
{
    PluginPianoNotes notes;
    PianoNote n;
    CHECK (! notes.pop (n));
    notes.noteOn (60 | (3 << 16), 90);
    notes.noteOn (61, -1); // no velocity given
    notes.noteOff (60);
    notes.noteOnOff (62, 200);
    notes.noteOnOff (62, 0);
    notes.noteOn (500, 90); // not a key
    CHECK (notes.pop (n) && n.note == 60 && n.velocity == 90);
    CHECK (notes.pop (n) && n.note == 61 && n.velocity == 100);
    CHECK (notes.pop (n) && n.note == 60 && n.velocity == 0);
    CHECK (notes.pop (n) && n.note == 62 && n.velocity == 127);
    CHECK (notes.pop (n) && n.note == 62 && n.velocity == 0);
    CHECK (! notes.pop (n));

    for (int i = 0; i < 1000; ++i) notes.noteOn (60, 100); // never overwrites unread notes
    int count = 0;
    while (notes.pop (n)) ++count;
    CHECK (count == 255);
}

// Transistor Bass gets what Fruit2Live gives it; no other plugin does.
static void testTransistorBass()
{
    namespace tb = transistorbass;
    CHECK (tb::matches ("Transistor Bass") && ! tb::matches ("Sytrus") && ! tb::matches ("Harmor") && ! tb::matches (""));
    CHECK (tb::pitchCents (48) == 0.0f && tb::pitchCents (60) == 1200.0f);
    CHECK (tb::songTime (0, 2.0, 120.0) == 2.0);
    CHECK (tb::songTime (0x80000000, 2.0, 120.0) == 2.0); // GT_LocalTime is a flag, not a format
    CHECK (tb::songTime (1, 2.0, 120.0) == 1000.0);
    CHECK (tb::songTime (4, 2.0, 120.0) == 192.0);
    const auto bits = (std::int32_t) tb::timeMultiplier();
    float speed = 0.0f;
    std::memcpy (&speed, &bits, sizeof speed);
    CHECK (speed == 1.0f);
    CHECK (tb::saturate (0.0f) == 0.0f && tb::saturate (4.0f) < 1.0f && tb::saturate (-4.0f) > -1.0f);
    float l = 0.0f, r = 0.0f;
    tb::computeLRVol (l, r, 0.0f, 1.0f);
    CHECK (std::abs (l - r) < 1.0e-6f && std::abs (l * l + r * r - 1.0f) < 1.0e-6f);
}

int main()
{
    testPianoNotes();
    testTransistorBass();

    // Voice pitch: middle C is 0 cents, 100 per semitone. The key counts from MIDI note 0.
    CHECK (voiceKeyCents (60) == 6000.0f);
    CHECK (voicePitchCents (60) == 0.0f);
    CHECK (voicePitchCents (72) == 1200.0f);
    CHECK (voicePitchCents (0) == -6000.0f);

    const auto root = fs::temp_directory_path() / "fruitcase_flhost_tests";
    std::error_code ec;
    fs::remove_all (root, ec);
    addPlugin (root, "Generators", "Sytrus");
    addPlugin (root, "Generators", "FL Keys");
    addPlugin (root, "Generators", "FPC");
    addPlugin (root, "Generators", "Fruity DrumSynth Live");
    addPlugin (root, "Generators", "FL Studio Mobile");
    addPlugin (root, "Generators", "Wasp XT");
    addPlugin (root, "Effects", "Fruity Reeverb 2");

    const auto all = scanPlugins (root);
    CHECK (all.size() == 7);

    // Normal plugins: shown and restorable.
    for (auto id : { "Sytrus", "Fruity Reeverb 2" })
        if (auto e = find (all, id)) { CHECK (e->unsupportedReason.empty()); CHECK (e->restorable); }
        else CHECK (! "plugin missing from scan");

    // Hidden until they played notes; now shown like any other.
    for (auto id : { "FL Keys", "FPC", "Fruity DrumSynth Live" })
        if (auto e = find (all, id)) { CHECK (e->unsupportedReason.empty()); CHECK (e->restorable); }
        else CHECK (! "plugin missing from scan");

    // Placeholders without a 64-bit version: hidden, but a project that has one still opens.
    if (auto e = find (all, "Wasp XT")) { CHECK (! e->unsupportedReason.empty()); CHECK (e->restorable); }
    else CHECK (false);
    // Mobile: hidden and never loaded.
    if (auto e = find (all, "FL Studio Mobile")) { CHECK (! e->unsupportedReason.empty()); CHECK (! e->restorable); }
    else CHECK (! "plugin missing from scan");

    // Resolving a saved state: by id (any case), by relative path, or not at all.
    CHECK (resolvePlugin (all, "sytrus", {}).has_value());
    CHECK (resolvePlugin (all, "Renamed", "Plugins/Fruity/Generators/Sytrus/Sytrus_x64" PLUGIN_EXT).has_value());
    CHECK (! resolvePlugin (all, "Harmor", "Plugins/Fruity/Generators/Harmor/Harmor_x64" PLUGIN_EXT).has_value());
    CHECK (! resolvePlugin ({}, "Sytrus", {}).has_value()); // FL Studio not found at all

    // FL's default for a new FLEX: only FLEX, and only when the file exists.
    FlPluginEntry flex; flex.id = "FLEX"; flex.generator = true;
    CHECK (! newInstancePreset (root, flex).has_value());
    fs::create_directories (root / "Data" / "System");
    std::ofstream (root / "Data" / "System" / "FLEX.fst") << "x";
    std::ofstream (root / "Data" / "System" / "Sytrus.fst") << "x";
    CHECK (newInstancePreset (root, flex) == root / "Data" / "System" / "FLEX.fst");
    if (auto e = find (all, "Sytrus")) CHECK (! newInstancePreset (root, *e).has_value());

    // FL Keys and the drum plugins start with their factory default.
    if (auto e = find (all, "FPC"))
    {
        CHECK (! newInstancePreset (root, *e).has_value());
        const auto dir = root / "Data" / "Patches" / "Plugin presets" / "Generators" / "FPC";
        fs::create_directories (dir);
        std::ofstream (dir / "Default.fst") << "x";
        CHECK (newInstancePreset (root, *e) == dir / "Default.fst");
    }

    // Presets in a plugin's own format are listed too, but only for that plugin.
    {
        FlPluginEntry gms; gms.id = "GMS"; gms.generator = true;
        const auto gens = root / "Data" / "Patches" / "Plugin presets" / "Generators";
        fs::create_directories (gens / "GMS" / "Basses");
        std::ofstream (gens / "GMS" / "Basses" / "Test Deep.gmsynth") << "x";
        std::ofstream (gens / "GMS" / "Test Plain.fst") << "x";
        std::ofstream (gens / "GMS" / "Test Other.tbio") << "x";
        int native = 0, fst = 0, other = 0;
        for (const auto& p : listPresets (root, gms))
        {
            if (p.user) continue; // whatever is in this computer's Documents
            if (p.name == "Test Deep") { ++native; CHECK (p.native && p.category == "Basses"); }
            else if (p.name == "Test Plain") { ++fst; CHECK (! p.native); }
            else ++other;
        }
        CHECK (native == 1 && fst == 1 && other == 0);
    }

    // Save dialog folders: created up front, removed again when nothing was saved into them.
    const auto presetDir = root / "Docs" / "Plugin presets" / "Generators" / "Sytrus";
    fs::create_directories (root / "Docs");
    auto made = createFolders (presetDir);
    CHECK (fs::is_directory (presetDir));
    CHECK (made.size() == 3 && made.front() == root / "Docs" / "Plugin presets" && made.back() == presetDir);
    CHECK (createFolders (presetDir).empty()); // already there
    removeFoldersIfEmpty (made);               // cancelled: all three go, the existing parent stays
    CHECK (! fs::exists (root / "Docs" / "Plugin presets") && fs::is_directory (root / "Docs"));
    made = createFolders (presetDir);
    std::ofstream (presetDir / "Mine.fst") << "x";
    removeFoldersIfEmpty (made);               // saved: everything stays
    CHECK (fs::exists (presetDir / "Mine.fst"));
    fs::remove (presetDir / "Mine.fst");
    std::ofstream (root / "Docs" / "Plugin presets" / "other.txt") << "x";
    removeFoldersIfEmpty (made);               // only the empty inner folders go
    CHECK (! fs::exists (root / "Docs" / "Plugin presets" / "Generators") && fs::exists (root / "Docs" / "Plugin presets"));

    // Parameter names without FL's hint-bar markup (real names from FL 2026 plugins).
    CHECK (displayParamName ("^b^aLow cut") == "Low cut");
    CHECK (displayParamName ("^aType") == "Type");
    CHECK (displayParamName ("^d^aHold visualization") == "Hold visualization");
    CHECK (displayParamName ("^b^a^^Space ^Play / pause") == "Play / pause");
    CHECK (displayParamName ("^b^a^^M^Mute audio") == "Mute audio");
    CHECK (displayParamName ("^b^a^^(shift-click for I + II) ^Mode") == "Mode");
    CHECK (displayParamName ("Main - Master level") == "Main - Master level");
    CHECK (displayParamName ("LFO1->DCO1 Amount ") == "LFO1->DCO1 Amount");
    CHECK (displayParamName ("^b^a") == "");
    CHECK (displayParamName ("^^unclosed") == "^^unclosed");

    fs::remove_all (root, ec);
    std::printf (failures == 0 ? "all flhost tests passed\n" : "%d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
}
