# Architecture

This page is for people who want to change Tapeloop's code. It describes how the
plugin is split into modules, which thread runs what, how pictures travel from a
source to the replay buffer, to disk and back on air, and how the code is tested.

What the plugin does from the user's side is in the [user guide](user-guide.md), the
warnings it gives are in [troubleshooting](troubleshooting.md), and the bytes of the
replay files are in the [file format page](file-format.md). This page does not repeat
them.

## Modules

The sources live in `src`, one folder per module:

| Module | Folder | What it is | Depends on |
|---|---|---|---|
| core | `src/core` | Buffers, the replay library, the replay format, the store, export, the decode planner, the playhead, the encoder policy and the sequence state | The standard library and, in FileIo, the operating system's file and I/O priority calls |
| decode | `src/decode` | The FFmpeg decoder, the AAC encoder and decoder and the MP4 writer | core, FFmpeg |
| obs | `src/obs` | The glue to libobs: captures, the replay source and its player, the composition on air, hotkeys, the frontend events | core, libobs, the interfaces of decode and ui |
| ui | `src/ui` | The Qt dock and its dialogs | core, Qt |
| plugin | `src/plugin-main.cpp` | The module entry | everything above |

core, decode and obs build as static libraries (`tapeloop-core`, `tapeloop-decode` and
`tapeloop-obs`). The plugin target compiles `src/plugin-main.cpp`, the ui sources and
`src/obs/FrontendBridge.cpp` itself, and links the three libraries. FrontendBridge is
the one obs file that links the frontend API, which is why it is not in
`tapeloop-obs`. The map from the frontend's events to those a replay on air answers is
apart, in `src/obs/FrontendEvents.hpp`, which takes only the API's header, so that the
libobs harness can test it.

The rules between them:

- core includes nothing from libobs, FFmpeg or Qt. That is what lets it be tested,
  fuzzed and measured as a plain C++ library.
- Only decode includes FFmpeg, always through `decode/FFmpegHeaders.hpp`. A configure
  check fails the build when a file includes an FFmpeg header without it.
- `tapeloop-obs` uses decode only through its header-only interfaces,
  `decode/Picture.hpp` and `decode/PictureDecoder.hpp`. The plugin entry creates the
  FFmpeg decoder, and FrontendBridge the MP4 writer and the audio encoder.
- ui never includes libobs. It reaches OBS through two interfaces it declares,
  `ui::DockBackend` and `ui::PictureSurface`, which obs implements
  (`ManagerDockBackend` and `SourceDisplay`) and the dock tests replace.

`obs_module_load` registers the capture output and the replay source type, creates the
FrontendBridge and adds the dock. The FrontendBridge owns the CaptureManager, the
SequencePlayer, the ProgramMuter and the hotkeys, and answers OBS's frontend events.

No exception crosses into libobs. Every callback the plugin registers is `noexcept`
and catches what it calls, and the module exports, which `obs-module.h` declares
without `noexcept`, catch everything themselves.

FFmpeg is built and linked statically on Windows and Linux; CONTRIBUTING.md says how.
The macOS build has no FFmpeg, so it has no decoder, no encoder or decoder of audio and no
MP4 export: its replay sources draw nothing.

## Threads

### UI thread

OBS's main thread, where Qt runs. Almost everything that changes state runs here:

- the dock and its dialogs;
- every call into CaptureManager, which owns the captures, the buffers' lifecycle, the
  replay library, the store and the exporter;
- SequencePlayer and AirComposition, which own the replay source, the private
  transitions, the intro and outro, and the output channel;
- ProgramMuter, which mutes the program while a replay sounds;
- the frontend events, the save callback and the hotkey actions.

ReplayLibrary is not thread-safe and is only touched here. Work reaches the UI thread
from other threads through `obs_queue_task(OBS_TASK_UI, ...)`. Each such task carries
a `weak_ptr` to an `alive` token of the object it is for, and does nothing once that
object is gone.

Capture calls are never made from inside a render callback or with the graphics
context entered. SourceCapture's `stop()` waits, polling, until libobs has stopped its
output, for five seconds at most. After an encoder error libobs can wait on itself
forever, so an output still running by then is left: the capture takes its source off
the view and its buffer away from the output, gives the output the view and the encoder,
and never touches the three again. The next start makes new ones.

### Graphics thread

libobs's video thread renders every frame and runs the tick callbacks. The plugin runs
on it:

- the replay source's `video_tick` and `video_render`, which call the player's
  `tick()` and `render()`, push the replay's audio to OBS and draw the picture with the
  plugin's own effect, converting it to RGB;
- the dock's player picture, an `obs_display` that draws the replay source;
- three tick callbacks. The FrontendBridge's queues a poll to the UI thread once a
  second, which restarts captures that failed or whose source changed size, drops
  removed sources, looks for the replay audio source if OBS did not have it, collects
  the store's results, lets the library forget what the buffers no longer hold and lets go
  of the replay audio older than their video. The SequencePlayer's watches for the clip on
  air to reach its end and for the store to end a read. The AirComposition's, while it is
  on the channel, watches for what its signals noted and the deadline of a part;
- a callback of each of those two after libobs has drawn the program, which hands what
  their ticks saw of the part on air to the UI thread.

It waits for the pass because a transition places what it shows as it ticks: the pass
that follows a cut made between the two could draw the new part out of place or not at
all. That a read ended goes to the UI thread from the tick, as nothing on air changes
for it.

Decoding never runs here: a frame takes as long as it takes on the player's own
thread, and the picture on screen follows when it is ready.

The replay source can also be drawn on another thread, one of a plugin that takes a
screenshot of it for instance, inside the graphics context and while the source ticks.
`render()` shares what it needs with `tick()` under the player's lock. What draws the
pictures relies on the graphics context, which lets in one thread at a time, and not on
which thread entered it.

### Encoder threads

Each buffered source has its own encoder, fed from an `obs_view` of its own. libobs
encodes on its threads and calls the capture output's packet callback on the encoder's
thread. The callback copies the packet into the source's SourceBuffer, because the
packet's data belongs to the encoder and is only valid during the call. On an encoder
error, or a packet that cannot be stored, it sets an atomic flag and stops the output;
the UI thread's poll sees the flag and restarts or reports.

Two structures are shared with the encoder thread. A CaptureTarget, which the capture and
its output both own, has the atomic flags and the pointer to the buffer; its mutex lets
the capture take the buffer away while a packet comes. In the SourceBuffer a mutex guards
the ring of GOPs. Readers cut clips that share the GOPs (`shared_ptr<const Gop>`), so
eviction never invalidates a clip.

### The replay audio source's thread and the audio thread

AudioCapture has a capture callback on the source chosen for the replay audio from when
the scene collection is loaded or, if later, from when the source is chosen, whether the
buffers run or not. A source with a clock of its own, such as a capture card, drifts from
the clock of OBS, 180 ms an hour at 50 parts per million, and libobs goes on from where it
placed the first packet. Only a clock that has listened since then knows where the program
has the audio by the time the buffers start. While they are stopped nothing of it is used
but the time.

By the time the frontend gives a module its settings, the sources of the collection have
been created and may have sent audio. So the FrontendBridge also has a preload callback,
which comes with the same data before any of them, and the CaptureManager puts the capture
callback on the chosen source as libobs signals that it was created. It does the same after
the load, for a source that comes back when its deletion is undone or its audio device is
enabled again. The source is known by its UUID or, while OBS has none with that UUID, by
its name. Loading the settings, or the next poll, decides as if nothing had been there, and
leaves the callback on if it comes to the same source.

Three things are still missed: what a source sends before its `create` returns, the
beginning of one that another plugin creates on a thread of its own, where the signal is
ignored, and that of a running one that is renamed to the chosen name, which sends no such
signal. The load finds the second, or the poll up to a second later, and the poll finds the
third.

libobs calls the callback with each packet of the source, on whatever thread the source
sends its audio from, and with three of the source's mutexes held. So it only asks libobs
for where the source's audio buffer starts, its sync offset and the time, copies the
packet into a ring and returns: it takes no lock and never allocates, waits or logs.

An AudioThread owns the ring, and an AudioFeed and an encoder that only its thread uses.
Every 20 ms the thread empties the ring, has the AudioClock work out when the program plays
each packet and, while the buffers run, encodes the packets into the AudioRing that the
replays are cut from, as [Keeping the audio](#keeping-the-audio) explains. The callback's
ring has one writer and one reader and needs no lock. A change of source, or the source
going away, keeps the thread, and so do the buffers when they start or stop, which only
switch the encoding on and off. It ends when no source is chosen or the collection goes.
The callback's ring is made in the format of the program mix, which OBS sets before it
loads its plugins and changes only by restarting.

The UI thread switches the encoding, reads its counters, and cuts and evicts the AudioRing,
while the thread encodes. The locks they share are held for a few assignments or, in the
AudioRing, while a clip is cut or a packet added, and none is held while the encoder works.
So the UI thread waits for the encoder only when it ends the thread, for as long as what is
in the callback's ring takes, and no thread of OBS ever waits for it. When the buffers stop
it does not wait either: what was lost while they ran is logged by the first poll that
finds the thread done with the run, or, if they start again before that, together with what
is lost then.

The AudioClock repeats what libobs does with the timestamps of the source, since replay
audio has to match what the program had. libobs appends a packet that comes within 70 ms
of where it expects it and places most others by their own time. To the timestamps of a
source on another clock it adds a correction, taken when the first packet arrives and
again after a jump of more than 2 s, or when libobs restarts the source's audio at the
maximum audio buffering. Of libobs's audio thread the clock sees only where the source's
audio buffer starts. The clock leaves out:

- The delay of libobs's resampler, a third of a millisecond at 44.1 kHz, which has no
  getter.
- The correction libobs takes from the video of a source on another clock, and the one it
  takes on every packet of a source both unbuffered and decoupled from its video.
- That the buffer ran short, until the next packet. Each tick of 1024 frames that finds too
  little makes what comes after play up to a tick later, and what had been given a time but
  not played keeps the earlier one. Less than half a sample short is not seen, and leaves
  the audio up to a tick early.
- A tick between libobs taking a packet and the callback reading where the buffer starts,
  which is rare. The audio is up to a tick late until the buffer runs short or starts
  again, or a packet is placed by its own time. If that packet started the buffer, the
  audio is early instead, and only a packet placed by its own time ends it.
- What came before, for a clock that starts on a source already running. It can be up to
  70 ms off, plus what the buffer had run short and a sync offset the program had not
  applied, until libobs and the clock both place a packet by its own time. On another
  clock the drift so far adds to that, and so does how late or early its first packet was
  next to the source's own first, until libobs takes its correction again. A clock that
  gets the first packet has none of this.
- Whether a packet or a tick left the start of the buffer where it is, when both fit within
  0.1 ms, or 2 ms while no end of a tick has been seen. For a source on another clock the
  correction can then be the wrong one, by as much as that packet was late. A correction
  taken again is missed if the buffer then starts at the end of a tick and the source is
  resampled, or its callback ran more than 0.1 ms late.
- Which correction libobs used, when the old and the new put a packet at nearly the same
  place. Later audio can be up to 140 ms off until it is taken again.
- A correction taken again at the maximum audio buffering that puts the audio less than
  three ticks past the end of the last, while no end of a tick has been seen. The audio is
  off by as long as the packets were held up, until it is taken once more.
- What libobs drops: the audio of a source on "Monitor Only (mute output)", and what goes
  past the 1000 ticks a buffer holds, 21 s at 48 kHz. It gets a time but never plays, and
  what comes after it can be off until a packet is placed by its own time.
- While libobs gives no start of the buffer, all that its audio thread does. The buffer
  running short adds up until a packet is placed by its own time. The buffer of a source
  that stopped is emptied, so the next packet is placed by its own time even where the
  clock appends it. At the maximum audio buffering audio can be dropped and the correction
  taken again.

When the ring has no room even for a packet without its samples, the clock no longer has
all that libobs had, and the ring gives the source another number, which the clock times
afresh. Under the same number, up to 70 ms missing would pull all the audio after it
early. Under another, a source on another clock is off by its drift since it started,
and a sync offset that the program has not applied yet is applied.

The callback is put on and taken off on the UI thread, and taking it off waits for one
that is running. Everything ends in the same order: the callback comes off, the encoding is
switched off, the thread drains the ring once more, which gives the AudioRing what the
encoder still held, and ends, and the source is forgotten. Only then can the AudioRing be
emptied for good. AudioCapture keeps only a weak reference, because OBS lets go of a global
audio device that is switched off, or a source deleted from its scenes, without the remove
signal, and a strong one would keep its device open.

So a source can be on its way out while the callback is on it. libobs destroys sources
one after another on a thread of its own, and one that is slow to close holds up those
behind it: the UI thread never waits for that. AudioCapture and the source's `destroy`
signal share a small block with the pointer to the source and a mutex. libobs keeps the
source and its mutexes until its signal comes back, and the signal clears the pointer
under the mutex, so with the mutex held and the pointer set the callback can come off a
source that has no reference left. The ring and the thread then end at once. The block
stays until the signal has come, which can be after AudioCapture is gone.

The dock says when nothing has come from the chosen source for five seconds. The
CaptureManager keeps when it began to wait for that source: when the buffers started or,
if later, when the source was chosen. Each packet has the time it came, on the same clock,
and the seconds count from the later of the two. A source OBS does not have and one that
cannot be captured are waited for in the same way, so the dock says it of them too. One
that goes and comes back under the same UUID is still the same wait, and one found again
under a new UUID starts another.

At each poll the CaptureManager also compares how much audio was kept and how much was lost,
wherever it was lost, with the poll before. It does so while the buffers are stopped too,
because the audio thread can still find losses in what came before the stop, and once more
when that thread goes. The dock says that the audio has gaps while the last loss is not older
than the audio in the AudioRing, whose times include the source's sync offset, and that it
cannot be kept when losses go on for five seconds and nothing is kept in between.

### The store's two threads

ReplayStore runs every write of a replay or its tags and every folder scan on one
thread of its own at low I/O priority, one job at a time in the order they were asked
for. The UI thread asks for jobs and collects their results with `poll()`. ReplayWriter
is used only on this thread.

A second thread reads what the UI thread must not wait for: the index of a replay whose
footage is not in the buffers, and whether the file of an intro or outro is there. It
runs at normal priority, because someone is about to press "Put on air". Jobs and reads
do not wait for each other, so a replay can be picked and put on air while another one
is being saved or a folder is being scanned. No lock is needed between them: a finished
replay's files are not replaced, and a tag edit only writes the manifest's tag slots,
which reading the index does not use. Reads run one at a time, the indexes ahead of the
intros and outros, and one that nobody holds any more when its turn comes is skipped.
If the folder of an intro or outro does not answer, an index still waits for the one
look already under way.

### Each player's decoding thread

Every ReplayPlayer starts a decoding thread of its own. The decoder factory runs on it,
so whatever device the decoder opens is opened there, and the decode planner and the
GopReader that reads GOPs from disk belong to it. Controls and `load()` may come from
any thread. Controls go into a fixed array of commands under a mutex. Seeks measured
from the start of the clip, as the dock's are, share one place when they come in a row:
the last one replaces the one before, unless a load came between them. A control that
finds the array full, as when OBS does not tick for a while, is dropped, and the log
says so at most once a minute. Letting go of a scrub is never dropped: the array keeps
room for one release of each hold. A load waits beside the array, under the same mutex,
with its place among the commands, and replaces a load still waiting. The next tick
applies them all to the playhead in that order. Pictures in memory come back through
three buffers (one being filled, one being drawn, one ready); pictures on the GPU go
through GpuPictures.

### The export thread

ReplayExporter runs exports on a thread of its own at low I/O priority, one at a time.
Requests and progress cross under a mutex, so it is safe to call from any thread.

### libobs hotkey and signal threads

libobs calls a hotkey with its hotkey lock held. Its own hotkey thread polls the
keyboard, but OBS hands the presses it finds to the UI thread and has the hotkey
called there. Another plugin can have it called on a thread of its own, as
obs-websocket does for a request that triggers a hotkey by name. The hotkey handler
acts on neither thread: it queues a task to the graphics queue, which queues the
action to the UI queue, so the action runs on a later pass of the UI thread after the
lock is released, in the order the presses came.

The AirComposition listens to the `channel_change`, `media_started`, `media_ended` and
`transition_stop` signals, which come on whatever thread libobs raises them. Their
handlers only note what they saw, under a mutex, and the composition queues a task to
the UI thread for it from the graphics thread. The handlers make no libobs call while
that mutex is held, because `channel_change` comes with libobs's channel lock held. A
source's `remove` signal sets an atomic flag that the next poll acts on. The ProgramMuter
listens to the `mute` signal of the sources it has met and, while a replay with sound is
on air, to `channel_change`, which each canvas but the main one has among signals of its
own, to `canvas_create`, to `source_activate` and to the `transition_start` of the
program's transition. Its handlers note at most the change of a mute, and queue a task to
the UI thread by way of the thread on which libobs destroys sources. The dock asks it, on
the UI thread, for what it holds muted. It reads the names through weak references,
since a lookup by UUID or by name would wait for a lock that libobs holds while it calls
back whoever goes through its sources.

The plugin runs no code on libobs's audio thread, the one that mixes: the capture views
mix no audio, the plugin registers no audio processing, the replay audio is taken on the
thread of its source and a replay's is pushed on the graphics thread.

## Buffers and storage

### Capturing a source

A SourceCapture renders one source on an `obs_view` of its own and feeds an encoder
from that view. The encoder is the first that starts among the candidates
EncoderPolicy ranks: the one the user chose, if any, then the texture encoders of the
vendor whose adapter OBS renders on, then the other hardware encoders the settings
allow, then x264. The capture's output, an encoded video output the plugin registers at
load, gives the SourceBuffer the codec's configuration when it starts, then every
packet.

A view takes video memory, so before creating one the CaptureManager asks a
ViewMemoryGate, with an estimate of what the view and the textures queued for its
encoder take and of the video memory left to OBS. The second comes from Windows, when
OBS renders with Direct3D 11. Where it is unknown, as on other systems, only failures
count. The gate gives one of three answers:

- Start, when the view fits: it leaves 128 MiB free, counting what the one it replaces
  gives back, or takes no more than that one.
- Rehearse, when it does not fit but takes at most 96 MiB, or no more than the last view
  that ran for the source. ViewRehearsal creates the same textures, all at once, and
  releases them, and the view is created only if that worked. A view that fits is
  rehearsed too when its source's last try failed, or for five minutes after any source
  failed.
- Wait, for any other view that does not fit, which is looked at again every 10 seconds,
  or sooner if the source's size or the settings change.

A source that failed also waits, 10 seconds at first and twice as long after each
failure of a view with the same estimate, up to five minutes, or less if enough memory
is freed. After three views in a row that failed although their rehearsal worked, it
waits until the buffers start again, or until the source is unticked and ticked again.
The gate never stops a running capture, but a source that changes size restarts its
capture, which asks again.

A GopBuilder groups packets into GOPs, each starting at a keyframe. A finished Gop is
immutable and carries its codec, H.264 or HEVC, and a shared copy of the codec
configuration. The SourceBuffer keeps a ring of them, bounded by a time window and a
byte limit, and evicts at keyframes; the newest GOP stays even when it alone is over
the limit. The GOP being built does not count towards the limit: one that passes 20
seconds is dropped, and the buffer waits for the next keyframe. While its capture is not
running, or once all it holds is older than the window because its encoder sends no
keyframes, the UI thread's poll evicts by age instead, down to an empty buffer. While
GOPs keep about the same size, adding a packet to the builder allocates nothing; each
finished GOP is copied into a new Gop of exactly its size.

The buffer refuses the packets that the reader of replay files would refuse for their
`pts` and `dts` (see the limits in [file-format.md](file-format.md)), and starts again at
the next keyframe. Otherwise a replay could play from the buffer and not from disk.

### Keeping the audio

An AudioFeed in core takes the captured audio on to an AudioRing, from which the audio of
the replays is cut. The AudioRing holds the encoded packets and shares them with the clips,
as the buffers do their GOPs.

The feed belongs to the audio thread and the AudioRing to the CaptureManager, because what
was kept outlives the thread. The AudioRing goes with the video, not with the source: it
stays when the buffers stop, when another source is chosen and when none is, and a replay
cut after that has the audio of its time. The UI thread's poll evicts what is older than
the oldest video in any buffer, except for the last five seconds. While the buffers are
stopped nothing is added. The cleanup of the scene collection and the end of the manager
empty it, once the audio thread is gone.

The feed has the AudioClock time every packet and encodes those that come while it is on.
Whoever switches it gives the time of the change, and the thread that drains the captured
audio compares it with the time each packet arrived, so the cut is in the right place
however long the packets waited. The two threads share a lock only for that, held for a
few assignments and never while the encoder works.

The encoder works on one run at a time. A run starts with the first audio after the feed is
switched on, wherever a packet does not go on from the one before it, and after a failure.
The one before is finished first, so the AudioRing gets what the encoder still held. A run
is also finished once no audio has come for half a second, or the last moments before a
source falls silent would stay in the encoder. Audio that goes on after that starts another
run where the last one ended.

Finishing a run and starting another can cost more than encoding the audio between the two,
so a source with a hole at every packet would take all of the thread's time. Only ten runs
start in a row, and after them one every 100 ms. An encoder that fails is left alone for a
second. Switching the feed on forgets both waits. The audio that comes meanwhile is left
out, and so is what the AudioRing had for the same time, if the source's audio has moved
back: the replays are silent there, but never have the wrong audio.

### The memory budget

All buffers share one budget, by default a quarter of physical memory, which the user
can set in MiB. When what the buffers need for their windows exceeds the budget, each
gets a share in proportion to its need. The user guide has the details under [Settings
and the RAM budget](user-guide.md#settings-and-the-ram-budget).

The replay loaded in the player, cued or on air, takes its part first. Once a second
the UI thread's poll works out the most compressed video that playing it may hold
besides the buffers: its GOPs no longer in memory, up to the size of the read cache,
the chunk they are read through, and one more GOP, which the player may keep after its
buffer drops it. The figure does not follow what the cache holds at each moment, so
scrubbing never shortens a buffer. The sizes are the ones the replay's manifest gives,
taken without looking at the disk. A replay copied from elsewhere may give any size, so
each GOP counts for at most the size of the cache, and at least half of the budget is
always left for the buffers and the replay audio. Both bound what is set aside, not what
the replay holds: one with GOPs larger than the cache, or one that needs more than half of
a small budget, can take the total over the budget. The audio of what plays counts the same
way, with a cache of its own, and so does what the player holds of it decoded. Decoded
pictures are not counted.

The replay audio takes its part of what the player leaves, once a source is chosen for it:
what the longest length among the selected sources needs at the encoder's bitrate. It is
set aside also while OBS does not have the source, so the buffers do not get shorter when
it comes back. The audio is never let go of to save memory, only with its video.

Captures waiting to be written can keep up to a quarter of the whole budget on top of what
the buffers and the player share, and the ones that are never dropped can keep more, as
the next section explains. The audio of those waiting counts too, unless the AudioRing
still holds it.

### Capturing a replay

A capture cuts a clip from every buffer, from now back to the longest window that
holds anything, and adds it to the ReplayLibrary. The library is only an index: the
pictures stay in the buffers, shared with the clips, until they are on disk. The capture
has the audio of the same time too, cut from the AudioRing and shared with it.

The store then writes the capture in the background. ReplayWriter appends the GOPs not
stored yet to the source's open segment, flushes, writes the replay's manifest under a
temporary name and renames it. A GOP already stored by an earlier capture is written again
only if this one has more of its audio, whose end comes out of the encoder after the
picture. The store records where each GOP is on disk in the replay's ReplayFiles,
which the library and the player share, before it lets go of the capture's GOPs, so a
replay played while it is written finds every GOP in memory or in a file. Once written,
a replay holds no picture or audio in memory. The file layout is in
[the file format page](file-format.md).

When the disk falls behind, the captures waiting for the writer keep in memory GOPs that
the buffers have already let go of. After each capture and at each poll, the
CaptureManager has the store check how much dropping them would free, and past a quarter
of the budget the store drops some of the older ones. A dropped replay is never saved,
and it plays only what the buffers still hold of it. The capture being written, the
newest one and the one of the replay that plays are never dropped, and while the disk
stalls each can keep as much as the buffers do.

### Reading back

The player sees a replay's source as a GopSource: the frames' times are known without
reading anything, and a GOP is read when decoding reaches it, so a long replay is
never all in memory. StoredGops takes a GOP from the buffer while it is still there,
and otherwise reads it from its segment through a GopReader of its own, which keeps
the GOPs read last in a cache of 64 MiB. A GopReader is not thread-safe: the planner
reads through it on the player's decoding thread, and the exporter reads through one
of its own on the export thread.

## Decoding and the player

### The playhead

Playhead is deterministic and never reads a clock: it is moved by the elapsed time it
is given. Speeds are in thousandths of real time, from 50 to 4000, negative for
reverse. Stepping pauses and moves by whole frames. Scrubbing runs at half speed for
the first 250 ms it is held, then speeds up to four times real time at 1500 ms. The
hotkeys and the dock's buttons can hold a scrub at the same time: it goes the way of the
latest hold still there and ends with the last one, or when a clip is loaded. Each new
hold and each change of direction begins the speeding up again. The speed presets that
the faster and slower controls move between are 250, 500, 750, 1000 and 2000.

### The decode planner

DecodePlanner decides what to feed a FrameDecoder so that the frame the playhead is on
is ready. Decoding starts at the keyframe of that frame's GOP and goes no further than
needed. The decoded frames of the last two GOPs are kept, within a cap in bytes, so
stepping back costs nothing while they fit. Playing in reverse decodes the previous GOP
ahead of time. A GOP is read from its source when a pass over it starts.

The cap is 512 MiB unless the settings say otherwise, and never more than a quarter of
the memory the frames live in or 4 GiB, nor less than 128 MiB. A discrete adapter keeps
the frames it decodes in its own video memory; an integrated one, and the CPU path, keep
them in system memory. So does a decoder asked for the GPU when the adapter cannot decode
the stream, which only the pictures tell: a clip starts within the smaller of the two caps
and takes its own with its first picture. The size set is taken when a clip is loaded, so
a changed setting leaves the one on screen alone.

A GOP that is damaged is remembered as such while it is one of the kept GOPs, so it is
not read on every frame. A GOP that could not be read for a reason that may pass, such
as a file that did not open or memory running out, takes no kept slot and is read again
after 250 ms, or four times what the read took, up to 30 s, so that a disk that takes
seconds to fail does not keep the decode thread waiting. Once a second GOP fails in that
time, the others wait too, but only as long as the last failed read took, 500 ms at
least, so that a healthy part of the replay shows soon. That makes about four failed
reads a second at most. GOPs that are still in memory are never held back.

Runs, the stretches of a buffer from one start of its encoder, are told apart by their
codec and configuration bytes. A new run reopens the decoder. When a decoder reports
that it lost its device, the planner lets go of every frame and opens it again. A GOP
the decoder refuses something in is tried until two passes in a row fail at the same
place, or four in all. Each time the playhead turns round it is tried again: once if it
fails where it last did, and four times at most. Once warm, the planner allocates
nothing unless a GOP is longer than any before it. It runs on the caller's thread, which
in the plugin is the player's decoding thread.

### Decoders

`FrameDecoder` in core is the interface the planner drives: open, send, receive,
flush, reset, release and close, all `noexcept`, returning a status that tells a
missing frame, invalid data, an unsupported stream, memory running out and a lost
device apart. `decode::PictureDecoder` adds the picture of a decoded frame: I420 or
NV12 in memory, or an NV12 Direct3D 11 texture. One decoder belongs to one replay
player and is used from one thread.

FFmpegDecoder is the implementation. Given the LUID of a graphics adapter, it decodes
with D3D11VA on its own device on that adapter, and copies each frame it holds into a
texture of its own. Without one, on other platforms, or for a stream that adapter
cannot decode, FFmpeg decodes on the CPU. Without a device it uses two frame threads,
since encoders write H.264 pictures as one slice and slice threads have nothing to
share. A frame then comes out one packet later, or when its GOP ends. With a device
one thread decodes, without that delay.

### The audio encoder

`AudioEncoder` in core turns planes of samples into packets: start, encode and finish,
all `noexcept`, with a status for a format it does not have, memory running out and any
other failure. It works on one run at a time, audio in one format without a gap, and a run
carries the configuration its packets decode with. The packets go to a sink during the
call, each with the time its first sample plays. Those that only prepare the decoder come
before the start of the run and are flagged.

AacEncoder in decode is the implementation, with FFmpeg's own AAC encoder. It gives each
channel 96 kbps in mono and stereo and 64 in the other layouts of OBS, and there is no
setting for it. Every start opens an encoder of FFmpeg's; once a run is open, the plugin's
code allocates nothing for it. AudioCapture has one made for each AudioThread, and only
that thread uses it.

AAC has no number for OBS's 4.1, so it is encoded and stored as AAC's layout of five full
channels. Tapeloop gives every channel back in its place; any other player takes
the LFE and the rear center for the two back channels. 2.1 likewise goes as three full
channels, and any other player takes its LFE for the center.

### The audio decoder

`AudioDecoder` in core turns a slice of audio packets back into planes of samples, in one
call and `noexcept`, with a status for audio it does not have, packets that do not decode
and memory running out. What is heard goes to a sink packet by packet, each with the time
its first sample plays; the packets that only prepare the decoder are decoded and
dropped. A slice can come from a damaged file, so the first packet that does not decode
ends it, and the sink only ever gets the channels, the rate and the packet length the run
declares, in finite samples.

AacDecoder in decode is the implementation, with FFmpeg's own AAC decoder. It takes only
the configuration `aacLcConfig` in core gives for the format of the run, which is the one
the encoder writes, and refuses any other before FFmpeg sees it. It opens a decoder for
every slice, and again for every run or hole inside one, so a slice gives the same
samples whatever was decoded before. Those are the samples of the whole run too, except
for the noise: the encoder sends some bands as their loudness alone, and the noise a
decoder puts there depends on all it decoded since it was opened.

### A replay's audio in OBS

The player's decoding thread reads and decodes the audio of its clip too, a second or so
ahead of the playhead and never before a picture that is due. At each tick the player
hands OBS what plays until two frames later, each sample at the time on OBS's clock when
the playhead reaches it. In slow motion it declares a lower sample rate and OBS's
resampler does the rest, so the pitch drops with the speed. There is no audio backwards,
in a scrub, below 0.25x or above 1x. Where it starts, stops or jumps it fades for 10 ms.

The replay source is private, so OBS's mixer does not list it, it has no hotkeys, and
nothing changes its volume. libobs plays the first audio of a source that gave it none for
over two seconds as it comes instead of at its time, so the source leads it in with
silence.

The level is applied to the samples before OBS gets them. It is the fader of the source the
replay audio comes from, as it stands when the replay goes on air, times the replay volume
of the settings. Muting that source does not count, as it may be muted just to hear the
replay. When none is chosen, or OBS does not have it, only the replay volume counts.

The tracks a replay plays on are those of the replay source in OBS, which reads them for
each block it mixes. A change on air takes the audio already pushed with it, without a
fade.

### The GPU path and its fallback

On Windows, the plugin reads the adapter OBS renders on at load time and the replay
source's decoders decode there. Their pictures go to SharedPictures: two NV12 textures
shared between the decoder's device and OBS's, with a keyed mutex. The decoding thread
publishes into them, and whichever thread draws the source latches the newest and draws
it, inside the graphics context. When OBS rebuilds its device, the player hands the
frame on screen over again.

If the shared textures cannot be prepared for the decoder's pictures, the player makes
a new decoder that gives pictures in memory, picks the clip up at the frame the
playhead is on, logs the change once and does not try the GPU again. On other
platforms there is no GpuPictures, and decoders give pictures in memory from the
start.

## On air

A replay goes on air over the program, on output channel 32, without touching the
user's scenes. Channels draw in order over the program on channel 0. The frontend
keeps channels 1 to 6 for its audio devices, and the downstream keyer plugin starts at
7.

SequencePlayer owns a private replay source and plays one replay through it. Its order
comes from ReplayPlayerState in core: the intro if there is one, then every shown
source that has a clip, in the order of the sequence, then the outro, then live. The
next part starts once the clip played forward to its end. Each source starts from the
first frame of its clip at the speed the one before had, and the first one at real
time. The first source of a cued replay instead goes on from where its playhead stands,
or from its first frame when the playhead stands on the last, forward at the speed it
has. With nothing on air, the current replay is cued: the replay source holds its first
clip paused on its first frame, for the dock's player and the controls, and nothing goes
on the channel.

The replay source holds one clip at a time, and going on to the next source loads the
next clip. The picture on screen stays until that one has its first, however long its
footage takes to read and decode, and goes at once with the replay. The intro gives way
to a picture as well, since the first source is loaded as the intro starts, or again when
the user changes which one is first, and waits paused until the intro is over.

A replay goes on air silent. The sequence's `startAudio()` has it play its audio from then
on, through its sources and speeds, until `stopAudio()` or the end of its last source. Only
AirAudio, below, calls it, right after the replay went on air or once the operator turns
its audio on. A cued replay never plays its audio.

After its last source, a replay that plays its audio stays on the channel until that has
faded out and OBS has mixed it, which takes about a tenth of a second and the audio
buffering OBS has. The outro and the way back come then. Another replay put on air in the
meantime gives the program back at once, unless it mutes the program too. Nothing waits
when another source takes the channel, the program goes black, the scene collection
changes or OBS closes: the sound is cut with the picture.

A replay whose footage is still in the buffers has its index in memory. One saved a
while ago or found on disk does not, so the sequence has the store read it once the
replay is the current one, and look for its footage files then too. Until that ends the
replay is neither cued nor goes on air: a press is refused as not ready, and does not
put the replay on air later by itself. A press on a replay whose read failed is refused
as unreadable, and has it read again. So is one on a replay that was not saved, once the
buffers let go of it, but it has nothing to read. The graphics thread's tick sees that a
read ended and queues a UI task, which takes the result only if the replay is still the
current one. With another replay on air, from its intro to the end of the way back, the
result waits and the clip loaded stays.

AirComposition puts the parts on the channel. The first part enters through the
"Going on air" transition when nothing was on air, each later part cuts from the one
before, and the way back to live goes through the "Back to live" transition. The
transitions are private copies of the ones the user picked, made ahead of their first
use. The intro and outro are private media or image sources, made once the store has
found their files. A replay never waits for that: it goes on air without a part whose
file is missing or still being looked for. A video that had its time on air without showing
a picture is reported to the dock. If OBS gave up on its file, or found no picture in it,
the source is made again for the next replay, since OBS opens a file only when its source
is made. One still opening, or that opened too late, is kept: made again, it would start
over each time. The store looks for its file again too, so one deleted since counts as
missing. If another source takes the channel, the composition leaves it and goes off air.

AirAudio puts the current replay on air with its audio. It asks whether the replay has
audio to play before it mutes anything: with none, the replay goes on air as any other
and the dock says why, where it says why a replay did not go on air. It has audio when a
source it shows does, in the buffers or in its files, as its index says. The source
chosen is for what is captured from then on, so a replay with audio plays it also when
none is chosen now. The files are only read as the replay plays, so audio that turns out
damaged is not heard, and a program muted for the replay stays muted. The dock says so
from then until the replay leaves the air or its audio is turned off. Audio that cannot be
read may only be late, so the ReplayPlayer goes by time: the dock says the same once what
should be heard of a source has been missing for two seconds on end, and no longer once some
is read again. A source without audio misses none. Mostly its index says so as it is loaded,
and otherwise the search for its audio finds none. With the replay volume or the source's
fader at silence, or no track chosen, there is nothing to play. Whether the program is muted
or the replay plays over it is a setting, "With audio" in the on-air settings dialog, which
the operator can change for one replay only in the list under the dock's "Put on air with
audio" button. The SequencePlayer holds that choice, which is never saved, until a replay on
air has its audio on or the scene collection goes. The dock's buttons run the actions of the
hotkeys. An intro or outro that does not open gives way after two seconds in a replay with
audio, and after five otherwise. The intro is already on air when the replay is asked, so its
wait is shortened then.

The operator can turn the audio of the replay on air on and off as often as they want, also
during its intro and outro. On asks the same first, so a replay with no audio to play mutes
nothing and the dock says why. Off fades the audio out and gives the program back at once.
A replay that was put on air silent takes the choice for one replay, or else the setting,
the first time its audio is turned on, and every replay keeps its own from then on. What the
user did to a source while the program was muted holds when it is muted again: one they
opened stays open, and one they asked to leave muted can be given back after all. With no
replay on air, or on the way back to live, there is nothing to turn on, and the next replay
goes by its own button.

A replay on air with its own sound has the ProgramMuter mute every source that OBS mixes
into the program from the other channels, and from every channel of the other canvases
with `MIX_AUDIO`, whose sound goes there too. OBS does not list private canvases, so one
of those that mixes audio is still heard. Until it is over the muter looks at the
program again when a transition of the main canvas starts or stops, when the scene,
studio mode or another channel of those canvases changes, when a canvas is made, when a
public source goes live, and once a second for what none of these tells, like a source
given a track, or one that something else had active before it came to the program,
since OBS signals only a source that was not active. It mutes what has come to sound
meanwhile. The AirComposition says when the program returns, as the way back starts or
as the replay is cut for any reason, and the muter then gives back what it muted, but
for what someone else muted or unmuted meanwhile and for what it was asked to leave
muted. That goes by source, with its private copies, and holds until the end of the
replay, unless it is taken back. If the user opens the source in OBS it stays open, and
its copies open with the program. If they mute it again, all of them stay muted, and so
they do if they press "Leave muted" while a copy is still held, which mutes the source
at once. Opening one copy changes nothing for the others. A source that is deleted by
the time the program is given back stays muted if the deletion is undone later, even if
the same replay is heard again: the muter was not listening to it, and cannot tell its
own mute from one by the user.

OBS's own mute hotkey does nothing on a source that is already muted, and signals nothing.
Pressed for one that the muter holds, it does not keep it muted after the replay: that
takes the dock's "Leave muted". A key bound to both mute and unmute opens the source on
air, and the muter leaves it open.

OBS saves the sources muted here as muted, so the scene collection says which ones are to
be given back, under `tapeloop_muted`, and loading it gives back what a crash or a close
during a replay left muted, as OBS saves before it tells the plugin that it is closing.
The muter asks for another save when the user takes over a source that the last save named
there, when it is asked to leave a source muted or to give it back after all, and when the
user opens a source that was to be left muted or mutes it again, so that a crash does not
undo what they did. The sources of that list still muted at the load are opened, also when
somebody muted them on purpose in a run without the plugin.

While the muter holds any source muted, the dock lists them all, each with a "Leave muted"
button that asks the muter for that, or takes it back. The list shows a few, fewer in a
low dock, and scrolls to the rest. The dock asks for them again every second, as it does
for the rest of what it shows, and tells them apart by UUID, since two can show the same
name. A source that the user opened or muted meanwhile is not among them, and nothing
comes of a press for one that is not held any more.

A private copy, as studio mode puts on the program, is not listed apart from its source,
which the muter looks up by name and type when it first meets the copy. If the source was
renamed before that and the muter had not met it under the old name, the copy has an entry
of its own, with the name it was made with.

A copy made of a muted source is muted too, so the muter gives back the ones it meets muted
that look, by name and type, like copies of what it muted. One whose name now belongs to a
source that the user muted is left muted, unless a source muted here has that name as well.
After renames in the middle of a replay a copy of the muter's own can stay muted that way,
which is better than to have something that the user muted heard on air.

What the sequence answers, all on the UI thread:

| Event | What happens |
|---|---|
| Scene collection changing | The program is given back before OBS saves the collection for the last time, and the sequence closes, taking any replay off air at once, before the frontend empties the channels |
| Scripting shutdown, the first event of OBS closing | The program is given back and the sequence closes the same way, then the manager ends: it stops the exports, waits for the replays being written and stops the captures. The cleanup of the scene collection comes next and would stop the captures before the writes |
| Scene collection cleanup | The muter lets go of the sources, the sequence closes, every capture stops, the one of the audio included, the buffers and the audio kept go, and every setting goes back to its default, the dock's list and the replay audio source included, and stays there unless the next collection loads its own |
| Scene collection changed | The sequence opens and cues the current replay. The manager counts the change, unless the collection was only renamed or duplicated, and the dock opens the player's window again if the settings have the player there |
| Program transition stopped | If the program is now black, the replay is taken off air at once, without an outro or a way back. If not, and a replay with sound is on air, what went live is muted |
| Scene changed, studio mode turned on or off | If a replay with sound is on air, what went live is muted |
| The buffers stopped | The replay goes back to live the way the user takes it off |
| Exit | The program is given back if it was not yet, the composition releases the sources it made, which belong to other modules, then the manager ends if it has not yet, and writes the tags edited since |

Of the other frontend events, streaming and recording starting and stopping go to the
CaptureManager, which can start and stop the buffers with them. The end of OBS's
loading loads the hotkeys' bindings from the profile and the replay library, and a
profile change loads the bindings again.

## Tests

| Suite | Folder | What it covers | Runs in CI as |
|---|---|---|---|
| Core tests | `tests/core` | The code in `src/core`, with a fake decoder and a synthetic encoder | `linux-gcc`, `linux-clang-asan`, `linux-clang-tsan`, `windows-msvc`, `macos` |
| Plugin tests | `tests/plugin` | The plugin's `obs_log`, and calls to it that must fail to build: one whose format is not a literal, one with an argument of the wrong type and one with an argument missing | The same presets as the core tests; MSVC leaves out the calls that must fail |
| Fuzzers | `tests/fuzz` | The source buffer, the audio ring, the playhead, the decode planner, the sequence state, the audio clock, the audio timeline, the replay format, the parameter set filter, decoding and exporting damaged replays, and decoding damaged audio | `linux-clang-fuzz`, a minute each |
| Coverage | `tests/core` | Line coverage of `src/core`, which must stay at 90% or above | `linux-clang-coverage` |
| libobs harness | `tests/obs` | Captures, decoding, encoding and decoding audio, the player, the picture renderer, the displays, the dock backend, the hotkeys and the manager, against a real libobs | `linux-obs` (with ASan and UBSan) and `windows-obs` |
| Dock tests | `tests/ui` | The dock, its dialogs and the player picture, with fake backends | `linux-ui`, plain and then with ASan and UBSan |
| clang-tidy | | `src/core`, `src/decode` and `src/obs` with `.clang-tidy`; the core tests and the fuzzers for braces only | the Analyze workflow |

[CONTRIBUTING.md](../CONTRIBUTING.md#tests) gives the commands for the core presets,
the fuzzers, the libobs harness on Linux and clang-tidy over the core. What it does not
cover follows.

The core tests, the libobs harness and the dock tests are each a CMake project of their
own with their own presets; the fuzzers and coverage are presets of the core tests. The
plugin tests are part of the core tests' project, and every preset that runs the core
tests runs them too; the fuzz preset leaves them out. All build into
`build_tests/<preset>` at the top of the checkout. The core tests build `src/core` with
counters and a file hook that the tests read, so their library is not the one the plugin
links. The fuzz preset is the only core preset that builds FFmpeg and `src/decode`, for
the fuzzers that decode or export.

Coverage has no workflow preset: in `tests`, run `cmake --preset`,
`cmake --build --preset` and `ctest --preset`, each with `linux-clang-coverage`. That
leaves the raw profiles; the `coverage` job in `.github/workflows/run-tests.yaml` has
the commands that turn them into a report.

The dock tests need Qt 6 Widgets (`qt6-base-dev` on Ubuntu) and no display, since they
set Qt's offscreen platform themselves:

```
cd tests/ui
cmake --workflow --preset linux-ui
```

The `linux-ui-asan` preset runs them with ASan and UBSan.

The libobs harness on Windows builds against the libobs in `.deps`, which the plugin's
configure builds with its Direct3D 11 renderer and obs-x264 when asked. It needs the
MSYS2 tools CONTRIBUTING.md lists for FFmpeg:

```
cmake --preset windows-ci-x64 -DTAPELOOP_OBS_TEST_RUNTIME=ON
cd tests/obs
cmake --preset windows-obs
cmake --build --preset windows-obs
ctest --preset windows-obs
```

clang-tidy also reads `src/decode` and `src/obs`, from the compile database of the
`linux-obs-tidy` preset, which compiles FrontendBridge as well. The database lists
only the files Linux compiles. With libobs built as CONTRIBUTING.md says:

```
cd tests/obs
export TAPELOOP_LIBOBS_PREFIX=$HOME/libobs
cmake --preset linux-obs-tidy
cd ../..
jq -r '.[].file' build_tests/linux-obs-tidy/compile_commands.json |
  grep -E '/src/(decode|obs)/' | sort -u |
  xargs clang-tidy -p build_tests/linux-obs-tidy
```
