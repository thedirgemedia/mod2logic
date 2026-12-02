# Mod2Logic

Converts tracker songs (MOD, XM, S3M, IT, MPTM, MO3, MED, PlayerPRO MADH/MADK and
the other formats OpenMPT reads) into Logic Pro projects.

note: vibe coded.

Each song becomes a folder next to it:

```
Song (Logic)/
  Song.logicx            one Sampler track per instrument, notes, volume, pan,
                         pitch bend and tempo; the instruments are stored in the project
  Samples/               the samples the instruments play
  Sampler Instruments/   the same instruments as .exs files
  Song.mid               MIDI file, one track per instrument
  Song.sf2               SoundFont of the instruments
  How to open in Logic.txt
```

The folder is a Logic project folder: keep it together when moving it.

## Requirements

- macOS 12 or later, Apple Silicon or Intel
- Logic Pro 13 to open the projects (the template was saved by Logic 13)
- Xcode or the Command Line Tools to build

## Build

```
./build.sh
```

Produces `build/Mod2Logic.app` and `build/mod2logic`. For an Intel build:
`ARCH=x86_64 ./build.sh`.

## Use

Drag songs onto the Mod2Logic window or its icon. From the terminal:

```
build/mod2logic song.xm [more songs] [-o output-folder] [-t template.logicx]
```

## How it works

- **Reading songs.** Formats OpenMPT supports are played tick by tick with
  OpenMPT's engine, recording each channel's notes, pitch, volume and panning.
  PlayerPRO's own formats are read with the PlayerPRO engine.
- **MIDI.** One track per instrument. Pitch effects become pitch bend (range 24
  semitones), volume changes after a note starts become CC11, panning CC10. When an
  instrument plays overlapping notes, the extra notes go on tracks named
  "NN Name (2)", "(3)".
- **Logic project.** Logic's project format is undocumented, so Mod2Logic fills in
  a template that Logic saved (`template/`): 64 Sampler tracks with empty regions.
  It sets each track's name, instrument and events, removes the unused tracks and
  writes the tempo map. Songs with more than 64 tracks keep the first 64.
- **Instruments.** Sampler instruments (.exs) are written directly and stored in
  the project, as Logic does when it saves a project with its Sampler audio.

## Limitations

- Not converted: filters, plug-ins, pitch and pan envelopes, notes kept alive by
  New Note Actions.
- Ping-pong loops play forwards; sustain loops become normal loops.
- The time signature is always 4/4.
- AdLib/OPL instruments have no samples; their tracks need a synth.

## Layout

```
src/                   the converter, app and command-line tool
template/              the Logic project template
third_party/openmpt/   OpenMPT 1.32 playback engine (BSD-3-Clause)
third_party/playerpro/ PlayerPRO engine and importers (public domain)
build.sh
```

## Credits

- [OpenMPT](https://openmpt.org), BSD-3-Clause.
- PlayerPRO by Antoine Rosset, public domain; macOS port by C.W. Betts.
- Logic project format notes: [LogicProFormatWriter](https://github.com/jonkubis/LogicProFormatWriter).
- EXS format notes: [jpcima's EXS notes](https://gist.github.com/jpcima/09328280f6832b61892e416d261073e5)
  and [ConvertWithMoss](https://github.com/git-moss/ConvertWithMoss).

## License

MIT for Mod2Logic's own code (`src/`, `build.sh`); see LICENSE. Third-party code
keeps its own license (see each folder in `third_party/`).
