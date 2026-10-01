/*
    SPDX-FileCopyrightText: 2026 kdenliveAI contributors

SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#include "aicommands.h"

#include "bin/bin.h"
#include "bin/clipcreator.hpp"
#include "bin/model/markerlistmodel.hpp"
#include "bin/model/subtitlemodel.hpp"
#include "bin/projectclip.h"
#include "bin/projectfolder.h"
#include "bin/projectitemmodel.h"
#include "core.h"
#include "definitions.h"
#include "doc/docundostack.hpp"
#include "doc/kdenlivedoc.h"
#include "effects/effectsrepository.hpp"
#include "effects/effectstack/model/abstracteffectitem.hpp"
#include "effects/effectstack/model/effectitemmodel.hpp"
#include "effects/effectstack/model/effectstackmodel.hpp"
#include "assets/model/assetcommand.hpp"
#include "assets/model/assetparametermodel.hpp"
#include "kdenlivesettings.h"
#include "monitor/monitor.h"
#include "monitor/monitorproxy.h"
#include "profiles/profilemodel.hpp"
#include "profiles/profilerepository.hpp"
#include "project/projectmanager.h"
#include "render/renderrequest.h"
#include "renderpresets/renderpresetrepository.hpp"
#include "timeline2/model/timelinefunctions.hpp"
#include "timeline2/model/timelineitemmodel.hpp"
#include "timeline2/model/timelinemodel.hpp"
#include "timeline2/model/trackmodel.hpp"
#include "transitions/transitionsrepository.hpp"
#include "utils/gentime.h"
#include <config-kdenlive.h>

#include <mlt++/Mlt.h>

#include <QBuffer>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QFontDatabase>
#include <QFontInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QSet>
#include <QTemporaryFile>
#include <QUuid>

namespace {

// -------------------------------------------------------------------------
// A render job started by render_start: the process itself, and the output
// captured so render_status can report progress and errors after the fact
// (QProcess loses buffered output once it has been read once).
// -------------------------------------------------------------------------
struct RenderJobEntry
{
    QProcess *process = nullptr;
    QString outputPath;
    QByteArray stdoutBuf;
    QByteArray stderrBuf;
    bool finished = false;
    int exitCode = -1;
};

QHash<QString, RenderJobEntry> &renderJobRegistry()
{
    static QHash<QString, RenderJobEntry> registry;
    return registry;
}

QString clipTypeName(ClipType::ProducerType type)
{
    switch (type) {
    case ClipType::Unknown:
        return QStringLiteral("unknown");
    case ClipType::Audio:
        return QStringLiteral("audio");
    case ClipType::Video:
        return QStringLiteral("video");
    case ClipType::AV:
        return QStringLiteral("av");
    case ClipType::Color:
        return QStringLiteral("color");
    case ClipType::Image:
        return QStringLiteral("image");
    case ClipType::Text:
        return QStringLiteral("title");
    case ClipType::SlideShow:
        return QStringLiteral("slideshow");
    case ClipType::Virtual:
        return QStringLiteral("virtual");
    case ClipType::Playlist:
        return QStringLiteral("playlist");
    case ClipType::WebVfx:
        return QStringLiteral("webvfx");
    case ClipType::TextTemplate:
        return QStringLiteral("title_template");
    case ClipType::QText:
        return QStringLiteral("qtext");
    case ClipType::Composition:
        return QStringLiteral("composition");
    case ClipType::Track:
        return QStringLiteral("track");
    case ClipType::Qml:
        return QStringLiteral("qml");
    case ClipType::Animation:
        return QStringLiteral("animation");
    case ClipType::Timeline:
        return QStringLiteral("sequence");
    }
    return QStringLiteral("unknown");
}

// A color given as "#RRGGBB" or "#RRGGBBAA" is turned into Kdenlive's own
// "0xRRGGBBAA" MLT color form; anything already starting "0x" passes through
// unchanged so a caller can also give the exact MLT form.
QString normalizeColor(const QString &color)
{
    QString c = color.trimmed();
    if (c.startsWith(QLatin1String("0x"), Qt::CaseInsensitive)) {
        return c;
    }
    if (c.startsWith(QLatin1Char('#'))) {
        c = c.mid(1);
    }
    if (c.length() == 6) {
        c += QStringLiteral("ff");
    }
    if (c.length() != 8) {
        return QStringLiteral("0x000000ff");
    }
    return QStringLiteral("0x") + c;
}

QString newJobId()
{
    return QUuid::createUuid().toString(QUuid::WithoutBraces);
}

// AssetParameterModel::setParameter() alone only mutates the effect (the
// same call the parameter widgets use internally) — it pushes nothing onto
// the undo stack. The UI itself always wraps that call in an AssetCommand
// (see collapsibleeffectview.cpp and the other widgets under
// assets/view/widgets/); this is that same wrapper, so a param an AI tool
// sets is undoable exactly like one dragged in the effect stack panel.
// Returns false, changing nothing, if the model has no parameter by that
// name.
bool setParameterUndoable(const std::shared_ptr<AssetParameterModel> &model, const QString &name, const QString &value)
{
    if (!model) {
        return false;
    }
    QModelIndex idx;
    for (int row = 0; row < model->rowCount(); ++row) {
        const QModelIndex candidate = model->index(row, 0);
        if (model->data(candidate, AssetParameterModel::NameRole).toString() == name) {
            idx = candidate;
            break;
        }
    }
    if (!idx.isValid()) {
        return false;
    }
    pCore->pushUndo(new AssetCommand(model, idx, value));
    return true;
}

} // namespace

// ===========================================================================
// Target resolution
// ===========================================================================

KdenliveDoc *AiCommands::currentDoc(QString &error)
{
    KdenliveDoc *doc = pCore->currentDoc();
    if (!doc) {
        error = QStringLiteral("no project is open");
        return nullptr;
    }
    return doc;
}

std::shared_ptr<TimelineItemModel> AiCommands::currentTimeline(QString &error)
{
    if (!currentDoc(error)) {
        return nullptr;
    }
    std::shared_ptr<TimelineItemModel> timeline = pCore->projectManager()->getTimeline();
    if (!timeline) {
        error = QStringLiteral("no timeline is open for the current project");
        return nullptr;
    }
    return timeline;
}

std::shared_ptr<ProjectItemModel> AiCommands::currentBin(QString &error)
{
    if (!currentDoc(error)) {
        return nullptr;
    }
    std::shared_ptr<ProjectItemModel> model = pCore->projectItemModel();
    if (!model) {
        error = QStringLiteral("no project bin is available");
        return nullptr;
    }
    return model;
}

bool AiCommands::resolveFrames(const QJsonObject &command, const QString &frameField, const QString &secondsField, int &value, QString &error)
{
    if (command.contains(frameField) && command.value(frameField).isDouble()) {
        value = int(std::lround(command.value(frameField).toDouble()));
        return true;
    }
    if (command.contains(secondsField) && command.value(secondsField).isDouble()) {
        const double fps = pCore->getCurrentFps();
        value = int(std::lround(command.value(secondsField).toDouble() * fps));
        return true;
    }
    error = QStringLiteral("missing required field \"%1\" (or \"%2\" in seconds)").arg(frameField, secondsField);
    return false;
}

// ===========================================================================
// Dispatch
// ===========================================================================

bool AiCommands::execute(const QJsonObject &command, QJsonObject &result, QString &error)
{
    const QString action = command.value(QStringLiteral("action")).toString();
    if (action.isEmpty()) {
        error = QStringLiteral("no action given");
        return false;
    }

    if (action == QStringLiteral("capabilities")) {
        result[QStringLiteral("actions")] = toolSpecs();
        return true;
    }

    // A batch runs every command in order on the SAME GUI-thread call, so a
    // real assembly pass (dozens of edits) is one round trip, not one HTTP
    // request per edit.
    if (action == QStringLiteral("batch")) {
        const QJsonArray commands = command.value(QStringLiteral("commands")).toArray();
        if (commands.isEmpty()) {
            error = QStringLiteral("batch needs a non-empty commands array");
            return false;
        }
        QJsonArray results;
        int failures = 0;
        for (const QJsonValue &value : commands) {
            const QJsonObject sub = value.toObject();
            QJsonObject subResult;
            QString subError;
            QJsonObject entry;
            entry[QStringLiteral("action")] = sub.value(QStringLiteral("action"));
            if (sub.value(QStringLiteral("action")).toString() == QStringLiteral("batch")) {
                entry[QStringLiteral("ok")] = false;
                entry[QStringLiteral("error")] = QStringLiteral("a batch cannot nest");
            } else if (execute(sub, subResult, subError)) {
                entry[QStringLiteral("ok")] = true;
                entry[QStringLiteral("result")] = subResult;
            } else {
                entry[QStringLiteral("ok")] = false;
                entry[QStringLiteral("error")] = subError;
            }
            if (!entry.value(QStringLiteral("ok")).toBool()) {
                ++failures;
            }
            results << entry;
            if (failures) {
                break; // stop at the first failure, as documented
            }
        }
        result[QStringLiteral("results")] = results;
        result[QStringLiteral("count")] = results.size();
        result[QStringLiteral("failures")] = failures;
        return true;
    }

    static const QHash<QString, bool (*)(const QJsonObject &, QJsonObject &, QString &)> handlers = {
        {QStringLiteral("status"), &AiCommands::cmdStatus},
        {QStringLiteral("project_new"), &AiCommands::cmdProjectNew},
        {QStringLiteral("project_open"), &AiCommands::cmdProjectOpen},
        {QStringLiteral("project_save"), &AiCommands::cmdProjectSave},
        {QStringLiteral("project_info"), &AiCommands::cmdProjectInfo},
        {QStringLiteral("bin_add"), &AiCommands::cmdBinAdd},
        {QStringLiteral("bin_list"), &AiCommands::cmdBinList},
        {QStringLiteral("bin_add_color"), &AiCommands::cmdBinAddColor},
        {QStringLiteral("bin_add_title"), &AiCommands::cmdBinAddTitle},
        {QStringLiteral("timeline_list"), &AiCommands::cmdTimelineList},
        {QStringLiteral("track_add"), &AiCommands::cmdTrackAdd},
        {QStringLiteral("clip_insert"), &AiCommands::cmdClipInsert},
        {QStringLiteral("clip_move"), &AiCommands::cmdClipMove},
        {QStringLiteral("clip_cut"), &AiCommands::cmdClipCut},
        {QStringLiteral("clip_resize"), &AiCommands::cmdClipResize},
        {QStringLiteral("clip_delete"), &AiCommands::cmdClipDelete},
        {QStringLiteral("effect_list"), &AiCommands::cmdEffectList},
        {QStringLiteral("effect_add"), &AiCommands::cmdEffectAdd},
        {QStringLiteral("clip_effects"), &AiCommands::cmdClipEffects},
        {QStringLiteral("effect_remove"), &AiCommands::cmdEffectRemove},
        {QStringLiteral("audio_fade"), &AiCommands::cmdAudioFade},
        {QStringLiteral("clip_volume"), &AiCommands::cmdClipVolume},
        {QStringLiteral("composition_add"), &AiCommands::cmdCompositionAdd},
        {QStringLiteral("composition_list"), &AiCommands::cmdCompositionList},
        {QStringLiteral("guide_add"), &AiCommands::cmdGuideAdd},
        {QStringLiteral("subtitle_add"), &AiCommands::cmdSubtitleAdd},
        {QStringLiteral("subtitle_list"), &AiCommands::cmdSubtitleList},
        {QStringLiteral("monitor_seek"), &AiCommands::cmdMonitorSeek},
        {QStringLiteral("frame_screenshot"), &AiCommands::cmdFrameScreenshot},
        {QStringLiteral("render_presets"), &AiCommands::cmdRenderPresets},
        {QStringLiteral("render_start"), &AiCommands::cmdRenderStart},
        {QStringLiteral("render_status"), &AiCommands::cmdRenderStatus},
        {QStringLiteral("undo"), &AiCommands::cmdUndo},
        {QStringLiteral("redo"), &AiCommands::cmdRedo},
        {QStringLiteral("undo_history"), &AiCommands::cmdUndoHistory},
    };

    const auto it = handlers.find(action);
    if (it == handlers.end()) {
        error = QStringLiteral("unknown action: ") + action;
        return false;
    }
    return (*it)(command, result, error);
}

// ===========================================================================
// status / project
// ===========================================================================

bool AiCommands::cmdStatus(const QJsonObject &, QJsonObject &result, QString &)
{
    result[QStringLiteral("version")] = QStringLiteral(KDENLIVE_VERSION);
    const bool hasProject = pCore->currentDoc() != nullptr;
    result[QStringLiteral("project_open")] = hasProject;
    if (hasProject) {
        result[QStringLiteral("fps")] = pCore->getCurrentFps();
        const QSize size = pCore->getCurrentFrameSize();
        result[QStringLiteral("width")] = size.width();
        result[QStringLiteral("height")] = size.height();
    }
    return true;
}

bool AiCommands::cmdProjectNew(const QJsonObject &command, QJsonObject &result, QString &error)
{
    ProjectManager *pm = pCore->projectManager();
    if (!pm) {
        error = QStringLiteral("no project manager available");
        return false;
    }
    QString profile = command.value(QStringLiteral("profile")).toString();
    if (profile.isEmpty() && command.contains(QStringLiteral("width")) && command.contains(QStringLiteral("height")) &&
        command.contains(QStringLiteral("fps"))) {
        const int width = command.value(QStringLiteral("width")).toInt();
        const int height = command.value(QStringLiteral("height")).toInt();
        const double fps = command.value(QStringLiteral("fps")).toDouble();
        if (width <= 0 || height <= 0 || fps <= 0) {
            error = QStringLiteral("width, height and fps must all be positive");
            return false;
        }
        // A deliberately simplified custom profile: square pixels (sar
        // 1:1), display aspect = width:height, progressive, Rec.709. Good
        // enough for an AI-authored project; interlaced or non-square-pixel
        // profiles still go through Project Settings by hand, same as today.
        const int fpsNum = qRound(fps * 1000.0);
        ProfileParam param(width, height, fpsNum, 1000, width, height, 1, 1, 709, false);
        profile = ProfileRepository::get()->saveProfile(&param, QString());
    }
    // ProjectManager::newFile() is void and silently does NOTHING if
    // closeCurrentDocument() refuses — which it does, with no dialog and no
    // signal back here, whenever pCore->window()->hasRunningTask() is true
    // (projectmanager.cpp:410-416): a background job from the PREVIOUS
    // project (bin_add's thumbnail/waveform analysis, still finishing after
    // bin_add's own readyCallBack already fired) counts. Confirmed live:
    // calling project_new right after a busy session left the OLD project
    // (old tracks, old bin ids) in place while still reporting success,
    // because pCore->currentDoc() is never null either way. The one
    // reliable sign an actually-new, empty project landed is an empty bin;
    // retry (with the event loop pumped, so a finishing task can clear
    // hasRunningTask()) until that is true or a bound is hit, rather than
    // report success for a no-op.
    //
    // "Empty" ignores sequence clips: since Kdenlive 24 every timeline is
    // itself a bin clip (ClipType::Timeline), so a brand-new project's bin
    // always holds one, and counting it made this fail on every fresh start.
    auto attemptNewFile = [&]() {
        if (!profile.isEmpty()) {
            pm->newFile(profile, false);
        } else {
            pm->newFile(false);
        }
    };
    auto binIsEmpty = [&]() {
        std::shared_ptr<ProjectItemModel> model = pCore->projectItemModel();
        if (!model) {
            return false;
        }
        for (const QString &id : model->getAllClipIds()) {
            std::shared_ptr<ProjectClip> clip = model->getClipByBinID(id);
            if (clip && clip->clipType() != ClipType::Timeline) {
                return false;
            }
        }
        return true;
    };
    attemptNewFile();
    if (!binIsEmpty()) {
        QElapsedTimer retryTimer;
        retryTimer.start();
        while (!binIsEmpty() && retryTimer.elapsed() < 5000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            attemptNewFile();
        }
    }
    if (!pCore->currentDoc()) {
        error = QStringLiteral("failed to create a new project");
        return false;
    }
    if (!binIsEmpty()) {
        error = QStringLiteral("project_new did not take effect (a background task from the previous "
                               "project may still be running); try again shortly");
        return false;
    }
    // Kdenlive bug worked around here, not fixed at its source (outside the
    // MCP code): opening a new timeline arms Monitor::refreshMonitorTimer,
    // a 250ms SINGLE-SHOT (setSingleShot(true), setInterval(250),
    // src/monitor/monitor.cpp:585-587; started from
    // src/timeline2/view/timelinetabs.cpp:209 when the timeline tab
    // connects). Its slot, Monitor::updateTimelineProducer
    // (src/monitor/monitor.cpp:3127), reaches TimelineWidget::model() ->
    // TimelineController::getModel() (src/timeline2/view/timelinewidget.cpp:478,
    // src/timeline2/view/timelinecontroller.cpp:256). project_new() replaces
    // the timeline; if that 250ms timer is still pending when the NEXT call
    // is project_open(), ProjectManager::doOpenFile's own nested
    // processEvents() (src/project/projectmanager.cpp:993) delivers it while
    // the old TimelineController is mid-teardown, and it dereferences a
    // stale `this` -> SIGSEGV. Reproduced directly and repeatedly under gdb:
    // project_new immediately followed by project_open crashes every time; a
    // single processEvents(..., 50) pass here is NOT enough (it returns
    // immediately once the queue is empty — it does not wait out the timer);
    // actively waiting past the full 250ms, pumping events the whole time,
    // lets the timer fire HERE, safely, against the timeline it was armed
    // for, instead of later during project_open's nested pump.
    {
        QElapsedTimer settle;
        settle.start();
        while (settle.elapsed() < 350) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        }
    }
    result[QStringLiteral("fps")] = pCore->getCurrentFps();
    const QSize size = pCore->getCurrentFrameSize();
    result[QStringLiteral("width")] = size.width();
    result[QStringLiteral("height")] = size.height();
    return true;
}

bool AiCommands::cmdProjectOpen(const QJsonObject &command, QJsonObject &result, QString &error)
{
    const QString path = command.value(QStringLiteral("path")).toString();
    if (path.isEmpty()) {
        error = QStringLiteral("path is required");
        return false;
    }
    if (!QFileInfo::exists(path)) {
        error = QStringLiteral("no such file: ") + path;
        return false;
    }
    // Same settle as cmdProjectNew's, cheap insurance here too: whatever
    // timeline-mutating call preceded this one may have armed
    // Monitor::refreshMonitorTimer (see the long comment in cmdProjectNew),
    // and openFile()'s own nested event pump is exactly where that timer
    // must NOT fire against a timeline it is mid-teardown.
    {
        QElapsedTimer settle;
        settle.start();
        while (settle.elapsed() < 350) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        }
    }
    pCore->projectManager()->openFile(QUrl::fromLocalFile(QFileInfo(path).absoluteFilePath()));
    KdenliveDoc *doc = pCore->currentDoc();
    if (!doc || doc->url().toLocalFile() != QFileInfo(path).absoluteFilePath()) {
        error = QStringLiteral("failed to open project: ") + path;
        return false;
    }
    result[QStringLiteral("url")] = doc->url().toLocalFile();
    result[QStringLiteral("fps")] = pCore->getCurrentFps();
    return true;
}

bool AiCommands::cmdProjectSave(const QJsonObject &command, QJsonObject &result, QString &error)
{
    KdenliveDoc *doc = currentDoc(error);
    if (!doc) {
        return false;
    }
    const QString path = command.value(QStringLiteral("path")).toString();
    bool ok = false;
    if (!path.isEmpty()) {
        ok = pCore->projectManager()->saveFileAs(path, true, false);
    } else {
        if (doc->url().isEmpty()) {
            error = QStringLiteral("project has never been saved; give a path");
            return false;
        }
        ok = pCore->projectManager()->saveFile();
    }
    if (!ok) {
        error = QStringLiteral("save failed");
        return false;
    }
    result[QStringLiteral("url")] = pCore->currentDoc()->url().toLocalFile();
    return true;
}

bool AiCommands::cmdProjectInfo(const QJsonObject &, QJsonObject &result, QString &error)
{
    KdenliveDoc *doc = currentDoc(error);
    if (!doc) {
        return false;
    }
    result[QStringLiteral("url")] = doc->url().toLocalFile();
    result[QStringLiteral("fps")] = pCore->getCurrentFps();
    const QSize size = pCore->getCurrentFrameSize();
    result[QStringLiteral("width")] = size.width();
    result[QStringLiteral("height")] = size.height();
    result[QStringLiteral("modified")] = doc->isModified();
    QString timelineError;
    std::shared_ptr<TimelineItemModel> timeline = currentTimeline(timelineError);
    result[QStringLiteral("duration")] = timeline ? timeline->duration() : 0;
    return true;
}

// ===========================================================================
// bin
// ===========================================================================

bool AiCommands::cmdBinAdd(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<ProjectItemModel> model = currentBin(error);
    if (!model) {
        return false;
    }
    const QJsonArray paths = command.value(QStringLiteral("paths")).toArray();
    if (paths.isEmpty()) {
        error = QStringLiteral("paths must be a non-empty array");
        return false;
    }
    const QString parentFolder = pCore->projectItemModel()->getRootFolder()->clipId();
    const int timeoutMs = command.contains(QStringLiteral("timeout_ms")) ? command.value(QStringLiteral("timeout_ms")).toInt() : 15000;

    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    QJsonArray ids;
    QSet<QString> pending;
    QSet<QString> ready;

    for (const QJsonValue &value : paths) {
        const QString path = value.toString();
        if (path.isEmpty() || !QFileInfo::exists(path)) {
            error = QStringLiteral("no such file: ") + path;
            return false;
        }
        const QString absolute = QFileInfo(path).absoluteFilePath();
        const QString id = ClipCreator::createClipFromFile(absolute, parentFolder, model, undo, redo,
                                                            [&ready](const QString &readyId) { ready.insert(readyId); });
        if (id == QLatin1String("-1")) {
            error = QStringLiteral("failed to add clip: ") + path;
            return false;
        }
        pending.insert(id);
        ids << id;
    }
    pCore->pushUndo(undo, redo, QStringLiteral("Add clips"));

    // pending never changes; ready fills in from the readyCallBacks above as
    // the event loop runs. "still waiting" is always pending - ready,
    // recomputed fresh so nothing here mutates either set.
    auto stillWaiting = [&pending, &ready]() {
        QSet<QString> remaining = pending;
        remaining.subtract(ready);
        return remaining;
    };
    QElapsedTimer timer;
    timer.start();
    while (!stillWaiting().isEmpty() && timer.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    }

    result[QStringLiteral("bin_ids")] = ids;
    result[QStringLiteral("ready")] = stillWaiting().isEmpty();
    return true;
}

bool AiCommands::cmdBinList(const QJsonObject &, QJsonObject &result, QString &error)
{
    std::shared_ptr<ProjectItemModel> model = currentBin(error);
    if (!model) {
        return false;
    }
    QJsonArray clips;
    for (const QString &id : model->getAllClipIds()) {
        std::shared_ptr<ProjectClip> clip = model->getClipByBinID(id);
        if (!clip) {
            continue;
        }
        QJsonObject entry;
        entry[QStringLiteral("id")] = id;
        entry[QStringLiteral("name")] = clip->clipName();
        entry[QStringLiteral("type")] = clipTypeName(clip->clipType());
        entry[QStringLiteral("duration")] = qint64(clip->frameDuration());
        entry[QStringLiteral("path")] = clip->url();
        clips << entry;
    }
    result[QStringLiteral("clips")] = clips;
    return true;
}

bool AiCommands::cmdBinAddColor(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<ProjectItemModel> model = currentBin(error);
    if (!model) {
        return false;
    }
    int duration = 0;
    if (!resolveFrames(command, QStringLiteral("duration"), QStringLiteral("duration_seconds"), duration, error)) {
        return false;
    }
    const QString color = normalizeColor(command.value(QStringLiteral("color")).toString());
    const QString name = command.value(QStringLiteral("name")).toString(QStringLiteral("Color clip"));
    const QString parentFolder = model->getRootFolder()->clipId();

    QSet<QString> ready;
    const QString id = ClipCreator::createColorClip(color, duration, name, parentFolder, model, [&ready](const QString &readyId) { ready.insert(readyId); });
    if (id == QLatin1String("-1")) {
        error = QStringLiteral("failed to create color clip");
        return false;
    }
    result[QStringLiteral("bin_id")] = id;
    return true;
}

bool AiCommands::cmdBinAddTitle(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<ProjectItemModel> model = currentBin(error);
    if (!model) {
        return false;
    }
    int duration = 0;
    if (!resolveFrames(command, QStringLiteral("duration"), QStringLiteral("duration_seconds"), duration, error)) {
        return false;
    }
    const QString text = command.value(QStringLiteral("text")).toString();
    if (text.isEmpty()) {
        error = QStringLiteral("text is required");
        return false;
    }
    const QJsonObject style = command.value(QStringLiteral("style")).toObject();
    const QSize frameSize = pCore->getCurrentFrameSize();
    const int fontSize = style.value(QStringLiteral("font_size")).toInt(64);
    const QString fontColor = style.value(QStringLiteral("color")).toString(QStringLiteral("255,255,255,255"));
    // The font must resolve to itself, the same test DocumentChecker applies
    // on open (QFontInfo(QFont(name)).family() == name, documentchecker.cpp).
    // A font that does not — the old hard-coded default "Sans" on a box that
    // only aliases it to "Noto Sans" — makes every later project_open stop
    // on the modal "missing items" dialog, which an unattended channel can
    // never click (seen 2026-10-01). So the default is the system UI font as
    // it actually resolves, and a named font that is not installed is refused.
    QString fontFamily;
    if (style.contains(QStringLiteral("font"))) {
        fontFamily = style.value(QStringLiteral("font")).toString();
        const QString resolved = QFontInfo(QFont(fontFamily)).family();
        if (resolved != fontFamily) {
            error = QStringLiteral("font not installed: ") + fontFamily + QStringLiteral(" (it would fall back to \"") + resolved +
                    QStringLiteral("\")");
            return false;
        }
    } else {
        fontFamily = QFontInfo(QFontDatabase::systemFont(QFontDatabase::GeneralFont)).family();
    }
    const int textWidth = qMax(100, frameSize.width() - 160);
    const int x = (frameSize.width() - textWidth) / 2;
    const int y = (frameSize.height() - fontSize) / 2;

    const QString titleXml = QStringLiteral("<kdenlivetitle width=\"%1\" height=\"%2\" out=\"%3\">\n"
                                            " <item z-index=\"0\" type=\"QGraphicsTextItem\">\n"
                                            "  <position x=\"%4\" y=\"%5\">\n"
                                            "   <transform>1,0,0,0,1,0,0,0,1</transform>\n"
                                            "  </position>\n"
                                            "  <content font-color=\"%6\" font-outline-color=\"0,0,0,255\" font-pixel-size=\"%7\" "
                                            "font-italic=\"0\" font-underline=\"0\" font-weight=\"50\" font=\"%8\" font-outline=\"0\">%9</content>\n"
                                            " </item>\n"
                                            " <startviewport rect=\"0,0,%1,%2\"/>\n"
                                            " <endviewport rect=\"0,0,%1,%2\"/>\n"
                                            " <background color=\"0,0,0,0\"/>\n"
                                            "</kdenlivetitle>")
                                  .arg(frameSize.width())
                                  .arg(frameSize.height())
                                  .arg(duration)
                                  .arg(x)
                                  .arg(y)
                                  .arg(fontColor)
                                  .arg(fontSize)
                                  .arg(fontFamily)
                                  .arg(text.toHtmlEscaped());

    std::unordered_map<QString, QString> properties;
    properties[QStringLiteral("xmldata")] = titleXml;
    const QString name = command.value(QStringLiteral("name")).toString(QStringLiteral("Title"));
    const QString parentFolder = model->getRootFolder()->clipId();
    const QString id = ClipCreator::createTitleClip(properties, duration, name, parentFolder, model, [](const QString &) {});
    if (id == QLatin1String("-1")) {
        error = QStringLiteral("failed to create title clip");
        return false;
    }
    result[QStringLiteral("bin_id")] = id;
    return true;
}

// ===========================================================================
// timeline / tracks
// ===========================================================================

bool AiCommands::cmdTimelineList(const QJsonObject &, QJsonObject &result, QString &error)
{
    std::shared_ptr<TimelineItemModel> timeline = currentTimeline(error);
    if (!timeline) {
        return false;
    }

    QList<int> trackIds;
    for (int id : timeline->getAllTracksIds()) {
        trackIds << id;
    }
    std::sort(trackIds.begin(), trackIds.end(), [&timeline](int a, int b) { return timeline->getTrackPosition(a) < timeline->getTrackPosition(b); });

    QJsonArray tracks;
    QJsonArray compositions;
    for (int trackId : trackIds) {
        // TrackModel itself (isLocked/isMute) is only reachable through
        // TimelineModel's friend list; trackIsLocked() is the public wrapper
        // for locked. There is no equivalent public wrapper for mute, so
        // "muted" is not reported here (see the report for this gap).
        QJsonObject trackEntry;
        trackEntry[QStringLiteral("id")] = trackId;
        trackEntry[QStringLiteral("name")] = timeline->getTrackTagById(trackId);
        const bool isAudio = timeline->isAudioTrack(trackId);
        trackEntry[QStringLiteral("audio")] = isAudio;
        trackEntry[QStringLiteral("locked")] = timeline->trackIsLocked(trackId);

        QJsonArray clips;
        const std::unordered_set<int> items = timeline->getItemsInRange(trackId, 0, -1, true);
        for (int itemId : items) {
            if (timeline->isClip(itemId)) {
                QJsonObject clipEntry;
                clipEntry[QStringLiteral("id")] = itemId;
                clipEntry[QStringLiteral("bin_id")] = timeline->getClipBinId(itemId);
                clipEntry[QStringLiteral("position")] = timeline->getClipPosition(itemId);
                clipEntry[QStringLiteral("in")] = timeline->getClipIn(itemId);
                clipEntry[QStringLiteral("out")] = timeline->getClipEnd(itemId) - 1;
                clipEntry[QStringLiteral("duration")] = timeline->getClipPlaytime(itemId);
                clipEntry[QStringLiteral("name")] = timeline->getClipName(itemId);
                clips << clipEntry;
            } else if (timeline->isComposition(itemId)) {
                QJsonObject compEntry;
                compEntry[QStringLiteral("id")] = itemId;
                compEntry[QStringLiteral("track_id")] = trackId;
                compEntry[QStringLiteral("position")] = timeline->getCompositionPosition(itemId);
                compEntry[QStringLiteral("duration")] = timeline->getCompositionPlaytime(itemId);
                compositions << compEntry;
            }
        }
        trackEntry[QStringLiteral("clips")] = clips;
        tracks << trackEntry;
    }
    result[QStringLiteral("tracks")] = tracks;
    result[QStringLiteral("compositions")] = compositions;

    QJsonArray guides;
    std::shared_ptr<MarkerListModel> guideModel = pCore->projectManager()->getGuideModel();
    if (guideModel) {
        const double fps = pCore->getCurrentFps();
        for (const CommentedTime &marker : guideModel->getAllMarkers()) {
            QJsonObject guideEntry;
            guideEntry[QStringLiteral("position")] = marker.time().frames(fps);
            guideEntry[QStringLiteral("comment")] = marker.comment();
            guides << guideEntry;
        }
    }
    result[QStringLiteral("guides")] = guides;
    return true;
}

bool AiCommands::cmdTrackAdd(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<TimelineItemModel> timeline = currentTimeline(error);
    if (!timeline) {
        return false;
    }
    const QString kind = command.value(QStringLiteral("kind")).toString();
    if (kind != QStringLiteral("audio") && kind != QStringLiteral("video")) {
        error = QStringLiteral("kind must be \"audio\" or \"video\"");
        return false;
    }
    const bool audio = kind == QStringLiteral("audio");
    const QString name = command.value(QStringLiteral("name")).toString();
    const int position = command.contains(QStringLiteral("position")) ? command.value(QStringLiteral("position")).toInt() : -1;

    int id = -1;
    if (!timeline->requestTrackInsertion(position, id, name, audio)) {
        error = QStringLiteral("failed to insert track");
        return false;
    }
    result[QStringLiteral("track_id")] = id;
    return true;
}

// ===========================================================================
// clips
// ===========================================================================

bool AiCommands::cmdClipInsert(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<TimelineItemModel> timeline = currentTimeline(error);
    if (!timeline) {
        return false;
    }
    const QString binId = command.value(QStringLiteral("bin_id")).toString();
    if (binId.isEmpty()) {
        error = QStringLiteral("bin_id is required");
        return false;
    }
    const int trackId = command.value(QStringLiteral("track_id")).toInt(-1);
    if (trackId < 0 || !timeline->isTrack(trackId)) {
        error = QStringLiteral("unknown track_id");
        return false;
    }
    int position = 0;
    if (!resolveFrames(command, QStringLiteral("position"), QStringLiteral("position_seconds"), position, error)) {
        return false;
    }

    int id = -1;
    if (!timeline->requestClipInsertion(binId, trackId, position, id)) {
        error = QStringLiteral("clip insertion failed (does it overlap another clip?)");
        return false;
    }
    result[QStringLiteral("clip_id")] = id;
    return true;
}

bool AiCommands::cmdClipMove(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<TimelineItemModel> timeline = currentTimeline(error);
    if (!timeline) {
        return false;
    }
    const int clipId = command.value(QStringLiteral("clip_id")).toInt(-1);
    if (clipId < 0 || !timeline->isClip(clipId)) {
        error = QStringLiteral("unknown clip_id");
        return false;
    }
    const int trackId = command.value(QStringLiteral("track_id")).toInt(-1);
    if (trackId < 0 || !timeline->isTrack(trackId)) {
        error = QStringLiteral("unknown track_id");
        return false;
    }
    int position = 0;
    if (!resolveFrames(command, QStringLiteral("position"), QStringLiteral("position_seconds"), position, error)) {
        return false;
    }
    if (!timeline->requestClipMove(clipId, trackId, position)) {
        error = QStringLiteral("clip move failed (does it overlap another clip?)");
        return false;
    }
    result[QStringLiteral("clip_id")] = clipId;
    result[QStringLiteral("track_id")] = timeline->getClipTrackId(clipId);
    result[QStringLiteral("position")] = timeline->getClipPosition(clipId);
    return true;
}

bool AiCommands::cmdClipCut(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<TimelineItemModel> timeline = currentTimeline(error);
    if (!timeline) {
        return false;
    }
    const int clipId = command.value(QStringLiteral("clip_id")).toInt(-1);
    if (clipId < 0 || !timeline->isClip(clipId)) {
        error = QStringLiteral("unknown clip_id");
        return false;
    }
    int position = 0;
    if (!resolveFrames(command, QStringLiteral("position"), QStringLiteral("position_seconds"), position, error)) {
        return false;
    }
    if (!TimelineFunctions::requestClipCut(timeline, clipId, position)) {
        error = QStringLiteral("cut failed (is the position inside the clip?)");
        return false;
    }
    const int newId = timeline->getClipByPosition(timeline->getClipTrackId(clipId), position);
    result[QStringLiteral("left_clip_id")] = clipId;
    result[QStringLiteral("right_clip_id")] = newId;
    return true;
}

bool AiCommands::cmdClipResize(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<TimelineItemModel> timeline = currentTimeline(error);
    if (!timeline) {
        return false;
    }
    const int clipId = command.value(QStringLiteral("clip_id")).toInt(-1);
    if (clipId < 0 || !timeline->isItem(clipId)) {
        error = QStringLiteral("unknown clip_id");
        return false;
    }
    int size = 0;
    if (!resolveFrames(command, QStringLiteral("size"), QStringLiteral("size_seconds"), size, error)) {
        return false;
    }
    const bool fromRight = command.value(QStringLiteral("from_right")).toBool(true);
    const int achieved = timeline->requestItemResize(clipId, size, fromRight, true, 0);
    if (achieved <= 0) {
        error = QStringLiteral("resize failed (does the new size overlap another clip?)");
        return false;
    }
    result[QStringLiteral("size")] = achieved;
    return true;
}

bool AiCommands::cmdClipDelete(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<TimelineItemModel> timeline = currentTimeline(error);
    if (!timeline) {
        return false;
    }
    const QJsonArray clipIds = command.value(QStringLiteral("clip_ids")).toArray();
    if (clipIds.isEmpty()) {
        error = QStringLiteral("clip_ids must be a non-empty array");
        return false;
    }
    for (const QJsonValue &value : clipIds) {
        const int id = value.toInt(-1);
        if (id < 0 || !timeline->isItem(id)) {
            error = QStringLiteral("unknown clip id: %1").arg(id);
            return false;
        }
    }
    int deleted = 0;
    for (const QJsonValue &value : clipIds) {
        const int id = value.toInt(-1);
        if (!timeline->isItem(id)) {
            continue; // already gone, e.g. the right half of a just-deleted group
        }
        if (!timeline->requestItemDeletion(id)) {
            error = QStringLiteral("failed to delete clip %1").arg(id);
            return false;
        }
        ++deleted;
    }
    result[QStringLiteral("deleted")] = deleted;
    return true;
}

// ===========================================================================
// effects
// ===========================================================================

bool AiCommands::cmdEffectList(const QJsonObject &command, QJsonObject &result, QString &error)
{
    Q_UNUSED(error)
    const QString filter = command.value(QStringLiteral("filter")).toString();
    QJsonArray effects;
    for (const auto &pair : EffectsRepository::get()->getNames()) {
        if (!filter.isEmpty() && !pair.second.contains(filter, Qt::CaseInsensitive) && !pair.first.contains(filter, Qt::CaseInsensitive)) {
            continue;
        }
        QJsonObject entry;
        entry[QStringLiteral("id")] = pair.first;
        entry[QStringLiteral("name")] = pair.second;
        effects << entry;
    }
    result[QStringLiteral("effects")] = effects;
    return true;
}

bool AiCommands::cmdEffectAdd(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<TimelineItemModel> timeline = currentTimeline(error);
    if (!timeline) {
        return false;
    }
    const int clipId = command.value(QStringLiteral("clip_id")).toInt(-1);
    if (clipId < 0 || !timeline->isClip(clipId)) {
        error = QStringLiteral("unknown clip_id");
        return false;
    }
    const QString effectId = command.value(QStringLiteral("effect_id")).toString();
    if (!EffectsRepository::get()->exists(effectId)) {
        error = QStringLiteral("unknown effect_id: ") + effectId;
        return false;
    }
    timeline->addClipEffect(clipId, effectId);

    std::shared_ptr<EffectStackModel> stack = timeline->getClipEffectStackModel(clipId);
    const QJsonObject params = command.value(QStringLiteral("params")).toObject();
    if (!params.isEmpty() && stack) {
        std::shared_ptr<AssetParameterModel> asset = stack->getAssetModelById(effectId);
        if (asset) {
            for (auto it = params.constBegin(); it != params.constEnd(); ++it) {
                setParameterUndoable(asset, it.key(), it.value().toVariant().toString());
            }
        }
    }
    result[QStringLiteral("clip_id")] = clipId;
    result[QStringLiteral("effect_id")] = effectId;
    return true;
}

bool AiCommands::cmdClipEffects(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<TimelineItemModel> timeline = currentTimeline(error);
    if (!timeline) {
        return false;
    }
    const int clipId = command.value(QStringLiteral("clip_id")).toInt(-1);
    if (clipId < 0 || !timeline->isClip(clipId)) {
        error = QStringLiteral("unknown clip_id");
        return false;
    }
    std::shared_ptr<EffectStackModel> stack = timeline->getClipEffectStackModel(clipId);
    QJsonArray effects;
    if (stack) {
        for (int row = 0; row < stack->rowCount(); ++row) {
            std::shared_ptr<AbstractEffectItem> item = stack->getEffectStackRow(row);
            if (!item) {
                continue;
            }
            std::shared_ptr<EffectItemModel> effect = std::dynamic_pointer_cast<EffectItemModel>(item);
            QJsonObject entry;
            entry[QStringLiteral("row")] = row;
            entry[QStringLiteral("enabled")] = item->isAssetEnabled();
            if (effect) {
                entry[QStringLiteral("effect_id")] = effect->getAssetId();
            }
            effects << entry;
        }
    }
    result[QStringLiteral("effects")] = effects;
    return true;
}

bool AiCommands::cmdEffectRemove(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<TimelineItemModel> timeline = currentTimeline(error);
    if (!timeline) {
        return false;
    }
    const int clipId = command.value(QStringLiteral("clip_id")).toInt(-1);
    if (clipId < 0 || !timeline->isClip(clipId)) {
        error = QStringLiteral("unknown clip_id");
        return false;
    }
    const int row = command.value(QStringLiteral("row")).toInt(-1);
    std::shared_ptr<EffectStackModel> stack = timeline->getClipEffectStackModel(clipId);
    if (!stack || row < 0 || row >= stack->rowCount()) {
        error = QStringLiteral("unknown effect row");
        return false;
    }
    std::shared_ptr<AbstractEffectItem> item = stack->getEffectStackRow(row);
    std::shared_ptr<EffectItemModel> effect = item ? std::dynamic_pointer_cast<EffectItemModel>(item) : nullptr;
    if (!effect) {
        error = QStringLiteral("effect row is not removable");
        return false;
    }
    stack->removeEffect(effect);
    result[QStringLiteral("clip_id")] = clipId;
    result[QStringLiteral("row")] = row;
    return true;
}

bool AiCommands::cmdAudioFade(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<TimelineItemModel> timeline = currentTimeline(error);
    if (!timeline) {
        return false;
    }
    const int clipId = command.value(QStringLiteral("clip_id")).toInt(-1);
    if (clipId < 0 || !timeline->isClip(clipId)) {
        error = QStringLiteral("unknown clip_id");
        return false;
    }
    int fadeIn = 0;
    int fadeOut = 0;
    if (command.contains(QStringLiteral("in_frames")) || command.contains(QStringLiteral("in_seconds"))) {
        if (!resolveFrames(command, QStringLiteral("in_frames"), QStringLiteral("in_seconds"), fadeIn, error)) {
            return false;
        }
    }
    if (command.contains(QStringLiteral("out_frames")) || command.contains(QStringLiteral("out_seconds"))) {
        if (!resolveFrames(command, QStringLiteral("out_frames"), QStringLiteral("out_seconds"), fadeOut, error)) {
            return false;
        }
    }

    std::shared_ptr<EffectStackModel> stack = timeline->getClipEffectStackModel(clipId);
    if (!stack) {
        error = QStringLiteral("clip has no effect stack (is it an audio clip?)");
        return false;
    }

    // "fadein"/"fadeout" are real, working effect ids — EffectStackModel
    // itself appends them by this exact name for the timeline's drag-a-fade-
    // handle feature (src/effects/effectstack/model/effectstackmodel.cpp:1017,
    // 1079) — but EffectsRepository::exists() returns false for both
    // (confirmed live): they are not in its general asset list, the same way
    // composition_add's "dissolve" is not in TransitionsRepository's. So
    // their availability is judged the only way that is actually true here:
    // by whether the stack has one afterwards, not by a repository lookup
    // first.
    //
    // The length is then set through TimelineModel::adjustEffectLength —
    // the call the timeline's own fade handles make (TimelineController::
    // adjustFade). It places the filter in the clip's own frame range
    // (fade-in from the clip's in point, fade-out ending at its last frame)
    // and pushes an "Adjust Fade" undo entry. Setting the filter's "in"/"out"
    // parameters directly got this wrong: a fade-out "in" of -N is not
    // relative to the end, it pinned the fade-out to frame 0, so a 1 s fade
    // ran over the whole clip (seen 2026-10-01 as narration fading from the
    // first second).
    auto applyFade = [&](const QString &effectId, bool fromStart, int length) {
        if (!stack->hasBuiltInEffect(effectId)) {
            timeline->addClipEffect(clipId, effectId);
        }
        if (!stack->getAssetModelById(effectId)) {
            error = effectId + QStringLiteral(" effect is not available");
            return false;
        }
        // A fresh fade starts at its default length, which is > 0, so the
        // adjustment always records an undo step that restores it.
        const int current = stack->getFadePosition(fromStart);
        timeline->adjustEffectLength(clipId, effectId, length, qMax(current, 1));
        return true;
    };
    if (fadeIn > 0 && !applyFade(QStringLiteral("fadein"), true, fadeIn)) {
        return false;
    }
    if (fadeOut > 0 && !applyFade(QStringLiteral("fadeout"), false, fadeOut)) {
        return false;
    }
    // Report what the model now holds, not what was asked for: the length
    // is clamped to the clip's duration.
    result[QStringLiteral("clip_id")] = clipId;
    result[QStringLiteral("fade_in")] = stack->getFadePosition(true);
    result[QStringLiteral("fade_out")] = stack->getFadePosition(false);
    return true;
}

bool AiCommands::cmdClipVolume(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<TimelineItemModel> timeline = currentTimeline(error);
    if (!timeline) {
        return false;
    }
    const int clipId = command.value(QStringLiteral("clip_id")).toInt(-1);
    if (clipId < 0 || !timeline->isClip(clipId)) {
        error = QStringLiteral("unknown clip_id");
        return false;
    }
    if (!command.contains(QStringLiteral("db"))) {
        error = QStringLiteral("db is required");
        return false;
    }
    const double db = command.value(QStringLiteral("db")).toDouble();

    std::shared_ptr<EffectStackModel> stack = timeline->getClipEffectStackModel(clipId);
    if (!stack) {
        error = QStringLiteral("clip has no effect stack (is it an audio clip?)");
        return false;
    }
    // getBuiltInEffect() only finds the specific instance an audio clip may
    // get auto-added (disabled) at creation time (see
    // EffectStackModel::hasBuiltInEffect/getBuiltInEffect); it returns
    // nullptr for a "volume" row added the normal way, by id, through
    // addClipEffect — confirmed live: addClipEffect happily adds a "volume"
    // row (clip_effects then lists it, enabled), but getBuiltInEffect still
    // came back null for it. So the row is found the same way
    // clip_effects/effect_remove find any row: scan the stack for its asset
    // id, whichever of the two paths put it there.
    auto findVolumeRow = [&stack]() -> std::shared_ptr<EffectItemModel> {
        for (int row = 0; row < stack->rowCount(); ++row) {
            if (auto effect = std::dynamic_pointer_cast<EffectItemModel>(stack->getEffectStackRow(row))) {
                if (effect->getAssetId() == QLatin1String("volume")) {
                    return effect;
                }
            }
        }
        return nullptr;
    };
    std::shared_ptr<EffectItemModel> volume = findVolumeRow();
    if (!volume) {
        if (!EffectsRepository::get()->exists(QStringLiteral("volume"))) {
            error = QStringLiteral("volume effect is not available");
            return false;
        }
        timeline->addClipEffect(clipId, QStringLiteral("volume"));
        volume = findVolumeRow();
    }
    if (!volume) {
        error = QStringLiteral("failed to reach the volume effect");
        return false;
    }
    if (!volume->isAssetEnabled()) {
        Fun undo = []() { return true; };
        Fun redo = []() { return true; };
        volume->markEnabled(true, undo, redo);
        pCore->pushUndo(undo, redo, QStringLiteral("Enable volume"));
    }
    setParameterUndoable(volume, QStringLiteral("level"), QString::number(db));
    result[QStringLiteral("clip_id")] = clipId;
    result[QStringLiteral("db")] = db;
    return true;
}

// ===========================================================================
// compositions
// ===========================================================================

bool AiCommands::cmdCompositionAdd(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<TimelineItemModel> timeline = currentTimeline(error);
    if (!timeline) {
        return false;
    }
    const QString requestedType = command.value(QStringLiteral("type")).toString(QStringLiteral("dissolve"));
    // "dissolve" (and "composite"/"wipe"/"slide") are real MLT transition
    // services TimelineController inserts directly
    // (TimelineController::insertComposition,
    // src/timeline2/view/timelinecontroller.cpp:697-704) but are NOT in
    // TransitionsRepository's own asset list, so exists(type) rejects the
    // very default the timeline UI itself uses for a plain dissolve —
    // confirmed live: composition_list's 73 entries do not include
    // "dissolve". The user-choosable luma*.pgm wipe patterns (and "luma"
    // itself) ARE in that list, but they are never passed to MLT as the
    // transition id: TimelineController::insertComposition special-cases
    // isLuma(id) by keeping the actual service as "dissolve" and putting the
    // chosen luma file on the "resource" property instead
    // (timelinecontroller.cpp:697-700). This replicates that mapping rather
    // than trusting a plain exists() check.
    //
    // Whatever id finally goes to the model MUST be registered in
    // TransitionsRepository: CompositionModel looks it up with
    // unordered_map::at(), so an unregistered id throws std::out_of_range
    // and takes the whole application down. "dissolve", "wipe", "composite"
    // and "slide" are registered from Kdenlive's own data/transitions/*.xml,
    // which only exist once Kdenlive is installed — an uninstalled build
    // tree has none of them (seen 2026-10-01: composition_add "dissolve"
    // aborted the app). Refuse instead of crashing.
    QString type = requestedType;
    std::unique_ptr<Mlt::Properties> transProps = std::make_unique<Mlt::Properties>();
    if (TransitionsRepository::get()->isLuma(requestedType)) {
        transProps->set("resource", requestedType.toUtf8().constData());
        type = QStringLiteral("dissolve");
    }
    if (!TransitionsRepository::get()->exists(type)) {
        error = QStringLiteral("unknown composition type: ") + requestedType;
        if (type != requestedType) {
            error += QStringLiteral(" (needs \"") + type + QStringLiteral("\", which is not registered — is Kdenlive's data installed?)");
        }
        return false;
    }
    // b_track is where the composition is planted (Kdenlive's own "which
    // track this Composition clip lives on"); a_track is the background it
    // composites against and is optional — omitted, Kdenlive picks its own
    // automatic choice (the next video track down), exactly as a
    // freshly-dropped composition does in the timeline UI.
    const int bTrack = command.value(QStringLiteral("b_track")).toInt(-1);
    if (bTrack < 0 || !timeline->isTrack(bTrack)) {
        error = QStringLiteral("unknown b_track");
        return false;
    }
    int position = 0;
    if (!resolveFrames(command, QStringLiteral("position"), QStringLiteral("position_seconds"), position, error)) {
        return false;
    }
    int duration = 0;
    if (!resolveFrames(command, QStringLiteral("duration"), QStringLiteral("duration_seconds"), duration, error)) {
        return false;
    }

    int id = -1;
    if (!timeline->requestCompositionInsertion(type, bTrack, position, duration, std::move(transProps), id)) {
        error = QStringLiteral("composition insertion failed");
        return false;
    }
    if (command.contains(QStringLiteral("a_track"))) {
        const int aTrackId = command.value(QStringLiteral("a_track")).toInt(-1);
        if (aTrackId < 0 || !timeline->isTrack(aTrackId)) {
            error = QStringLiteral("unknown a_track");
            return false;
        }
        // setCompositionATrack takes a track POSITION (row from the
        // bottom), not a track id — TimelineFunctions::setCompositionATrack
        // (timelinefunctions.cpp) converts it back via
        // getTrackIndexFromPosition(aTrack - 1) internally.
        TimelineFunctions::setCompositionATrack(timeline, id, timeline->getTrackPosition(aTrackId));
    }
    result[QStringLiteral("composition_id")] = id;
    return true;
}

bool AiCommands::cmdCompositionList(const QJsonObject &, QJsonObject &result, QString &)
{
    QJsonArray compositions;
    for (const auto &pair : TransitionsRepository::get()->getNames()) {
        QJsonObject entry;
        entry[QStringLiteral("id")] = pair.first;
        entry[QStringLiteral("name")] = pair.second;
        compositions << entry;
    }
    result[QStringLiteral("compositions")] = compositions;
    return true;
}

// ===========================================================================
// guides
// ===========================================================================

bool AiCommands::cmdGuideAdd(const QJsonObject &command, QJsonObject &result, QString &error)
{
    if (!currentDoc(error)) {
        return false;
    }
    std::shared_ptr<MarkerListModel> guideModel = pCore->projectManager()->getGuideModel();
    if (!guideModel) {
        error = QStringLiteral("no guide model available");
        return false;
    }
    int position = 0;
    if (!resolveFrames(command, QStringLiteral("position"), QStringLiteral("position_seconds"), position, error)) {
        return false;
    }
    const QString comment = command.value(QStringLiteral("comment")).toString();
    const double fps = pCore->getCurrentFps();
    if (!guideModel->addMarker(GenTime(position, fps), comment)) {
        error = QStringLiteral("failed to add guide (one may already exist at that position)");
        return false;
    }
    result[QStringLiteral("position")] = position;
    result[QStringLiteral("comment")] = comment;
    return true;
}

// ===========================================================================
// subtitles
// ===========================================================================

bool AiCommands::cmdSubtitleAdd(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<TimelineItemModel> timeline = currentTimeline(error);
    if (!timeline) {
        return false;
    }
    // A project has no SubtitleModel until something asks for one — a
    // human first hits this via the "Add Subtitle" menu action, which
    // calls the same createSubtitleModel() (idempotent: returns the
    // existing one if already created). getSubtitleModel() alone stays
    // null forever and subtitle_add always failed with "no subtitle track
    // is available" until this was found live.
    std::shared_ptr<SubtitleModel> subtitles = timeline->createSubtitleModel();
    if (!subtitles) {
        error = QStringLiteral("no subtitle track is available");
        return false;
    }
    int start = 0;
    int end = 0;
    if (!resolveFrames(command, QStringLiteral("start"), QStringLiteral("start_seconds"), start, error)) {
        return false;
    }
    if (!resolveFrames(command, QStringLiteral("end"), QStringLiteral("end_seconds"), end, error)) {
        return false;
    }
    if (end <= start) {
        error = QStringLiteral("end must be after start");
        return false;
    }
    const QString text = command.value(QStringLiteral("text")).toString();
    const int layer = command.value(QStringLiteral("layer")).toInt(0);
    const double fps = pCore->getCurrentFps();

    SubtitleEvent event(true, GenTime(end, fps), QString(), QString(), 0, 0, 0, QString(), text);
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    if (!subtitles->addSubtitle({layer, GenTime(start, fps)}, event, undo, redo)) {
        error = QStringLiteral("failed to add subtitle (does one already occupy that range?)");
        return false;
    }
    pCore->pushUndo(undo, redo, QStringLiteral("Add subtitle"));
    result[QStringLiteral("start")] = start;
    result[QStringLiteral("end")] = end;
    return true;
}

bool AiCommands::cmdSubtitleList(const QJsonObject &, QJsonObject &result, QString &error)
{
    std::shared_ptr<TimelineItemModel> timeline = currentTimeline(error);
    if (!timeline) {
        return false;
    }
    std::shared_ptr<SubtitleModel> subtitles = timeline->getSubtitleModel();
    QJsonArray entries;
    if (subtitles) {
        const double fps = pCore->getCurrentFps();
        const auto all = subtitles->getAllSubtitles();
        for (const auto &item : all) {
            QJsonObject entry;
            entry[QStringLiteral("layer")] = item.first.first;
            entry[QStringLiteral("start")] = item.first.second.frames(fps);
            entry[QStringLiteral("end")] = item.second.endTime().frames(fps);
            entry[QStringLiteral("text")] = item.second.text();
            entries << entry;
        }
    }
    result[QStringLiteral("subtitles")] = entries;
    return true;
}

// ===========================================================================
// monitor / frames
// ===========================================================================

bool AiCommands::cmdMonitorSeek(const QJsonObject &command, QJsonObject &result, QString &error)
{
    if (!currentDoc(error)) {
        return false;
    }
    Monitor *monitor = pCore->getMonitor(Kdenlive::ProjectMonitor);
    if (!monitor) {
        error = QStringLiteral("project monitor is not available");
        return false;
    }
    int position = 0;
    if (!resolveFrames(command, QStringLiteral("position"), QStringLiteral("position_seconds"), position, error)) {
        return false;
    }
    monitor->slotSeek(position);
    QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    result[QStringLiteral("position")] = monitor->position();
    return true;
}

bool AiCommands::cmdFrameScreenshot(const QJsonObject &command, QJsonObject &result, QString &error)
{
    if (!currentDoc(error)) {
        return false;
    }
    Monitor *monitor = pCore->getMonitor(Kdenlive::ProjectMonitor);
    if (!monitor) {
        error = QStringLiteral("project monitor is not available");
        return false;
    }
    if (command.contains(QStringLiteral("position")) || command.contains(QStringLiteral("position_seconds"))) {
        int position = 0;
        if (!resolveFrames(command, QStringLiteral("position"), QStringLiteral("position_seconds"), position, error)) {
            return false;
        }
        monitor->slotSeek(position);
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    }

    QTemporaryFile file(QDir::tempPath() + QStringLiteral("/kdenliveai-frame-XXXXXX.png"));
    file.setAutoRemove(false);
    if (!file.open()) {
        error = QStringLiteral("failed to create a temporary file");
        return false;
    }
    const QString path = file.fileName();
    file.close();
    file.remove(); // extractFrameToFile writes it fresh

    monitor->getControllerProxy()->extractFrameToFile(monitor->position(), {QString(), path, QString()}, false, false);

    QImage image(path);
    QFile::remove(path);
    if (image.isNull()) {
        error = QStringLiteral("failed to extract a frame at the current position");
        return false;
    }
    if (command.contains(QStringLiteral("width"))) {
        const int width = command.value(QStringLiteral("width")).toInt();
        if (width > 0 && width != image.width()) {
            image = image.scaledToWidth(width, Qt::SmoothTransformation);
        }
    }
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "PNG");
    result[QStringLiteral("png_base64")] = QString::fromLatin1(bytes.toBase64());
    result[QStringLiteral("mime")] = QStringLiteral("image/png");
    result[QStringLiteral("position")] = monitor->position();
    result[QStringLiteral("width")] = image.width();
    result[QStringLiteral("height")] = image.height();
    return true;
}

// ===========================================================================
// render
// ===========================================================================

bool AiCommands::cmdRenderPresets(const QJsonObject &, QJsonObject &result, QString &)
{
    QJsonArray presets;
    for (const QString &name : RenderPresetRepository::get()->getAllPresets()) {
        presets << name;
    }
    result[QStringLiteral("presets")] = presets;
    return true;
}

bool AiCommands::cmdRenderStart(const QJsonObject &command, QJsonObject &result, QString &error)
{
    if (!currentDoc(error)) {
        return false;
    }
    const QString outputPath = command.value(QStringLiteral("output_path")).toString();
    if (outputPath.isEmpty()) {
        error = QStringLiteral("output_path is required");
        return false;
    }
    const QString preset = command.value(QStringLiteral("preset")).toString(QStringLiteral("MP4-H264/AAC"));

    RenderRequest request;
    request.setOutputFile(outputPath);
    request.loadPresetParams(preset);
    request.setDelayedRendering(false);
    request.setProxyRendering(false);
    request.setEmbedSubtitles(false);
    request.setTwoPass(false);
    request.setAudioFilePerTrack(false);
    request.setOverlayData(QString());

    int in = -1;
    int out = -1;
    if (command.contains(QStringLiteral("in")) || command.contains(QStringLiteral("in_seconds"))) {
        if (!resolveFrames(command, QStringLiteral("in"), QStringLiteral("in_seconds"), in, error)) {
            return false;
        }
    }
    if (command.contains(QStringLiteral("out")) || command.contains(QStringLiteral("out_seconds"))) {
        if (!resolveFrames(command, QStringLiteral("out"), QStringLiteral("out_seconds"), out, error)) {
            return false;
        }
    }
    if (in >= 0 || out >= 0) {
        request.setBounds(in, out);
    }

    std::vector<RenderRequest::RenderJob> jobs = request.process();
    if (!request.errorMessages().isEmpty()) {
        error = request.errorMessages().join(QStringLiteral("; "));
        return false;
    }
    if (jobs.empty()) {
        error = QStringLiteral("no render job was produced");
        return false;
    }

    QJsonArray jobIds;
    for (const RenderRequest::RenderJob &job : jobs) {
        const QStringList args = RenderRequest::argsByJob(job, false);
        auto *process = new QProcess();
        const QString jobId = newJobId();
        RenderJobEntry &entry = renderJobRegistry()[jobId];
        entry.process = process;
        entry.outputPath = job.outputFile;

        QObject::connect(process, &QProcess::readyReadStandardOutput, process, [process, jobId]() {
            renderJobRegistry()[jobId].stdoutBuf += process->readAllStandardOutput();
        });
        QObject::connect(process, &QProcess::readyReadStandardError, process, [process, jobId]() {
            renderJobRegistry()[jobId].stderrBuf += process->readAllStandardError();
        });
        QObject::connect(process, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), process,
                          [jobId](int exitCode, QProcess::ExitStatus) {
                              RenderJobEntry &entry = renderJobRegistry()[jobId];
                              entry.finished = true;
                              entry.exitCode = exitCode;
                          });

        process->start(KdenliveSettings::kdenliverendererpath(), args);
        if (!process->waitForStarted(5000)) {
            error = QStringLiteral("failed to start the renderer process");
            renderJobRegistry().remove(jobId);
            delete process;
            return false;
        }
        jobIds << jobId;
    }
    result[QStringLiteral("job")] = jobIds.first();
    result[QStringLiteral("job_ids")] = jobIds;
    result[QStringLiteral("output")] = jobs.front().outputFile;
    return true;
}

bool AiCommands::cmdRenderStatus(const QJsonObject &command, QJsonObject &result, QString &error)
{
    const QString jobId = command.value(QStringLiteral("job")).toString();
    if (!renderJobRegistry().contains(jobId)) {
        error = QStringLiteral("unknown render job id");
        return false;
    }
    const RenderJobEntry &entry = renderJobRegistry().value(jobId);
    result[QStringLiteral("output")] = entry.outputPath;
    result[QStringLiteral("done")] = entry.finished;
    if (entry.finished) {
        result[QStringLiteral("exit_code")] = entry.exitCode;
        const bool success = entry.exitCode == 0 && QFileInfo::exists(entry.outputPath);
        result[QStringLiteral("success")] = success;
        // kdenlive_render reports frame-accurate progress back to this
        // process over D-Bus while it runs (MainWindow::setRenderingProgress
        // — see renderer/renderjob.cpp), which the effort of a second
        // tracking path here is not worth duplicating for a v1 poll tool:
        // 100 once it is really done and the file is on disk is exact and
        // is what render_status's caller actually needs to know.
        result[QStringLiteral("progress")] = success ? 100 : -1;
        if (entry.exitCode != 0) {
            result[QStringLiteral("error")] = QString::fromUtf8(entry.stderrBuf.right(4000));
        }
    } else {
        result[QStringLiteral("running")] = entry.process && entry.process->state() != QProcess::NotRunning;
        result[QStringLiteral("progress")] = -1;
    }
    return true;
}

// ===========================================================================
// undo
// ===========================================================================

bool AiCommands::cmdUndo(const QJsonObject &, QJsonObject &result, QString &error)
{
    if (!currentDoc(error)) {
        return false;
    }
    std::shared_ptr<DocUndoStack> stack = pCore->projectManager()->undoStack();
    if (!stack) {
        error = QStringLiteral("no undo stack available");
        return false;
    }
    stack->undo();
    result[QStringLiteral("index")] = stack->index();
    result[QStringLiteral("count")] = stack->count();
    return true;
}

bool AiCommands::cmdRedo(const QJsonObject &, QJsonObject &result, QString &error)
{
    if (!currentDoc(error)) {
        return false;
    }
    std::shared_ptr<DocUndoStack> stack = pCore->projectManager()->undoStack();
    if (!stack) {
        error = QStringLiteral("no undo stack available");
        return false;
    }
    stack->redo();
    result[QStringLiteral("index")] = stack->index();
    result[QStringLiteral("count")] = stack->count();
    return true;
}

bool AiCommands::cmdUndoHistory(const QJsonObject &, QJsonObject &result, QString &error)
{
    if (!currentDoc(error)) {
        return false;
    }
    std::shared_ptr<DocUndoStack> stack = pCore->projectManager()->undoStack();
    if (!stack) {
        error = QStringLiteral("no undo stack available");
        return false;
    }
    QJsonArray entries;
    for (int i = 0; i < stack->count(); ++i) {
        QJsonObject entry;
        entry[QStringLiteral("index")] = i;
        entry[QStringLiteral("text")] = stack->text(i);
        entry[QStringLiteral("undone")] = i >= stack->index();
        entries << entry;
    }
    result[QStringLiteral("history")] = entries;
    result[QStringLiteral("index")] = stack->index();
    result[QStringLiteral("count")] = stack->count();
    return true;
}

// ===========================================================================
// Tool schemas
// ===========================================================================

namespace {

struct FieldSpec
{
    // A real constructor (rather than plain aggregate init) so a 3-element
    // {"name", "type", "doc"} list at each of the ~90 call sites below
    // binds required/extra to their defaults through overload resolution,
    // not brace-aggregate-init — which is what -Wmissing-field-initializers
    // warns about otherwise.
    FieldSpec(const char *name, const char *type, const char *doc, bool required = false, QJsonObject extra = QJsonObject())
        : name(name), type(type), doc(doc), required(required), extra(std::move(extra))
    {
    }

    const char *name;
    const char *type; ///< string, number, integer, boolean, object, array
    const char *doc;
    bool required;
    QJsonObject extra; ///< enum, properties, items, additionalProperties...
};

QJsonObject fieldSchema(const FieldSpec &field)
{
    QJsonObject schema = field.extra;
    if (field.type && *field.type) {
        schema[QStringLiteral("type")] = QString::fromLatin1(field.type);
    }
    if (field.doc && *field.doc) {
        schema[QStringLiteral("description")] = QString::fromUtf8(field.doc);
    }
    return schema;
}

QJsonObject toolSpec(const char *name, const char *doc, const QList<FieldSpec> &fields)
{
    QJsonObject properties;
    QJsonArray required;
    for (const FieldSpec &field : fields) {
        properties[QString::fromLatin1(field.name)] = fieldSchema(field);
        if (field.required) {
            required << QString::fromLatin1(field.name);
        }
    }
    QJsonObject schema;
    schema[QStringLiteral("type")] = QStringLiteral("object");
    schema[QStringLiteral("properties")] = properties;
    if (!required.isEmpty()) {
        schema[QStringLiteral("required")] = required;
    }
    QJsonObject tool;
    tool[QStringLiteral("name")] = QString::fromLatin1(name);
    tool[QStringLiteral("action")] = QString::fromLatin1(name);
    tool[QStringLiteral("description")] = QString::fromUtf8(doc);
    tool[QStringLiteral("inputSchema")] = schema;
    return tool;
}

QJsonObject arrayOf(const char *itemType)
{
    QJsonObject item;
    item[QStringLiteral("type")] = QString::fromLatin1(itemType);
    QJsonObject extra;
    extra[QStringLiteral("items")] = item;
    return extra;
}

QJsonObject arrayOfObjects()
{
    return arrayOf("object");
}

QJsonObject objectSchema()
{
    QJsonObject extra;
    extra[QStringLiteral("additionalProperties")] = true;
    return extra;
}

} // namespace

// Every FieldSpec{...} below deliberately omits the trailing `extra` member
// for readability (a plain field has no enum/items/etc to give) - that is
// exactly what -Wmissing-field-initializers warns about for an aggregate.
#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#endif

QJsonArray AiCommands::toolSpecs()
{
    QJsonArray tools;

    tools << toolSpec("capabilities", "List every action this instance understands, with its schema.", {});

    tools << toolSpec("batch",
                      "Run many commands in one call, in order. Each entry is a command object "
                      "({\"action\": ..., ...fields}); the reply carries one {ok, result|error} per "
                      "command. Stops at the first failure. Use this for anything beyond a couple of "
                      "edits.",
                      {{"commands", "array", "the commands to run", true, arrayOfObjects()}});

    tools << toolSpec("status", "Version, whether a project is open, and its fps/resolution.", {});

    tools << toolSpec(
        "project_new",
        "Create a new, empty project (one video and one audio track by default). Give width+height+fps to build "
        "a simplified custom profile (square pixels, progressive, Rec.709) matching e.g. an external tool's render "
        "output; give profile instead for an exact named Kdenlive profile id (e.g. \"atsc_1080p_25\"); give "
        "neither for the application default.",
        {{"width", "integer", "profile width in pixels"},
         {"height", "integer", "profile height in pixels"},
         {"fps", "number", "profile frame rate"},
         {"profile", "string", "an exact Kdenlive profile id, alternative to width/height/fps"}});

    tools << toolSpec("project_open", "Open a .kdenlive project file.", {{"path", "string", "path to the .kdenlive file", true}});

    tools << toolSpec("project_save",
                      "Save the current project. Without a path, saves to the project's existing file "
                      "(an error if it was never saved).",
                      {{"path", "string", "path to save to; creates or overwrites"}});

    tools << toolSpec("project_info", "The open project's url, fps, resolution, duration (frames) and modified flag.", {});

    tools << toolSpec("bin_add",
                      "Add one or more media files to the project bin. Waits until each clip is ready "
                      "(analysed), bounded by timeout_ms.",
                      {{"paths", "array", "absolute file paths to add", true, arrayOf("string")},
                       {"timeout_ms", "integer", "how long to wait for readiness (default 15000)"}});

    tools << toolSpec("bin_list", "Every clip in the project bin: id, name, type, duration (frames), path.", {});

    tools << toolSpec("bin_add_color",
                      "Add a solid color clip to the bin.",
                      {{"color", "string", "\"#RRGGBB\", \"#RRGGBBAA\" or Kdenlive's own \"0xRRGGBBAA\"", true},
                       {"duration", "integer", "length in frames"},
                       {"duration_seconds", "number", "length in seconds, instead of duration"},
                       {"name", "string", "clip name in the bin"}});

    tools << toolSpec(
        "bin_add_title",
        "Add a simple title card clip (centred text on a transparent background) to the bin.",
        {{"text", "string", "the text to show", true},
         {"duration", "integer", "length in frames"},
         {"duration_seconds", "number", "length in seconds, instead of duration"},
         {"name", "string", "clip name in the bin"},
         {"style", "object", "optional {font, font_size, color (\"r,g,b,a\")}", false, objectSchema()}});

    tools << toolSpec("timeline_list",
                      "Every track (id, name, audio/video, locked/muted) with its clips (id, bin id, "
                      "position, in, out, duration, name), plus compositions and guides.",
                      {});

    tools << toolSpec("track_add", "Add a track.",
                      {{"kind", "string", "\"audio\" or \"video\"", true},
                       {"name", "string", "track name"},
                       {"position", "integer", "track order position; end of the stack if omitted"}});

    tools << toolSpec("clip_insert",
                      "Insert a bin clip onto a track at a position. Fails if it would overlap another clip.",
                      {{"bin_id", "string", "id from bin_add / bin_list", true},
                       {"track_id", "integer", "id from timeline_list", true},
                       {"position", "integer", "frame to insert at"},
                       {"position_seconds", "number", "position in seconds, instead of position"}});

    tools << toolSpec("clip_move", "Move a timeline clip to a new track and/or position.",
                      {{"clip_id", "integer", "id from timeline_list / clip_insert", true},
                       {"track_id", "integer", "destination track id", true},
                       {"position", "integer", "destination frame"},
                       {"position_seconds", "number", "position in seconds, instead of position"}});

    tools << toolSpec("clip_cut", "Split a timeline clip in two at a frame position.",
                      {{"clip_id", "integer", "id of the clip to cut", true},
                       {"position", "integer", "frame to cut at (must be inside the clip)"},
                       {"position_seconds", "number", "position in seconds, instead of position"}});

    tools << toolSpec("clip_resize", "Trim a timeline clip's edge to a new absolute size.",
                      {{"clip_id", "integer", "id of the clip to resize", true},
                       {"size", "integer", "the new total length, in frames"},
                       {"size_seconds", "number", "size in seconds, instead of size"},
                       {"from_right", "boolean", "resize the right (out) edge; false resizes the left (in) edge. Default true."}});

    tools << toolSpec("clip_delete", "Delete one or more timeline clips (or compositions).",
                      {{"clip_ids", "array", "ids to delete", true, arrayOf("integer")}});

    tools << toolSpec("effect_list", "Available effect ids and names.", {{"filter", "string", "case-insensitive substring filter"}});

    tools << toolSpec("effect_add", "Add an effect to a timeline clip, optionally setting its parameters.",
                      {{"clip_id", "integer", "id of the clip", true},
                       {"effect_id", "string", "an id from effect_list", true},
                       {"params", "object", "parameter name -> value, applied after adding", false, objectSchema()}});

    tools << toolSpec("clip_effects", "The effects on a timeline clip, in stack order: row, effect_id, enabled.",
                      {{"clip_id", "integer", "id of the clip", true}});

    tools << toolSpec("effect_remove", "Remove one effect from a timeline clip by its row (from clip_effects).",
                      {{"clip_id", "integer", "id of the clip", true}, {"row", "integer", "row index from clip_effects", true}});

    tools << toolSpec("audio_fade",
                      "Set an audio clip's fade in and/or fade out length, using Kdenlive's own fadein/"
                      "fadeout effects. A length of 0 (or omitted) leaves that fade untouched.",
                      {{"clip_id", "integer", "id of the clip", true},
                       {"in_frames", "integer", "fade-in length in frames"},
                       {"in_seconds", "number", "fade-in length in seconds, instead of in_frames"},
                       {"out_frames", "integer", "fade-out length in frames"},
                       {"out_seconds", "number", "fade-out length in seconds, instead of out_frames"}});

    tools << toolSpec("clip_volume", "Set a clip's volume level in dB, using Kdenlive's built-in volume effect.",
                      {{"clip_id", "integer", "id of the clip", true}, {"db", "number", "gain in dB (-100..50)", true}});

    tools << toolSpec("composition_add",
                      "Add a composition (transition), e.g. a dissolve, at a position on a track. b_track is "
                      "where it is planted (the foreground); a_track is the background it composites against "
                      "— omit it for Kdenlive's own automatic choice (the next video track down).",
                      {{"type", "string", "a composition id from composition_list, e.g. \"dissolve\"; default \"dissolve\""},
                       {"b_track", "integer", "the track the composition is planted on", true},
                       {"a_track", "integer", "the background track id; omit for automatic"},
                       {"position", "integer", "frame to insert at"},
                       {"position_seconds", "number", "position in seconds, instead of position"},
                       {"duration", "integer", "length in frames"},
                       {"duration_seconds", "number", "length in seconds, instead of duration"}});

    tools << toolSpec("composition_list", "Available composition/transition ids and names.", {});

    tools << toolSpec("guide_add", "Add a guide (marker) on the timeline.",
                      {{"position", "integer", "frame position"},
                       {"position_seconds", "number", "position in seconds, instead of position"},
                       {"comment", "string", "guide text"}});

    tools << toolSpec("subtitle_add", "Add a subtitle entry.",
                      {{"start", "integer", "start frame"},
                       {"start_seconds", "number", "start in seconds, instead of start"},
                       {"end", "integer", "end frame"},
                       {"end_seconds", "number", "end in seconds, instead of end"},
                       {"text", "string", "subtitle text", true},
                       {"layer", "integer", "subtitle layer, default 0"}});

    tools << toolSpec("subtitle_list", "Every subtitle entry: layer, start, end (frames), text.", {});

    tools << toolSpec("monitor_seek", "Move the project monitor's playhead to a frame.",
                      {{"position", "integer", "frame position"}, {"position_seconds", "number", "position in seconds, instead of position"}});

    tools << toolSpec("frame_screenshot",
                      "Render a project-monitor frame through MLT and return it as a PNG image. Works on "
                      "a hidden display; this is not a screen grab.",
                      {{"position", "integer", "frame to render; current playhead position if omitted"},
                       {"position_seconds", "number", "position in seconds, instead of position"},
                       {"width", "integer", "scale the PNG to this width, keeping aspect"}});

    tools << toolSpec("render_presets", "Available render preset names.", {});

    tools << toolSpec("render_start", "Start a render job (runs kdenlive_render as a subprocess). Returns a job id to poll with render_status.",
                      {{"output_path", "string", "file to render to", true},
                       {"preset", "string", "a name from render_presets; default \"MP4-H264/AAC\""},
                       {"in", "integer", "in point, frames; project start if omitted"},
                       {"in_seconds", "number", "in point in seconds, instead of in"},
                       {"out", "integer", "out point, frames; project end if omitted"},
                       {"out_seconds", "number", "out point in seconds, instead of out"}});

    tools << toolSpec("render_status",
                      "Poll a render job: running/done, exit code, output path, error tail. progress is -1 "
                      "(unknown) while running and 100 once it has finished successfully — the renderer's own "
                      "frame-accurate progress reports back to the app over D-Bus, not to this tool.",
                      {{"job", "string", "a job id from render_start", true}});

    tools << toolSpec("undo", "Undo the last edit.", {});
    tools << toolSpec("redo", "Redo the last undone edit.", {});
    tools << toolSpec("undo_history", "The full undo stack: index, text, undone, for every entry.", {});

    return tools;
}

#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif
