/*
    SPDX-FileCopyrightText: 2026 James Belcher (fixstuff)

SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QString>

#include <memory>

class AssetParameterModel;
class EffectItemModel;
class EffectStackModel;
class KdenliveDoc;
class MarkerListModel;
class ProjectClip;
class ProjectItemModel;
class TimelineItemModel;

/**
    @class AiCommands
    Applies the JSON commands that arrive on the MCP server (McpServer,
    http://127.0.0.1:8395/mcp — every action is a tool there, described by
    toolSpecs()) to the project this instance has open.

    The command set is built around one workflow: another tool renders each
    scene with its zooms and pans already baked in, so Kdenlive's job is
    assembly and finishing — join scenes, trim, add music and narration under
    them with levels and fades, add title cards and captions, add
    transitions, render, and let the caller look at frames to check its own
    work. The project stays a normal .kdenlive file a person can open and
    finish by hand.

    Every mutation goes through Kdenlive's own model calls
    (TimelineModel::request*, TimelineFunctions, ProjectItemModel,
    ClipCreator) and lands on the project's undo stack
    (pCore->pushUndo / DocUndoStack), so an AI pass is undoable like any
    other edit. A command that fails leaves the project unchanged.
*/
class AiCommands
{
public:
    static bool execute(const QJsonObject &command, QJsonObject &result, QString &error);

    /// Every action as an MCP tool: name, description and a JSON Schema for
    /// its fields. The one table the server reads for tools/list.
    static QJsonArray toolSpecs();

private:
    // Target resolution — the single active project/timeline this instance
    // edits. Kdenlive can have several sequences open; the AI channel always
    // acts on the one the project manager considers active.
    static KdenliveDoc *currentDoc(QString &error);
    static std::shared_ptr<TimelineItemModel> currentTimeline(QString &error);
    static std::shared_ptr<ProjectItemModel> currentBin(QString &error);

    // Frames <-> seconds, using the current profile's fps. A command may
    // give "<field>_seconds" instead of "<field>" (an integer frame count);
    // this is the one place that trade-off is made, so every tool honours it
    // the same way. Required: false when neither field is present.
    static bool resolveFrames(const QJsonObject &command, const QString &frameField, const QString &secondsField, int &value, QString &error);

    // The effect a command names by clip_id + row (the row in clip_effects).
    static std::shared_ptr<EffectItemModel> effectAt(const QJsonObject &command, int &clipId, QString &error);
    // The effect stack a command names: clip_id, track_id or master: true.
    static std::shared_ptr<EffectStackModel> effectStackFor(const QJsonObject &command, int &clipId, QString &label, QString &error);
    // The composition a command names by composition_id, as its parameter model.
    static std::shared_ptr<AssetParameterModel> compositionAt(const QJsonObject &command, int &compoId, QString &error);
    // Replace one parameter's keyframes from command's param + keyframes; shared by effects and compositions.
    static bool applyKeyframes(const std::shared_ptr<AssetParameterModel> &model, const QJsonObject &command, QJsonObject &result, QString &error);
    // Guides and clip markers share MarkerListModel; these serve both. noun names the thing in
    // messages; length (> 0) bounds the frame for a clip marker.
    static std::shared_ptr<MarkerListModel> guideModel(QString &error);
    static std::shared_ptr<MarkerListModel> clipMarkerModel(const QJsonObject &command, int &length, QString &error);
    static bool markerAdd(const std::shared_ptr<MarkerListModel> &model, const QJsonObject &command, const QString &noun, int length, QJsonObject &result,
                          QString &error);
    static void markerList(const std::shared_ptr<MarkerListModel> &model, const QString &key, QJsonObject &result);
    static bool markerEdit(const std::shared_ptr<MarkerListModel> &model, const QJsonObject &command, const QString &noun, const QString &lister, int length,
                           QJsonObject &result, QString &error);
    static bool markerDelete(const std::shared_ptr<MarkerListModel> &model, const QJsonObject &command, const QString &noun, QJsonObject &result,
                             QString &error);

    // Per-tool handlers. Each returns true/fills result on success, or
    // returns false/fills error on failure, exactly like execute() itself —
    // execute() is just the dispatch table.
    static bool cmdStatus(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdProjectNew(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdProjectOpen(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdProjectSave(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdProjectInfo(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdProjectSettingsGet(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdProjectSettingsSet(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdProfileList(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdOtioImport(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdOtioExport(const QJsonObject &command, QJsonObject &result, QString &error);

    static bool cmdBinAdd(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdBinList(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdBinFolderAdd(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdBinRename(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdBinMove(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdBinDelete(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdBinClipInfo(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdBinClipSet(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdBinProxy(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdBinAddColor(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdBinAddTitle(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdTitleGet(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdTitleUpdate(const QJsonObject &command, QJsonObject &result, QString &error);
    // The title clip a command names by bin_id.
    static std::shared_ptr<ProjectClip> titleClip(const QJsonObject &command, QString &error);

    static bool cmdTimelineList(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdTrackAdd(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdTrackSet(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdTrackDelete(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdTrackVolume(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdTrackPan(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdRangeRemove(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdMulticamSelect(const QJsonObject &command, QJsonObject &result, QString &error);
    // in/out (or _seconds) of a range, out after in.
    static bool rangeFromCommand(const QJsonObject &command, int &in, int &out, QString &error);

    static bool cmdClipInsert(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdClipMove(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdClipCut(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdClipResize(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdClipDelete(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdClipSpeed(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdClipTimeRemap(const QJsonObject &command, QJsonObject &result, QString &error);

    static bool cmdEffectList(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdEffectAdd(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdClipEffects(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdEffectRemove(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdEffectParams(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdEffectSet(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdEffectKeyframes(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdEffectEnable(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdEffectMove(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdEffectAnalyse(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdAudioFade(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdClipVolume(const QJsonObject &command, QJsonObject &result, QString &error);

    static bool cmdCompositionAdd(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdCompositionList(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdCompositionParams(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdCompositionSet(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdCompositionKeyframes(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdCompositionMove(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdCompositionResize(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdCompositionDelete(const QJsonObject &command, QJsonObject &result, QString &error);

    static bool cmdGuideAdd(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdGuideList(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdGuideEdit(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdGuideDelete(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdClipMarkerAdd(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdClipMarkerList(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdClipMarkerEdit(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdClipMarkerDelete(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdClipGroup(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdClipUngroup(const QJsonObject &command, QJsonObject &result, QString &error);

    static bool cmdSubtitleAdd(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdSubtitleList(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdSubtitleEdit(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdSubtitleDelete(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdSubtitlesFromSpeech(const QJsonObject &command, QJsonObject &result, QString &error);

    static bool cmdMonitorSeek(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdFrameScreenshot(const QJsonObject &command, QJsonObject &result, QString &error);

    static bool cmdRenderPresets(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdRenderStart(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdRenderStatus(const QJsonObject &command, QJsonObject &result, QString &error);

    static bool cmdUndo(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdRedo(const QJsonObject &command, QJsonObject &result, QString &error);
    static bool cmdUndoHistory(const QJsonObject &command, QJsonObject &result, QString &error);
};
