# MCP roadmap: everything an editor does, over MCP

The goal: "do all of it". Every editing operation a person
does in Kdenlive can be done through the built-in MCP server, with nothing
left that needs a click. This file is the resume point. **Read it first, update
it as each step lands, and commit it with the code.**

The v1 server (38 tools) builds a straightforward edit: projects, bin import,
insert/move/cut/trim/delete, fixed-value effects, fades and volume,
transitions, guides, subtitles, frame grabs, render, undo. The gaps below are
in the order they are being done.

## How each phase is done (the definition of done)

1. Code in `src/ai/aicommands.cpp`. Every edit goes through
   Kdenlive's own model calls and lands on the undo stack. A failure returns
   the reason and changes nothing. Engine changes (`src/timeline2/model/`,
   `src/bin/`) only when no public call exists. Record why.
2. The tool's schema goes in `toolSpecs()`. Its row goes in the table in
   `docs/MCP.md`.
3. Tests go in `tests/mcp/features.py` (one section per phase), run headless by
   `SUITE=features tests/mcp/run_headless.sh WORKDIR`. The e2e suite
   (`tests/mcp/run_headless.sh WORKDIR`) must stay green: 86/86.
4. Mutation proof: add the phase's mutants to `tests/mcp/mutate.py` and run
   `tests/mcp/mutate.py SCRATCH PHASE`. It builds each mutant into a scratch
   prefix, never the real install, runs the suite, restores the source
   exactly, and reinstalls the real build. Every mutant must be CAUGHT.
   Do not build or edit `src/` while it runs: it shares the build tree.
   It runs only the phase under test (`PHASES=` on run_headless.sh). A suite
   that dies without a summary (Kdenlive hung or crashed) counts as caught.
5. Commit per phase. Push only when a push has been decided.

Build: `nice -n 19 ninja -C build -j4 && ninja -C build install`.

## Phases

Status: `todo` · `doing` · `done <commit>`.

| # | Phase | Status |
|---|---|---|
| 1 | Keyframes, and reading/editing an effect after it is added | done (see Log) |
| 2 | Changing what is already placed: compositions (params, keyframes, move, resize, delete), subtitles (edit, delete), guides (list, move, rename, delete), effect reorder (enable/disable landed in phase 1) | done (see Log) |
| 3 | Clip speed and reverse (3a); time remap = keyframed speed (3b) | done (see Log) |
| 4 | Tracks: delete, mute, hide, lock, rename; report mute | done (see Log) |
| 5 | Groups (group/ungroup) and clip markers | done (see Log) |
| 6 | Titles: alignment, layout, multiple lines and styles | done (see Log) |
| 7 | Bin: folders, delete, rename, clip properties, proxies | done (see Log) |
| 8 | Project settings after creation; render options (range, custom params) | done (see Log) |
| 9 | `otio_import` (OpenTimelineIO interchange, the external render path) | done (see Log) |
| 10 | Audio mixer (track volume/pan), multicam, speech-to-text, object tracking and masks: each assessed, built if feasible headless | done except speech-to-text and AI object masks (both need a model download, which needs a decision) |
| 11 | Kdenlive's own startup prompts (crash splash, autosave recovery) answerable unattended | done (see Log) |
| 12 | F5: unattended state scoped so a person's own File > Open is never auto-cancelled | done (see Log) |

## Phase 1 — keyframes and effect editing

Design (decided 2026-10-07):
- An effect is named by `clip_id` + `row` (the row in `clip_effects`).
- **Values are the MLT values** (what `effect_add`'s `params` already take),
  not the UI's display numbers. Kdenlive's XML gives `min`/`max` in display
  units (value × `factor`). `effect_params` converts them to MLT units, so
  everything the tool reports is in one unit.
- **Keyframe frames are relative to the clip's first frame on the timeline**
  (0 = the clip's first frame). Kdenlive stores them in the source clip's
  time (offset by the clip's in point) unless the parameter is marked
  `relative`. The tool converts.
- Tools:
  - `effect_params {clip_id, row}`: every parameter with name, label, type,
    value, animated, min/max/default, list choices, and for an animated
    parameter its keyframes `[{frame, value, type}]`.
  - `effect_set {clip_id, row, params}`: change fixed values after the add,
    as one undo step (`AssetUpdateCommand`, which also refreshes the keyframe
    model).
  - `effect_keyframes {clip_id, row, param, keyframes:[{frame|seconds, value,
    type}]}`: replace an animated parameter's keyframes, one undo step. The
    type is one of the MLT interpolations (linear, discrete, smooth, and the
    MLT 7 easings).
  - `effect_enable {clip_id, row, enabled}`.

Progress:
- [x] effect_params
- [x] effect_set
- [x] effect_keyframes
- [x] effect_enable
- [x] features.py section 1 + runner: 48/48; e2e 86/86
- [x] mutation proof: 7/7 caught
- [x] docs/MCP.md rows + "Effect parameters and keyframes"
- [x] effect_params schema text: value at frame 0, `animated`
- [x] commit

Found on the way:
- Kdenlive stores an un-animated parameter as `0=1`, a single keyframe. The
  tools report that as one keyframe at frame 0 and `animated: false`.
- Trimming a colour clip from the left leaves its in point at 0. So the
  in-point keyframe test uses real media (clip1.mp4).

## Phase 2 — changing what is already placed

Progress:
- [x] composition_params / _set / _keyframes / _move / _resize / _delete
- [x] effect_move
- [x] guide_list / guide_edit / guide_delete
- [x] subtitle_edit / subtitle_delete (named by layer + start)
- [x] features.py section 2: 92/92 with phase 1; e2e 86/86
- [x] mutation proof: 8/8 caught
- [x] docs/MCP.md rows
- [x] commit

### Phase 2 notes (written before it started)

- Compositions: `TimelineModel::getCompositionParameterModel(id)` is public,
  and its model is the same AssetParameterModel, so `describeParam`,
  `setParamsUndoable` and `buildAnimation` work unchanged. Planned tools:
  `composition_params`, `composition_set`, `composition_keyframes`,
  `composition_move` (`requestCompositionMove`), `composition_resize`
  (`requestItemResize`). Delete already works through `clip_delete`; say so
  in the docs or add a `composition_delete` alias.
- Subtitles: `SubtitleModel` has `editSubtitle(id, text)`, `moveSubtitle`,
  `requestResize`, `removeSubtitle`. Check which of them push undo; the
  Q_INVOKABLE `editSubtitle(id, new, old)` / `deleteSubtitle(layer, start,
  end, text)` are the UI's undoable forms.
- Guides: `MarkerListModel` has `removeMarker(pos)`, `editMarker(oldPos, pos,
  comment, type)`, `moveMarker`. Check for undo.

## Phase 3b notes — time remap (keyframed speed)

Kdenlive's Time Remap panel (`src/dialogs/timeremap.cpp`) enables it with
`TimelineModel::requestClipTimeRemap(cid, true, undo, redo)` (public). That
puts the producer in a chain with a `timeremap` link. Then it writes the
link's `time_map` property directly, inside its own undo lambdas
(`TimeRemap::updateKeyframesWithUndo`). Map format
(`RemapView::getKeyframesData`): `"<clock time of in+frame>=<source
seconds>;..."`. The LAST key is written one frame later (an MLT hack, read
back with -1). The clip is resized first when the last key changes its length
(`requestItemResize` for the clip and its split partner). Test with the ramp
media (luma = 20 + 40 × source seconds), so the source time shown can be
read off the pixels.

## Phase 7 findings (Kdenlive bugs met on the way)

- **A clip's description was lost on every full producer reload.** Turning
  video off, or changing fps or autorotate, reloads the producer. Only
  properties on `ClipController::getPassPropertiesList` survive, and
  `kdenlive:description` was not on it. Fixed by adding it (a one-line
  engine change); the test proves a description survives a video-off reload.
  `video_index` is still re-derived by the reload; `set.test_image` /
  `set.test_audio` carry the state, so `bin_clip_info` reads those
  (`video_enabled` / `audio_enabled`).
- **Deleting a bin clip while its load task runs deadlocks Kdenlive.**
  `requestBinClipDeletion` holds ProjectItemModel's lock;
  `TaskManager::discardJobs` then waits for the task, and
  `ClipLoadTask::abort` needs the same lock (`getClipByBinID`). Caught by
  gdb: main thread in `TaskManager::discardJobs` (taskmanager.cpp:134) under
  `requestBinClipDeletion`; a pool thread in `ClipLoadTask::abort` ->
  `ProjectItemModel::getClipByBinID` waiting for the read lock.
  `bin_delete` now waits for the clips to be idle (`waitClipsIdle`). The
  GUI can still hit it by deleting a clip right after changing a property;
  an engine fix (`abort()` must not take the model lock) is still open.
- Turning a clip's video off does not change uses already on the timeline
  over MCP (seen, not chased): the bin clip reloads, but the timeline clip
  kept its picture in the test. Untested in the GUI.

## Phase 8 notes

- `project_settings_set` changes metadata, proxy settings and the profile at the
  same frame rate. A frame-rate change is refused: the dialog saves and
  reloads the project for it (`ProjectManager::saveWithUpdatedProfile`),
  which needs a file and a reload path not built yet. **Open.**
- (Frame-rate changes: see "Still open", item 3, now done.)
- Untested line: after a profile change it calls `slotResetProfiles` (reload
  all producers), as the dialog does. A mutant without it survived every
  check tried (frame size, a smaller clip filling the bigger frame, render
  size), so the effect is not observable here. Kept for parity, not proven.
- Render metadata goes in through the dialog's "Export metadata" path
  (`render_start` `export_metadata`, on by default). A title with spaces
  arrives intact in the file.

## Phase 9 notes

- Kdenlive's `OtioImport::importFile(path, newDocument=false)` deletes every
  track the open project already had (`importTimeline`, "Delete the default
  tracks"), with no undo. Only File > Import's new-project path is offered.
- Media missing from an .otio would be imported silently as missing clips
  (the mutant without the check proved it does not hang); refused instead.

## Phase 12 notes

- F5 was wider than the unattended state. Any command that pumps the
  event loop (project_open's load, bin_add, reload waits) let a person's
  input run mid-command. Proven with xdotool on the virtual display: a
  Ctrl+Z pressed during bin_clip_set undid that command's own edit. Fix: an
  application-wide input filter for the length of every command.
- Kdenlive holds shortcuts back while a project loads or a task runs, so
  Ctrl+O during project_open / bin_proxy showed nothing. The test uses
  Ctrl+Z during bin_clip_set, which does show it.
- Found by the full run: otio_import judged "new project started?" by the
  document pointer, and the new KdenliveDoc can reuse the old address. Now
  compared by the active timeline uuid. Still open: if Kdenlive really
  refused to close the old project, OtioImport would go on importing into
  it (and delete its tracks) after the tool has already returned an error.
  The preconditions (no running mask task, not modified) make that unlikely
  but do not make it impossible.

## Phase 10 notes

- Mixer: track_volume / track_pan write the mixer's own `volume` / `panner`
  filters (internal_added 237) on the track tractor or the master, as undo
  steps. Untested line: the path that creates them when missing. In a
  running GUI the mixer has already made them for every audio track, so it
  never ran. Kept for parity with MixerWidget::setupFilters.
- Multicam is a range operation in Kdenlive (lift the other video tracks);
  `multicam_select` does that. `range_remove` is the zone Lift/Extract.
- Speech-to-text: **blocked, needs a decision.** Kdenlive needs Whisper or Vosk
  and a model. Neither is installed (`import whisper` / `import vosk` fail),
  and installing either is a download.
- Object tracking: done. `effect_analyse` runs an effect's analysis job
  (FilterTask, as the Analyse button does). The Motion Tracker follows a
  moving square at exactly its 100 px/s.
- Effects on a track's or the master's effect stack: done. Every effect tool takes clip_id, track_id or master.

## Still open after the phases (in the order they will be taken)

1. **Engine fix for the delete-while-loading deadlock** (phase 7): root
   cause found and fixed. TaskManager files tasks by bare item id, and a
   timeline clip and a bin clip can share one. So deleting timeline clip N
   cancelled bin clip N's load, and its abort then blocked the main thread
   (BlockingQueuedConnection, and the model lock). TaskManager now touches
   only the owner's own kind of task (`discardJobs`, `hasPendingJob`).
   Deterministic test P7b: deleting timeline clip 5 while bin clip 5 reloads
   hangs the unfixed app every time. Still guarded by bin_delete's idle wait:
   deleting a bin clip during its own load (same owner), where abort still
   needs the lock the deletion holds.
2. **Parameters not yet writable** (phase 1): the rotoscoping spline is done
   (masks as pixel polygons, fixed or keyframed; P1b 7/7, mutants 3/3). The
   fake rect/point parameters are done too: Kdenlive's model already spreads
   them onto the real properties, so they only needed opening up (Vignette's
   centre keyframed left to right, proven on pixels; mutant caught).
3. **A frame-rate change** in project_settings_set (phase 8): done, through
   Kdenlive's own converter (saveWithUpdatedProfile), its questions refused
   first. Found on the way: a Kdenlive crash. The monitor's refresh timer
   fired with no current timeline, inside the next open (Monitor::
   updateTimelineProducer). Now guarded at the source; the mutant without
   the guard crashes every time.
4. **Turning a clip's video off does not reach its uses already on the
   timeline**: checked with the fixed screenshot, and it is Kdenlive's
   design, not a tool bug. Each placed use of an A/V clip gets its own track
   producer, built with video forced on (`set.test_image=0`,
   projectclip.cpp:1037). The bin clip's switch governs what later
   insertions get. Documented in MCP.md; to drop a placed clip's picture,
   delete its video part or hide the track.
5. **Speech-to-text: done** (Whisper was chosen, 2026-10-07). Installed:
   Kdenlive's venv at ~/.local/share/kdenlive/venv (CPU PyTorch 2.14,
   openai-whisper 20250625 from Kdenlive's requirements-whisper.txt; 2.1 GB
   with triton), the base model in ~/.cache/whisper (139 MB), and
   kdenliverc [speech] whisperModel=base. Tool: subtitles_from_speech. The
   test runner links the venv in as a folder of links (never one directory
   link: Kdenlive can delete its venv recursively). Still blocked, needs a
   decision: the AI object mask (SAM2 + PyTorch + checkpoint).

## Log

Newest first. One line per landed step: what, commit, test result.

- 2026-10-07 speech-to-text: Whisper installed (Whisper was chosen); subtitles_from_speech. features P13 5/5 (espeak speech -> "The fish tank is full. Open the mouth slowly." placed at the range offset; uninstalled model refused), e2e 86/86, offset mutant caught; the model-check mutant is deliberately not run (it would download GBs).

- 2026-10-07 fresh review of the work since "Never leave a Kdenlive prompt waiting on the MCP channel": 7 findings, all fixed. (1) Undoing an upward effect move did nothing: a Kdenlive bug in EffectStackModel::moveEffectWithUndo, fixed there. (2) bin_delete of a folder skipped the in-use and sequence checks for the clips inside it. (3) effect_analyse reported failure on an identical re-run and waited out the timeout on a failed job; now judged by the undo entry. (4) Title text containing %1 was rewritten by chained .arg(). (5) The input blocker let mouse moves through and swallowed releases; it now drops moves and lets releases end a gesture begun earlier. That one was PLAUSIBLE and is not drag-tested; P12 still passes. (6) A frame-rate change on a never-saved project hit a Kdenlive error box; it is refused now, and overwrite keeps the old copy until the conversion works. (7) render_start with in past the end. Tests added for 1, 2, 3, 4, 6 and 7; mutants caught for 1, 2 and 4. Full suites: features 315/315, e2e 86/86, recovery 55/55. mutate.py: 77 mutants, all anchors current.

- 2026-10-07 open items: frame-rate change via saveWithUpdatedProfile (+ Kdenlive monitor crash fixed at source); fake point/rect parameters; video-off on placed uses found to be Kdenlive's design (documented). Full suites before the fake-param change: features 306/306, e2e 86/86, recovery 55/55; after it, phases 1/1b/2 101/101.

- 2026-10-07 masks + screenshot fix: rotoscoping spline settable/keyframable as pixel polygons (P1b 7/7, mutants 3/3). frame_screenshot now takes the frame from the timeline sought on the GUI thread. It used the monitor producer's frame wherever its asynchronous seek had got to, and under load returned the previous position's frame. Not mutation-provable (timing): the full suite failed 2/2 before and passed 302/302 twice after; e2e 86/86.

- 2026-10-07 phase 10 (tracking): effect_analyse (FilterTask, as the Analyse button). features P10track 6/6 (tracked path +20 px per 5 frames = the square's 100 px/s), e2e 86/86, mutants 3/3. mutate.py now deletes caught runs (the scratch tmpfs filled up once).

- 2026-10-07 phase 10 (effects): every effect tool targets clip_id, track_id or master (effectStackFor). features P10fx 14/14 + P1/P2 still green (106/106 together), e2e 86/86, mutants 3/3.

- 2026-10-07 phase 10 (part): track_volume / track_pan (mixer filters, undoable), range_remove (zone extract/lift), multicam_select. features P10 20/20 (rendered: -12 dB exact, pan L only, master -6 dB), e2e 86/86, mutants 4/4 (+1 unobservable, dropped, see notes).

- 2026-10-07 phase 3b: clip_time_remap (keyframed speed via the timeremap link, as the Time Remap panel; + time_remap in timeline_list). features P3b 15/15 (pixels prove double speed, freeze, backwards, undo, off, save/reopen), mutants 4/4. Not proven: that the audio half's map follows (its length does; its content is a constant tone).

- 2026-10-07 phase 12: user input dropped while an MCP command runs (UserInputBlocker in execute). features P12 6/6 with xdotool, full features 232/233 (the P9 failure was the otio_import pointer bug, fixed; P8+P9 24/24), e2e 86/86, recovery 55/55, mutant caught.

- 2026-10-07 phase 11: `--unattended` launch flag (no crash question, no autosave-recovery question, no welcome screen; autosaves left for the project tools). recovery.py scenario U: 55/55, mutants 3/3 (mutate.py now runs recovery.py for phase 11).

- 2026-10-07 phase 9: otio_import (new project only), otio_export; round trip gives back the same cuts and the guide. features P9 8/8, e2e 86/86, mutants 3/3.

- 2026-10-07 phase 8: project_settings_get/_set, profile_list; render_start params/two_pass/embed_subtitles/audio_file_per_track/split_at_guides/export_metadata (+ RenderRequest::overridePresetParams). features P8 16/16 (full suite before the extra checks: 222/222), e2e 86/86, mutants 5/5 (one dropped as unobservable, see notes).

- 2026-10-07 phase 7: bin_folder_add/_rename/_move/_delete, bin_clip_info, bin_clip_set (Clip Properties panel changes incl. video/audio on-off), bin_proxy; bin_list gives folders. Two Kdenlive bugs found (description lost on reload: fixed in clipcontroller.cpp; delete-while-loading deadlock: avoided in bin_delete, engine fix open). features 208/208, e2e 86/86, mutants 7/7 (the idle-wait mutant hangs Kdenlive, as the gdb trace showed).

- 2026-10-07 phase 6: bin_add_title with items (text: font/size/color/weight/italic/underline/align/spacing/outline/shadow, placed by x/y or h/v anchors; rect; image) + background; title_get; title_update (undoable, via Bin::slotEditClipCommand). Text measured with its font so centring is exact. Fixed: titles wrote font-weight 50 (a Qt 5 value; Qt 6 reads it as near-thinnest), now 400/700. features 176/176, e2e 86/86, mutants 6/6.

- 2026-10-07 phase 5: clip_group/clip_ungroup (+ grouped_with in timeline_list), clip_marker_add/_list/_edit/_delete; guides and clip markers share one set of MarkerListModel helpers; guide_add takes a category. features 148/148, e2e 86/86, mutants 5/5.

- 2026-10-07 phase 4: track_set (name/locked/muted/hidden, one undo step), track_delete; timeline_list reports muted/hidden. No engine change needed: MLT's track "hide" property, as the track header writes it. features 125/125 (mute proven on a rendered file, -24 → -91 dB), e2e 86/86, mutants 5/5.

- 2026-10-07 phase 3a: clip_speed (+ speed in timeline_list). features 107/107 (P1-P3), e2e 86/86, mutants 4/4.

- 2026-10-07 phase 2: composition_params/_set/_keyframes/_move/_resize/_delete, effect_move, guide_list/_edit/_delete, subtitle_edit/_delete. features 92/92 (P1+P2), e2e 86/86, mutants 8/8 caught.

- 2026-10-07 phase 1: effect_params / effect_set / effect_keyframes / effect_enable. features 48/48, e2e 86/86, mutants 7/7 caught.
