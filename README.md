# Fruitcase

[![CI](https://github.com/MauriceVanMental/Fruitcase/actions/workflows/ci.yml/badge.svg)](https://github.com/MauriceVanMental/Fruitcase/actions/workflows/ci.yml)
[![Release](https://img.shields.io/github/v/release/MauriceVanMental/Fruitcase?include_prereleases)](https://github.com/MauriceVanMental/Fruitcase/releases)
[![License: AGPL-3.0](https://img.shields.io/badge/license-AGPL--3.0-blue)](LICENSE)

> **Fruitcase 0.1.3.** [Fruitcase 0.1.2](https://github.com/MauriceVanMental/Fruitcase) by MauriceVanMental,
> modified on 2026-12-23 with improvements by David Álvarez.
> See [what's new](#whats-new-in-this-version) and [who made what](#credits).

Use the FL Studio plugins installed on your computer (Sytrus, Harmor, FLEX, the Fruity effects, …) in any
DAW, as VST3 or CLAP plugins.

![Harmor and Gross Beat running in Ableton Live 12 through Fruitcase](docs/images/ableton.png)

* **Fruitcase Instrument** hosts an FL generator.
* **Fruitcase Effect** hosts an FL effect.

Fruitcase uses your own FL Studio installation. It ships no Image-Line files and never
patches or fakes a plugin's licence checks.

## What's new in this version
* **Transistor Bass** sounds and follows the song as in Fruit2Live. It gets its own pitch, tempo, song time and panning,
  and a soft saturation that rounds off the resonance's peaks instead of letting them clip. No other plugin is changed by this.
* **The piano in the plugin's window plays**, in Harmor, Transistor Bass and any other FL plugin that has one.
* **Only the automation you use**: 128 automation slots instead of 64, so Ableton doesn't list the empty ones. A knob
  appears, with its name, once you move it.
* **Edit while it plays**: the audio waits up to 2 ms for the short pauses a plugin asks for while it is edited, so the
  sound isn't cut. In longer ones, such as loading a preset, the notes are kept and played afterwards.
* **Your own presets**: **Save** keeps them in FL's preset folder for that plugin (already in Fruitcase 0.1.2).
* **More FL Studio folders** (not tested in a DAW yet): set `FRUITCASE_FL_PATH` to use an FL Studio in another folder.

It has the same name and plugin IDs as Fruitcase, so it takes its place, and projects made with Fruitcase open with it.

## Requirements
* Windows 10 or 11, 64-bit
* FL Studio, installed on the same computer. Tested with FL Studio 2026; older versions (20 and up) may work
* A DAW that loads VST3 or CLAP plugins

## Install
[Build it](#building), then close your DAW and run `tools\install.cmd` as administrator. It copies **Fruitcase Instrument**
and **Fruitcase Effect** to `C:\Program Files\Common Files\VST3` and `...\CLAP`, over the official ones if they're there.

The installer in [Fruitcase's releases](https://github.com/MauriceVanMental/Fruitcase/releases) is the official version. It
doesn't have these improvements, and running it puts the official version back. That's also why this version doesn't look
for updates.

## Usage
* Pick an FL plugin from the list at the top. Its own editor opens below.
* Browse FL's presets with the preset menu or the arrows. **Save** writes a preset to FL's user preset
  folder, so FL Studio sees it too.
* Move a knob in the FL plugin's window and it appears as an automatable parameter in your DAW (up to 128 per
  plugin, in the order you first touch them). In Ableton, turn on **Configure** to keep it in the device panel.
* Everything is saved with your DAW project. If the FL plugin is missing when a project opens, Fruitcase
  shows a message and keeps the settings unchanged.

## Status (2026-12-23)
Beta. The improvements in 0.1.3 pass the automatic tests. In Ableton Live, the piano in the window of Harmor and
Transistor Bass plays, and Transistor Bass's cutoff works as it should. Other plugins' pianos haven't been checked yet.

Fruitcase v0.1.2 was tested in Ableton Live 12. DAW knobs and automation move FL parameters correctly, and undo (Ctrl+Z) of FL
knob moves works. Sustain pedal support is new and not tested in a DAW yet. 138 of FL Studio 2026's 141 plugins load.

v0.1.0 played FL instruments five octaves too high, so please update. If you moved your notes down to make up for it,
move them back up afterwards. See the [changelog](CHANGELOG.md).

Known limitations:
* An FL plugin that crashes can take the DAW down with it. Save often.
* Wasp and Wasp XT can't work: they have no 64-bit version.
* The demo versions of some FL plugins (Sakura, Sawer, PoiZone, GMS, Morphine, Toxic Biohazard) don't take back a saved
  sound: when you reopen the project, they start with their default sound. That's a limit of the plugin's demo.
* The mod wheel and other MIDI controllers only reach FL plugins that read MIDI themselves (Fruity LSD, Pitcher).
  For the others, map the controller to a Fruitcase parameter in your DAW, like "Link to controller" in FL.
* Undo (Ctrl+Z) in Ableton: several moves of the same FL knob in a row are undone together as one step.
* macOS isn't supported yet.

See the [roadmap](docs/ROADMAP.md) for what's next, and [Issues](https://github.com/MauriceVanMental/Fruitcase/issues)
to report a problem.

## Building
See [CONTRIBUTING.md](CONTRIBUTING.md). In short, with Visual Studio 2022 Build Tools, CMake and Ninja installed:

```
tools\build.cmd
```

## Documentation
* [Architecture](docs/ARCHITECTURE.md): layers, parameters, saved state format
* [FL plugin interface](docs/SDK.md): how FL plugins are hosted, and the undocumented behaviour they need
* [Roadmap](docs/ROADMAP.md)
* [Changelog](CHANGELOG.md)

## Credits
* Fruitcase: © MauriceVanMental and its contributors.
* The improvements in 0.1.3, and Fruit2Live, which they come from: © 2026 David Álvarez.

## License
[AGPL-3.0](LICENSE), for all of it.

Fruitcase is not affiliated with or endorsed by Image-Line. FL Studio is a trademark of Image-Line.
