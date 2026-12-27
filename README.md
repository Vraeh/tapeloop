# Tapeloop

Instant replay for OBS Studio. Tapeloop keeps a rolling buffer of the sources you
choose, so when something happens you can cut back to it from any angle, slowed down
or sped up.

It is being built for live amateur sports production, where a dedicated replay server
is out of budget and the existing OBS options either fill the RAM with raw frames or
are not stable enough to trust during a match.

## Status

Early development. There are no releases yet. The first test releases will be alphas.
Until the first stable release, settings, names and file formats can still change from
one version to the next.

## What the development branch has

- A buffer for each source you choose, encoded by a hardware encoder where one can
  take the source and by x264 on the CPU otherwise. Buffers hold 10 to 300 seconds
  (60 by default), at the height of the canvas, of the output or a fixed height, never
  above the source's own and keeping its shape, with their own length and resolution
  per source if you want. The buffers can follow streaming and recording. They share a
  memory limit (a quarter of the computer's memory by default) with the current replay,
  and are shortened evenly if the selected sources need more than it leaves them.
- Encoder choice: automatic, which tries the encoders of the graphics card OBS renders
  on first, or one picked in the advanced settings. Tapeloop can use NVENC, Quick
  Sync, AMF, Apple VideoToolbox and x264. Replays are encoded in HEVC where the card
  can and in H.264 elsewhere, or in H.264 only if you choose. The encoders you stream
  and record with are never touched.
- Capture replay: a hotkey or a button keeps everything each buffer holds as a replay.
  Replays are written to disk as they are captured, in a Tapeloop folder inside the
  OBS recording folder, and stay across restarts. The buffers keep recording.
- A list of replays, newest first, with tags you can filter by.
- A player with play and pause, reverse, speeds of 0.25x, 0.5x, 0.75x, 1x and 2x,
  frame stepping and hold-to-scrub, which speeds up to 4x while held, in the dock or
  in its own window. Playback reads from the buffer while it still holds the replay
  and from disk afterwards.
- A sequence: the sources shown in the replay play one after another, in the order
  you set.
- On air: a replay goes on air over the program and back to live, with a transition,
  and an optional intro and outro (video or image) set in the on-air settings.
- Overlays: sources and scenes of yours drawn over the replay while it is on air, placed
  in a preview, with an opacity for each. A whole scene of yours can go on air for
  replays instead, with the replay where you put it.
- Stats of each buffer in the advanced settings: the memory it holds and the frames
  skipped because its encoder did not keep up.
- Export: each source of a replay to MP4 without encoding it again, in one file, or
  in several where its codec or picture size changed during the replay, or the whole
  replay to a single `.tplp` file. Placed in a folder inside another computer's
  Tapeloop folder, it is listed the next time OBS starts, without the rest of its
  broadcast folder. There is no import control.
- Hotkeys, set in the OBS hotkey settings, for starting and stopping the buffers,
  capturing, going on and off air, play and pause, reverse, frames, speed, scrubbing,
  skipping to the next source and moving between replays.

## Not there yet

- Replay audio. Replays play without sound for now.
- Stream Deck and MIDI controls.

## Requirements

- OBS Studio 32.0 or newer.
- Windows 10 or 11, x64. macOS on Apple Silicon is planned. The macOS build has not
  been run in OBS on a Mac yet, and it cannot play replays or export them to MP4,
  because it has no FFmpeg.
- A hardware encoder is recommended. NVIDIA NVENC is the one tried so far; Intel Quick
  Sync and AMD AMF can be used too, but have not been tried yet. Without any of them
  Tapeloop falls back to x264, which costs CPU time.

## Documentation

The [user guide](docs/user-guide.md) walks through installing the plugin, capturing
replays, the sequence and its hotkeys, putting a replay on air and exporting.

The [troubleshooting page](docs/troubleshooting.md) says where the logs are and what
the warnings in the dock and in the log mean.

The [file format page](docs/file-format.md) describes the replay files byte by byte
and what a program that reads them must check.

The [architecture page](docs/architecture.md) is for contributors: the modules, the
threads, the buffers, decoding, the composition on air and the tests.

## Building

Tapeloop uses the build system of the
[OBS plugin template](https://github.com/obsproject/obs-plugintemplate). The first
configure run downloads the OBS sources and prebuilt dependencies listed in
`buildspec.json` into `.deps/`.

Windows, with Visual Studio 2022 and CMake 3.28 or newer:

```
cmake --preset windows-x64
cmake --build --preset windows-x64
```

macOS, with Xcode 16 and CMake 3.28 or newer:

```
cmake --preset macos
cmake --build --preset macos
```

See [CONTRIBUTING.md](CONTRIBUTING.md) before sending changes.

## License

GPL-2.0-or-later. See [LICENSE](LICENSE), installed with the plugin's data as
`Tapeloop-LICENSE.txt`.

The Windows and Linux builds include [FFmpeg](https://ffmpeg.org) 8.1, linked
statically for decoding and for exporting replays to MP4, under the LGPL 2.1 or later.
Its notice, with the exact version, the source and the configure options, its license,
FFmpeg's own account of its licensing, the notices of the few files under other licenses
and the Independent JPEG Group's READMEs are installed with the plugin's data
(`FFmpeg-NOTICE.txt`, `FFmpeg-LICENSE.txt`, `FFmpeg-LICENSE.md`, `FFmpeg-THIRD-PARTY.txt`,
`FFmpeg-IJG-README-6b.txt`, `FFmpeg-IJG-README-4.txt`); `cmake/ffmpeg/BuildFFmpeg.cmake`
builds it. Every release carries the exact FFmpeg source it was built from.
