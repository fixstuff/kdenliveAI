# AI control: the built-in MCP server

Kdenlive serves an AI control channel as a [Model Context Protocol](https://modelcontextprotocol.io)
endpoint from inside the running application. An MCP client on the same
machine — Claude Code, or anything else that speaks the protocol — connects
to it and finds every AI command as a tool with a real schema. Calls run on
the GUI thread against the project the user has open, and every edit lands
on the project's undo stack.

There is no second process and no gateway. The server is the application.

## Why

The intended workflow: another tool renders each scene with its
zooms and pans already baked in, so Kdenlive's job through this channel is
assembly and finishing — join scenes, trim, add music and narration under
them with levels and fades, add title cards and captions, add transitions,
render, and look at frames to check the work. The project stays a normal
`.kdenlive` file a person can open and keep working on by hand; nothing here
writes raw MLT XML behind the project model's back.

## Connecting

The server starts once the main window is built and listens on
`http://127.0.0.1:8395/mcp`. Register it with Claude Code once:

```
claude mcp add --transport http --scope user kdenlive http://127.0.0.1:8395/mcp
```

Then start Kdenlive and, in Claude Code, `/mcp` shows it connected. When
Kdenlive is not running the client reports the server as unreachable, which
is the truth: the tools act on a live editor.

A browser on the same machine can check it is alive at
`http://127.0.0.1:8395/health`.

## Settings and flags

The keys in the configuration file are `ai/mcp_enabled` (default `true`) and
`ai/mcp_port` (default `8395`), declared in `src/kdenlivesettings.kcfg`
(group `ai`) and read through the generated `KdenliveSettings::mcp_enabled()`
/ `KdenliveSettings::mcp_port()`. There is no settings-dialog page for them
yet in this v1 — change them by editing the config file (or with
`kwriteconfig6 --file kdenliverc --group ai --key mcp_enabled false`) and
restarting, or use the launch flags below.

For one launch, the command line wins:

```
kdenlive --mcp-port=8396      # serve on another port
kdenlive --no-mcp             # do not serve
kdenlive --unattended         # ask nothing at startup (for an AI or a script)
```

`--unattended` is for a Kdenlive that nobody is watching: no crash
question, no "recover the auto-save?" question, no welcome screen. Auto-saves
are left on disk; `project_new` / `project_open` report them and take
`autosave: "recover"` or `"ignore"`. A project file given on the command
line is not covered: opening it may still ask about missing media, so launch
without one and use `project_open`, which never asks.

`--mcp-port` must be a port number from 1 to 65535; anything else stops
the launch with an error rather than starting with the channel silently
off. If the port cannot be bound (another Kdenlive is already serving it,
or something else owns the port) the application logs a warning and runs
without the server.

## Security

The server binds to the loopback interface only (`QHostAddress::LocalHost`);
it is never reachable from the network. A request carrying an `Origin`
header naming any host other than this machine is refused with 403, which
closes the DNS-rebinding hole a web page could otherwise use. There is no
authentication beyond that: anything running as you on this computer can
drive the editor, exactly as it could through the GUI — the same trust
model as qelectrotechAI's and kicadAI's built-in servers.

## Units: frames, with an optional seconds twin

Every position or duration a tool takes is in **frames** by default —
`status` / `project_info` report the project's fps for the conversion.
Wherever a tool takes a frame-valued field named `<x>`, it also accepts
`<x>_seconds` as an alternative (e.g. `position` / `position_seconds`,
`duration` / `duration_seconds`, `in_frames` / `in_seconds`). Give one or
the other, not both.

Clip, track and composition ids are Kdenlive's own internal ids, as returned
by `timeline_list`, `clip_insert`, `track_add`, etc. They are only valid for
the project currently open.

## The tools

Ask the server: `tools/list` returns every action with its description and
JSON Schema. The set, in workflow order:

| Tool | What it does |
|---|---|
| `status` | version, whether a project is open, fps/resolution |
| `capabilities` | this table, as a live schema list |
| `project_new`, `project_open`, `project_save`, `project_info` | project life cycle. `project_new` takes optional `width`/`height`/`fps` (builds a simplified custom profile — square pixels, progressive, Rec.709 — see Limitations; NTSC rates such as 29.97 get their exact N×1000/1001 fraction) or an exact profile id. `project_new` and `project_open` refuse while the open project has unsaved changes — save first, or pass `discard_changes: true` — because Kdenlive would otherwise stop on its modal "Save changes?" box. `project_open` refuses a media file (that is `bin_add`'s job). Neither shows a recovery or missing-media prompt: see No prompts below for `autosave` and `missing_media`. `project_save` without a path uses the project's existing file; with a path it creates or overwrites, subtitle files (`<project>.ass`) included, with no overwrite prompt |
| `bin_add`, `bin_list`, `bin_add_color`, `bin_add_title` | the project bin. `bin_add` checks every path before adding any, adds them as one undo step, and waits for each clip to finish analysis, bounded by `timeout_ms`. `bin_list` includes the timeline itself as a `sequence` clip, as Kdenlive's bin does |
| `bin_folder_add`, `bin_rename`, `bin_move`, `bin_delete` | bin folders (nested), renaming clips and folders, moving them into folders (never a folder into itself), deleting all or nothing. Where Kdenlive asks first, `bin_delete` refuses unless told: `remove_from_timeline` for a clip in use, `with_contents` for a non-empty folder; a sequence is never deleted. It waits for the clips' background jobs first: deleting a clip while it loads deadlocks Kdenlive. `bin_list` gives each clip's `folder_id`, the folders and `root_folder_id` |
| `bin_clip_info`, `bin_clip_set`, `bin_proxy` | one clip in detail (size, fps, codecs, streams, proxy state, whether the timeline uses it, `video_enabled`/`audio_enabled`), and the Clip Properties panel's changes: name, description, a still's length, video/audio on or off, forced aspect/fps/field order/colour space, stream choice, audio delay. Turning video or audio off changes the bin clip, which is what later insertions get; uses already on the timeline keep theirs (Kdenlive builds each placed use its own producer); to silence or blank a placed clip, delete that part or mute/hide its track. Make or drop proxies, waiting for each proxy to be in use |
| `bin_add_title`, `title_get`, `title_update` | title clips in Kdenlive's own title format (editable later in its title editor): any number of text items (font, size, color, weight, italic, underline, multi-line text aligned left/center/right inside its box, letter and line spacing, outline, shadow), placed by x/y or by h/v anchors with a margin, plus rectangles and images, over a background color. Text is measured with its font so a centred item really is centred. `title_update` replaces a title's content (and length) the way the title editor's OK does, as one undo step; every use of the clip changes |
| `timeline_list` | every track (id, `name` = the positional tag such as V1/A2, `label` = the track's own name, audio/video, locked) with its clips (id, bin id, position, in, out, duration, name), plus compositions (with the `a_track` each blends against: a track id, `"background"`, or null for automatic) and guides |
| `track_add`, `track_set`, `track_delete` | add an audio or video track (its `name` comes back as `label` in `timeline_list`); rename, lock, mute (audio) or hide (video) one, as one undo step through the same track properties the track header's buttons set; delete one with everything on it (a locked track is refused). `timeline_list` reports `locked` and `muted`/`hidden` |
| `track_volume`, `track_pan` | the audio mixer: an audio track's (or, with `master`, the whole mix's) volume in dB and stereo balance, through the same filters the mixer's fader and balance knob write, but as undo steps. `timeline_list` gives each audio track's `volume_db` and `pan` |
| `range_remove`, `multicam_select` | ranges: remove frames from tracks as the zone Extract (ripple, the default) or Lift (leave a gap) do; multicam: keep one video track's picture for a range by lifting the other video tracks there, as the multicam tool does |
| `clip_insert`, `clip_move`, `clip_cut`, `clip_resize`, `clip_delete` | place and edit clips on the timeline. `clip_insert` of a clip with picture and sound on a video track brings the sound onto that track's mirror audio track, grouped, and returns `audio_clip_id` / `audio_track_id`; when the mirror is missing (a video track added later) or occupied, the picture lands alone and `audio_not_placed` says why. Each fails cleanly (no half-apply) if the edit would overlap another clip. `clip_delete` is all or nothing, as one undo step |
| `clip_speed` | a clip's playback speed in percent, as the Clip Speed dialog sets it: the length changes with it, the audio half follows, a negative speed plays backwards. Refused with the reason for a colour/image/title clip, when the longer clip would not fit before what follows, or below one frame. `timeline_list` reports each clip's `speed` |
| `clip_time_remap` | keyframed speed, as the Time Remap panel does: keyframes say which source frame plays at which output frame (faster, slower, frozen, backwards between them); the clip and its audio half take the new length; one undo step; `enabled: false` turns it off. A clip with a `clip_speed` other than 100 is refused. `timeline_list` marks it `time_remap` |
| `effect_list`, `effect_add`, `clip_effects`, `effect_remove` | effects on a timeline clip, a track or the master (see Effect parameters and keyframes). `effect_add` acts on the one clip named, never on the rest of its group; its `params` land on the row it just added, and an unknown parameter name changes nothing |
| `effect_params`, `effect_set`, `effect_keyframes`, `effect_enable`, `effect_move` | read and change an effect after it is added: every parameter with its type, value, range, list choices and keyframes; change values as one undo step; animate a parameter with keyframes (numbers, Transform's rect for pan/zoom, points, colors; Kdenlive's interpolation types); bypass it and turn it back on; reorder the stack. See Effect parameters and keyframes below |
| `effect_analyse` | run an effect's analysis as its Analyse button does and wait for it: the Motion Tracker (`opencv.tracker`) follows a rectangle from the item's first frame and stores the path as keyframes of its `results` (returned); the result is an undo step |
| `audio_fade`, `clip_volume` | the two edits that matter most for narration/music: Kdenlive's own `fadein`/`fadeout` effects, and the built-in `volume` effect in dB (−100 to 50). Both need a clip that carries audio; for the video half of an A/V clip the error names its audio clip |
| `composition_add`, `composition_list` | transitions/compositions (dissolve, wipe, ...). The direction is chosen as the timeline UI chooses it — when the `b_track` clip ends first the transition runs top to bottom and the reply says `reversed: true`; `reverse` forces it. `b_track` is where it is planted; `a_track` (optional, a track id below `b_track`) is the background it composites against — omitted, Kdenlive picks its own automatic choice |
| `composition_params`, `composition_set`, `composition_keyframes`, `composition_move`, `composition_resize`, `composition_delete` | change a placed composition: its parameters and keyframes exactly as for effects (the Transform composition's `rect` keyframes make a picture-in-picture move), move it (and to another video track), change its length, delete it (all or nothing; a clip id is refused) |
| `guide_add`, `guide_list`, `guide_edit`, `guide_delete` | timeline guides: add with an optional category (a position that already has one is an error), list with the guide categories, move/rename/recategorise (the new position must be free; a comment cannot be emptied, since Kdenlive keeps the old one when given none), delete (all or nothing) |
| `subtitles_from_speech` | transcribe the timeline's speech into subtitles, as the Speech Recognition dialog does with Whisper: the range's audio (all audio tracks or one) is mixed, transcribed by Kdenlive's own script in its speech environment, and imported as one undo step. The model must already be installed; nothing is downloaded from here. On a CPU-only machine it takes a while (base model: seconds for a short clip) |
| `clip_marker_add`, `clip_marker_list`, `clip_marker_edit`, `clip_marker_delete` | a bin clip's markers, at frames of its source (they show wherever the clip is used); the same rules as guides, plus a marker must lie inside the clip |
| `clip_group`, `clip_ungroup` | group clips and compositions so they move and delete together (Ctrl+G), and dissolve a clip's group. A picture and its sound inserted together are already a group: ungrouping that unlinks them. `timeline_list` gives each grouped clip's `grouped_with` |
| `subtitle_add`, `subtitle_list`, `subtitle_edit`, `subtitle_delete` | the subtitle track. A subtitle is named by its layer and start frame. Edit changes text, start (keeping the length unless an end is given), end and layer as one undo step; delete is all or nothing. An entry that would overlap another on its layer, or names a layer the project does not have, is an error |
| `monitor_seek`, `frame_screenshot` | move the project monitor's playhead, and render a frame there through MLT (not a screen grab — works on a hidden display) as a PNG. The frame is taken from the timeline sought to the position, not from the monitor (whose seek is asynchronous) |
| `render_presets`, `render_start`, `render_status` | render to a file via `kdenlive_render`, the same subprocess `--render` on the command line uses; poll a job by id. Options: an in/out range, consumer `params` over the preset (e.g. `s`, `crf`), two-pass, subtitles embedded as a stream, an audio file per track, one file per section between guides (`split_at_guides`), and the project metadata written into the file (on by default) |
| `otio_import`, `otio_export` | OpenTimelineIO interchange through Kdenlive's own importer and exporter: import opens the .otio as a new project (media into the bin; tracks, clips, transitions and markers onto the timeline; a profile matching its frame rate), refusing first a file that is not OTIO or whose media are missing (Kdenlive would import those silently as missing clips). Importing into the open project is not offered: Kdenlive's importer then deletes that project's existing tracks. Export writes the timeline (`.otio` added if missing; overwrites) |
| `project_settings_get`, `project_settings_set`, `profile_list` | the Project Settings dialog's changes: metadata (title, author, copyright, ... written into renders), proxy settings, and the profile. A different frame rate is converted as the dialog converts it: a copy of the saved project (`name-<fps×100>`, clip lengths and guides rescaled, Kdenlive's own rounding can leave a clip one frame short) is written and opened; it needs the project saved and `overwrite: true` to replace an existing copy. Like the dialog, not undo steps; the project is marked modified |
| `undo`, `redo`, `undo_history` | the project's one undo stack |
| `batch` | run many commands in one call, in order; stops at the first failure unless `keep_going` |

### `batch`

Run many commands in one call: `{"commands": [{"action": "clip_insert", ...}, ...], "keep_going": false}`.
The reply carries one `{ok, result|error}` per command. A batch cannot
nest. Use this for anything beyond a couple of edits — a real assembly pass
is dozens of calls, and batching keeps it one round trip.

A batch with any failing command is a failed call (`isError`): the error
names the first failure, and the per-command results come back with it.
It stops there unless `keep_going` is true. A batch is the one tool that
can leave work half done — the commands before the failure stay applied —
so read the results and `undo` what should not stay.

### One command at a time

Commands run strictly one after another, across every connection. Several
of them pump Kdenlive's event loop while they wait (opening a project,
waiting for clip analysis); a request arriving meanwhile, on any
connection, waits its turn rather than running inside the one in flight.
Parallel tool calls are therefore safe, and simply queue.

A person at the Kdenlive window does not get in between either: while a
command runs, keyboard and mouse input that Kdenlive would dispatch in the
middle of it is dropped (an application-wide event filter). Without that, a
Ctrl+Z pressed while a command waited undid the command's own edit, and a
File > Open met the command's unattended state and was answered Cancel.
Input that arrives while no command is pumping waits in the queue and runs
normally afterwards.

### No prompts

Nothing can click a Kdenlive dialog, and since commands run one at a time a
dialog left waiting would stall every later command. So no command opens
one. Where Kdenlive would ask, the command refuses with what it would have
asked, changes nothing, and takes the answer as an argument:

- **A newer auto-save** (a crash, or a killed instance, left unsaved work):
  `project_open` refuses, naming the auto-save file, until
  `autosave: "recover"` (open the auto-save) or `"ignore"` (open the saved
  file). `project_new` does the same for the unsaved new project's auto-save
  and offers only `"ignore"`: a recovered project is not the empty one
  `project_new` promises, so recovering it is left to Kdenlive itself.
  "ignore" never removes the auto-save (Kdenlive's own "Do not recover"
  deletes it); the result lists it in `autosave_files` so a person can still
  recover it. Looking for an auto-save never takes its lock, which is what
  would delete it, and skips one a running Kdenlive holds (this one's own
  live auto-save included).
- **Missing media** (a moved clip, font or image): `project_open` refuses,
  listing what is missing, until `missing_media: "placeholder"`, which does
  what the dialog's "Use placeholders" button does (missing proxies are
  dropped, as with its "Recreate missing proxies" box left unchecked).
  `"recover"` when there is no such auto-save is an error, not a quiet open
  of the saved file. On recover, the missing-media check reads the auto-save,
  since that is what opens.
- **Anything else on the way** (a corrupt file's "open a backup?", an
  unusable project folder) is not asked; it comes back in the error, or in
  `warnings` when the open went ahead. As a backstop for the many places
  Kdenlive's loader can still ask (the document validator alone has a
  dozen: a project too new for this Kdenlive, a missing locale, GPU effects
  to convert…), any modal question that appears while a project command runs
  is answered Cancel and quoted in the error or `warnings`. On the open path
  Cancel is always the answer that changes nothing. A failed open leaves a
  blank project, as it does in Kdenlive.
- **A running task** (an asset-panel mask job) keeps Kdenlive from closing
  the project, so `project_new`/`project_open` refuse until it ends.
- **A dialog already showing** (for example the startup recovery prompt):
  every tool except `capabilities` refuses and quotes the dialog, instead of
  running inside its event loop.

`project_open` of the project already open loads it again from disk, so
`discard_changes` really discards and `autosave: "recover"` really recovers.

### Effect parameters and keyframes

An effect is named by its stack and `row` (its row in `clip_effects`). The
stack is a timeline clip's (`clip_id`), a track's (`track_id`: video effects
on a video track, audio effects on an audio track, applying to everything
on it) or the whole timeline's (`master: true`). Every effect tool takes
any of the three; a track's or the master's keyframes count from the
timeline's frame 0.

- **Values are MLT values**, the ones `effect_add`'s `params` already take.
  The Kdenlive UI shows some numbers scaled: Intensity reads 100 % where MLT
  holds 1. `effect_params` gives `display_factor` when the two differ, and
  its `min`/`max` are in MLT units, so everything it reports is in one unit.
- **Keyframe frames count from the clip's first frame on the timeline** (0),
  whatever its in point in the source. Kdenlive stores them in the source
  clip's time, and the tools convert both ways.
- A parameter that is not animated is one keyframe at frame 0, as
  Kdenlive's keyframe editor shows it. `animated` is true when there are
  more. `value` is the value at the clip's first frame.
- `effect_keyframes` replaces all of a parameter's keyframes at once, one
  undo step. Each keyframe's `type` is how the value moves from it to the
  next: `linear` (default), `discrete`, `smooth`, `smooth_natural`, and the
  ease curves `bounce`, `cubic`, `exponential`, `circular`, `elastic`, each
  `_in` or `_out`. Before the first keyframe the value holds.
- `effect_set` with one value on an animated parameter replaces its
  keyframes with that fixed value.
- Everything is checked before anything changes: an unknown parameter, a
  value outside `min`/`max`, a list value not among its `choices`, a frame
  outside the clip, two keyframes on one frame.
- A mask (the Rotoscoping effect's `spline`) is a polygon in pixels,
  `[[x, y], ...]`, at least three points with sharp corners: one value for a
  fixed mask (`effect_set`), or keyframes to move it (`effect_keyframes`).
- A "fake" point or rect (one widget over several MLT properties, such as
  Vignette's centre) takes its widget's value, e.g. `"0.25 0.5"` as
  fractions of the frame, fixed or keyframed; Kdenlive spreads it onto the
  real properties.
- Not writable here: UI-only parameter types (buttons, read-only, hidden,
  analysis jobs: see `effect_analyse`). `effect_params` marks each with
  `settable` / `keyframable`.

### Undoing

`undo`, `redo` and `undo_history` drive the project's one undo stack — the
same one Ctrl+Z uses. `undo_history` lists every entry's text and whether it
is currently undone, so a build pass gone wrong can be walked back precisely.

## Limitations in this v1

- **`project_new`**'s `width`/`height`/`fps` path builds a deliberately
  simplified custom profile — square pixels (sar 1:1), progressive, Rec.709
  — via `ProfileParam` + `ProfileRepository::saveProfile()`, the same
  mechanism the Project Settings dialog's "Custom" profile uses. Interlaced
  or non-square-pixel profiles still need Project Settings by hand, same as
  today; give `profile` (an exact Kdenlive profile id) instead when one of
  those is needed.
- **`composition_add`**'s `a_track` goes through
  `TimelineFunctions::setCompositionATrack()`, which takes the track's MLT
  index — its position + 1, because of the black background track Kdenlive
  keeps at index 0 — converted with `TimelineModel::getTrackMltIndex()`.
  It is checked before anything is inserted. Omitting `a_track` leaves
  Kdenlive's own automatic choice in place (the next video track down),
  exactly like a freshly-dropped composition in the timeline UI.
- **`render_status`** progress is coarse: `running` / `done`, an exit code,
  and `progress` is `-1` (unknown) while running and `100` once the job has
  actually finished and the output file exists. `kdenlive_render`'s own
  frame-accurate progress reports back to this process over D-Bus
  (`MainWindow::setRenderingProgress`, see `renderer/renderjob.cpp`) — the
  same channel that drives the Render dialog's progress bar — but that
  signal carries no job id, so wiring it into a per-job `render_status`
  poll cleanly is future work; watching the subprocess's own exit is exact
  and is what this tool's caller actually needs (`done`/`success`/`output`).
- **`bin_add`** adds files one at a time through `ClipCreator::createClipFromFile`
  rather than `ClipCreator::createClipsFromList`, specifically to avoid that
  function's `KMessageBox` popup on a duplicate path — a blocking dialog is
  the wrong failure mode for an unattended AI channel. A path already in the
  bin is instead added again as a second clip.
- **Effect/fade/volume parameter edits land on the undo stack via
  `AssetCommand`** (`assets/model/assetcommand.hpp`), the same QUndoCommand
  the effect stack panel's own widgets push — not
  `AssetParameterModel::setParameter()` directly, which only mutates and
  pushes nothing. `effect_add`'s `params` and `clip_volume`'s dB are
  wrapped this way (`setParameterUndoable()` in `aicommands.cpp`); adding
  the fadein/fadeout/volume *effect itself* the first time is undoable
  separately, through the clip's own `EffectStackModel::appendEffectWithUndo`
  (not `TimelineModel::addClipEffect`, which applies to the clip's whole
  group).
- **`render_start`** refuses a preset name Kdenlive does not have (its
  repository would otherwise substitute H.264 without a word), and frees
  each renderer process once it exits. A crashed renderer reports failure.
- **`audio_fade` lengths go through `TimelineModel::adjustEffectLength`**,
  the call the timeline's own fade handles make, so a fade lands in the
  clip's own frame range and leaves an "Adjust Fade" undo entry. It reports
  the lengths the model actually holds (clamped to the clip).
- **`bin_add_title` fonts must be installed.** A font that does not resolve
  to itself is what Kdenlive's document checker flags on open, and that
  check opens a modal dialog. So the default font is the system UI font as
  it resolves, and a `style.font` that is not installed is refused.
- **Kdenlive's own startup questions** come before the MCP server exists, so
  no tool can answer them: after a crash, it asks whether to recover the
  unsaved project's auto-save, and the "crashed on last start" screen
  offers a config reset; there is also the welcome screen. Launch with
  `--unattended` and none of them is shown: the crash is logged, settings
  stay as they are, and auto-saves stay on disk for `project_new` /
  `project_open` to report (see No prompts). Without the flag, every tool
  call is refused with the startup dialog's text until someone answers it.
- **No settings-dialog page yet** for `ai/mcp_enabled` / `ai/mcp_port` (see
  Settings and flags above) — change them by editing the config file or
  with the launch flags.

## Where it lives

- `src/ai/mcpprotocol.{h,cpp}` — HTTP and JSON-RPC, no sockets, no
  application; transport-free (same design as qelectrotechAI's
  `mcpprotocol.*`)
- `src/ai/mcpserver.{h,cpp}` — the `QTcpServer` that binds the protocol to
  real sockets, on the GUI thread, loopback only
- `src/ai/aicommands.{h,cpp}` — the commands, the tool table (`toolSpecs()`)
  and the dispatch (`execute()`)
- `src/mainwindow.{h,cpp}` — `startMcpServer()` / `restartMcpServer()`, and
  the one call to `startMcpServer()` at the end of `MainWindow::init()`
- `src/main.cpp` — `--mcp-port=` / `--no-mcp` / `--unattended` (`Core::setUnattendedLaunch`), recorded via
  `MainWindow::setMcpLaunchOverride()` before the window is built
- `src/kdenlivesettings.kcfg` (group `ai`) — `mcp_enabled`, `mcp_port`
- `tests/mcp/e2e.py` — drives a running Kdenlive through the real protocol:
  build a project, assemble a timeline, cut/move/delete, fades and volume,
  a composition, a title and a subtitle, screenshots, a render (with its
  audio levels measured, not just its streams), undo/redo, save and reopen
- `tests/mcp/features.py` — the later tools (effects, keyframes, markers,
  speech-to-text and the rest), one section per phase; reads every result back from the model and measures
  the rendered frames (`SUITE=features run_headless.sh WORKDIR`)
- `tests/mcp/mutate.py SCRATCH PHASE` — the mutation proof for a phase:
  breaks the code on purpose, installs to a scratch prefix, and the suite
  must fail on every mutant
- `tests/mcp/run_headless.sh WORKDIR` — the only way to run it: against
  the installed build, fully headless (private D-Bus, virtual X, no
  Wayland, private config). Install first with `ninja -C build install`.
- `tests/mcp/recovery.py`, run by `tests/mcp/run_recovery.sh WORKDIR` — No
  prompts, end to end: several instances on one profile (ports 8411–8414),
  one killed with -9 while its auto-save is live; checks every refusal
  leaves the auto-save byte for byte, that recover brings the unsaved edit
  back, missing media refused and then opened with placeholders, an
  instance's own live auto-save not mistaken for an orphan, and the startup
  recovery prompt quoted by the next instance's tools
- `ProjectManager::Unattended` (`src/project/projectmanager.h`) — the
  decisions a project command records for Kdenlive's own loader while it
  runs; read in `ProjectManager::checkForBackupFile`/`doOpenFile`/`openFile`
  and `KdenliveDoc::Open`
