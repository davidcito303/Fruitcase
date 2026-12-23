# Changelog

All notable changes to Fruitcase. The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and versions follow [Semantic Versioning](https://semver.org/).

## [Unreleased]

## [0.1.3] - 2026-12-23
Fruitcase 0.1.2 with improvements by David Álvarez, from Fruit2Live.
### Added
- The piano in an FL plugin's own window plays.
- Only the automation you use: 128 automation slots instead of 64, so Ableton doesn't list the empty ones. A knob appears,
  with its name, once you move it. Projects saved with 64 slots still open.
- `FRUITCASE_FL_PATH`: the FL Studio folder to use, for one that isn't in the usual place. Plugins are also found when
  their DLL's name only starts with the folder's name. Not tested in a DAW yet.

### Changed
- Transistor Bass gets the pitch, tempo, song time, panning and soft saturation Fruit2Live gives it. Every other plugin is
  driven as before.
- Without an `FL64.exe` to read the version from, plugins are told it's FL Studio 21.1. Not tested in a DAW yet.
- No update button, as the official installer would replace this version.

### Fixed
- The audio waits up to 2 ms for the short pauses a plugin asks for while it is edited, so they no longer cut the sound.
- Notes that arrive during a longer pause, such as a preset loading, are kept and played afterwards.

## [0.1.2] - 2026-12-23
### Fixed
- Notes played at the moment the DAW saved the project or a preset was loading could get lost or hang. They are now
  played as soon as the plugin is ready.
- Arpeggiators, sequencers and tempo-synced effects could restart or drift: almost every note made Fruitcase tell the
  plugin that the song position had jumped.
- Sawer, Sakura, Minisynth, GMS and Morphine play.
- GMS, Minisynth, Morphine and Toxic Biohazard show their presets, both in Fruitcase's preset menu and in the menu
  inside the plugin's window.
- DAW automation of GMS, Morphine, Minisynth and Toxic Biohazard jumped to the maximum instead of following the curve.

### Changed
- Wasp and Wasp XT are no longer in the plugin list: they have no 64-bit version, and FL Studio 2026 only ships a
  placeholder for them. Projects that contain one still open.

### Known limitations
- The demo versions of Sakura, Sawer, PoiZone, GMS, Morphine and Toxic Biohazard don't take back a saved sound: when you
  reopen the project, they start with their default sound. That's a limit of the plugin's demo.

## [0.1.1] - 2026-12-23
### Fixed
- FL instruments played every note five octaves too high. Middle C is now middle C. If you moved your notes down to
  make up for it, move them back up after updating.
- Notes for plugins that use FL's older note format (SimSynth, Fruity DrumSynth Live).
- FPC finds its factory samples.
- Held notes could keep sounding after the DAW stopped (Kepler).

### Added
- Update button: Fruitcase looks for a new version on GitHub at most once a day when its window is opened, and can
  download and start the installer. The new "..." menu checks at once or switches the daily check off.
- FL Keys, FPC and Fruity DrumSynth Live play and are in the plugin list. A new one starts with its default preset.

### Known limitations
- Sawer, Sakura, Minisynth, Wasp and Wasp XT may stay silent; GMS and Morphine may need a preset loaded first.

## [0.1.0] - 2026-12-15
### Added
- Fruitcase Instrument and Fruitcase Effect as VST3 and CLAP plugins for Windows (64-bit).
- Hosts the FL Studio plugins from your own FL Studio installation: 138 of FL Studio 2026's 141 load. Older FL
  versions (20 and up) may work but haven't been tested.
- FL plugin editor inside the DAW, FL preset browser, saving presets to FL's user preset folder.
- FL parameters exposed as DAW-automatable parameters: 64 slots, each taken by an FL knob the first time it's
  moved. Knob moves in the FL editor can be undone in the DAW.
- Settings and the preset name saved with the DAW project. A project whose FL plugin is missing keeps
  its settings unchanged.
- Sustain pedal for FL generators. MIDI controllers (mod wheel, aftertouch, ...) reach the FL plugins that read
  MIDI themselves (Fruity LSD, Pitcher, ...); for the others, map the controller to a Fruitcase parameter in the DAW.
- Windows installer (unsigned).

### Known limitations
- A crashing FL plugin can crash the DAW.
- FL Keys, FPC and Fruity DrumSynth Live don't play yet and are hidden.
- In Ableton, several moves of the same knob in a row are undone together as one step.
- Only knob-style FL parameters can be undone in the DAW. Edits that aren't parameters (envelope and
  curve drawing, sample loads) are part of the plugin's saved state but not of the DAW's undo history.

[Unreleased]: https://github.com/MauriceVanMental/Fruitcase/compare/v0.1.2...HEAD
[0.1.2]: https://github.com/MauriceVanMental/Fruitcase/compare/v0.1.1...v0.1.2
[0.1.1]: https://github.com/MauriceVanMental/Fruitcase/compare/v0.1.0...v0.1.1
[0.1.0]: https://github.com/MauriceVanMental/Fruitcase/releases/tag/v0.1.0
