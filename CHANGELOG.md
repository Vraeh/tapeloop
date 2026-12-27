# Changelog

All notable changes to this project are documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

First version of Tapeloop, an instant replay plugin for OBS Studio 32.0 or newer on
Windows 10 or 11, x64. It is an early test version: settings, names and file formats
can still change from one version to the next.

### Added

- A Tapeloop dock that lists the video sources of the scene collection. Each source you
  tick gets a buffer, a rolling compressed copy of its last seconds.
- Buffers of 10 to 300 seconds, 60 by default, kept at the height of the canvas, of the
  output or a fixed one (360p, 480p, 720p, 1080p or 2160p), and never above the source's
  own. Each source can have its own length and resolution.
- Buffers that start and stop with streaming and recording, or by hand with a button or
  a hotkey.
- A limit on the memory that the buffers and the current replay share, a quarter of the
  computer's memory by default. When the sources need more than the replay leaves them,
  every buffer is shortened by the same share and the dock says so. Replays waiting for
  a slow disk can take more on top of it.
- An option, off by default, to keep the selected sources active while they are off air,
  for sources that only run while active. Its tooltip lists the sources it leaves out.
- Automatic choice of the replay encoder: the hardware encoders of the graphics card
  OBS renders on first, then those of other cards, then x264 on the CPU. An option
  leaves the other cards out. It can use NVENC, Quick Sync, AMF and x264, and any of
  them the computer has can be picked by hand. The encoders you stream and record with
  are never touched.
- Replays in HEVC where the graphics card can encode it and in H.264 elsewhere, with an
  option to use H.264 only.
- Notes in the dock and in the OBS log when a source is not encoded the fastest way,
  with the reason. The dock also shows the note of the highlighted row below the list of
  sources, and gives the notes to screen readers.
- Buffers that wait while there is too little free video memory for them. Tapeloop tries
  them again on its own, and the other buffers go on. The dock says when a source waits,
  and what to do if Tapeloop stops trying. A buffer may also start while video memory is
  short, and its note in the dock then says that OBS may stutter.
- Capturing a replay with a button or a hotkey. It keeps everything each buffer holds,
  with one clip per source, while the buffers go on recording.
- Replays saved to disk as they are captured, in a `Tapeloop` folder inside the OBS
  recording folder, with one folder per broadcast. They are listed again after a
  restart. When the disk cannot keep up, some older replays still waiting may be left
  unsaved, so that they do not fill the memory, and the dock then says so.
- A list of the replays of every broadcast, newest first. They are checked when the list
  is read from disk, and one whose file is damaged, or whose footage files are missing,
  is marked and cannot be selected. Damage inside the footage is only found when it is
  played or exported.
- Tags on replays, saved with them, and a filter that shows only the replays with a tag.
- A mini player, in the dock or in its own window, to look at a replay and find the
  moment before it goes on air. It can show the controls, the picture or both.
- Play and pause, reverse, speeds of 0.25x, 0.5x, 0.75x, 1x and 2x, and stepping one
  frame at a time in both directions, on air as well as in the player.
- Scrubbing in both directions while a button or a key is held, speeding up to 4x.
- A sequence: the sources of a replay play one after another, in an order you set by
  dragging them, without the ones you leave out. The order and the ones left out are
  saved with the scene collection.
- Rows marked "Missing" in the dock for the sources that only the current replay has, as
  they were deleted or belong to another scene collection, to leave them out or change
  their place too. What you set on them lasts until OBS closes or the scene collection
  changes.
- Putting a replay on air over the program with a hotkey, without touching your scenes.
  It goes back to live when the replay ends, or earlier with another hotkey.
- An advanced setting for the output channel replays go on air through, 7 to 63 and 32
  by default, to put them above or below what other plugins draw over the program.
- An optional intro and outro, each a video or an image, and a transition of your choice
  for going on air and for going back to live. The dock says when the file of one is
  missing, or when a video could not be played.
- Overlays on replays: up to 32 sources and scenes of yours drawn over a replay while it
  is on air. "Overlays..." in the dock sets their order, place, size and opacity, with
  presets and a preview to drag them in. The advanced settings add an anchor, how each
  fits its box, a crop and a blending mode.
- A scene of your own to put replays on air in, instead of the replay with its overlays,
  chosen in the advanced settings. The new source "Tapeloop Replay View" shows the
  replay where you place it in that scene.
- Stats in the advanced settings: the memory each buffer holds, the frames skipped
  because its encoder did not keep up, and the video memory Tapeloop keeps for overlays.
- An advanced setting for the memory a replay may use to keep playing in reverse and
  stepping back smooth, 512 MiB by default.
- Hotkeys for the buffers, capturing, going on and off air, play and pause, reverse,
  speed, frames, scrubbing, skipping to the next source and moving between replays. None
  has a key until you set one in the OBS hotkey settings.
- Export of a replay to MP4 without encoding it again, one file per source, or more when
  its codec or picture size changed during the replay.
- Export of a whole replay with its tags to a single `.tplp` file. Another computer
  lists it when the file is in a folder inside its `Tapeloop` folder and OBS starts.
- Settings saved with the scene collection, and hotkeys with the OBS profile.
- A `SHA256SUMS` file and build attestations with each release, to check a download, and
  Tapeloop's license inside the package.
- A [user guide](docs/user-guide.md), a [troubleshooting page](docs/troubleshooting.md)
  and a description of the [replay file format](docs/file-format.md).

### Known limitations

- `tapeloop.dll` is not signed. On Windows 11, Smart App Control can block it where it
  is on, and OBS should then start without the Tapeloop dock. This has not been seen so
  far. The [user guide](docs/user-guide.md#installing) says where to look.
- Replays have no audio: not in the player, on air or in the exported MP4 files. The
  program audio goes on as it was. The sound of an intro or outro video, of a stinger
  not set to "Monitor Only (mute output)", of an overlay at 100% opacity or of the
  sources in your replay scene is added to it, but this has not been tried yet.
- Overlays and the replay scene have run in tests only, not inside OBS yet.
- There are no Stream Deck or MIDI controls. Use the OBS hotkeys.
- Going on air, coming off air and skipping to the next source have no button in the
  dock, only hotkeys.
- A replay on air also ends when the buffers stop, on Fade to Black, when the scene
  collection changes, when another source takes the replay's output channel or when the
  scene it is on air in is removed. It does not go on air while another source is on
  that channel.
- Replays cannot be deleted from the dock, and Tapeloop never deletes old ones. To free
  the space, close OBS and delete the folder of a whole broadcast, with any exports in
  it. Its replays share the files in `data`: deleting the `.tplp` of one frees almost no
  space, and deleting files in `data` damages every replay that uses them.
- There is no import button for `.tplp` files.
- NVIDIA NVENC is the only hardware encoder tried so far. Intel Quick Sync and AMD AMF
  can be used but have not been tried.
- The macOS build, which can use Apple VideoToolbox, has not been run in OBS on a Mac,
  and it cannot play replays or export them to MP4.
