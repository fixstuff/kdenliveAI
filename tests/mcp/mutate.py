#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
# SPDX-FileCopyrightText: 2026 James Belcher (fixstuff)
"""
Mutation proof for the feature tests: each mutant breaks the code on purpose,
and the suite must FAIL on it. A mutant that survives means a test that does
not test what it claims.

    tests/mcp/mutate.py SCRATCH_DIR PHASE [MUTANT ...]

Each mutant is built and installed to SCRATCH_DIR/prefix (never the real
install), the suite runs headless against it, and the source file is
restored exactly afterwards, whatever happens. The real build is rebuilt at
the end. Results are appended to SCRATCH_DIR/log.txt.
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
AI = "src/ai/aicommands.cpp"

# phase -> [(name, file, exact old text, replacement)]
MUTANTS = {
    "1": [
        ("keyframes-ignore-in-point", AI,
         "    return model->data(idx, AssetParameterModel::ParentInRole).toInt();\n}",
         "    return 0;\n}"),
        ("keyframe-types-dropped", AI,
         "        animation->key_set_type(i, keys.at(i).type);", "        (void)i;"),
        ("effect-set-not-undoable", AI,
         "    pCore->pushUndo(new AssetUpdateCommand(model, values));",
         "    for (const auto &v : values) {\n        model->setParameter(v.first, v.second.toString());\n    }"),
        ("range-in-display-units", AI,
         "    if (factor > 0) {\n        min /= factor;\n        max /= factor;\n    }", ""),
        ("readback-absolute-frames", AI,
         "        key[QStringLiteral(\"frame\")] = frame - base;", "        key[QStringLiteral(\"frame\")] = frame;"),
        ("enable-ignored", AI,
         "        effect->markEnabled(enabled, undo, redo);", ""),
        ("no-range-check", AI,
         "        if (paramRange(model, idx, min, max) && (number < min - 1e-9 || number > max + 1e-9)) {",
         "        if (false) {"),
    ],
    "2": [
        ("effect-move-off-by-one", AI,
         "        const int dest = toRow > row ? toRow + 1 : toRow;", "        const int dest = toRow;"),
        ("subtitle-edit-overlap-unchecked", AI,
         "        if (newStart < otherEnd && otherStart < newEnd) {", "        if (false) {"),
        ("subtitle-edit-length-ignored", AI,
         "    if (newEnd - newStart != end - start) {", "    if (false) {"),
        ("subtitle-delete-not-atomic", AI,
         "            error += QStringLiteral(\"; nothing was deleted\");\n            return false;", "            continue;"),
        ("subtitle-delete-undo-loses-text", AI,
         "subtitles->addSubtitle(d.id, {d.layer, GenTime(d.start, fps)}, d.event);",
         "subtitles->addSubtitle(d.id, {d.layer, GenTime(d.start, fps)}, SubtitleEvent(true, d.event.endTime(), QString(), QString(), 0, 0, 0, QString(), QString()));"),
        ("composition-delete-accepts-clips", AI,
         "        if (!timeline->isComposition(value.toInt(-1))) {", "        if (false) {"),
        ("guide-edit-occupied-unchecked", AI,
         "        if (newPosition != position && model->hasMarker(GenTime(newPosition, fps))) {", "        if (false) {"),
        ("composition-keyframes-on-nothing", AI,
         "    if (!applyKeyframes(model, command, result, error)) {\n        return false;\n    }\n    result[QStringLiteral(\"composition_id\")] = compoId;",
         "    result[QStringLiteral(\"composition_id\")] = compoId;"),
    ],
    "3": [
        ("speed-room-unchecked", AI, "            if (newDuration - playtime > free) {", "            if (false) {"),
        ("speed-endless-unchecked", AI,
         "    if (type == ClipType::Color || type == ClipType::Image || type == ClipType::Text || type == ClipType::TextTemplate || type == ClipType::QText) {",
         "    if (false) {"),
        ("speed-as-ratio", AI, "    if (!timeline->requestClipTimeWarp(clipId, speed, pitch, true)) {",
         "    if (!timeline->requestClipTimeWarp(clipId, speed / 100.0, pitch, true)) {"),
        ("speed-not-listed", AI, "                clipEntry[QStringLiteral(\"speed\")] = 100.0 * timeline->getClipSpeed(itemId);\n", ""),
    ],
    "4": [
        ("mute-reads-video-bit", AI,
         "    return (timeline->getTrackProperty(trackId, QStringLiteral(\"hide\")).toInt() & 2) != 0;",
         "    return (timeline->getTrackProperty(trackId, QStringLiteral(\"hide\")).toInt() & 1) != 0;"),
        ("mute-writes-nothing", AI,
         "        const QString state = off ? QStringLiteral(\"3\") : (isAudio ? QStringLiteral(\"1\") : QStringLiteral(\"2\"));",
         "        const QString state = isAudio ? QStringLiteral(\"1\") : QStringLiteral(\"2\");"),
        ("track-name-not-undoable", AI,
         "            Fun rev = [timeline, trackId, old]() {\n                timeline->setTrackProperty(trackId, QStringLiteral(\"kdenlive:track_name\"), old);",
         "            Fun rev = [timeline, trackId, old]() {\n                (void)old;"),
        ("track-delete-locked-allowed", AI,
         "    if (timeline->trackIsLocked(trackId)) {\n        error = QStringLiteral(\"track %1 is locked; unlock it first",
         "    if (false) {\n        error = QStringLiteral(\"track %1 is locked; unlock it first"),
        ("muted-accepted-on-video", AI,
         "    if (command.contains(QStringLiteral(\"muted\")) && !isAudio) {", "    if (false) {"),
    ],
    "5": [
        ("group-not-reported", AI, "                    clipEntry[QStringLiteral(\"grouped_with\")] = groupedWith;\n", ""),
        ("ungroup-lone-unchecked", AI, "    if (!timeline->isInGroup(id)) {", "    if (false) {"),
        ("marker-past-end-unchecked", AI, "    if (length > 0 && position >= length) {", "    if (false) {"),
        ("marker-category-dropped", AI, "    if (!model->addMarker(GenTime(position, fps), comment, category)) {",
         "    if (!model->addMarker(GenTime(position, fps), comment)) {"),
        ("group-of-one", AI, "    if (ids.size() < 2) {", "    if (ids.size() < 1) {"),
    ],
    "6": [
        ("title-align-ignored", AI, "               .arg(alignment)\n", "               .arg(0)\n"),
        ("title-box-width-zero", AI, "               .arg(boxWidth, 0, 'f', 2)\n", "               .arg(0.0, 0, 'f', 2)\n"),
        ("title-centre-unmeasured", AI, "            x = (frame.width() - boxWidth) / 2;", "            x = frame.width() / 2;"),
        ("title-update-not-undoable", AI, "    pCore->bin()->slotEditClipCommand(clip->clipId(), oldProps, newProps);",
         "    pCore->bin()->slotEditClipCommand(clip->clipId(), newProps, newProps);"),
        ("title-background-ignored", AI, "QString::number(duration), body, background);", "QString::number(duration), body, QStringLiteral(\"0,0,0,0\"));"),
        ("title-rect-fill-ignored", AI, "               .arg(fill);", "               .arg(QStringLiteral(\"0,0,0,0\"));"),
    ],
    "7": [
        ("folder-cycle-unchecked", AI, "                if (p == item) {", "                if (false) {"),
        ("bin-move-backwards", AI, "                clipMoves.insert(id, {folderId, oldParent});", "                clipMoves.insert(id, {oldParent, folderId});"),
        ("video-off-index-only", AI,
         "            newProps.insert(QStringLiteral(\"set.test_image\"), on ? QStringLiteral(\"0\") : QStringLiteral(\"1\"));\n", ""),
        ("description-not-passed", "src/mltcontroller/clipcontroller.cpp",
         "kdenlive:rating,\"\n", "kdenlive:rating\"\n"),
        ("proxy-ready-on-file", AI, "                if (!clip->hasProxy() || !clip->statusReady()) {",
         "                if (!QFileInfo::exists(clip->getProducerProperty(QStringLiteral(\"kdenlive:proxy\")))) {"),
        ("delete-without-idle-wait", AI, "    if (!waitClipsIdle(affected, 15000)) {", "    if (affected.isEmpty() && affected.size() > 0) {"),
    ],
    "8": [
        ("metadata-not-exported", AI, "        request.overridePresetParams(pCore->currentDoc()->metadata());\n", ""),
        ("render-overrides-ignored", AI, "    request.overridePresetParams(overrides);\n", ""),
        ("fps-change-allowed", AI, "        if (!qFuzzyCompare(oldFps, newFps)) {", "        if (false) {"),
        ("split-at-guides-ignored", AI,
         "        request.setGuideParams(pCore->projectManager()->getGuideModel(), true, command.value(QStringLiteral(\"guide_category\")).toInt(-1));\n", ""),
        ("proxy-setting-misnamed", AI, "{QStringLiteral(\"enabled\"), QStringLiteral(\"enableproxy\")},",
         "{QStringLiteral(\"enabled\"), QStringLiteral(\"enable_proxy\")},"),
    ],
    "9": [
        ("otio-missing-media-unchecked", AI, "    if (!missing.isEmpty()) {", "    if (false) {"),
        ("otio-parse-unchecked", AI, "    if (!timeline || OTIO_NS::is_error(otioError)) {", "    if (false) {"),
        ("otio-no-wait", AI, "    while (pCore->currentDoc() && pCore->currentDoc()->loading && timer.elapsed() < timeoutMs) {",
         "    while (false && timer.elapsed() < timeoutMs) {"),
    ],
    "11": [
        ("unattended-flag-ignored", "src/main.cpp", "    Core::setUnattendedLaunch(parser.isSet(unattendedOption));",
         "    Core::setUnattendedLaunch(false);"),
        ("crash-prompt-not-skipped", "src/core.cpp", "        if (lockFile.exists() && s_unattendedLaunch) {", "        if (false) {"),
        ("autosave-prompt-not-skipped", "src/project/projectmanager.cpp", "        (!m_unattended && Core::unattendedLaunch())) {",
         "        false) {"),
    ],
}

MUTANTS["3b"] = [
    ("remap-last-key-not-offset", AI, "        const int offset = (it.key() == map.lastKey()) ? 1 : 0;", "        const int offset = 0;"),
    ("remap-no-resize", AI, "    if (length != timeline->getClipPlaytime(clipId)) {", "    if (false) {"),
    ("remap-not-undoable", AI, "    UPDATE_UNDO_REDO_NOLOCK(apply, revert, undo, redo);\n", ""),
    ("remap-not-listed", AI, "                    clipEntry[QStringLiteral(\"time_remap\")] = true;\n", ""),
]

MUTANTS["10"] = [
    ("mixer-value-not-written", AI, "        fl->set(prop.toUtf8().constData(), value);\n", ""),
    ("pan-mirrored", AI, "(pan + 1.0) / 2.0", "(1.0 - pan) / 2.0"),
    ("multicam-lifts-the-kept-camera", AI, "        if (id != keep && !timeline->isAudioTrack(id) && !timeline->trackIsLocked(id)) {",
     "        if (!timeline->isAudioTrack(id) && !timeline->trackIsLocked(id)) {"),
    ("extract-acts-as-lift", AI, "QPoint(in, out), !ripple, -1, {}, undo, redo)", "QPoint(in, out), true, -1, {}, undo, redo)"),
]

MUTANTS["10fx"] = [
    ("track-stack-not-used", AI, "        stack = timeline->getTrackEffectStackModel(trackId);", "        stack = nullptr;"),
    ("master-stack-not-used", AI, "        stack = timeline->getMasterEffectStackModel();", "        stack = nullptr;"),
    ("track-kind-unchecked", AI, "        if (audioEffect != audioTrack) {", "        if (false) {"),
]

MUTANTS["10track"] = [
    ("analyse-ignores-rect", AI, "        fParams.insert({QStringLiteral(\"rect\"), initialRect});\n", ""),
    ("analyse-short-range", AI, "        out = in + pCore->getItemDuration(owner);", "        out = in + 10;"),
]

MUTANTS["7b"] = [
    ("discard-any-owner-kind", "src/jobs/taskmanager.cpp",
     "        if (t->ownerId().type != owner.type) {\n            ix--;\n            continue;\n        }\n", ""),
]

MUTANTS["1b"] = [
    ("roto-not-normalised", AI, "        const QJsonArray p{xy.at(0).toDouble() / frame.width(), xy.at(1).toDouble() / frame.height()};",
     "        const QJsonArray p{xy.at(0).toDouble(), xy.at(1).toDouble()};"),
    ("roto-not-settable", AI, "    case ParamType::Roto_spline:\n    case ParamType::FakePoint:", "    case ParamType::FakePoint:"),
    ("roto-only-first-keyframe", AI, "        return buildRoto(model, idx, masks, anim, error);", "        return buildRoto(model, idx, masks.mid(0, 1), anim, error);"),
]

MUTANTS["8"] += [
    ("fps-unsaved-unchecked", AI, "            if (doc->isModified()) {", "            if (false) {"),
    ("fps-overwrite-unchecked", AI, "            if (QFile::exists(converted)) {", "            if (false) {"),
    ("monitor-refresh-unguarded", "src/monitor/monitor.cpp", "    if (!timeline || !pCore->currentDoc() || !timeline->model()) {\n        return;\n    }\n", ""),
]

MUTANTS["1b"].append(("fake-point-not-keyframable", AI, "        type == ParamType::Roto_spline || type == ParamType::AnimatedFakePoint || type == ParamType::AnimatedFakeRect;",
                      "        type == ParamType::Roto_spline;"))

MUTANTS["2"].append(("effect-move-undo-kdenlive-bug", "src/effects/effectstack/model/effectstackmodel.cpp",
                     "moveItem_lambda(itemId, oldRow > item->row() ? oldRow + 1 : oldRow);", "moveItem_lambda(itemId, oldRow);"))
MUTANTS["7"].append(("folder-subtree-in-use-unchecked", AI,
                     "        if (clip->isIncludedInTimeline() && !fromTimeline) {", "        if (false) {"))
MUTANTS["6"].append(("title-xml-chained-args", AI,
                     ".arg(QString::number(frame.width()), QString::number(frame.height()), QString::number(duration), body, background);",
                     ".arg(frame.width()).arg(frame.height()).arg(duration).arg(body).arg(background);"))

MUTANTS["12"] = [
    ("no-input-blocker", AI, "    const UserInputBlocker blockInput;\n", ""),
]

MUTANTS["13"] = [
    ("speech-offset-ignored", AI, "    subtitles->importSubtitle(srtPath, in, true);", "    subtitles->importSubtitle(srtPath, 0, true);"),
    # Not here on purpose: removing the installed-model check would let
    # Whisper download a multi-GB model during the test.
]

# Phases tested by tests/mcp/recovery.py (several instances, crashes) rather
# than the features suite.
RECOVERY_PHASES = {"11"}


def main():
    if len(sys.argv) < 3 or sys.argv[2] not in MUTANTS:
        print(__doc__)
        return 2
    scratch = Path(sys.argv[1]).resolve()
    phase = sys.argv[2]
    only = sys.argv[3:]
    scratch.mkdir(parents=True, exist_ok=True)
    prefix = scratch / "prefix"
    logf = scratch / "log.txt"

    def log(msg):
        with open(logf, "a") as f:
            f.write(msg + "\n")
        print(msg, flush=True)

    survived = 0
    for name, rel, old, new in MUTANTS[phase]:
        if only and name not in only:
            continue
        path = REPO / rel
        orig = path.read_text()
        if orig.count(old) != 1:
            log(f"{name}: STALE (the text to mutate is not in {rel} exactly once)")
            survived += 1
            continue
        try:
            path.write_text(orig.replace(old, new))
            b = subprocess.run(["nice", "-n", "19", "ninja", "-C", "build", "-j4", "kdenlive"], cwd=REPO, capture_output=True, text=True)
            if b.returncode:
                log(f"{name}: BUILD FAILED\n{b.stdout[-1500:]}")
                survived += 1
                continue
            subprocess.run(["cmake", "--install", "build", "--prefix", str(prefix)], cwd=REPO, capture_output=True, check=True)
            env = dict(os.environ, SUITE="features", PHASES=phase)
            runner = "tests/mcp/run_recovery.sh" if phase in RECOVERY_PHASES else "tests/mcp/run_headless.sh"
            t = subprocess.run(["timeout", "1500", str(REPO / runner), str(scratch / f"w-{name}"), str(prefix)],
                               cwd=REPO, capture_output=True, text=True, env=env)
            fails = [line for line in t.stdout.splitlines() if line.startswith("FAIL")]
            finished = any(line.endswith(" passed") for line in t.stdout.splitlines())
            if t.returncode == 2 and not finished and not fails:
                verdict = "SETUP-ERROR"  # run_headless refused to start (port busy, no install)
            elif t.returncode != 0 and (fails or not finished):
                # No summary means the instance hung or crashed mid-suite:
                # the mutant broke Kdenlive itself, which counts as caught.
                verdict = "CAUGHT" if fails else "CAUGHT (suite aborted: hang or crash)"
            else:
                verdict = "SURVIVED"
            if not verdict.startswith("CAUGHT"):
                survived += 1
            log(f"{name}: {verdict} rc={t.returncode} fails={len(fails)}")
            for line in fails[:5]:
                log("   " + line[:200])
            if verdict.startswith("CAUGHT"):
                # Each run leaves hundreds of MB; a survivor's run is kept to study.
                shutil.rmtree(scratch / f"w-{name}", ignore_errors=True)
        finally:
            path.write_text(orig)
    b = subprocess.run(["nice", "-n", "19", "ninja", "-C", "build", "-j4", "install"], cwd=REPO, capture_output=True, text=True)
    shutil.rmtree(prefix, ignore_errors=True)
    log(f"source restored; real build reinstalled rc={b.returncode}; survivors={survived}")
    return 1 if survived else 0


if __name__ == "__main__":
    sys.exit(main())
