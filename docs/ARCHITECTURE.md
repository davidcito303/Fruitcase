# Fruitcase architecture

Fruitcase loads Image-Line's native FL Studio plugins (Sytrus, Harmor, Fruity effects, …)
inside any DAW, as standard plugins. It comes in two products built from one codebase:

| Product              | Role       | I/O                                        |
|----------------------|------------|--------------------------------------------|
| Fruitcase Instrument | instrument | MIDI in → stereo out                       |
| Fruitcase Effect     | effect     | stereo in (+ optional sidechain) → stereo out |

## Requirements

1. **Any DAW**: ship VST3 (Windows/macOS), AU (macOS, needed for Logic and GarageBand) and CLAP.
   Standalone is optional. AAX is a later decision, because it needs Avid developer signing.
2. **Any device FL plugins exist on**: Windows x64, Windows ARM64 (if Image-Line ships ARM64 builds),
   and macOS (Apple Silicon and Intel). Linux, iOS and Android can't be supported, because Image-Line
   ships no native plugin binaries for them.
3. **No licence circumvention.** Fruitcase only loads plugins from the user's own installed
   FL Studio. It never patches, spoofs or bypasses registration or demo checks. If a hosted plugin
   reports demo or unlicensed mode, Fruitcase shows that.
4. **Portable projects**: a project saved on Windows must reopen on macOS, and the reverse,
   whenever the same FL plugin is installed there.
5. **Backward compatibility**: read the FLBR v2 state written by the first Fruitcase build (see "State format").

## Layers

```
┌─────────────────────────────────────────────────────────────┐
│  Format adapters (VST3 / AU / CLAP)  — framework-generated  │
├─────────────────────────────────────────────────────────────┤
│  FruitcaseProcessor / FruitcaseEditor                        │
│   - plugin picker, parameter-slot bank, state (FLBR v3)     │
├─────────────────────────────────────────────────────────────┤
│  flhost::Host  — host side of Image-Line's plugin interface │
│   - audio/MIDI/tempo/transport bridge, param enumeration,   │
│     editor embedding, state save/restore passthrough        │
├─────────────────────────────────────────────────────────────┤
│  flhost::platform  — per-OS: library loading, install       │
│   discovery, native window parenting  (win/ , mac/)         │
└─────────────────────────────────────────────────────────────┘
```

* `src/state/`: FLBR reader and writer. Pure C++ with no framework dependency, unit-tested against
  `tests/fixtures/legacy/*.flbr`.
* `src/flhost/`: framework-independent. It knows nothing about VST3, AU or CLAP.
* `src/flhost/platform/{win,mac}/`: `LoadLibrary`/`dlopen` (or a CFBundle), FL install discovery
  (registry on Windows, `/Applications/FL Studio*.app` on macOS) and native editor window handles.
* `src/plugin/`: framework glue for the two products.

## Parameters

* A fixed bank of 128 slots (hosts dislike parameter counts that change). With at most 64, Ableton lists them
  all, empty ones included; with more, its panel starts empty and only the knobs in use show up.
* Slots start empty. Moving a knob in the FL editor assigns it to the next free slot, which is then **named
  after the FL parameter**, and the host is told the parameter info changed.
* Every slot starts at a marker value (`0.1234567687`) that means "the FL knob's value before its first move".
  Ableton reads a parameter's undo baseline once, when the device is created, so this lets undo return a knob
  to where it was before it was assigned.
* The slot → FL parameter map is stored in the state (`PMAP`), so automation survives reloads.

## State format (FLBR v3)

Little-endian. A chunked layout makes it extensible and portable:

```
"FLBR"  u32 version=3  u32 chunkCount
repeat: 4-byte tag, u32 length, bytes
  PLID  hosted plugin identity: FL internal name, e.g. "Sytrus" (portable key)
  RELP  path relative to the FL plugin root, '/'-separated (hint)
  ABSP  absolute path where it was saved (last-resort hint)
  PLAT  "win-x64" | "win-arm64" | "mac-arm64" | "mac-x64"
  PMAP  slot → hosted-parameter index map
  PNAM  optional: name of the last loaded/saved FL preset (UTF-8); only written when there is one
  DATA  the hosted plugin's own saved state, opaque and passed through unchanged
```

To resolve the plugin on load, try PLID (by scanning the local FL install), then RELP, then ABSP.
If none resolves, keep the blob untouched and show "plugin not found". **Never discard state** the
user can't currently load. Version 2 blobs are read and upgraded on the next save.

Version 2, written by the first Fruitcase build (Windows only): `"FLBR"`, `u32 version=2`, then three
`u32 length + bytes` fields: the absolute DLL path, the path relative to the FL folder, and the plugin's own
state. Test fixtures (Sytrus, Harmor) are in `tests/fixtures/legacy/`.
New optional chunks keep the version at 3: a state without them is written exactly as before. Builds since
PNAM keep chunks they don't know (from a newer Fruitcase) and write them back on the next save of the same
plugin. Older builds ignore PNAM and drop it (and any other unknown chunk) if they resave the state.

## Lessons from the first build

1. **Hard-coded FL version path** (`…\FL Studio 21\Plugins\Fruity\…`) breaks when FL is updated.
   → Discover the install, and key plugins by identity.
2. **Windows-only absolute paths in state** → v3 stores portable identity first.
3. **Anonymous parameter bank** → named, mapped slots.
4. **Tested in Ableton only** → CI and a manual matrix across DAWs.

## Decisions (2026-11-28)

* **Framework**: JUCE 8.0.15, with CLAP through clap-juce-extensions. Fruitcase is open source under
  AGPL-3.0, which is compatible with JUCE's AGPL option.
* **Image-Line plugin SDK**: the headers are used, fetched from the fpsdk crate at configure time.
  Image-Line calls hosting "possible but unsupported". See `docs/SDK.md`.
* **First build's VST3 class ID**: not reused. Fruitcase has fresh IDs; old sets get converted by hand.
* **Prior art**: FL Studio itself can be loaded as a VST plugin. Fruitcase is instead a single,
  lightweight, per-plugin wrapper.

## As built (Windows)

* `src/state/`: FLBR v2/v3 (`Flbr.*`) and the `.fst` preset reader (`Fst.*`). No dependencies.
* `src/flhost/`: `HostedPlugin.h` (API), `FlInstall.*` (install, plugin and preset discovery),
  `win/HostedPluginWin.cpp` (host implementation), `HostedPluginStub.cpp` (other platforms).
* `src/plugin/`: JUCE processor, editor (picker, presets, embedded FL editor), `SlotParameter`.
* `tools/flprobe/`: command-line host that exercises loading, rendering, state and presets without a DAW.

Threading: the processor's `hostLock` is only `try`-locked on the audio thread, and the FL-facing
`MixGate` never blocks it. Message-thread work (loading, presets, state) takes `hostLock` briefly.
