# Tapeloop user guide

This guide is for the people testing the first alphas. It follows a match from
installing the plugin to putting a replay on air.

Tapeloop is in early development. The names, texts and defaults quoted here are
provisional and may change before the first stable release, and so may the way
settings and replay files are saved. Where a section says what a setting starts at,
that is the default of this version.

## Installing

Tapeloop needs OBS Studio 32.0 or newer on Windows 10 or 11, x64.

The Windows package is a zip with one folder, `tapeloop`. It holds `bin\64bit` (the
plugin) and `data` (texts and license notices).

Before installing, you can check that the zip downloaded whole. In PowerShell,
`(Get-FileHash "<zip>").Hash`, with the path of the zip between the quotes, must give
the hash on the zip's line in the release's `SHA256SUMS` file. Upper or lower case does
not matter. The release notes give other ways to check a download.

To install Tapeloop, close OBS and copy the `tapeloop` folder into
`C:\ProgramData\obs-studio\plugins`, creating the `plugins` folder if it is not there.
Start OBS, open the Docks menu and tick Tapeloop. OBS adds a new dock hidden and as a
floating window, so tick it once and drag it into place.

`tapeloop.dll` is not signed. On Windows 11, Smart App Control can block apps and files
that are not signed when it is on. This has not been seen with Tapeloop so far, but if
it happens OBS should start without Tapeloop in the Docks menu. To see whether it is on,
open Windows Security and look under App & browser control. Windows has no way to let a
single app through; [Microsoft's page](https://support.microsoft.com/en-us/topic/what-is-smart-app-control-285ea03d-fa88-4d56-882e-6698afdb7003)
says how it decides.

A hardware encoder is recommended. NVIDIA NVENC is the only one tried so far. Intel
Quick Sync and AMD AMF can be used, but have not been tried. Without a usable
hardware encoder Tapeloop falls back to x264, which costs CPU time.

The macOS build has not been run in OBS on a Mac. It has no FFmpeg, so it cannot play
replays or export them to MP4.

## How it works

Each source you choose gets a buffer: a rolling, compressed copy of its last seconds,
encoded by a hardware encoder where one can take the source. The encoders you stream
and record with are never touched.

Capturing a replay keeps everything each buffer holds at that moment. The replay is
written to disk as it is captured, and the buffers keep recording. A replay has one
clip per source, so you can show the same moment from every angle.

## Choosing the sources to buffer

The dock lists the video sources of the current scene collection, other than the
Tapeloop Replay View, and those that only the current replay has (see "The sequence").
Each row has three columns, Source, Shown and Buffer.

- Tick a source's name to give it a buffer.
- Shown decides whether the source plays when the replay goes on air (see "The
  sequence").
- Buffer says what the buffer is doing: "Stopped", "Waiting for a picture"
  (display, window and game captures have no picture until something shows them),
  "Waiting for video memory" (Tapeloop tries again on its own), "Not enough video
  memory" (it no longer does; the tooltip says what to do), "Too large to capture"
  (over 8192 pixels on a side), "Encoder failed", or the seconds and megabytes it
  holds, as "%1 s, %2 MB". A tooltip on the status says more when a buffer waits,
  cannot start or is not on the best path, for instance when it is encoded by x264
  or video memory is short. The same note shows below the list for the selected row.
  "Missing" marks a source that only the replay has: it has no buffer and no settings.

Below the list are the settings every buffer shares:

| Setting | What it does |
|---|---|
| Buffer length | 10 to 300 seconds, 60 by default. |
| Resolution | The height replays are kept at: "Canvas" (the default), "Output (scaled)" or a fixed 360p, 480p, 720p, 1080p or 2160p. |
| Start with streaming or recording | On by default. The buffers run while streaming or recording runs. |
| Activate selected sources that are not on air | Off by default. Keeps sources active while they are buffered, for sources that only run while active. Its tooltip lists the sources it leaves out. |

Resolution gives a target height, never above the source's own height, and the
source keeps its shape. A 720p source set to 1080p stays 720p.

"Source settings..." (or Enter on a row) opens "Settings for" that source, where
"Own buffer length", "Own resolution" and "Own activation off air" replace the
shared setting for that source alone.

Changes reach a running buffer at its next start, except activation, "Memory for
buffers" and "Start with streaming or recording", which apply at once.

## Starting the buffers

With "Start with streaming or recording" on, the buffers start when you start
streaming or recording and stop when both have stopped. While either runs, the "Start
buffers" and "Stop buffers" button is disabled and the dock says "The buffers follow
streaming and recording while either runs." While neither runs, the button and the
hotkey "Tapeloop: Start or stop buffers" start and stop them by hand, for instance to
try them before the match.

With it off, only the button or the hotkey moves them, at any time.

Each start names a new broadcast, a folder for the replays captured until the next
start.

## Capturing a replay

Press "Capture replay" or the hotkey "Tapeloop: Capture replay". A new replay selects
itself in the list and is cued in the player.

Each source's clip reaches back as far as its own buffer holds, so the replay is as
long as the longest buffer. A source whose buffer holds nothing is left out.

Replays are written to a folder named after the scene collection and the start time
of the broadcast, inside a `Tapeloop` folder in the recording folder of OBS. They stay
on disk across restarts.

Without a recording folder in OBS the replay is not saved. When the disk cannot keep up,
some older replays still waiting to be written may be left unsaved too, so that they do
not fill the memory, and the dock then says so. An error while writing, such as a full
disk, also leaves a replay unsaved. The OBS log gives the reason every time; see
"Capture and saving" in [troubleshooting](troubleshooting.md#capture-and-saving). A
replay that was not saved is listed as "not saved" and plays only while the buffers
still hold it.

The dock cannot delete a replay, and Tapeloop never deletes old ones. To free the
space, close OBS and delete the folder of a whole broadcast, which takes the exports
inside it too. The replays of a broadcast share the files in its `data` folder: deleting
the `.tplp` of one takes it off the list but frees almost no space, and deleting files
in `data` damages every replay that uses them.

After they stop, the buffers go on dropping their oldest part as if they were
running, so a replay captured just after the stream or recording ends still holds the
last moments, less the time since the stop. A buffer length after the stop they hold
nothing. Once a buffer starts again, it starts empty.

## The replay list

The list shows the replays of every broadcast, newest first, under a heading row for
each broadcast. The one selected is the one that goes on air next. A replay whose file
is damaged, or whose footage files are missing when the list is read from disk, is
listed as damaged and cannot be selected. While one is being written, or waits to be,
the list says "saving".

The hotkeys "Tapeloop: Newer replay" and "Tapeloop: Older replay" move through
every replay, newest to oldest, whatever the filter shows, and skip damaged replays.
A replay the filter hides can be the current one: it is then not selected in the
list, but it is still the one that goes on air next.

## Tags

Tags help to find a replay later: type a name in the "Tag" field and press "Add tag"
(or Enter) to put it on the selected replay, which creates the tag if it is new.
"Remove tag" takes the tag typed in the field off the selected replay. Tags show
after the replay in the list, as `#name`.

A tag is trimmed of spaces and tabs at both ends and is matched without regard to
case for the letters A to Z: typing "Goal" when "goal" exists uses "goal". Accented
letters are matched as typed, so "Ñuble" and "ñuble" are two tags.

A tag has at most 64 characters. It cannot be empty or hold control characters, line
separators or the invisible marks that change the direction of the text. A replay
takes up to 32 tags, which must also fit in about 4 KB, and there can be up to 2000
tags in all. The field stops at 64 characters, and a tag that breaks another of these
rules is not added and stays in the field.

A replay file from elsewhere can hold tags that break them. The dock leaves those out
of its lists, and they stay in the file: editing the other tags of the replay keeps
them, and so does "Export replay file". The OBS log says how many were left out for
being too many or too long; see "Replay list and files" in
[troubleshooting](troubleshooting.md#replay-list-and-files).

The filter above the list ("All replays" or a tag) shows only the replays that carry
the tag. "Delete tag" takes the filtered tag off every replay and deletes it, after
asking, and also takes it out of the files that hold it past a limit. The replays
stay. Tags are saved with the replay.

## The player

The mini player has a position slider, a line of status ("Cued" or "On air", "playing"
or "paused", the speed and the position in seconds), and these buttons: "<< Hold",
"< Frame", "Play" (which reads "Pause" while playing), "Frame >", "Hold >>",
"Reverse", "Slower", "1x" and "Faster".

- The speeds are 0.25x, 0.5x, 0.75x, 1x and 2x. "Slower" and "Faster" move between
  them and "1x" returns to normal speed.
- "Reverse" turns the direction around, keeping the speed.
- "< Frame" and "Frame >" step one frame.
- "<< Hold" and "Hold >>" scrub while held. A scrub starts at 0.5x, speeds up after a
  quarter of a second and reaches 4x after a second and a half, and stops when
  released. With more than one scrub button or hotkey held, it goes the way of the last
  one pressed that is still held, and stops when none is. It also stops when the player
  goes on to another source or replay, or when the replay goes off air.

Off air the player shows the selected replay cued on its first shown source, and
the controls work on it, so you can find the moment before going on air. The replay
goes on air from where the player stands, playing forward at the speed it has, even
when the player was paused or in reverse. With the player on the last frame, as after
playing to the end, it starts from the first frame.

"Mini player" puts the player "In the dock" or "In its own window" (shown with "Show
player"). "Player shows" picks "Controls and picture", "Controls only" or "Picture
only". Both are saved with the scene collection.

In a scene collection that has the player in its own window, that window opens by itself
when OBS starts and each time you switch to the collection, even if you had closed it
and with the dock closed. With OBS in the system tray, it opens once OBS's main window
shows.

Playback reads from the buffer while it still holds the replay and from disk after.

## The sequence

When a replay goes on air, its sources play one after another, top of the list
first. The order is the order of the rows in the dock: drag a row to move it. Only
the sources with Shown ticked play, and a source with fewer than two frames in the
replay is left out.

Each source starts at its first frame at the speed the last one had. The next one
follows when a clip plays forward to its end, and after the last the replay goes back
to live. Changing the order or the Shown boxes while a replay plays affects what has
not played yet.

When you drag a row or change a Shown box, the whole list is saved with the scene
collection as it then stands, without the missing sources. Sources that are not in the
saved list, which is all of them until your first change, come after it, shown and in
order of name (without regard to case for the letters A to Z; accented letters sort
after Z). When a replay goes on air, those it plays join the end of the list, above the
others. Unless you then change the list, they lose that place when OBS restarts or the
scene collection changes.

A source you delete from the collection stays in the replays that hold it. Once OBS
restarts or the scene collection changes, it counts as one that is not in the list, so
those replays play it even if its Shown box was off.

While such a replay is the current one, the dock lists that source as "Missing". It does
the same with the sources of a replay captured in another scene collection. Untick Shown
to leave one out, or drag it to change its place. Neither is saved: both last until OBS
closes or the scene collection changes.

## Hotkeys

The hotkeys are set in OBS, in Settings, Hotkeys, under the names below. None has a
key by default, so none works until you give it one.

| Hotkey | What it does |
|---|---|
| Tapeloop: Start or stop buffers | Starts or stops the buffers, as the button does. |
| Tapeloop: Capture replay | Captures a replay. |
| Tapeloop: Put replay on air | Puts the current replay on air. |
| Tapeloop: Take replay off air | Takes the replay off air. |
| Tapeloop: Play or pause | Plays or pauses. |
| Tapeloop: Reverse direction | Reverses the direction. |
| Tapeloop: Next frame | Steps one frame forward. |
| Tapeloop: Previous frame | Steps one frame back. |
| Tapeloop: Faster | Moves to the next faster speed. |
| Tapeloop: Slower | Moves to the next slower speed. |
| Tapeloop: Normal speed | Plays at 1x. |
| Tapeloop: Scrub forward (hold) | Scrubs forward while the key is held. |
| Tapeloop: Scrub backward (hold) | Scrubs backward while the key is held. |
| Tapeloop: Skip to next source | Ends the part on air and goes to the next. |
| Tapeloop: Newer replay | Selects the next newer replay. |
| Tapeloop: Older replay | Selects the next older replay. |

Putting a replay on air and taking it off have no dock button, only a hotkey. The
player buttons work on the replay cued or on air, as the hotkeys do.

## Putting a replay on air

Press the hotkey "Tapeloop: Put replay on air". The current replay (see "The replay
list") goes over the program: your scenes are not touched. It goes out on an output
channel, 32 unless you change "Replay channel" in the advanced settings. It draws above
the program and above the lower channels, where the frontend keeps its audio devices and
the Downstream Keyer plugin puts its sources by default. A source on a higher channel,
such as a keyer you have moved above the channel of the replay, draws over the
replay. What you stream and record shows it. The replay is scaled to the canvas and
keeps its shape: a source whose shape is not the canvas's, such as a 4:3 webcam on a
16:9 canvas, leaves the program visible at its sides or above and below. The same goes
for an intro or outro. Replays play without audio for now, and the program audio goes
on as it was. The sound of an intro or outro video, of a stinger transition whose
"Audio Monitoring" is not "Monitor Only (mute output)", of an overlay at 100% opacity or
of the sources in your replay scene is added to it, but this has not been tried yet.

Only one replay can be on air at a time. A replay does not go on air if another source
is already on the channel, if the replay cannot be read or is damaged, or if none of its
shown sources can play. In each case the dock says why, for instance "Another source is
on the replay's channel, so the replay did not go on air." A saved replay older than
the buffer length, or from an earlier session, is read from disk when you select it,
which a slow disk or network folder can delay: until it is read it does not go on air
either, and you ask again once the dock stops saying so. When a replay is already on
air, it goes on undisturbed and the dock says so until it goes back to live. With no
replay to put on air, nothing happens.

The replay goes back to live when its last source ends, or earlier with "Tapeloop:
Take replay off air", which goes through the outro when there is one. "Tapeloop: Skip
to next source" ends only the part on air.

When the buffers stop while a replay is on air, it is taken off as with "Tapeloop:
Take replay off air", through the outro when there is one.

The replay is taken off air at once, without an outro or a way back, in these cases:

- The program goes to black with Fade to Black, so the whole output is black.
- The scene collection changes.
- Another source takes the replay's channel.
- The scene it is on air in is removed (see "A scene of your own for replays").
- OBS closes.

## Intro and outro

"On-air settings..." sets how a replay goes on air and back. It has two parts, each
with a kind ("None", "Video" or "Image"), a file ("Browse..." opens the file
dialog), and a transition.

- "Going on air" has an "Intro" and a transition from live into the intro, or into
  the replay when there is no intro.
- "Back to live" has an "Outro" and a transition from the outro, or from the replay
  when there is no outro, back to live.

A video plays to its end, and its sound goes out with the program audio (see "Putting
a replay on air"). An image shows for "Image time", 0.5 to 60 seconds, 3 by default.
The transition is "Default fade" or any transition you have in OBS, picked by name,
with a length of 50 to 20000 ms, 300 by default. Steps in between are cuts. A picked
transition that is no longer in OBS shows as "(not found)" in the list.

When an intro or outro file is missing, replays go on air without it and the dock says
so. A video that is there but cannot be played leaves the program showing for up to 5
seconds, or for its whole length when OBS can read that, before the replay or before
going back to live. The dock says so once that has happened. An image that cannot be
shown does the same for its time, and nothing tells you. Check a new file by putting a
replay on air before the match. These settings are saved with the scene collection.

Once a missing file is back, save the on-air settings again to use it from the next
replay. Without that, Tapeloop looks for it each time a replay goes on air or off it, so
the first replay after the file is back may still go without it.

A video that could not be played is opened again for the next replay, so a file you fixed
needs nothing else. A replay put on air while the last one is still going back to live
does not open it again; the one after does. A file that was only slow to open is kept,
and plays once it is ready. The dock stops naming a video once it plays, or when you pick
another.

## Overlays

Overlays are sources of yours, such as a logo, a scoreboard or a "Replay" sign, drawn
over the replay while it is on air. They come and go with the replay, in the same
transition, and stay as it goes from one source to the next. They do not show over the
intro or the outro. So far they have run in tests only, not inside OBS, so try yours
before a match.

"Overlays..." in the dock opens their window. You can use the dock and OBS while it is
open.

- "Add..." lists the scenes of the scene collection, and the sources that have a picture
  and are in one of those scenes, even hidden. Groups are not in the list: put the group
  in a scene and add the scene. Nor are the Tapeloop Replay View, the scenes with one in
  them and the scene you chose for replays (see below). The new overlay goes on top, in
  the center, at the size of its source or smaller to fit the canvas. A source with no
  size yet, such as a game capture whose game is not running, gets a quarter of the
  canvas's width and height. There can be up to 32 overlays.
- The list has the topmost overlay first. "Move up" and "Move down" change the order.
  The box of each row shows or hides that overlay.
- "Remove" takes an overlay off the list. The source stays in OBS.
- "Properties..." opens the properties of the source itself. What you change there
  changes the source everywhere it is used, at once.

In the list, Space shows or hides the selected overlay, Delete removes it, and Alt+Up
and Alt+Down move it.

### Placing an overlay

The preview shows the overlays over a gray area that stands for the replay. It is not
what is on air.

- Click an overlay to select it and drag it to move it. Drag one of its eight handles to
  resize it; hold Shift to keep its proportions.
- It snaps to the edges and the center of the canvas, and to a margin of 5% inside the
  edges. Hold Ctrl to move it freely.
- The arrow keys move it one pixel, and ten with Shift.
- Escape undoes the drag you are making. With no drag, it closes the window as "Cancel"
  does.

A hidden overlay is not in the preview: select it in the list. Where overlays lie over
each other, a click takes the top one. To move one below it, select it in the list and
use the fields, or hide the top one for a moment.

What you place is the box of the overlay. The picture fits inside it in its proportions,
unless you change "Fit" in the advanced settings.

"Preset" places the box for you:

| Preset | What it does |
|---|---|
| Top left corner, Top right corner, Bottom left corner, Bottom right corner | Moves it to that corner, inside the 5% margin, at the size it has. |
| Lower third | Makes it as wide as the canvas between the margins and a third of the canvas's height, at the bottom margin. |
| Full screen | Makes it cover the canvas. |

"Preset" reads "Custom" for a new overlay and once you place the box yourself. "X" and
"Y" are the top left corner of the box and "Width" and "Height" its size, all in pixels
of the canvas. "Opacity" goes from 0% to 100%. If the canvas changes size, the overlays
change with it.

"Apply" saves what you changed and leaves the window open, "OK" saves it and closes, and
"Cancel" closes without what you had not applied. If you switch to another scene
collection while the window is open, what you had not applied is lost.

A change you apply while a replay is on air shows from the next replay. A replay put on
air while the last one is still going back to live keeps the overlays from before the
change too.

With "Advanced settings" ticked in the dock, the window also has these:

| Setting | What it does |
|---|---|
| Anchor | The corner, side or center of the canvas that "Distance" is measured from. A picture that does not fill its box also keeps to that side of it. Changing the anchor does not move the box. |
| Distance | How far the overlay is from its anchor, inward. From the center, to the right and down. |
| Fit | "Fit inside" shows the whole source in its proportions, "Stretch" fills the box, and "Fill and crop" fills it in proportion and cuts what is left over. |
| Crop | Pixels of the source to cut from the left, top, right and bottom. |
| Blend | How the overlay mixes with what is under it, with the blending modes of OBS. |

### Good to know

- The mini player shows the replay without its overlays.
- An overlay with sound is heard with the program audio while it is on air, if its
  opacity is 100%. Below that it is silent, unless the source is in the program too.
  This has not been tried yet.
- The source of an overlay has to stay in one of your scenes. It can be hidden there,
  and the scene can be one you never show. If you delete it from the last scene that has
  it, or delete that scene, its overlay is left out from the next replay on and reads
  "(not found)" in the list. Undo the deletion in OBS to get it back. Once you restart
  OBS or change the scene collection you can no longer undo it. The overlay then leaves
  the list too; if it is still there, remove it.
- When the overlay is a scene, deleting that scene leaves it out at once, and undoing
  the deletion brings it back.
- A scene with a Tapeloop Replay View in it is not used as an overlay, since the replay
  could show twice. That includes a view that is hidden, or in a group or another scene
  inside it. If you put a view in a scene that is already an overlay, that overlay reads
  "(has a Replay View)" in the list and is left out from the next replay on, until you
  remove the view.
- Overlays are saved with the scene collection.

## A scene of your own for replays

If you want the replay in a frame, or beside something else, make a scene for it. It
goes on air for replays instead of the replay with its overlays.

1. In OBS, create a scene and add the source "Tapeloop Replay View" to it. The replay
   shows there. It has the size of the canvas, and you can move, resize and crop it like
   any other source.
2. Add to the scene whatever else has to show with the replay, and a background that
   covers the canvas, since the program shows where the scene is empty. OBS puts each new
   source on top: move the background to the bottom of the scene's list, or it hides the
   replay.
3. In the dock, tick "Advanced settings", open "Overlays..." and choose the scene in
   "Replay scene (advanced)". Click "OK".
4. Put a replay on air to check it.

The scene goes over the program as a replay does, and OBS does not switch scenes. The
intro, the outro and the transitions stay the same. The overlays of the list do not
show, but they are kept, and "None: the overlays above" goes back to them. The scene
goes on being used when you untick "Advanced settings"; the "Overlays..." window then
says so. What you change in the scene in OBS shows at once, on air too. Choosing another
scene while a replay is on air counts once that replay is back to live. The sources of
the scene are heard with the program audio, which has not been tried yet.

The view shows the replay only while it is on air, from its first source until it is
back to live. It is empty the rest of the time, during the intro and the outro too, so
you will not see the replay in it while you set up the scene.

- If the scene is missing, replays go on air with the overlays of the list, and the dock
  says "The replay scene is missing, so replays go on air with the overlays instead:
  %1". It is used again once it is back.
- If the scene has no Tapeloop Replay View, or the view is hidden, it goes on air
  without the replay. The "Overlays..." window says so when you choose the scene, and
  the dock from then on: "The scene %1 shows no Tapeloop Replay View, so it goes on air
  without the replay. Add one to the scene, or show it if it is hidden."

The choice of the scene is saved with the scene collection.

## Export

Both buttons work on the selected replay, once it is saved on disk, and write to an
`Export` folder inside its broadcast folder. The dock shows the progress, "Exporting
%1: %2%", and then where the files are.

- "Export to MP4" writes each source to an MP4 file without encoding it again. It
  makes one file per source, and more for a source whose codec or picture size
  changed during the replay. The MP4 files have no audio. The button is not shown
  where the build has no FFmpeg.
- "Export replay file" writes the whole replay with its tags to one `.tplp` file,
  which plays without its broadcast folder.

There is no import control. A `.tplp` from another computer is listed when you place
it in a folder inside the `Tapeloop` folder of OBS's recording folder, for instance
`Tapeloop\Imported\`, and then start OBS. After you change the recording folder, its
replays are listed when the buffers next start.

## Settings and the RAM budget

"Advanced settings" shows the stats of each buffer (below), more fields in the
"Overlays..." window (see "Overlays") and these settings:

| Setting | What it does |
|---|---|
| Replay encoder | "Automatic (recommended)" tries the encoders of the graphics card OBS renders on first, then those of other cards, then x264. Choosing one uses it even if it is not the fastest path, and falls back to the automatic order if it cannot start. |
| Allow encoders on another graphics card | On by default. Lets the automatic order use a card other than the one OBS renders on. |
| Encode replays in H.264 only | By default replays are HEVC where your card can encode it, which takes less memory and disk, and H.264 elsewhere. Ignored while an encoder is chosen. |
| Memory for buffers | How much memory the buffers and the current replay share. Automatic is a quarter of the computer's memory. |
| Memory for smooth reverse | How much memory a replay may use to keep pictures it has already decoded, 512 MiB by default. It keeps playing in reverse and stepping back smooth; with less, they may stutter, first of all in 4K. It can go from 128 MiB to a quarter of the graphics card's own memory, or of the computer's when the card has little or none, or does not decode the replays, and never above 4096 MiB. Until a replay has been loaded the dock goes by the card. A change applies from the next replay loaded. |
| Replay channel | The output channel replays go on air through, 7 to 63, 32 by default. A channel draws over the ones below it: raise it to put replays above another plugin's sources, or lower it to keep those above the replay. A change counts the next time a replay is put on air, once the last one is back to live. |

"Stats" has a row for each source you ticked. "Memory" is what its buffer holds now.
"Skipped frames" counts the frames lost since the buffer started because its encoder had
not taken the ones before. If the count keeps growing, the encoder cannot keep up: use a
lower resolution, fewer sources or another encoder. "Encoder load" always reads "Not
reported", as OBS does not report it. Below the table is the video memory Tapeloop keeps
for overlays. Only overlays below 100% opacity take any. They keep it once they have
been on air, and the "Overlays..." window takes its own while it is open.

If the selected sources need more memory than the budget for their lengths, every
buffer holds less than its length, the same share of it, and the dock says "The
selected sources need about %1 MiB for their buffer lengths, more than the %2 MiB the
buffers may use, so each buffer holds less time than its length." Shorter lengths,
fewer sources or more memory fix it. A budget above half the computer's memory shows a
warning, since OBS and other programs may run short.

The current replay takes part of the memory for buffers while it is cued or on air: a
moment of its video at first and, as the video leaves the buffers and has to be read
from disk, up to about 64 MiB. The memory for smooth reverse is counted apart. The
buffers share the rest, so the dock can show less than you set, and says that the
current replay takes part of it. The buffers always keep at least half of the memory you
set. A replay that needs more than the other half still plays, and then the total goes
over it.

The total can also go over the memory you set while replays wait for a slow disk. The
older ones take at most a quarter of that memory on top. The one being written, the
newest one and the current one are not part of that quarter: each can take up to as much
as the buffers do.

Buffer settings, on-air settings, overlays, the replay scene, the order of the sources
and the Shown boxes are saved with the scene collection. Replays are saved in the
recording folder.

## Limits of this alpha

- Replays play without audio. This applies to the player, to going on air and to
  the MP4 files.
- Overlays and the replay scene have run in tests only, not inside OBS yet.
- No Stream Deck or MIDI controls. Use the OBS hotkeys.
- Putting on air and taking off air have no dock button.
- Replays cannot be deleted from the dock, and old ones are never deleted (see
  "Capturing a replay").
- Only NVENC has been tried. Quick Sync and AMF can be used, but have not been
  tried.
- macOS has not been run in OBS on a Mac, and its build cannot play replays or export
  to MP4.

Please report what you find at https://github.com/Vraeh/tapeloop, with the OBS log if
you can.
