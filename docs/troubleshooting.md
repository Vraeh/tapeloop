# Troubleshooting

This page lists what the Tapeloop dock and the OBS log can tell you while you test an
alpha, what each message means and what to do about it. Tapeloop is not released and
everything here may change. So far only NVENC on an NVIDIA card has been tried, and
nothing has run in OBS on a Mac.

The [user guide](user-guide.md) explains how the plugin works and what each setting
does. This page links to it instead of repeating it.

## Where the logs are

OBS writes one log file for each session, and Tapeloop writes into it. Every line
Tapeloop writes starts with `[tapeloop]`.

- Help, then Log Files, then "View Current Log" opens the log of this session.
- Help, then Log Files, then "Show Log Files" opens the folder with the logs of the
  last ten or so sessions; OBS deletes older ones.
- The folder on Windows is `%APPDATA%\obs-studio\logs`.
- A portable OBS keeps it in `config\obs-studio\logs` inside its own folder, beside
  `bin`.
- Crash reports are in the `crashes` folder next to `logs`. Help, then Crash Reports,
  then "Show Crash Reports" opens it.

OBS starts a new log file each time it starts. If a problem happened in an earlier
session, take that session's file, not the newest one.

## What to attach to a bug report

Report at https://github.com/Vraeh/tapeloop and attach:

- the log file of the session where it happened, as a file;
- the steps that led to it, and what you expected;
- the OBS version, the Windows version and the graphics card with its driver
  version;
- the Tapeloop version, which the log gives in its first Tapeloop line (see
  "Loading").

Please do not use the upload buttons of OBS's log menu. Attach the file instead.

## Loading

- `[tapeloop] plugin loaded successfully (version %s)` appears once when OBS starts.
  If it is missing, the plugin did not load: check the install steps in the
  [user guide](user-guide.md#installing) and the log for lines about `tapeloop`.
- `[tapeloop] decoding with FFmpeg %s` follows it in builds that include FFmpeg.
  Without it the build has no decoder: replays show no picture in the player or on
  air, and MP4 export is not offered.
- `[tapeloop] could not start` (error): the plugin stopped while loading and gave
  up, so there is no dock. The code gives no remedy. Send the log.
- `[tapeloop] could not stop cleanly` (error): something failed while OBS closed the
  plugin. Nothing to do; send the log if OBS misbehaved around it.
- `[tapeloop] plugin unloaded` appears when OBS closes.

## Settings

- `[tapeloop] This scene collection holds settings of another version; changes made
  here are not saved`: the collection was saved by a version of Tapeloop this one does
  not know. Changes you make in the dock are not kept.
- `[tapeloop] This scene collection has settings of version %lld, which this version
  does not know; they are kept as they are and the defaults apply`: the same cause.
  The stored settings are left untouched and the defaults are used meanwhile.
- `[tapeloop] Found the saved source '%s' again by its name` is informational: a
  selected source whose identity changed was matched by its name.
- `[tapeloop] Found the replay audio source '%s' again by its name` is informational:
  the same, for the source chosen in "Replay audio from".
- `[tapeloop] The selected source '%s' is not in this scene collection` is
  informational: a source you selected earlier was deleted, and no other source has
  its name. Select its replacement if you still want a buffer for it. Renaming a
  source does not cause this.
- `[tapeloop] Saving or loading the settings failed` (error): the settings of the
  scene collection were not saved or read. Send the log.
- `[tapeloop] Reading the settings before their scene collection failed` (error): the
  audio of the source chosen in "Replay audio from" is listened to a moment later, once
  the collection has loaded. Send the log.

Dock texts:

- "%1 (not found)" in "Replay audio from", in the on-air settings: the source you chose
  is not in OBS, or its plugin did not load. Tapeloop keeps the choice. If the source is
  gone from OBS and one other with audio has its name, Tapeloop takes that one within
  about a second, whether the buffers run or not. So there is nothing to do when you
  disable an audio device in OBS's audio settings and enable it again: OBS makes a new
  source with the same name, and the list has it the next time you open the settings.
  Tapeloop does not find the new source if you had renamed the device, because OBS gives
  it the usual name, or if another source or a scene has that name by then, because OBS
  adds a number to it, as in "Mic/Aux (2)". Then pick it yourself, or "None". Replays have
  no sound yet, so nothing else is affected. While the buffers run, the dock also says
  that no audio is received from the source; see "On air".
- "This is more than half of this computer's memory: OBS and the other programs may
  run short of it." appears under "Memory for buffers" when the value is too high.
  Lower it. See "Settings and the RAM budget" in the
  [user guide](user-guide.md#settings-and-the-ram-budget).
- "The selected sources need about %1 MiB for their buffer lengths, more than the %2
  MiB the buffers may use, so each buffer holds less time than its length. Shorter
  lengths, fewer sources or more memory for buffers in the advanced settings make
  room." The dock itself gives the remedy. The tooltip "This buffer holds less than
  its length: the buffers together need more memory than they may use, which the
  advanced settings set. The seconds it shows are the ones it holds." marks the
  buffers that hold less. Both end with "The current replay takes part of the memory
  for buffers." while a replay is cued or on air: its part comes back when it no longer
  is.

## Buffers and encoders

The dock shows one status for each selected source: "Stopped", "%1 s, %2 MB" while it
runs, "Waiting for a picture", "Waiting for video memory", "Not enough video memory",
"Too large to capture" and "Encoder failed".

Waiting for a picture:

- Tooltip: "This source has no picture until something shows it, as display, window
  and game captures do. Tapeloop shows it on its own and starts its buffer as soon as
  it has one." Log: `[tapeloop] '%s' has no size yet; showing it and waiting for a
  picture`. Nothing to do. If it stays, the source has no picture; check the source
  in OBS.

Waiting for video memory:

- Tooltip: "There is too little free video memory for this source's buffer. Tapeloop
  tries again on its own and starts it when there is room. Closing other programs or a
  lower replay resolution makes room." Log: `[tapeloop] '%s' needs about %llu MiB of
  free video memory and there are %llu MiB; trying again on its own`, or `[tapeloop]
  Could not get about %llu MiB of video memory for '%s'; trying again on its own` when
  the graphics card refused it. The buffers that already run go on.

Not enough video memory:

- Tooltip: "Tapeloop could not start this source's buffer after several tries, most
  likely for lack of video memory, and no longer tries on its own. Close other programs
  or choose a lower replay resolution, then untick this source and tick it again." Log:
  `[tapeloop] Could not get about %llu MiB of video memory for '%s' after several
  tries; to try again, untick it in the dock and tick it again`. If it comes back with
  video memory free, something else failed: send the log.

Too large to capture:

- Tooltip: "This source is over 8192 pixels on a side. Its buffer starts when it is
  smaller. If nothing in OBS shows it, open its Properties for a moment while it is
  smaller." Log: `[tapeloop] '%s' is %ux%u, larger than the %u pixels a capture allows`.
  A window or a game that nothing shows does not tell its new size. OBS shows it while
  its Properties window is open, without putting it on air. The limit is on the source's
  own size, so a lower Resolution does not help.

Video memory is short:

- A buffer that runs, with its seconds and megabytes in the status, has the tooltip
  "Video memory is short. This source's replays work, but OBS may stutter: it is not the
  optimal path." Log: `[tapeloop] Video memory is short for '%s'. Its replays work, but
  OBS may stutter: it is not the optimal path`. Close other programs that use the
  graphics card: the note goes away on its own when there is room. A lower Resolution
  makes room too, but only from the buffer's next start: choose it, then untick the
  source and tick it again, which empties its buffer, or stop and start the buffers,
  which empties them all.

Encoder failed:

- "Encoder failed" in the status, and `[tapeloop] %s failed while capturing '%s',
  which tries H.264 first from its next start` in the log when the encoder was HEVC.
  The tooltip says: "This source's HEVC encoder failed while it ran. When its buffer
  starts again, it tries the H.264 encoder of the same graphics card first, and goes
  on doing so until OBS closes. A buffer starts again when it is started, or when its
  source is unticked and ticked." After that, the source shows "This source's HEVC
  encoder failed earlier, so until OBS closes it tries the H.264 encoder of the same
  graphics card first." For any other encoder, start the buffers again or untick and
  tick the source: it tries the same encoders again. If it fails again, send the log.
  The status can also mean the buffer could not store what the encoder gave it, which
  the log may not mention.

Slower paths. These work but cost more CPU time or memory bandwidth. The dock shows
an information icon with a tooltip, and the log has a warning:

- "This source is encoded on the CPU by x264, because no hardware encoder could take
  it. Its replays work, but it costs CPU time: it is not the optimal path." Log: `'%s'
  is encoded by %s on the CPU because no hardware encoder could take it. Replays
  work, but this costs CPU time: it is not the optimal path`.
- "This source is encoded on the CPU by x264, the replay encoder chosen in the
  advanced settings. ..." Log: `'%s' is encoded by %s on the CPU, the encoder chosen
  for replays. ...`. You chose it. Set "Replay encoder" back to "Automatic
  (recommended)", then stop and start the buffers, or untick and tick the source: a
  running buffer keeps its encoder until its next start.
- "This source's encoder takes every frame read back through memory instead of OBS's
  textures. ..." Log: `'%s' is encoded by %s, which takes every frame read back
  through memory instead of OBS's textures. Replays work, but this costs CPU time
  and memory bandwidth: it is not the optimal path`.
- "This source's encoder runs on another graphics card than the one OBS renders on,
  so every frame is read back through memory for it. ..." Log: `'%s' is encoded by
  %s, which runs on another graphics card than the one OBS renders on, ...`.
  "Allow encoders on another graphics card" in the advanced settings controls whether
  the automatic order may use such an encoder. Change it, then stop and start the
  buffers, or untick and tick the source: a running buffer keeps its encoder until its
  next start.
- "This source's encoder cannot take OBS's textures, so every frame is read back
  through memory for it. ..." Log: `'%s' is encoded by %s, which cannot take OBS's
  textures, so every frame is read back through memory for it. ...`.
- "OBS cannot hand this source's encoder its frames as textures with this graphics
  card or renderer, so every frame is read back through memory for it. ..." Log:
  `'%s' is encoded by %s, but OBS cannot hand it textures with this graphics card or
  renderer, ...`.
- "This encoder is the one chosen in the advanced settings; Automatic tries the
  encoders of the graphics card OBS renders on first." You chose a path that is not
  the fastest.

For all of these the code offers no further remedy than "Automatic" and the settings
named above. If you expected a hardware encoder to be used, send the log: it names
the encoder in the `Capturing` line below.

Choosing an encoder:

- `[tapeloop] Capturing '%s' at %ux%u with %s` is informational and names the
  encoder of each source.
- `[tapeloop] %s could not encode '%s'%s%s` is informational: that encoder failed
  to start and the next one in the order is tried. The reason follows when OBS gave
  one.
- "The replay encoder chosen in the advanced settings could not start for this
  source, or is not available on this computer, so it is encoded by the next one in
  the automatic order. The OBS log says why." Log: `%s, the encoder chosen for
  replays, could not start for '%s', which %s encodes instead, the next encoder in
  the automatic order` or `%s, the encoder chosen for replays, is not available, so
  %s encodes '%s' instead, the next encoder in the automatic order`. Pick another
  encoder or "Automatic", then stop and start the buffers, or untick and tick the
  source: a running buffer keeps its encoder until its next start.
- `[tapeloop] No encoder could start for '%s'` and `[tapeloop] No encoder can
  capture '%s'`: nothing could encode the source, so it has no buffer. Send the log.
  `No encoder can capture` means no usable encoder was found at all; for `No encoder
  could start`, the `could not encode` lines above it name the encoders that failed to
  start. An encoder OBS could not create is skipped without one.

Other reasons a buffer does not start:

- `[tapeloop] '%s' is %ux%u, too small to encode at height %u`: the source itself is
  too small or too narrow to encode (under 2 pixels on a side at the replay's height).
  Replays are never scaled up, so a higher Resolution helps only a source many times
  taller than it is wide; check the source's size and crop.
- `[tapeloop] OBS has no video, not capturing '%s'`: OBS had no video to take the
  picture from. The code gives no remedy; send the log.
- `[tapeloop] Could not create a view of '%s' at %ux%u`: OBS could not make the
  textures for the source's pictures, usually because the graphics card had no memory
  left. The dock shows "Waiting for video memory" or "Not enough video memory" (see
  above). When the line goes on with `OBS left its graphics locked and Tapeloop unlocked
  them; the memory the view had taken stays lost until OBS closes`, restart OBS once
  nothing is on air to get that memory back.
- `[tapeloop] Not capturing '%s' yet: the thread that starts it is inside OBS's
  graphics`: Tapeloop tries again on its own. If it repeats, send the log.
- `[tapeloop] Out of memory while starting the capture of '%s'` (error): the
  computer ran out of memory. The code gives no remedy; see "Memory for buffers"
  in the [user guide](user-guide.md#settings-and-the-ram-budget) and send the log.
- `[tapeloop] A captured source changed size, restarting its capture` is
  informational.
- `[tapeloop] The encoder of '%s' sent no keyframe for %lld s, so nothing of this source
  can be kept until one arrives`: a replay can only start at a keyframe, and the encoder
  stopped making them. What it sent since its last keyframe is lost, and so is what it
  sends before the next. The line is said once and not again while this lasts, and at most
  once a minute when keyframes come and stop again. Once the length of the buffer has
  passed, the dock shows 0.0 s for the source and new replays leave it out. If the seconds
  do not go up again, or the line comes back, pick another encoder, then stop and start the
  buffers, and send the log.
- `[tapeloop] The encoder of '%s' (%s) never stopped and was left as it is. Captured
  replays are not affected and the source can be buffered again, but only restarting OBS
  frees that encoder. If OBS does not close by itself, end it by hand`: the encoder had
  not stopped five seconds after its buffer did, usually after an error of its own. The
  source shows "Encoder failed" until its buffer starts again. Restart OBS when you can,
  and send the log.

A source that restarts when it becomes active:

- Tooltip: "This source restarts, unpauses or refreshes when it becomes active, so
  Tapeloop does not keep it active while it is off air: ..." It is explained in the
  user guide under "Choosing the sources to buffer" and "Activate selected sources
  that are not on air". Nothing is wrong.

## Capture and saving

- `[tapeloop] Captured replay %llu from %zu sources, %zu of them with nothing in
  range` appears when you capture. The last number counts sources with no footage
  in the range.
- `[tapeloop] Replays of these buffers go to '%s'` names the broadcast folder.
- `[tapeloop] Replay %llu saved as '%s': %llu bytes written, %zu GOPs written, %zu on
  disk already` confirms the replay is on disk.
- `[tapeloop] Replay %llu was saved, but it may not survive a power loss: %s`, right
  after the line above, on macOS and Linux only: the replay is saved and plays as any
  other, but the folder that the line names could not be flushed, so the system did not
  confirm that what is new in it is on the disk. With "Permission denied" or "Operation
  not permitted", give OBS permission to read that folder, which it needs to flush it.
  With another error, check the disk if the line comes back. This covers a flush that
  fails now and then: where the file system refuses to flush any folder, replays are not
  saved at all, and the reason in the line about that below is `cannot flush the
  directory`. Record to another disk then.
- "%1, %2 sources, not saved" in the list with the tooltip "This replay could not be
  saved on disk; the OBS log says why. It plays only while the buffers still hold
  it." The log line is one of:
  - `Replay %llu is not saved: OBS has no recording folder`. OBS has no recording
    path to put the replay in; set one in OBS.
  - `Replay %llu could not be saved: it could not be handed to the writer`. The code
    gives no remedy. Send the log.
  - `Replay %llu could not be saved: %s`. The reason follows; it often names the
    folder or the disk. `disk too slow` means the replay was dropped while it waited to
    be written, as described below. If the reason does not explain itself, send the log.
- `[tapeloop] The disk falls behind: the writer has %zu replays, tag edits or scans
  to do, and every replay among them keeps its footage in memory`: the disk
  is writing slower than replays are captured, and the unsaved ones stay in memory
  meanwhile. When the ones waiting keep more than a quarter of the memory for buffers
  beyond what the buffers hold, some older ones are dropped and not saved. The replay
  being written, the newest one and the one on air or cued are never dropped, so while
  the disk stalls each of them can still take as much memory as the buffers do. Set the
  OBS recording folder on a faster disk.
- "The disk fell behind. Some older replays waiting to be saved were not saved, so that
  they would not fill the memory. They play only while the buffers still hold them. An
  OBS recording folder on a faster disk avoids it." in the dock: at least one replay was
  dropped that way since OBS started. Each has its own `disk too slow` line in the log,
  and the message stays until OBS restarts.
- `[tapeloop] Replays are written at normal I/O priority: the system refused a lower
  one`: replays still save, written at the normal priority.

## Replay list and files

- `[tapeloop] Found %zu replays on disk` appears after the folder is read.
- `[tapeloop] The replays on disk could not be read: %s`: the folder could not be
  scanned. The reason follows; send the log if it does not explain itself.
- `[tapeloop] Reading the replays on disk: %s`: one file or folder of the scan gave an
  error, and the scan went on.
- `[tapeloop] The replay '%s' is damaged` and, in the list, "%1, damaged" with the
  tooltip "The file of this replay is damaged, or a part of it is gone, so it cannot
  play." It cannot be repaired from the dock. Check that the whole broadcast folder
  is still there.
- `[tapeloop] Deleted '%s', which a crash left half written` is informational.
- `[tapeloop] The tags of '%s' could not be saved: %s`: the tag edit did not reach
  the disk. Check the reason that follows.
- `[tapeloop] Left %zu tags of replays on disk out of the tag list, %zu for being past
  %zu on a replay, %zu for being past %zu in all and %zu for being longer than %zu
  characters; their files keep them`: replay files hold more tags, or longer ones, than
  the dock lists. The counts add up every replay read, and the replays play as usual. To
  list a tag that was one too many, take another off that replay, or delete one if there
  are 2000 in all, and add it by its name. One that is too long cannot be listed. See
  "Tags" in the [user guide](user-guide.md#tags).

A `.tplp` file is listed only when it sits in a folder inside the `Tapeloop` folder,
such as `Tapeloop\Imported\`, after OBS starts or after the buffers next start with a
new recording folder; see "Export" in the [user guide](user-guide.md#export).

## Any time

- `[tapeloop] A hotkey failed` (error), `[tapeloop] A task on the UI thread failed`
  (error), `[tapeloop] Handling a frontend event failed` (error): something went wrong
  inside Tapeloop and was caught, and these can come from any area. Note what you
  pressed and send the log.
- `[tapeloop] The dock could not update %s: %s`: that part of the dock may show an old
  state, and the rest goes on. The dock tries again every second and logs it again only
  if that part has worked in between. The reason follows; send the log.

## Playback

Replays decoded on the CPU. When the graphics card could have kept a replay's pictures
and did not, the dock says why in a note with an information icon. The note stays in the
dock when the player is in its own window. It ends with "Replays work, but it costs CPU
time: it is not the optimal path."

- "Replays are decoded on the CPU, because this graphics card or OBS's renderer cannot
  share their pictures with the decoder. ..." It stays until OBS restarts, and comes back
  with the same card and renderer. On Windows, OBS has to render with Direct3D 11: look
  at Renderer in OBS's Settings, Advanced.
- "Replays are decoded on the CPU, because the textures that would keep their pictures
  on the graphics card could not be made. ..." It stays until OBS restarts. Restart OBS
  to try again.
- "The replay shown last was decoded on the CPU, because the graphics card did not
  decode it. ..." It goes away once a replay decoded on the graphics card is shown. The
  card may not decode the codec or the picture size of that source, or it gave no
  decoder. If it began after the graphics driver was updated or restarted, restart OBS:
  Tapeloop looks up the graphics card only when OBS starts.

In the log:

- `[tapeloop] A replay player cannot show pictures decoded on the GPU, so it decodes
  them in memory from now on. Replays work, but this costs CPU time: it is not the
  optimal path`. From then on replays decode on the CPU, in the player and on
  air, until OBS restarts. The dock shows the note with one of the first two reasons
  above, and one of the next three lines says more.
- `[tapeloop] This graphics card or OBS's renderer gives no shared NV12 textures, so
  replay pictures are copied through memory. Replays work, but this costs CPU time
  and memory bandwidth: it is not the optimal path`.
- `[tapeloop] Shared NV12 textures for replay pictures could not be made, so pictures
  are copied through memory until they can be`.
- `[tapeloop] Shared textures for replay pictures have only even sizes, not %ux%u, so the
  pictures are copied through memory`: a replay with an odd width or height, which
  Tapeloop's own captures never have.
- `[tapeloop] This graphics card or OBS's renderer cannot share pictures with the
  decoder, so the CPU decodes replays. Replays work, but this costs CPU time: it is not
  the optimal path`, once until OBS restarts: the first reason above, known before the
  graphics card was asked for a picture.
- `[tapeloop] The graphics card did not decode a replay, so the CPU does. Replays work,
  but this costs CPU time: it is not the optimal path`, once until OBS restarts: the
  third reason above.
- `[tapeloop] A replay picture could not be handed over on the GPU: %s %s`, and the
  same with `, as it did %llu more times since this was last said`: the log repeats
  it at a limited rate. If playback stutters or freezes, send the log.
- `[tapeloop] Part of a replay cannot be read, so its pictures do not show until it
  can: %s` and `[tapeloop] Part of a replay is damaged, so its pictures do not show:
  %s`: the reason follows, with the name of the file when it is about one. The picture
  before stays on screen meanwhile. Tapeloop reads the first kind again by itself, a few
  times a second, or up to 30 seconds apart when the disk takes long to answer: check
  that the disk with the recording folder is connected. `it has no files yet` means that
  saving the replay failed, or that memory ran out right after it, which passes by
  itself. In the first case the log has the reason further up, and `it was never saved`
  follows some seconds later if the replay is still on. The log repeats each kind at most
  once a minute.
- `[tapeloop] A replay player ignored a control: %zu were already waiting for OBS's
  next frame`, and the same with `, as they were %llu more times since this was last
  said`: OBS drew no frame for a while, and so many controls came meanwhile that the
  last ones were dropped. They can be anything you do in the player or with its hotkeys,
  other than letting go of a scrub. The start of a replay on air, or of its next source,
  can be dropped too. The log repeats the line at most once a minute. Once OBS draws
  again, repeat what did not take effect; if a replay on air stands still, press play.
  If OBS keeps stopping like this, send the log.
- `[tapeloop] The picture effect does not compile: %s` (error): the picture effect of
  the replay player could not be built. Send the log with your graphics card and
  driver.
- `[tapeloop] Going on to the next source failed` (error): something went wrong
  inside Tapeloop and was caught. Note what you pressed and send the log.

## On air

Dock messages:

- "No replay audio source is chosen in the on-air settings." Nothing is wrong. Replays
  have no sound yet, whether you choose a source or not. The message goes away when you
  pick one in "Replay audio from". See "Replay audio" in the
  [user guide](user-guide.md#replay-audio).
- "No audio received from %1, the replay audio source. This is normal while it is
  stopped, paused or has nothing to play. It may also have no audio, or no longer be in
  OBS." The buffers run, and nothing has come for 5 seconds from the source chosen in
  "Replay audio from". Often nothing is wrong: a media source sends nothing while it is
  stopped, paused or over, and many cameras have no audio. A muted source does not cause
  it. If you expect audio, check that the source is still in OBS and that its level moves
  in the audio mixer. If it does and the message stays, look in the log for the `Could not
  start capturing the audio` line below. The message goes when audio comes, and when the
  buffers stop. Replays have no sound yet, so nothing else is affected.
- "The audio from %1, the replay audio source, cannot be kept, so replays are left without
  it. Their video is not affected." Audio comes, but for 5 seconds none of it could be
  compressed or stored. A pause of the source between two losses counts in the 5 seconds,
  so after one the message can show at once. Tapeloop keeps trying, and the message goes as
  soon as some is kept, or when the buffers stop. The log has the reason just after they
  stop, in the line `could not be kept` or the one about gaps, both below. During a match
  there is no need to stop them for it.
- "Replay audio: %1 s, %2 MB, with gaps" Some of the audio of the time the buffers hold was
  lost. "with gaps" goes when that part is too old for them. The same log lines say how
  much was lost: `could not be kept` in seconds, and the one about gaps in packets, most of
  them of 10 to 20 ms. If it stays or comes back, send the log.
- "%1 captures OBS's monitoring device. While it is on program and not muted, streams and
  recordings get the replays through it, late and at its volume.": "Hear replays in
  monitoring" is on in the on-air settings, and the source named, often Desktop Audio,
  captures the device OBS monitors on. It does so whatever audio tracks you chose for
  replays. Choose another "Monitoring Device" under "Audio" in OBS's settings, or untick
  "Hear replays in monitoring". The message goes when the two are on different devices, or
  when the source is gone. Muting the source or taking it off program does not take it away.
  See "Replay audio" in the [user guide](user-guide.md#replay-audio).
  - If OBS could not open the monitoring device, streams and recordings may have no replay
    sound at all on the source's audio tracks: OBS leaves the replays out of those tracks
    even so. See the next entry.
  - After Windows changes its default device, OBS may not check again which source captures
    the monitoring device. The message may then be missing or stay when it should not, and
    on the audio tracks replays share with that source they may be missing or be heard
    twice. To make OBS check, choose another "Monitoring Device", choose OK, and then choose
    the first one again. Restarting OBS does it too.
- "Hear replays in monitoring" is on and nothing is heard on the monitoring device. When
  OBS could not open it, the log has a line that starts with `[audio monitoring:` and says
  what failed. OBS does not try again by itself: once the device works, untick "Hear replays
  in monitoring" and choose OK, then tick it again.
- "Another source is on the replay's channel, so the replay did not go on air."
  Log: `Another source is on the replay's channel, so replay %llu cannot go on air`.
  Something else uses the output channel the replay needs. See "Putting a replay on
  air" in the [user guide](user-guide.md#putting-a-replay-on-air).
- "That replay cannot be read, so it did not go on air." Log: `Replay %llu cannot be
  read, so it cannot go on air`. Check the replay in the list; its files, or some of the
  footage in its `data` folder, may be gone. Putting it on air again reads it again, and
  the message goes if that works: then ask once more. Log at that press: `Replay %llu
  could not be read, so it does not go on air; reading it again`. A replay listed as "not
  saved" has no files: once the buffers no longer hold it, it cannot be brought back.
- "That replay is still being read from disk, so it did not go on air. Try again in a
  moment." A saved replay older than the buffer length, or from an earlier session, is
  read from disk when you select it. The message goes once it is read, and it goes on
  air only when you ask again. If it stays long, the disk or network folder is slow or
  does not answer. Log: `Replay %llu is still being read, so it does not go on air`.
- "That replay is damaged, so it did not go on air." Log: `Replay %llu is damaged, so it
  cannot go on air`. See "Replay list and files".
- "That replay has no shown source that can play, so it was not shown." Usually every
  source the replay has is unticked under "Shown" in the dock, or has fewer than two
  frames in it. Log: `No shown source of replay %llu has anything to play, so it cannot
  go on air`. If the log says instead `No shown source of replay %llu could be loaded, so
  it was not shown`, `The replay player could not be made` or `A hotkey failed`, the
  computer may be out of memory: send the log. With an intro this may show only once the
  intro ends; the replay then goes back to live without its outro.
- "A replay is already on air. Take it off air to put another one on." The replay on air
  goes on undisturbed, and the message goes when it is back to live. Log: `A replay is
  already on air, so replay %llu does not go on air`.
- "The intro is missing or cannot be opened, so replays go on air without it: %1" and
  the same for the outro. The path follows. Check the file in the on-air settings; see
  "Intro and outro" in the [user guide](user-guide.md#intro-and-outro). Saving those
  settings looks for the file again at once.
- "The intro could not be played and only delays replays. Fix the file or pick another:
  %1" and "The outro could not be played and only delays the way back to live. Fix the
  file or pick another: %1". The file is there, but in the last replay that got to it OBS
  showed nothing of it, for up to 5 seconds, or for its whole length when OBS can read
  that. Try it in a Media Source of OBS: it may be damaged, still being copied, in a
  format OBS does not play, hold only sound, or be on a drive too slow to open it in
  time. The message goes once the file plays in a replay, or when you pick another. Log:
  `%s could not be played, so the %s showed nothing`, with OBS's own lines about the
  file, which start with `MP:`, before it.

Log lines:

- `[tapeloop] Another source took the replay's channel, so the replay is off air` is
  informational.
- `[tapeloop] Capturing the audio of '%s' for the replays` is informational and names the
  source chosen in "Replay audio from". It comes when the buffers start, when you choose
  another source, and when the source is back in OBS.
- `[tapeloop] Could not start capturing the audio of '%s' for the replays: %s`: OBS had no
  audio, or the computer ran out of memory. The reason follows. The buffers go on without
  that audio, and Tapeloop tries again every second without logging it again until they
  stop. If the message about no audio stays in the dock, send the log.
- `[tapeloop] The replay audio has gaps: %llu packets of it were dropped`: the computer
  was too busy to take all the audio in time. The line comes just after the buffers stop,
  or when the capture ends. Replays have no sound yet, so you hear nothing missing from
  them. If it comes back, send the log.
- `[tapeloop] %.1f s of the replay audio could not be kept: the encoder failed %llu times
  (%s), and %llu parts could not be stored`: the audio came, but some of it could not be
  compressed or stored, and is left out. The video of the replays is not affected. If parts
  could not be stored, or it says "out of memory", the computer was short of memory: close
  other programs or set less memory for buffers. Otherwise, send the log. The line comes
  just after the buffers stop, or when the capture ends.
- `[tapeloop] %.1f s of the replay audio could not be kept: the source sends it with too
  many gaps`: the audio of the source stops and starts more than ten times a second, and
  Tapeloop leaves some of it out. Look at the device or the program the audio comes from.
- `[tapeloop] OBS has no transition named %s, so the replay fades`: the transition
  you chose in the on-air settings is gone from OBS. The settings list it as "%1 (not
  found)".
- `[tapeloop] OBS has no %s, so the replay cuts`: OBS could not make the transition.
- `[tapeloop] A transition is not ready yet, so it may run short this once` is a
  one-off.
- `[tapeloop] OBS has no %s, so there is no %s` and
  `[tapeloop] %s is not there, so there is no %s`: the intro or outro could not be made,
  or its file is missing.
- `[tapeloop] %s %s, so the replay goes on air without %s`: a replay went on air without
  its intro or outro, because the file is missing or cannot be opened, or because the
  disk had not answered yet whether it is there.
- `[tapeloop] Taking what was read from disk failed` (error): something went wrong inside
  Tapeloop and was caught. Send the log.
- `[tapeloop] Following the replay on air failed` (error) and
  `[tapeloop] Letting go of the replay failed as OBS exits` (error): send the log.
- `[tapeloop] Waiting for the replays being written failed as OBS exits` (error): send
  the log.

## Export

- "Exporting %1: %2%" and "Exporting %1: %2%, %3 more waiting" are progress, and
  "Exported %1 to %2" says where the files are.
- "Could not export %1: %2". The reason follows. The log has the same: `[tapeloop]
  The export of '%s' failed: %s`. A build without FFmpeg shows no Export to MP4
  button; see "Loading". Otherwise the code gives no remedy: send the log.
- `[tapeloop] The export of '%s' was not started, OBS is closing`: the export waited
  while you closed OBS. Start it again next session.
- `[tapeloop] Exporting '%s' to MP4` or `as a replay file`, and `Exported '%s' to 1
  file in '%s'` or `to %zu files in '%s'`, are informational.

The export buttons stay greyed out for a replay that is saving, not saved or damaged.
A saved replay whose files cannot be read fails with "Could not export %1: %2". See
"Capture and saving" and "Replay list and files", and also "Export" in the
[user guide](user-guide.md#export).
