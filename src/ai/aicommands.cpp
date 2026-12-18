/*
    SPDX-FileCopyrightText: 2026 James Belcher (fixstuff)

SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#include "aicommands.h"

#include "bin/bin.h"
#include "bin/bincommands.h"
#include "bin/clipcreator.hpp"
#include "bin/model/markerlistmodel.hpp"
#include "bin/model/subtitlemodel.hpp"
#include "bin/projectclip.h"
#include "bin/projectfolder.h"
#include "bin/projectitemmodel.h"
#include "core.h"
#include "definitions.h"
#include "doc/docundostack.hpp"
#include "doc/documentchecker.h"
#include "doc/kthumb.h"
#include "utils/qstringutils.h"
#include "doc/kdenlivedoc.h"
#include "mainwindow.h"
#include "jobs/filtertask.h"
#include "otio/otioexport.h"
#include "otio/otioimport.h"
#include "pythoninterfaces/speechtotextwhisper.h"
#include <opentimelineio/externalReference.h>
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

#include <QApplication>
#include <QBuffer>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QFontDatabase>
#include <QFontInfo>
#include <QDialog>
#include <QDomDocument>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QProcess>
#include <QProgressDialog>
#include <QSet>
#include <QTemporaryFile>
#include <QTemporaryDir>
#include <QTimer>
#include <QUuid>

#include <cmath>
#include <limits>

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

// project_new / project_open replace the open project. Kdenlive's
// ProjectManager::closeCurrentDocument asks "Save changes?" in a modal box
// whenever that project is modified — the normal state after any edit made
// through this channel — and nothing can click it. So unsaved changes are
// refused with a reason, or dropped deliberately with discard_changes: true
// (the project is marked unmodified first, so the box never opens).
bool mayReplaceProject(const QJsonObject &command, QString &error)
{
    // Kdenlive will not close a project while an asset panel task (a mask,
    // for instance) runs; the open or new would quietly not happen.
    if (pCore->window() && pCore->window()->hasRunningTask()) {
        error = QStringLiteral("a running task keeps the project open; wait for it to finish, then retry. Nothing was changed.");
        return false;
    }
    KdenliveDoc *doc = pCore->currentDoc();
    if (!doc || !doc->isModified()) {
        return true;
    }
    if (!command.value(QStringLiteral("discard_changes")).toBool(false)) {
        error = QStringLiteral("the open project has unsaved changes: project_save first, or pass discard_changes: true to drop them");
        return false;
    }
    doc->setModified(false);
    return true;
}

// Kdenlive asks "Auto-saved file exists. Do you want to recover now?" in a
// modal box when the project being opened (or the blank one being created)
// has a newer autosave — after a crash, or after an instance was killed —
// and answering "Do not recover" deletes it. Nothing can click that box, and
// the one command queue waits on it. So an autosave is reported and the
// caller decides: "recover" opens the autosave, "ignore" opens the saved file
// and leaves the autosave untouched for a person to recover later. Looking
// for it takes no lock and removes nothing.
bool checkAutosave(const QJsonObject &command, const QUrl &url, bool newFile, bool recoverAllowed, ProjectManager::Unattended &unattended,
                   QJsonObject &result, QString &error)
{
    const QString choice = command.value(QStringLiteral("autosave")).toString();
    if (!choice.isEmpty() && choice != QLatin1String("ignore") && !(recoverAllowed && choice == QLatin1String("recover"))) {
        error = recoverAllowed ? QStringLiteral("autosave must be \"recover\" or \"ignore\"")
                               : QStringLiteral("autosave must be \"ignore\" here (recover an unsaved project from Kdenlive itself)");
        return false;
    }
    const QStringList pending = ProjectManager::pendingAutosaves(url, newFile);
    if (pending.isEmpty() && choice == QLatin1String("recover")) {
        // Only an autosave no running Kdenlive holds can be recovered (an
        // open project's own is discarded with it, as Kdenlive does).
        error = QStringLiteral("%1 has no autosave newer than the saved file to recover. Nothing was changed.").arg(url.toLocalFile());
        return false;
    }
    if (!pending.isEmpty()) {
        if (choice.isEmpty()) {
            error = QStringLiteral("%1 has an autosave newer than the saved file (%2). Pass autosave: %3\"ignore\" to "
                                   "open the saved file and leave the autosave for later. Nothing was changed.")
                        .arg(newFile ? QStringLiteral("the unsaved new project") : url.toLocalFile(), pending.join(QStringLiteral(", ")),
                             recoverAllowed ? QStringLiteral("\"recover\" to open the autosave, or ") : QString());
            return false;
        }
        result[QStringLiteral("autosave_files")] = QJsonArray::fromStringList(pending);
        result[QStringLiteral("autosave")] = choice;
    }
    unattended.target = url;
    unattended.autosave = choice == QLatin1String("recover") ? ProjectManager::Unattended::Autosave::Recover : ProjectManager::Unattended::Autosave::Ignore;
    return true;
}

// A modal dialog's title and the text it shows, for an error or a warning.
QString dialogText(QWidget *modal)
{
    QStringList text;
    const QList<QLabel *> labels = modal->findChildren<QLabel *>();
    for (QLabel *label : labels) {
        if (label->isVisible() && !label->text().trimmed().isEmpty()) {
            text << label->text().trimmed();
        }
    }
    return QStringLiteral("\"%1\"%2").arg(modal->windowTitle(), text.isEmpty() ? QString() : QStringLiteral(" — ") + text.join(QStringLiteral(" ")));
}

// While a project command runs, every Kdenlive prompt on the way takes the
// recorded decision instead of opening a modal box (see ProjectManager::Unattended).
// The places that ask are many (the document validator alone has a dozen),
// so as a backstop any modal question that still appears is answered with
// Cancel (rejected) from inside its own event loop and reported. On the
// open path Cancel is the answer that changes nothing: don't convert, don't
// overwrite, don't open a backup. The one destructive answer, "Do not
// recover" an autosave, is never asked unattended (checkForBackupFile).
// The loading progress box is not a question and is left alone.
class UnattendedScope
{
public:
    UnattendedScope(ProjectManager *pm, ProjectManager::Unattended &state)
        : m_pm(pm)
        , m_state(state)
    {
        m_pm->setUnattended(&state);
        m_backstop.setInterval(50);
        QObject::connect(&m_backstop, &QTimer::timeout, [this]() { answerPrompt(); });
        m_backstop.start();
    }
    ~UnattendedScope() { m_pm->setUnattended(nullptr); }

private:
    void answerPrompt()
    {
        auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
        if (!dialog || qobject_cast<QProgressDialog *>(dialog) || !dialog->isVisible()) {
            return;
        }
        m_state.notAsked << QStringLiteral("Kdenlive asked %1; answered Cancel").arg(dialogText(dialog));
        dialog->reject();
    }

    ProjectManager *m_pm;
    ProjectManager::Unattended &m_state;
    QTimer m_backstop;
};

bool hasParameter(const std::shared_ptr<AssetParameterModel> &model, const QString &name)
{
    for (int row = 0; row < model->rowCount(); ++row) {
        if (model->data(model->index(row, 0), AssetParameterModel::NameRole).toString() == name) {
            return true;
        }
    }
    return false;
}

// Adds effectId to the ONE clip named, and returns that new effect row.
//
// TimelineModel::addClipEffect is not used: it applies to every clip in the
// target's group, so "fade the video half of an A/V clip" quietly added a
// fade to the audio half and then failed. Here the clip's own stack takes
// the effect (EffectStackModel::appendEffectWithUndo, the same call
// addClipEffect makes per clip), a refusal is an error with the reason, and
// the caller gets the exact row it added, so parameters land on it and not
// on an older row with the same effect id.
//
// params are checked against the new row before anything is pushed; an
// unknown name takes the effect back out and fails. On success the add is
// one undo entry; the caller then sets each parameter (one entry each).
std::shared_ptr<EffectItemModel> appendStackEffect(const std::shared_ptr<EffectStackModel> &stack, const QString &label, const QString &effectId,
                                                   const QStringList &paramNames, QString &error);

std::shared_ptr<EffectItemModel> appendClipEffect(const std::shared_ptr<TimelineItemModel> &timeline, int clipId, const QString &effectId,
                                                  const QStringList &paramNames, QString &error)
{
    std::shared_ptr<EffectStackModel> stack = timeline->getClipEffectStackModel(clipId);
    if (!stack) {
        error = QStringLiteral("clip %1 has no effect stack").arg(clipId);
        return nullptr;
    }
    const auto state = timeline->getClipState(clipId);
    if (EffectsRepository::get()->isTextEffect(effectId) && state.second != ClipType::Text) {
        error = QStringLiteral("%1 only applies to title clips").arg(effectId);
        return nullptr;
    }
    if (EffectsRepository::get()->isAudioEffect(effectId) && state.first == PlaylistState::VideoOnly) {
        error = QStringLiteral("clip %1 is video only; %2 is an audio effect").arg(clipId).arg(effectId);
        const int partner = timeline->getClipSplitPartner(clipId);
        if (partner > -1) {
            error += QStringLiteral(" — its audio is clip %1").arg(partner);
        }
        return nullptr;
    }
    return appendStackEffect(stack, QStringLiteral("clip %1").arg(clipId), effectId, paramNames, error);
}

// The add itself, on any effect stack (a clip's, a track's, the master's):
// one undo entry, the exact new row back, unknown param names refused.
std::shared_ptr<EffectItemModel> appendStackEffect(const std::shared_ptr<EffectStackModel> &stack, const QString &label, const QString &effectId,
                                                   const QStringList &paramNames, QString &error)
{
    QSet<int> before;
    for (int row = 0; row < stack->rowCount(); ++row) {
        if (auto item = stack->getEffectStackRow(row)) {
            before.insert(item->getId());
        }
    }
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    if (!stack->appendEffectWithUndo(effectId, undo, redo).first) {
        error = QStringLiteral("%1 refused %2 (a unique effect already on it, a master-only effect, or the wrong kind of item)").arg(label, effectId);
        return nullptr;
    }
    std::shared_ptr<EffectItemModel> added;
    for (int row = 0; row < stack->rowCount() && !added; ++row) {
        auto item = stack->getEffectStackRow(row);
        if (item && !before.contains(item->getId())) {
            added = std::dynamic_pointer_cast<EffectItemModel>(item);
        }
    }
    if (!added) {
        undo();
        error = QStringLiteral("added %1 but could not find its row").arg(effectId);
        return nullptr;
    }
    for (const QString &name : paramNames) {
        if (!hasParameter(added, name)) {
            undo();
            error = QStringLiteral("%1 has no parameter \"%2\"").arg(effectId, name);
            return nullptr;
        }
    }
    pCore->pushUndo(undo, redo, QStringLiteral("Add effect ") + EffectsRepository::get()->getName(effectId));
    return added;
}

// ---------------------------------------------------------------------------
// Asset parameters: reading, setting and keyframing the parameters of any
// AssetParameterModel (a clip effect today; a composition is the same model).
//
// Values are the MLT values, the same ones effect_add's params take. The
// effect XML gives min/max in the UI's display units (MLT value × factor) but
// default in MLT units, so min/max are divided by the factor and everything
// reported is in one unit.
//
// Keyframe frames are relative to the item's first frame (0 = the clip's first
// frame on the timeline). Kdenlive stores them in the source clip's time —
// offset by the clip's in point — unless the parameter is marked relative
// (KeyframeModel::parseAnimProperty), so the offset is added and taken off here.
// ---------------------------------------------------------------------------

QModelIndex paramIndex(const std::shared_ptr<AssetParameterModel> &model, const QString &name)
{
    for (int row = 0; row < model->rowCount(); ++row) {
        const QModelIndex idx = model->index(row, 0);
        if (model->data(idx, AssetParameterModel::NameRole).toString() == name) {
            return idx;
        }
    }
    return {};
}

ParamType paramType(const std::shared_ptr<AssetParameterModel> &model, const QModelIndex &idx)
{
    return model->data(idx, AssetParameterModel::TypeRole).value<ParamType>();
}

QString paramTypeName(ParamType type)
{
    switch (type) {
    case ParamType::Double:
        return QStringLiteral("double");
    case ParamType::List:
    case ParamType::ListWithDependency:
        return QStringLiteral("list");
    case ParamType::UrlList:
        return QStringLiteral("urllist");
    case ParamType::Bool:
        return QStringLiteral("bool");
    case ParamType::Switch:
        return QStringLiteral("switch");
    case ParamType::EffectButtons:
        return QStringLiteral("buttons");
    case ParamType::MultiSwitch:
        return QStringLiteral("multiswitch");
    case ParamType::AnimatedRect:
        return QStringLiteral("rect");
    case ParamType::AnimatedFakeRect:
        return QStringLiteral("fakerect_animated");
    case ParamType::FakeRect:
        return QStringLiteral("fakerect");
    case ParamType::AnimatedPoint:
        return QStringLiteral("point_animated");
    case ParamType::Point:
        return QStringLiteral("point");
    case ParamType::AnimatedFakePoint:
        return QStringLiteral("fakepoint_animated");
    case ParamType::FakePoint:
        return QStringLiteral("fakepoint");
    case ParamType::Geometry:
        return QStringLiteral("geometry");
    case ParamType::KeyframeParam:
        return QStringLiteral("number_animated");
    case ParamType::Color:
        return QStringLiteral("color");
    case ParamType::FixedColor:
        return QStringLiteral("color_fixed");
    case ParamType::ColorWheel:
        return QStringLiteral("colorwheel");
    case ParamType::Position:
        return QStringLiteral("position");
    case ParamType::Curve:
        return QStringLiteral("curve");
    case ParamType::Bezier_spline:
        return QStringLiteral("bezier_spline");
    case ParamType::Roto_spline:
        return QStringLiteral("roto_spline");
    case ParamType::Wipe:
        return QStringLiteral("wipe");
    case ParamType::Url:
        return QStringLiteral("url");
    case ParamType::Keywords:
        return QStringLiteral("keywords");
    case ParamType::Fontfamily:
        return QStringLiteral("font");
    case ParamType::Filterjob:
        return QStringLiteral("filterjob");
    case ParamType::Readonly:
        return QStringLiteral("readonly");
    case ParamType::Hidden:
        return QStringLiteral("hidden");
    case ParamType::Unknown:
        break;
    }
    return QStringLiteral("unknown");
}

// Types whose value is one plain string or number this channel can write.
// The fake rects/points spread one widget over several MLT properties, the
// roto spline is a JSON path, and the rest are UI-only or computed — those are
// refused by name rather than half-written.
bool paramSettable(ParamType type)
{
    switch (type) {
    case ParamType::Double:
    case ParamType::List:
    case ParamType::ListWithDependency:
    case ParamType::UrlList:
    case ParamType::Bool:
    case ParamType::Switch:
    case ParamType::AnimatedRect:
    case ParamType::AnimatedPoint:
    case ParamType::Point:
    case ParamType::Geometry:
    case ParamType::KeyframeParam:
    case ParamType::Color:
    case ParamType::FixedColor:
    case ParamType::Position:
    case ParamType::Curve:
    case ParamType::Bezier_spline:
    case ParamType::Wipe:
    case ParamType::Url:
    case ParamType::Keywords:
    case ParamType::Fontfamily:
    case ParamType::Roto_spline:
    case ParamType::FakePoint:
    case ParamType::AnimatedFakePoint:
    case ParamType::FakeRect:
    case ParamType::AnimatedFakeRect:
        return true;
    default:
        return false;
    }
}

// The types whose keyframes this channel writes: one number, or one string
// per keyframe (a rect "x y w h opacity", a point "x y", a color).
bool paramKeyframable(ParamType type)
{
    return type == ParamType::KeyframeParam || type == ParamType::AnimatedRect || type == ParamType::AnimatedPoint || type == ParamType::Color ||
        type == ParamType::Roto_spline || type == ParamType::AnimatedFakePoint || type == ParamType::AnimatedFakeRect;
}

bool paramIsNumber(ParamType type)
{
    return type == ParamType::Double || type == ParamType::KeyframeParam;
}

// Kdenlive's own keyframe types (KeyframeType::KeyframeEnum), by the names the
// tools use. Only these: the keyframe editor shows no others.
const QList<QPair<QString, mlt_keyframe_type>> &keyframeTypes()
{
    static const QList<QPair<QString, mlt_keyframe_type>> types = {
        {QStringLiteral("linear"), mlt_keyframe_linear},
        {QStringLiteral("discrete"), mlt_keyframe_discrete},
        {QStringLiteral("smooth"), mlt_keyframe_smooth},
        {QStringLiteral("smooth_natural"), mlt_keyframe_smooth_natural},
        {QStringLiteral("bounce_in"), mlt_keyframe_bounce_in},
        {QStringLiteral("bounce_out"), mlt_keyframe_bounce_out},
        {QStringLiteral("cubic_in"), mlt_keyframe_cubic_in},
        {QStringLiteral("cubic_out"), mlt_keyframe_cubic_out},
        {QStringLiteral("exponential_in"), mlt_keyframe_exponential_in},
        {QStringLiteral("exponential_out"), mlt_keyframe_exponential_out},
        {QStringLiteral("circular_in"), mlt_keyframe_circular_in},
        {QStringLiteral("circular_out"), mlt_keyframe_circular_out},
        {QStringLiteral("elastic_in"), mlt_keyframe_elastic_in},
        {QStringLiteral("elastic_out"), mlt_keyframe_elastic_out},
    };
    return types;
}

QString keyframeTypeName(mlt_keyframe_type type)
{
    for (const auto &entry : keyframeTypes()) {
        if (entry.second == type) {
            return entry.first;
        }
    }
    return QStringLiteral("mlt_%1").arg(int(type));
}

QStringList keyframeTypeNames()
{
    QStringList names;
    for (const auto &entry : keyframeTypes()) {
        names << entry.first;
    }
    return names;
}

// The frame Kdenlive's animation string counts from: the clip's in point, or 0
// for a parameter marked relative.
int keyframeBase(const std::shared_ptr<AssetParameterModel> &model, const QModelIndex &idx)
{
    if (model->data(idx, AssetParameterModel::RelativePosRole).toBool()) {
        return 0;
    }
    return model->data(idx, AssetParameterModel::ParentInRole).toInt();
}

// min/max in MLT units, or false when the XML gives none (or a %width-style
// one that does not parse as a number).
bool paramRange(const std::shared_ptr<AssetParameterModel> &model, const QModelIndex &idx, double &min, double &max)
{
    bool okMin = false;
    bool okMax = false;
    const double factor = model->data(idx, AssetParameterModel::FactorRole).toDouble();
    min = model->data(idx, AssetParameterModel::MinRole).toDouble(&okMin);
    max = model->data(idx, AssetParameterModel::MaxRole).toDouble(&okMax);
    if (!okMin || !okMax || min >= max) {
        return false;
    }
    if (factor > 0) {
        min /= factor;
        max /= factor;
    }
    return true;
}

// The rotoscoping spline (a drawn mask). Kdenlive keeps it as JSON: a map
// of zero-padded absolute frame -> list of Bezier points, each
// [handle1, point, handle2] in 0..1 frame coordinates
// (KeyframeModel::getRotoProperty, RotoHelper::getSpline). The tools take a
// polygon in pixels, [[x, y], ...], with sharp corners (handles on the point).
bool rotoPolygon(const QJsonValue &value, QJsonArray &spline, QString &error)
{
    const QSize frame = pCore->getCurrentFrameSize();
    const QJsonArray points = value.toArray();
    if (points.size() < 3) {
        error = QStringLiteral("a mask is a polygon: at least three [x, y] points in pixels");
        return false;
    }
    for (const QJsonValue &pv : points) {
        const QJsonArray xy = pv.toArray();
        if (xy.size() != 2 || !xy.at(0).isDouble() || !xy.at(1).isDouble()) {
            error = QStringLiteral("every mask point is [x, y] in pixels");
            return false;
        }
        const QJsonArray p{xy.at(0).toDouble() / frame.width(), xy.at(1).toDouble() / frame.height()};
        spline << QJsonArray{p, p, p};
    }
    return true;
}

QJsonArray rotoPoints(const QJsonValue &spline)
{
    const QSize frame = pCore->getCurrentFrameSize();
    QJsonArray points;
    for (const QJsonValue &bp : spline.toArray()) {
        const QJsonArray triple = bp.toArray();
        if (triple.size() == 3) {
            const QJsonArray p = triple.at(1).toArray();
            points << QJsonArray{qRound(p.at(0).toDouble() * frame.width()), qRound(p.at(1).toDouble() * frame.height())};
        }
    }
    return points;
}

QString rotoFrameKey(const std::shared_ptr<AssetParameterModel> &model, const QModelIndex &idx, int frame)
{
    const int in = model->data(idx, AssetParameterModel::ParentInRole).toInt();
    const int out = in + model->data(idx, AssetParameterModel::ParentDurationRole).toInt();
    return QString::number(frame).rightJustified(int(log10(double(qMax(out, 1)))) + 1, QLatin1Char('0'));
}

QJsonArray readRotoKeyframes(const std::shared_ptr<AssetParameterModel> &model, const QModelIndex &idx)
{
    QJsonArray out;
    const QString name = model->data(idx, AssetParameterModel::NameRole).toString();
    const QJsonDocument doc = QJsonDocument::fromJson(model->getParam(name).toUtf8());
    const int base = keyframeBase(model, idx);
    if (doc.isArray()) {
        out << QJsonObject{{QStringLiteral("frame"), 0}, {QStringLiteral("value"), rotoPoints(doc.array())}, {QStringLiteral("type"), QStringLiteral("linear")}};
    } else if (doc.isObject()) {
        const QJsonObject map = doc.object();
        QList<int> frames;
        for (auto it = map.constBegin(); it != map.constEnd(); ++it) {
            frames << it.key().toInt();
        }
        std::sort(frames.begin(), frames.end());
        for (int f : std::as_const(frames)) {
            QJsonValue v;
            for (auto it = map.constBegin(); it != map.constEnd(); ++it) {
                if (it.key().toInt() == f) {
                    v = it.value();
                }
            }
            out << QJsonObject{{QStringLiteral("frame"), f - base}, {QStringLiteral("value"), rotoPoints(v)}, {QStringLiteral("type"), QStringLiteral("linear")}};
        }
    }
    return out;
}

bool buildRoto(const std::shared_ptr<AssetParameterModel> &model, const QModelIndex &idx, const QList<std::pair<int, QJsonValue>> &keys, QString &anim,
               QString &error)
{
    const int base = keyframeBase(model, idx);
    const int duration = model->data(idx, AssetParameterModel::ParentDurationRole).toInt();
    QJsonObject map;
    for (const auto &key : keys) {
        if (key.first < 0 || (duration > 0 && key.first >= duration)) {
            error = QStringLiteral("keyframe at frame %1 is outside the item (frames 0 to %2)").arg(key.first).arg(duration - 1);
            return false;
        }
        QJsonArray spline;
        if (!rotoPolygon(key.second, spline, error)) {
            error = QStringLiteral("keyframe at frame %1: %2").arg(key.first).arg(error);
            return false;
        }
        const QString frameKey = rotoFrameKey(model, idx, base + key.first);
        if (map.contains(frameKey)) {
            error = QStringLiteral("two keyframes at frame %1").arg(key.first);
            return false;
        }
        map.insert(frameKey, spline);
    }
    anim = QString::fromUtf8(QJsonDocument(map).toJson(QJsonDocument::Compact));
    return true;
}

// The keyframes an animated parameter holds, frames relative to the item.
// A fixed value is one keyframe at frame 0, as Kdenlive's keyframe editor
// shows it — whether stored as "0=1" (Kdenlive's own default) or as a plain
// "1" (MLT's constant, what effect_set writes).
QJsonArray readKeyframes(const std::shared_ptr<AssetParameterModel> &model, const QModelIndex &idx)
{
    if (paramType(model, idx) == ParamType::Roto_spline) {
        return readRotoKeyframes(model, idx);
    }
    QJsonArray out;
    const QString name = model->data(idx, AssetParameterModel::NameRole).toString();
    const QString anim = model->getParam(name);
    const ParamType type = paramType(model, idx);
    if (!anim.contains(QLatin1Char('='))) {
        QJsonObject key;
        key[QStringLiteral("frame")] = 0;
        bool ok = false;
        const double number = anim.toDouble(&ok);
        key[QStringLiteral("value")] = paramIsNumber(type) && ok ? QJsonValue(number) : QJsonValue(anim);
        key[QStringLiteral("type")] = keyframeTypeName(mlt_keyframe_linear);
        out << key;
        return out;
    }
    const int base = keyframeBase(model, idx);
    const int length = base + model->data(idx, AssetParameterModel::ParentDurationRole).toInt();
    Mlt::Properties props;
    model->passProperties(props);
    props.set("key", anim.toUtf8().constData());
    // A query with a length is what makes MLT parse the string.
    (void)props.anim_get_double("key", 0, length);
    Mlt::Animation animation = props.get_animation("key");
    if (!animation.is_valid()) {
        return out;
    }
    for (int i = 0; i < animation.key_count(); ++i) {
        int frame = 0;
        mlt_keyframe_type kfType = mlt_keyframe_linear;
        animation.key_get(i, frame, kfType);
        QJsonObject key;
        key[QStringLiteral("frame")] = frame - base;
        if (paramIsNumber(type)) {
            key[QStringLiteral("value")] = props.anim_get_double("key", frame, length);
        } else {
            key[QStringLiteral("value")] = QString::fromUtf8(props.anim_get("key", frame, length));
        }
        key[QStringLiteral("type")] = keyframeTypeName(kfType);
        out << key;
    }
    return out;
}

QJsonObject describeParam(const std::shared_ptr<AssetParameterModel> &model, const QModelIndex &idx)
{
    const ParamType type = paramType(model, idx);
    const QString name = model->data(idx, AssetParameterModel::NameRole).toString();
    QJsonObject entry;
    entry[QStringLiteral("name")] = name;
    entry[QStringLiteral("label")] = model->data(idx, Qt::DisplayRole).toString();
    entry[QStringLiteral("type")] = paramTypeName(type);
    entry[QStringLiteral("settable")] = paramSettable(type);
    entry[QStringLiteral("keyframable")] = paramKeyframable(type);
    // An animated parameter's value is its value at the item's first frame;
    // "animated" says whether it changes, and "keyframes" says how.
    if (paramKeyframable(type)) {
        const QJsonArray keys = readKeyframes(model, idx);
        entry[QStringLiteral("keyframes")] = keys;
        entry[QStringLiteral("animated")] = keys.size() > 1;
        if (!keys.isEmpty()) {
            entry[QStringLiteral("value")] = keys.first().toObject().value(QStringLiteral("value"));
        }
    } else {
        const QString value = model->getParam(name);
        bool ok = false;
        const double number = value.toDouble(&ok);
        entry[QStringLiteral("value")] = paramIsNumber(type) && ok ? QJsonValue(number) : QJsonValue(value);
    }
    if (paramIsNumber(type)) {
        double min = 0;
        double max = 0;
        if (paramRange(model, idx, min, max)) {
            entry[QStringLiteral("min")] = min;
            entry[QStringLiteral("max")] = max;
        }
        bool ok = false;
        const double def = model->data(idx, AssetParameterModel::DefaultRole).toDouble(&ok);
        if (ok) {
            entry[QStringLiteral("default")] = def;
        }
        const double factor = model->data(idx, AssetParameterModel::FactorRole).toDouble();
        if (factor > 0 && !qFuzzyCompare(factor, 1.0)) {
            entry[QStringLiteral("display_factor")] = factor;
        }
        const QString suffix = model->data(idx, AssetParameterModel::SuffixRole).toString();
        if (!suffix.isEmpty()) {
            entry[QStringLiteral("display_suffix")] = suffix;
        }
    } else {
        const QString def = model->data(idx, AssetParameterModel::DefaultRole).toString();
        if (!def.isEmpty()) {
            entry[QStringLiteral("default")] = def;
        }
    }
    if (type == ParamType::List || type == ParamType::ListWithDependency) {
        const QStringList values = model->data(idx, AssetParameterModel::ListValuesRole).toStringList();
        const QStringList names = model->data(idx, AssetParameterModel::ListNamesRole).toStringList();
        QJsonArray choices;
        for (int i = 0; i < values.size(); ++i) {
            QJsonObject choice;
            choice[QStringLiteral("value")] = values.at(i);
            if (i < names.size() && !names.at(i).isEmpty()) {
                choice[QStringLiteral("label")] = names.at(i);
            }
            choices << choice;
        }
        entry[QStringLiteral("choices")] = choices;
    }
    return entry;
}

// One value checked against its parameter and turned into the MLT string.
bool paramValueToMlt(const std::shared_ptr<AssetParameterModel> &model, const QModelIndex &idx, const QJsonValue &value, QString &out, QString &error)
{
    const ParamType type = paramType(model, idx);
    const QString name = model->data(idx, AssetParameterModel::NameRole).toString();
    if (type == ParamType::Roto_spline) {
        // One fixed mask: a single keyframe at the item's first frame.
        return buildRoto(model, idx, {{0, value}}, out, error);
    }
    if (paramIsNumber(type)) {
        if (!value.isDouble() || !std::isfinite(value.toDouble())) {
            error = QStringLiteral("%1 takes a number").arg(name);
            return false;
        }
        const double number = value.toDouble();
        double min = 0;
        double max = 0;
        if (paramRange(model, idx, min, max) && (number < min - 1e-9 || number > max + 1e-9)) {
            error = QStringLiteral("%1 must be from %2 to %3, got %4").arg(name).arg(min).arg(max).arg(number);
            return false;
        }
        out = QString::number(number, 'g', 12);
        return true;
    }
    if (type == ParamType::Bool) {
        if (value.isBool()) {
            out = value.toBool() ? QStringLiteral("1") : QStringLiteral("0");
            return true;
        }
        if (value.isDouble() && (value.toInt() == 0 || value.toInt() == 1)) {
            out = QString::number(value.toInt());
            return true;
        }
        error = QStringLiteral("%1 takes true or false").arg(name);
        return false;
    }
    if (value.isDouble()) {
        out = QString::number(value.toDouble(), 'g', 12);
    } else if (value.isString()) {
        out = value.toString();
    } else if (value.isBool()) {
        out = value.toBool() ? QStringLiteral("1") : QStringLiteral("0");
    } else {
        error = QStringLiteral("%1 takes a string or a number").arg(name);
        return false;
    }
    if (type == ParamType::List || type == ParamType::ListWithDependency) {
        const QStringList values = model->data(idx, AssetParameterModel::ListValuesRole).toStringList();
        if (!values.isEmpty() && !values.contains(out)) {
            error = QStringLiteral("%1 must be one of: %2").arg(name, values.join(QStringLiteral(", ")));
            return false;
        }
    }
    if ((type == ParamType::Color || type == ParamType::FixedColor) && out.startsWith(QLatin1Char('#'))) {
        out = normalizeColor(out);
    }
    return true;
}

// Every name in params checked before anything is written, then all of them
// written as one undo step (AssetUpdateCommand: the effect stack's own
// "update parameters" command, which also refreshes the keyframe model).
bool setParamsUndoable(const std::shared_ptr<AssetParameterModel> &model, const QJsonObject &params, QJsonArray &changed, QString &error)
{
    if (params.isEmpty()) {
        error = QStringLiteral("params is empty");
        return false;
    }
    QVector<QPair<QString, QVariant>> values;
    for (auto it = params.constBegin(); it != params.constEnd(); ++it) {
        const QModelIndex idx = paramIndex(model, it.key());
        if (!idx.isValid()) {
            error = QStringLiteral("no parameter \"%1\"; effect_params lists them").arg(it.key());
            return false;
        }
        const ParamType type = paramType(model, idx);
        if (!paramSettable(type)) {
            error = QStringLiteral("parameter \"%1\" (%2) cannot be set over MCP").arg(it.key(), paramTypeName(type));
            return false;
        }
        QString mlt;
        if (!paramValueToMlt(model, idx, it.value(), mlt, error)) {
            return false;
        }
        values.append({it.key(), mlt});
        changed << it.key();
    }
    pCore->pushUndo(new AssetUpdateCommand(model, values));
    return true;
}

struct KeyIn
{
    int frame;
    QJsonValue value;
    mlt_keyframe_type type;
};

// The animation string for keys (frames relative to the item, sorted, unique,
// checked), written the way KeyframeModel::getAnimProperty writes its own.
bool buildAnimation(const std::shared_ptr<AssetParameterModel> &model, const QModelIndex &idx, QList<KeyIn> keys, QString &anim, QString &error)
{
    if (paramType(model, idx) == ParamType::Roto_spline) {
        // Masks move straight between keyframes (the rotoscoping filter
        // interpolates the points); the keyframe type is not used.
        QList<std::pair<int, QJsonValue>> masks;
        for (const KeyIn &key : keys) {
            masks.append({key.frame, key.value});
        }
        return buildRoto(model, idx, masks, anim, error);
    }
    const ParamType type = paramType(model, idx);
    const QString name = model->data(idx, AssetParameterModel::NameRole).toString();
    const int base = keyframeBase(model, idx);
    const int duration = model->data(idx, AssetParameterModel::ParentDurationRole).toInt();
    std::sort(keys.begin(), keys.end(), [](const KeyIn &a, const KeyIn &b) { return a.frame < b.frame; });
    for (int i = 0; i < keys.size(); ++i) {
        if (keys.at(i).frame < 0 || (duration > 0 && keys.at(i).frame >= duration)) {
            error = QStringLiteral("keyframe at frame %1 is outside the item (frames 0 to %2)").arg(keys.at(i).frame).arg(duration - 1);
            return false;
        }
        if (i > 0 && keys.at(i).frame == keys.at(i - 1).frame) {
            error = QStringLiteral("two keyframes at frame %1").arg(keys.at(i).frame);
            return false;
        }
    }
    Mlt::Properties props;
    model->passProperties(props);
    for (const KeyIn &key : keys) {
        QString mlt;
        if (!paramValueToMlt(model, idx, key.value, mlt, error)) {
            error = QStringLiteral("keyframe at frame %1: %2").arg(key.frame).arg(error);
            return false;
        }
        if (paramIsNumber(type)) {
            props.anim_set("key", mlt.toDouble(), base + key.frame);
        } else {
            props.anim_set("key", mlt.toUtf8().constData(), base + key.frame);
        }
    }
    std::unique_ptr<Mlt::Animation> animation(props.get_anim("key"));
    if (!animation || !animation->is_valid() || animation->key_count() != keys.size()) {
        error = QStringLiteral("MLT did not take the keyframes for %1").arg(name);
        return false;
    }
    for (int i = 0; i < keys.size(); ++i) {
        animation->key_set_type(i, keys.at(i).type);
    }
    char *cut = animation->serialize_cut();
    anim = QString::fromUtf8(cut);
    free(cut);
    return true;
}

// ---------------------------------------------------------------------------
// Titles: the kdenlivetitle XML that Kdenlive's title editor writes
// (TitleDocument::xml) and MLT's kdenlivetitle producer renders. Text items
// are measured here with the same font, so box-width/box-height — what the
// producer aligns each line inside — are right, and a centred item really
// sits in the middle of the frame.
// ---------------------------------------------------------------------------

// "#RRGGBB" / "#RRGGBBAA" (alpha last, as elsewhere in these tools) or
// "r,g,b[,a]" -> the title format "r,g,b,a".
bool titleColor(const QJsonValue &value, const QString &field, QString &out, QString &error)
{
    const QString text = value.toString().trimmed();
    if (text.contains(QLatin1Char(','))) {
        const QStringList parts = text.split(QLatin1Char(','));
        bool ok = parts.size() == 3 || parts.size() == 4;
        QStringList clean;
        for (const QString &part : parts) {
            bool partOk = false;
            const int v = part.trimmed().toInt(&partOk);
            ok = ok && partOk && v >= 0 && v <= 255;
            clean << QString::number(v);
        }
        if (ok) {
            if (clean.size() == 3) {
                clean << QStringLiteral("255");
            }
            out = clean.join(QLatin1Char(','));
            return true;
        }
    } else if (text.startsWith(QLatin1Char('#')) && (text.size() == 7 || text.size() == 9)) {
        bool ok = true;
        QList<int> c;
        for (int i = 1; i < text.size(); i += 2) {
            bool partOk = false;
            c << text.mid(i, 2).toInt(&partOk, 16);
            ok = ok && partOk;
        }
        if (ok) {
            out = QStringLiteral("%1,%2,%3,%4").arg(c.at(0)).arg(c.at(1)).arg(c.at(2)).arg(c.size() == 4 ? c.at(3) : 255);
            return true;
        }
    }
    error = QStringLiteral("%1 must be \"#RRGGBB\", \"#RRGGBBAA\" or \"r,g,b[,a]\", got \"%2\"").arg(field, text);
    return false;
}

QString xmlAttr(const QString &value)
{
    return value.toHtmlEscaped();
}

// One text item. Placement: x/y put the text box's top-left corner there;
// without them the box is placed by h (left|center|right) and v
// (top|center|bottom) with margin pixels from the frame's edge.
bool titleTextItem(const QJsonObject &item, const QSize &frame, int z, QString &xml, QString &error)
{
    const QString text = item.value(QStringLiteral("text")).toString();
    if (text.isEmpty()) {
        error = QStringLiteral("a text item needs text");
        return false;
    }
    QString family;
    if (item.contains(QStringLiteral("font"))) {
        family = item.value(QStringLiteral("font")).toString();
        // The font must resolve to itself, the same test DocumentChecker
        // applies on open (QFontInfo(QFont(name)).family() == name). One that
        // does not makes every later project_open stop on the modal "missing
        // items" dialog (seen 2026-10-01), so it is refused here.
        const QString resolved = QFontInfo(QFont(family)).family();
        if (resolved != family) {
            error = QStringLiteral("font not installed: %1 (it would fall back to \"%2\")").arg(family, resolved);
            return false;
        }
    } else {
        family = QFontInfo(QFontDatabase::systemFont(QFontDatabase::GeneralFont)).family();
    }
    const int size = item.value(QStringLiteral("size")).toInt(64);
    if (size < 4 || size > 2000) {
        error = QStringLiteral("size must be from 4 to 2000 pixels");
        return false;
    }
    // Qt 6 weights (QFont::Weight): 400 normal, 700 bold. Kdenlive built on
    // Qt 6 writes these, and MLT's producer passes the number to QFont as is.
    int weight = 400;
    const QJsonValue w = item.value(QStringLiteral("weight"));
    if (w.isString()) {
        const QString name = w.toString();
        if (name == QLatin1String("bold")) {
            weight = 700;
        } else if (name != QLatin1String("normal")) {
            error = QStringLiteral("weight must be \"normal\", \"bold\" or a number from 100 to 900");
            return false;
        }
    } else if (w.isDouble()) {
        weight = w.toInt();
        if (weight < 100 || weight > 900) {
            error = QStringLiteral("weight must be \"normal\", \"bold\" or a number from 100 to 900");
            return false;
        }
    }
    const bool italic = item.value(QStringLiteral("italic")).toBool(false);
    const bool underline = item.value(QStringLiteral("underline")).toBool(false);
    QString color = QStringLiteral("255,255,255,255");
    if (item.contains(QStringLiteral("color")) && !titleColor(item.value(QStringLiteral("color")), QStringLiteral("color"), color, error)) {
        return false;
    }
    const QString align = item.value(QStringLiteral("align")).toString(QStringLiteral("center"));
    int alignment = 0;
    if (align == QLatin1String("left")) {
        alignment = int(Qt::AlignLeft);
    } else if (align == QLatin1String("center")) {
        alignment = int(Qt::AlignHCenter);
    } else if (align == QLatin1String("right")) {
        alignment = int(Qt::AlignRight);
    } else {
        error = QStringLiteral("align must be left, center or right");
        return false;
    }
    const int letterSpacing = item.value(QStringLiteral("letter_spacing")).toInt(0);
    const int lineSpacing = item.value(QStringLiteral("line_spacing")).toInt(0);

    QFont font(family);
    font.setPixelSize(size);
    font.setWeight(QFont::Weight(weight));
    font.setItalic(italic);
    font.setUnderline(underline);
    font.setLetterSpacing(QFont::AbsoluteSpacing, letterSpacing);
    const QFontMetricsF metrics(font);
    const QStringList lines = text.split(QLatin1Char('\n'));
    double boxWidth = 0;
    for (const QString &line : lines) {
        boxWidth = qMax(boxWidth, metrics.horizontalAdvance(line));
    }
    const double boxHeight = lines.size() * metrics.lineSpacing() + (lines.size() - 1) * lineSpacing;

    double x = 0;
    double y = 0;
    if (item.contains(QStringLiteral("x")) || item.contains(QStringLiteral("y"))) {
        x = item.value(QStringLiteral("x")).toDouble();
        y = item.value(QStringLiteral("y")).toDouble();
    } else {
        const int margin = item.value(QStringLiteral("margin")).toInt(frame.height() / 12);
        const QString h = item.value(QStringLiteral("h")).toString(QStringLiteral("center"));
        const QString v = item.value(QStringLiteral("v")).toString(QStringLiteral("center"));
        if (h == QLatin1String("left")) {
            x = margin;
        } else if (h == QLatin1String("center")) {
            x = (frame.width() - boxWidth) / 2;
        } else if (h == QLatin1String("right")) {
            x = frame.width() - margin - boxWidth;
        } else {
            error = QStringLiteral("h must be left, center or right");
            return false;
        }
        if (v == QLatin1String("top")) {
            y = margin;
        } else if (v == QLatin1String("center")) {
            y = (frame.height() - boxHeight) / 2;
        } else if (v == QLatin1String("bottom")) {
            y = frame.height() - margin - boxHeight;
        } else {
            error = QStringLiteral("v must be top, center or bottom");
            return false;
        }
    }

    QString extra;
    const QJsonObject outline = item.value(QStringLiteral("outline")).toObject();
    if (!outline.isEmpty()) {
        QString outlineColor = QStringLiteral("0,0,0,255");
        if (outline.contains(QStringLiteral("color")) && !titleColor(outline.value(QStringLiteral("color")), QStringLiteral("outline.color"), outlineColor, error)) {
            return false;
        }
        const double width = outline.value(QStringLiteral("width")).toDouble(3);
        extra += QStringLiteral(" font-outline=\"%1\" font-outline-color=\"%2\"").arg(width).arg(outlineColor);
    } else {
        extra += QStringLiteral(" font-outline=\"0\" font-outline-color=\"0,0,0,255\"");
    }
    const QJsonObject shadow = item.value(QStringLiteral("shadow")).toObject();
    if (!shadow.isEmpty()) {
        QString shadowColor = QStringLiteral("0,0,0,180");
        if (shadow.contains(QStringLiteral("color")) && !titleColor(shadow.value(QStringLiteral("color")), QStringLiteral("shadow.color"), shadowColor, error)) {
            return false;
        }
        const QStringList c = shadowColor.split(QLatin1Char(','));
        const QColor qc(c.at(0).toInt(), c.at(1).toInt(), c.at(2).toInt(), c.at(3).toInt());
        // MyTextItem::shadowInfo: enabled;#AARRGGBB;blur;x;y
        extra += QStringLiteral(" shadow=\"1;%1;%2;%3;%4\"")
                     .arg(qc.name(QColor::HexArgb))
                     .arg(shadow.value(QStringLiteral("blur")).toInt(3))
                     .arg(shadow.value(QStringLiteral("x")).toInt(4))
                     .arg(shadow.value(QStringLiteral("y")).toInt(4));
    }
    if (lineSpacing != 0) {
        extra += QStringLiteral(" line-spacing=\"%1\"").arg(lineSpacing);
    }
    xml += QStringLiteral(" <item z-index=\"%1\" type=\"QGraphicsTextItem\">\n"
                          "  <position x=\"%2\" y=\"%3\">\n"
                          "   <transform>1,0,0,0,1,0,0,0,1</transform>\n"
                          "  </position>\n"
                          "  <content font=\"%4\" font-weight=\"%5\" font-pixel-size=\"%6\" font-italic=\"%7\" font-underline=\"%8\" "
                          "letter-spacing=\"%9\" font-color=\"%10\" alignment=\"%11\" box-width=\"%12\" box-height=\"%13\"%14>%15</content>\n"
                          " </item>\n")
               .arg(z)
               .arg(qRound(x))
               .arg(qRound(y))
               .arg(xmlAttr(family))
               .arg(weight)
               .arg(size)
               .arg(italic ? 1 : 0)
               .arg(underline ? 1 : 0)
               .arg(letterSpacing)
               .arg(color)
               .arg(alignment)
               .arg(boxWidth, 0, 'f', 2)
               .arg(boxHeight, 0, 'f', 2)
               .arg(extra)
               .arg(text.toHtmlEscaped());
    return true;
}

bool titleRectItem(const QJsonObject &item, int z, QString &xml, QString &error)
{
    for (const QString &field : {QStringLiteral("x"), QStringLiteral("y"), QStringLiteral("width"), QStringLiteral("height")}) {
        if (!item.value(field).isDouble()) {
            error = QStringLiteral("a rect item needs x, y, width and height");
            return false;
        }
    }
    if (item.value(QStringLiteral("width")).toDouble() <= 0 || item.value(QStringLiteral("height")).toDouble() <= 0) {
        error = QStringLiteral("a rect item needs a positive width and height");
        return false;
    }
    QString fill = QStringLiteral("0,0,0,255");
    if (item.contains(QStringLiteral("color")) && !titleColor(item.value(QStringLiteral("color")), QStringLiteral("color"), fill, error)) {
        return false;
    }
    QString border = QStringLiteral("0,0,0,0");
    if (item.contains(QStringLiteral("border_color")) && !titleColor(item.value(QStringLiteral("border_color")), QStringLiteral("border_color"), border, error)) {
        return false;
    }
    const double borderWidth = item.value(QStringLiteral("border_width")).toDouble(0);
    xml += QStringLiteral(" <item z-index=\"%1\" type=\"QGraphicsRectItem\">\n"
                          "  <position x=\"%2\" y=\"%3\">\n"
                          "   <transform>1,0,0,0,1,0,0,0,1</transform>\n"
                          "  </position>\n"
                          "  <content rect=\"0,0,%4,%5\" pencolor=\"%6\" penwidth=\"%7\" brushcolor=\"%8\"/>\n"
                          " </item>\n")
               .arg(z)
               .arg(item.value(QStringLiteral("x")).toDouble())
               .arg(item.value(QStringLiteral("y")).toDouble())
               .arg(item.value(QStringLiteral("width")).toDouble())
               .arg(item.value(QStringLiteral("height")).toDouble())
               .arg(border)
               .arg(borderWidth)
               .arg(fill);
    return true;
}

bool titleImageItem(const QJsonObject &item, int z, QString &xml, QString &error)
{
    const QString path = item.value(QStringLiteral("path")).toString();
    QImage image;
    if (path.isEmpty() || !QFileInfo(path).isAbsolute() || !image.load(path)) {
        error = QStringLiteral("an image item needs path: an absolute path to a readable image, got \"%1\"").arg(path);
        return false;
    }
    double sx = 1;
    double sy = 1;
    if (item.contains(QStringLiteral("width"))) {
        sx = item.value(QStringLiteral("width")).toDouble() / image.width();
        sy = item.contains(QStringLiteral("height")) ? item.value(QStringLiteral("height")).toDouble() / image.height() : sx;
    } else if (item.contains(QStringLiteral("height"))) {
        sy = item.value(QStringLiteral("height")).toDouble() / image.height();
        sx = sy;
    }
    if (sx <= 0 || sy <= 0) {
        error = QStringLiteral("an image item's width/height must be positive");
        return false;
    }
    xml += QStringLiteral(" <item z-index=\"%1\" type=\"QGraphicsPixmapItem\">\n"
                          "  <position x=\"%2\" y=\"%3\">\n"
                          "   <transform zoom=\"100\">%4,0,0,0,%5,0,0,0,1</transform>\n"
                          "  </position>\n"
                          "  <content url=\"%6\"/>\n"
                          " </item>\n")
               .arg(z)
               .arg(item.value(QStringLiteral("x")).toDouble())
               .arg(item.value(QStringLiteral("y")).toDouble())
               .arg(sx)
               .arg(sy)
               .arg(xmlAttr(path));
    return true;
}

// The whole title document from a command: items (or the legacy text +
// style), a background, a duration.
bool buildTitleXml(const QJsonObject &command, int duration, QString &xml, QString &error)
{
    const QSize frame = pCore->getCurrentFrameSize();
    QJsonArray items = command.value(QStringLiteral("items")).toArray();
    if (items.isEmpty() && command.contains(QStringLiteral("text"))) {
        // The original single-text form: centred, style.font/font_size/color.
        const QJsonObject style = command.value(QStringLiteral("style")).toObject();
        QJsonObject item{{QStringLiteral("type"), QStringLiteral("text")}, {QStringLiteral("text"), command.value(QStringLiteral("text"))}};
        if (style.contains(QStringLiteral("font"))) {
            item[QStringLiteral("font")] = style.value(QStringLiteral("font"));
        }
        if (style.contains(QStringLiteral("font_size"))) {
            item[QStringLiteral("size")] = style.value(QStringLiteral("font_size"));
        }
        if (style.contains(QStringLiteral("color"))) {
            item[QStringLiteral("color")] = style.value(QStringLiteral("color"));
        }
        items << item;
    }
    if (items.isEmpty()) {
        error = QStringLiteral("give items (text / rect / image), or text");
        return false;
    }
    QString background = QStringLiteral("0,0,0,0");
    if (command.contains(QStringLiteral("background")) &&
        !titleColor(command.value(QStringLiteral("background")), QStringLiteral("background"), background, error)) {
        return false;
    }
    QString body;
    int z = 0;
    for (const QJsonValue &value : std::as_const(items)) {
        const QJsonObject item = value.toObject();
        const QString type = item.value(QStringLiteral("type")).toString(QStringLiteral("text"));
        bool ok = false;
        if (type == QLatin1String("text")) {
            ok = titleTextItem(item, frame, z, body, error);
        } else if (type == QLatin1String("rect")) {
            ok = titleRectItem(item, z, body, error);
        } else if (type == QLatin1String("image")) {
            ok = titleImageItem(item, z, body, error);
        } else {
            error = QStringLiteral("item type must be text, rect or image, got \"%1\"").arg(type);
        }
        if (!ok) {
            error = QStringLiteral("item %1: %2").arg(z).arg(error);
            return false;
        }
        ++z;
    }
    // One multi-argument arg(): chained .arg() calls would rescan the text
    // already put in (a title saying "%1" would be rewritten).
    xml = QStringLiteral("<kdenlivetitle width=\"%1\" height=\"%2\" out=\"%3\">\n%4"
                         " <startviewport rect=\"0,0,%1,%2\"/>\n"
                         " <endviewport rect=\"0,0,%1,%2\"/>\n"
                         " <background color=\"%5\"/>\n"
                         "</kdenlivetitle>")
              .arg(QString::number(frame.width()), QString::number(frame.height()), QString::number(duration), body, background);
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
    // Every frame-valued field (positions, lengths, subtitle times) is a
    // non-negative frame count. Checked as a double BEFORE the int
    // conversion, which overflows into garbage for a large value.
    const double maxFrames = double(std::numeric_limits<int>::max() / 2);
    auto take = [&](const QString &field, double frames) {
        if (!std::isfinite(frames) || frames < 0 || frames > maxFrames) {
            error = QStringLiteral("\"%1\" must be a non-negative frame value no larger than %2 frames").arg(field).arg(qint64(maxFrames));
            return false;
        }
        value = int(std::lround(frames));
        return true;
    };
    if (command.contains(frameField) && command.contains(secondsField)) {
        error = QStringLiteral("give \"%1\" or \"%2\", not both").arg(frameField, secondsField);
        return false;
    }
    if (command.contains(frameField) && command.value(frameField).isDouble()) {
        return take(frameField, command.value(frameField).toDouble());
    }
    if (command.contains(secondsField) && command.value(secondsField).isDouble()) {
        return take(secondsField, command.value(secondsField).toDouble() * pCore->getCurrentFps());
    }
    error = QStringLiteral("missing required field \"%1\" (or \"%2\" in seconds)").arg(frameField, secondsField);
    return false;
}

// ===========================================================================
// Dispatch
// ===========================================================================

// While a command runs, a person's keyboard and mouse input is dropped.
// Several commands pump the event loop while they wait (project_open's load,
// bin_add's analysis, reloads), and input dispatched then would run in the
// middle of the command: a File > Open would even meet the unattended state
// and be answered Cancel (F5, 2026-10-06). Input that arrives while a command
// does not pump just waits in the queue and runs normally afterwards. Nested
// commands (batch) share one filter.
class UserInputBlocker : public QObject
{
public:
    UserInputBlocker()
    {
        if (s_depth++ == 0 && qApp) {
            s_filter = new UserInputBlocker(true);
            qApp->installEventFilter(s_filter);
        }
    }
    ~UserInputBlocker() override
    {
        if (!m_isFilter && --s_depth == 0 && s_filter) {
            qApp->removeEventFilter(s_filter);
            delete s_filter;
            s_filter = nullptr;
        }
    }

protected:
    bool eventFilter(QObject *watched, QEvent *event) override
    {
        switch (event->type()) {
        // Presses, moves and wheel are dropped; releases go through, so a
        // drag or key a person began before the command ends normally
        // instead of being left half-done (and nothing moves under the
        // command meanwhile).
        case QEvent::KeyPress:
        case QEvent::ShortcutOverride:
        case QEvent::Shortcut:
        case QEvent::MouseButtonPress:
        case QEvent::MouseButtonDblClick:
        case QEvent::MouseMove:
        case QEvent::HoverMove:
        case QEvent::Wheel:
        case QEvent::TouchBegin:
        case QEvent::TouchUpdate:
        case QEvent::TouchEnd:
        case QEvent::ContextMenu:
        case QEvent::Drop:
            return true;
        default:
            return QObject::eventFilter(watched, event);
        }
    }

private:
    explicit UserInputBlocker(bool)
        : m_isFilter(true)
    {
    }
    bool m_isFilter = false;
    static int s_depth;
    static UserInputBlocker *s_filter;
};
int UserInputBlocker::s_depth = 0;
UserInputBlocker *UserInputBlocker::s_filter = nullptr;

bool AiCommands::execute(const QJsonObject &command, QJsonObject &result, QString &error)
{
    const UserInputBlocker blockInput;
    const QString action = command.value(QStringLiteral("action")).toString();
    if (action.isEmpty()) {
        error = QStringLiteral("no action given");
        return false;
    }

    if (action == QStringLiteral("capabilities")) {
        result[QStringLiteral("actions")] = toolSpecs();
        return true;
    }

    // A Kdenlive dialog is waiting for a person (at startup Kdenlive can ask
    // to recover an autosave while this server already listens). A command
    // would run inside that dialog's event loop, against a project that is
    // half set up, and could not see the answer it is waiting for. Name the
    // dialog and refuse instead.
    if (QWidget *modal = QApplication::activeModalWidget()) {
        error = QStringLiteral("Kdenlive is showing a dialog that needs a person to answer it: %1. Answer it in the Kdenlive "
                               "window, then retry.")
                    .arg(dialogText(modal));
        return false;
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
        // keep_going: run the rest after a failure instead of stopping.
        // Either way a batch with any failure is a failed call (isError),
        // and its per-command results still come back with it.
        const bool keepGoing = command.value(QStringLiteral("keep_going")).toBool(false);
        QJsonArray results;
        int failures = 0;
        int firstFailure = -1;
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
                if (firstFailure < 0) {
                    firstFailure = results.size();
                }
                ++failures;
            }
            results << entry;
            if (failures && !keepGoing) {
                break; // stop at the first failure unless told to keep going
            }
        }
        result[QStringLiteral("results")] = results;
        result[QStringLiteral("count")] = results.size();
        result[QStringLiteral("failures")] = failures;
        if (failures) {
            const QJsonObject failed = results.at(firstFailure).toObject();
            error = QStringLiteral("batch: %1 of %2 command(s) failed; first at index %3 (%4): %5")
                        .arg(failures)
                        .arg(results.size())
                        .arg(firstFailure)
                        .arg(failed.value(QStringLiteral("action")).toString(), failed.value(QStringLiteral("error")).toString());
            return false;
        }
        return true;
    }

    static const QHash<QString, bool (*)(const QJsonObject &, QJsonObject &, QString &)> handlers = {
        {QStringLiteral("status"), &AiCommands::cmdStatus},
        {QStringLiteral("project_new"), &AiCommands::cmdProjectNew},
        {QStringLiteral("project_open"), &AiCommands::cmdProjectOpen},
        {QStringLiteral("project_save"), &AiCommands::cmdProjectSave},
        {QStringLiteral("project_info"), &AiCommands::cmdProjectInfo},
        {QStringLiteral("project_settings_get"), &AiCommands::cmdProjectSettingsGet},
        {QStringLiteral("project_settings_set"), &AiCommands::cmdProjectSettingsSet},
        {QStringLiteral("profile_list"), &AiCommands::cmdProfileList},
        {QStringLiteral("otio_import"), &AiCommands::cmdOtioImport},
        {QStringLiteral("otio_export"), &AiCommands::cmdOtioExport},
        {QStringLiteral("bin_add"), &AiCommands::cmdBinAdd},
        {QStringLiteral("bin_list"), &AiCommands::cmdBinList},
        {QStringLiteral("bin_folder_add"), &AiCommands::cmdBinFolderAdd},
        {QStringLiteral("bin_rename"), &AiCommands::cmdBinRename},
        {QStringLiteral("bin_move"), &AiCommands::cmdBinMove},
        {QStringLiteral("bin_delete"), &AiCommands::cmdBinDelete},
        {QStringLiteral("bin_clip_info"), &AiCommands::cmdBinClipInfo},
        {QStringLiteral("bin_clip_set"), &AiCommands::cmdBinClipSet},
        {QStringLiteral("bin_proxy"), &AiCommands::cmdBinProxy},
        {QStringLiteral("bin_add_color"), &AiCommands::cmdBinAddColor},
        {QStringLiteral("bin_add_title"), &AiCommands::cmdBinAddTitle},
        {QStringLiteral("title_get"), &AiCommands::cmdTitleGet},
        {QStringLiteral("title_update"), &AiCommands::cmdTitleUpdate},
        {QStringLiteral("timeline_list"), &AiCommands::cmdTimelineList},
        {QStringLiteral("track_add"), &AiCommands::cmdTrackAdd},
        {QStringLiteral("track_set"), &AiCommands::cmdTrackSet},
        {QStringLiteral("track_delete"), &AiCommands::cmdTrackDelete},
        {QStringLiteral("track_volume"), &AiCommands::cmdTrackVolume},
        {QStringLiteral("track_pan"), &AiCommands::cmdTrackPan},
        {QStringLiteral("range_remove"), &AiCommands::cmdRangeRemove},
        {QStringLiteral("multicam_select"), &AiCommands::cmdMulticamSelect},
        {QStringLiteral("clip_insert"), &AiCommands::cmdClipInsert},
        {QStringLiteral("clip_move"), &AiCommands::cmdClipMove},
        {QStringLiteral("clip_cut"), &AiCommands::cmdClipCut},
        {QStringLiteral("clip_resize"), &AiCommands::cmdClipResize},
        {QStringLiteral("clip_delete"), &AiCommands::cmdClipDelete},
        {QStringLiteral("clip_speed"), &AiCommands::cmdClipSpeed},
        {QStringLiteral("clip_time_remap"), &AiCommands::cmdClipTimeRemap},
        {QStringLiteral("effect_list"), &AiCommands::cmdEffectList},
        {QStringLiteral("effect_add"), &AiCommands::cmdEffectAdd},
        {QStringLiteral("clip_effects"), &AiCommands::cmdClipEffects},
        {QStringLiteral("effect_remove"), &AiCommands::cmdEffectRemove},
        {QStringLiteral("effect_params"), &AiCommands::cmdEffectParams},
        {QStringLiteral("effect_set"), &AiCommands::cmdEffectSet},
        {QStringLiteral("effect_keyframes"), &AiCommands::cmdEffectKeyframes},
        {QStringLiteral("effect_enable"), &AiCommands::cmdEffectEnable},
        {QStringLiteral("effect_move"), &AiCommands::cmdEffectMove},
        {QStringLiteral("effect_analyse"), &AiCommands::cmdEffectAnalyse},
        {QStringLiteral("audio_fade"), &AiCommands::cmdAudioFade},
        {QStringLiteral("clip_volume"), &AiCommands::cmdClipVolume},
        {QStringLiteral("composition_add"), &AiCommands::cmdCompositionAdd},
        {QStringLiteral("composition_list"), &AiCommands::cmdCompositionList},
        {QStringLiteral("composition_params"), &AiCommands::cmdCompositionParams},
        {QStringLiteral("composition_set"), &AiCommands::cmdCompositionSet},
        {QStringLiteral("composition_keyframes"), &AiCommands::cmdCompositionKeyframes},
        {QStringLiteral("composition_move"), &AiCommands::cmdCompositionMove},
        {QStringLiteral("composition_resize"), &AiCommands::cmdCompositionResize},
        {QStringLiteral("composition_delete"), &AiCommands::cmdCompositionDelete},
        {QStringLiteral("guide_add"), &AiCommands::cmdGuideAdd},
        {QStringLiteral("guide_list"), &AiCommands::cmdGuideList},
        {QStringLiteral("guide_edit"), &AiCommands::cmdGuideEdit},
        {QStringLiteral("guide_delete"), &AiCommands::cmdGuideDelete},
        {QStringLiteral("clip_marker_add"), &AiCommands::cmdClipMarkerAdd},
        {QStringLiteral("clip_marker_list"), &AiCommands::cmdClipMarkerList},
        {QStringLiteral("clip_marker_edit"), &AiCommands::cmdClipMarkerEdit},
        {QStringLiteral("clip_marker_delete"), &AiCommands::cmdClipMarkerDelete},
        {QStringLiteral("clip_group"), &AiCommands::cmdClipGroup},
        {QStringLiteral("clip_ungroup"), &AiCommands::cmdClipUngroup},
        {QStringLiteral("subtitle_add"), &AiCommands::cmdSubtitleAdd},
        {QStringLiteral("subtitle_list"), &AiCommands::cmdSubtitleList},
        {QStringLiteral("subtitle_edit"), &AiCommands::cmdSubtitleEdit},
        {QStringLiteral("subtitle_delete"), &AiCommands::cmdSubtitleDelete},
        {QStringLiteral("subtitles_from_speech"), &AiCommands::cmdSubtitlesFromSpeech},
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
    if (!profile.isEmpty() && !ProfileRepository::get()->profileExists(profile)) {
        error = QStringLiteral("unknown profile: ") + profile;
        return false;
    }
    // A new project checks for the autosave of an unsaved one. Recovering
    // it is not what project_new promises (an empty project), so only
    // "ignore" is offered here.
    ProjectManager::Unattended unattended;
    if (!checkAutosave(command, ProjectManager::untitledUrl(), true, false, unattended, result, error)) {
        return false;
    }
    if (!mayReplaceProject(command, error)) {
        return false;
    }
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
        //
        // The NTSC rates (23.976, 29.97, 59.94, ...) are N*1000/1001 exactly;
        // writing 29.97 as 29970/1000 would be a slightly different rate from
        // every NTSC source, so they get their real fraction. A whole rate is
        // N/1; anything else keeps three decimals.
        int fpsNum = qRound(fps * 1000.0);
        int fpsDen = 1000;
        const int ntscBase = qRound(fps * 1001.0 / 1000.0);
        if (std::abs(fps - qRound(fps)) < 0.001) {
            fpsNum = qRound(fps);
            fpsDen = 1;
        } else if (std::abs(fps - ntscBase * 1000.0 / 1001.0) < 0.001) {
            fpsNum = ntscBase * 1000;
            fpsDen = 1001;
        }
        ProfileParam param(width, height, fpsNum, fpsDen, width, height, 1, 1, 709, false);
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
    {
        UnattendedScope scope(pm, unattended);
        attemptNewFile();
        if (!binIsEmpty()) {
            QElapsedTimer retryTimer;
            retryTimer.start();
            while (!binIsEmpty() && retryTimer.elapsed() < 5000) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
                attemptNewFile();
            }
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
    // openFile() on a media file closes the open project and starts a new
    // one holding that file as a clip, then this tool would report an error
    // on top of the damage. A media file belongs in bin_add.
    const QUrl url = QUrl::fromLocalFile(QFileInfo(path).absoluteFilePath());
    if (!path.endsWith(QLatin1String(".kdenlive")) && !ProjectManager::isKdenliveProjectFile(url)) {
        error = QStringLiteral("not a Kdenlive project: %1 (to use a media file, bin_add it)").arg(path);
        return false;
    }
    ProjectManager::Unattended unattended;
    if (!checkAutosave(command, url, false, true, unattended, result, error)) {
        return false;
    }
    // Missing media opens Kdenlive's modal "resolve missing items" dialog.
    // Look first, on a private copy of the file, so a refusal leaves the open
    // project as it was; the same decision is also enforced inside the open.
    const QString missingMedia = command.value(QStringLiteral("missing_media")).toString();
    if (!missingMedia.isEmpty() && missingMedia != QLatin1String("placeholder")) {
        error = QStringLiteral("missing_media must be \"placeholder\"");
        return false;
    }
    unattended.placeholders = missingMedia == QLatin1String("placeholder");
    if (!unattended.placeholders) {
        // Check what will really be opened: on recover that is the autosave
        // (the first pending one, the one checkForBackupFile picks), which can
        // reference media the saved file never had.
        const QStringList autosaves = result.value(QStringLiteral("autosave_files")).toVariant().toStringList();
        const QString opened =
            unattended.autosave == ProjectManager::Unattended::Autosave::Recover && !autosaves.isEmpty() ? autosaves.first() : url.toLocalFile();
        QFile file(opened);
        QDomDocument dom;
        if (file.open(QIODevice::ReadOnly) && dom.setContent(&file)) {
            DocumentChecker checker(QUrl::fromLocalFile(opened), dom);
            const bool problems = checker.hasErrorInProject();
            // hasErrorInProject() puts up the modal "Loading Project" box;
            // nothing else takes it down when the open is refused here.
            Q_EMIT pCore->loadingMessageHide();
            if (problems && checker.needsResolution()) {
                error = QStringLiteral("%1 has missing items: %2. Pass missing_media: \"placeholder\" to open it with placeholders "
                                       "for them (Kdenlive's \"Use placeholders\"). Nothing was changed.")
                            .arg(path, checker.describeProblems().join(QStringLiteral("; ")));
                return false;
            }
        }
    }
    if (!mayReplaceProject(command, error)) {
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
    {
        UnattendedScope scope(pCore->projectManager(), unattended);
        pCore->projectManager()->openFile(url);
    }
    KdenliveDoc *doc = pCore->currentDoc();
    if (!doc || doc->url().toLocalFile() != QFileInfo(path).absoluteFilePath()) {
        error = QStringLiteral("failed to open project: ") + path;
        if (!unattended.notAsked.isEmpty()) {
            error += QStringLiteral(" — ") + unattended.notAsked.join(QStringLiteral("; "));
        }
        return false;
    }
    result[QStringLiteral("url")] = doc->url().toLocalFile();
    result[QStringLiteral("fps")] = pCore->getCurrentFps();
    if (!unattended.notAsked.isEmpty()) {
        result[QStringLiteral("warnings")] = QJsonArray::fromStringList(unattended.notAsked);
    }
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
    const int timeoutMs = qMax(0, command.contains(QStringLiteral("timeout_ms")) ? command.value(QStringLiteral("timeout_ms")).toInt() : 15000);

    // Every path is checked before anything is added, so a bad path late in
    // the list cannot leave the earlier ones in the bin.
    QStringList absolutePaths;
    for (const QJsonValue &value : paths) {
        const QString path = value.toString();
        if (path.isEmpty() || !QFileInfo::exists(path)) {
            error = QStringLiteral("no such file: ") + path;
            return false;
        }
        absolutePaths << QFileInfo(path).absoluteFilePath();
    }

    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    QJsonArray ids;
    QSet<QString> pending;
    // The ready callbacks are stored by Kdenlive's clip loader and fire from
    // the event loop when analysis finishes, which can be long after this
    // function has returned (timeout, or an early error return). So the set
    // they write to lives on the heap and each callback holds its own share
    // of it; a stack set captured by reference was written after it died.
    auto ready = std::make_shared<QSet<QString>>();

    for (const QString &absolute : std::as_const(absolutePaths)) {
        // A local pair per clip, merged in only on success, so the rollback
        // below covers exactly the clips that were added and never replays
        // anything a failing call already took back itself.
        Fun localUndo = []() { return true; };
        Fun localRedo = []() { return true; };
        const QString id = ClipCreator::createClipFromFile(absolute, parentFolder, model, localUndo, localRedo,
                                                            [ready](const QString &readyId) { ready->insert(readyId); });
        if (id == QLatin1String("-1")) {
            // Take back the clips this call already added; none of it was
            // pushed to the undo stack yet.
            undo();
            error = QStringLiteral("failed to add clip: ") + absolute + QStringLiteral("; nothing was added");
            return false;
        }
        PUSH_LAMBDA(localRedo, redo);
        PUSH_FRONT_LAMBDA(localUndo, undo);
        pending.insert(id);
        ids << id;
    }
    pCore->pushUndo(undo, redo, QStringLiteral("Add clips"));

    // pending never changes; ready fills in from the readyCallBacks above as
    // the event loop runs. "still waiting" is always pending - ready,
    // recomputed fresh so nothing here mutates either set.
    auto stillWaiting = [&pending, ready]() {
        QSet<QString> remaining = pending;
        remaining.subtract(*ready);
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
        entry[QStringLiteral("folder_id")] = clip->parent() ? clip->parent()->clipId() : model->getRootFolder()->clipId();
        clips << entry;
    }
    result[QStringLiteral("clips")] = clips;
    result[QStringLiteral("root_folder_id")] = model->getRootFolder()->clipId();
    QJsonArray folders;
    for (const std::shared_ptr<ProjectFolder> &folder : model->getFolders()) {
        if (folder == model->getRootFolder()) {
            continue;
        }
        folders << QJsonObject{{QStringLiteral("id"), folder->clipId()},
                               {QStringLiteral("name"), folder->name()},
                               {QStringLiteral("parent_id"), folder->parent() ? folder->parent()->clipId() : QString()}};
    }
    result[QStringLiteral("folders")] = folders;
    return true;
}

// ===========================================================================
// bin housekeeping: folders, rename, move, delete, clip properties, proxies
// ===========================================================================

// The clip-property keys bin_clip_set accepts: what Kdenlive's Clip
// Properties panel (ClipPropertiesController) lets a person change, by the
// same MLT/Kdenlive property names, with the kind of value each takes.
struct ClipPropertySpec
{
    const char *key;
    const char *kind; // "number", "bool", "int"
};

static const QList<ClipPropertySpec> &clipPropertySpecs()
{
    static const QList<ClipPropertySpec> specs = {
        {"force_aspect_ratio", "number"}, {"force_fps", "number"},       {"force_progressive", "bool"}, {"force_tff", "bool"},
        {"force_colorspace", "int"},      {"video_index", "int"},        {"audio_index", "int"},        {"video_delay", "number"},
        {"autorotate", "bool"},
    };
    return specs;
}

// Waits (bounded) until no background job — load, thumbnail, audio
// thumbnail, cache, proxy, analysis — is pending for these bin clips. Some
// edits start such a job a moment after they return (a queued reload), so
// the wait always lets the event loop run a little first. Returns false if
// one is still running at the deadline.
//
// Deleting a clip while its load task runs deadlocks Kdenlive: the deletion
// holds ProjectItemModel's lock and TaskManager::discardJobs then waits for
// the task, whose abort() needs that same lock (ClipLoadTask::abort ->
// getClipByBinID). Seen 2026-10-07 deleting a clip right after changing a
// property; bin_delete waits here first.
static bool waitClipsIdle(const QStringList &binIds, int timeoutMs)
{
    static const QList<AbstractTask::JOBTYPE> types = {AbstractTask::LOADJOB,  AbstractTask::THUMBJOB, AbstractTask::AUDIOTHUMBJOB,
                                                       AbstractTask::CACHEJOB, AbstractTask::PROXYJOB, AbstractTask::ANALYSECLIPJOB};
    auto busy = [&binIds]() {
        for (const QString &id : binIds) {
            const ObjectId owner(KdenliveObjectType::BinClip, id.toInt(), QUuid());
            for (AbstractTask::JOBTYPE type : types) {
                if (pCore->taskManager.hasPendingJob(owner, type)) {
                    return true;
                }
            }
        }
        return false;
    };
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < 250 || (busy() && timer.elapsed() < timeoutMs)) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    }
    return !busy();
}

bool AiCommands::cmdBinFolderAdd(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<ProjectItemModel> bin = currentBin(error);
    if (!bin) {
        return false;
    }
    const QString name = command.value(QStringLiteral("name")).toString().trimmed();
    if (name.isEmpty()) {
        error = QStringLiteral("name is required");
        return false;
    }
    QString parentId = bin->getRootFolder()->clipId();
    if (command.contains(QStringLiteral("parent_id"))) {
        parentId = command.value(QStringLiteral("parent_id")).toVariant().toString();
        if (!bin->getFolderByBinId(parentId)) {
            error = QStringLiteral("parent_id %1 is not a folder (bin_list lists folders)").arg(parentId);
            return false;
        }
    }
    QString id;
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    if (!bin->requestAddFolder(id, name, parentId, undo, redo)) {
        error = QStringLiteral("Kdenlive refused to add the folder");
        return false;
    }
    pCore->pushUndo(undo, redo, QStringLiteral("Add folder"));
    result[QStringLiteral("folder_id")] = id;
    return true;
}

bool AiCommands::cmdBinRename(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<ProjectItemModel> bin = currentBin(error);
    if (!bin) {
        return false;
    }
    const QString id = command.value(QStringLiteral("bin_id")).toVariant().toString();
    const QString name = command.value(QStringLiteral("name")).toString().trimmed();
    if (name.isEmpty()) {
        error = QStringLiteral("name is required");
        return false;
    }
    if (std::shared_ptr<ProjectFolder> folder = id.isEmpty() ? nullptr : bin->getFolderByBinId(id)) {
        if (folder == bin->getRootFolder()) {
            error = QStringLiteral("the root folder has no name to change");
            return false;
        }
        if (!bin->requestRenameFolder(folder, name)) {
            error = QStringLiteral("Kdenlive refused to rename folder %1").arg(id);
            return false;
        }
    } else if (std::shared_ptr<ProjectClip> clip = id.isEmpty() ? nullptr : bin->getClipByBinID(id)) {
        QMap<QString, QString> newProps{{QStringLiteral("kdenlive:clipname"), name}};
        pCore->bin()->slotEditClipCommand(id, clip->currentProperties(newProps), newProps);
    } else {
        error = QStringLiteral("unknown bin_id (bin_list lists clips and folders)");
        return false;
    }
    result[QStringLiteral("bin_id")] = id;
    result[QStringLiteral("name")] = name;
    return true;
}

bool AiCommands::cmdBinMove(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<ProjectItemModel> bin = currentBin(error);
    if (!bin) {
        return false;
    }
    const QString folderId = command.value(QStringLiteral("folder_id")).toVariant().toString();
    std::shared_ptr<ProjectFolder> target = folderId.isEmpty() ? nullptr : bin->getFolderByBinId(folderId);
    if (!target) {
        error = QStringLiteral("folder_id is not a folder (bin_list lists folders; the root is %1)").arg(bin->getRootFolder()->clipId());
        return false;
    }
    const QJsonArray ids = command.value(QStringLiteral("bin_ids")).toArray();
    if (ids.isEmpty()) {
        error = QStringLiteral("bin_ids must be a non-empty array");
        return false;
    }
    QMap<QString, std::pair<QString, QString>> clipMoves;
    QList<std::pair<QString, QString>> folderMoves; // id, old parent
    for (const QJsonValue &value : ids) {
        const QString id = value.toVariant().toString();
        std::shared_ptr<AbstractProjectItem> item = bin->getItemByBinId(id);
        if (!item || item == bin->getRootFolder()) {
            error = QStringLiteral("unknown bin id %1; nothing was moved").arg(id);
            return false;
        }
        const QString oldParent = item->parent() ? item->parent()->clipId() : QString();
        if (item->itemType() == AbstractProjectItem::FolderItem) {
            // A folder cannot go inside itself or its own subfolders.
            for (auto p = std::static_pointer_cast<AbstractProjectItem>(target); p; p = p->parent()) {
                if (p == item) {
                    error = QStringLiteral("folder %1 cannot move into itself; nothing was moved").arg(id);
                    return false;
                }
            }
            if (oldParent != folderId) {
                folderMoves.append({id, oldParent});
            }
        } else if (item->itemType() == AbstractProjectItem::ClipItem) {
            if (oldParent != folderId) {
                clipMoves.insert(id, {folderId, oldParent});
            }
        } else {
            error = QStringLiteral("bin id %1 is a subclip; move its clip instead. Nothing was moved").arg(id);
            return false;
        }
    }
    auto *command_ = new QUndoCommand();
    command_->setText(QStringLiteral("Move bin items"));
    if (!clipMoves.isEmpty()) {
        new MoveBinClipCommand(pCore->bin(), clipMoves, command_);
    }
    for (const auto &move : std::as_const(folderMoves)) {
        new MoveBinFolderCommand(pCore->bin(), move.first, move.second, folderId, command_);
    }
    if (command_->childCount() == 0) {
        delete command_;
    } else {
        pCore->pushUndo(command_);
    }
    result[QStringLiteral("moved")] = int(clipMoves.size() + folderMoves.size());
    return true;
}

bool AiCommands::cmdBinDelete(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<ProjectItemModel> bin = currentBin(error);
    if (!bin) {
        return false;
    }
    const QJsonArray ids = command.value(QStringLiteral("bin_ids")).toArray();
    if (ids.isEmpty()) {
        error = QStringLiteral("bin_ids must be a non-empty array");
        return false;
    }
    const bool fromTimeline = command.value(QStringLiteral("remove_from_timeline")).toBool(false);
    const bool withContents = command.value(QStringLiteral("with_contents")).toBool(false);
    // The checks Bin::slotDeleteClip makes before its confirmation boxes,
    // turned into refusals that say which flag means "yes".
    QList<std::shared_ptr<AbstractProjectItem>> items;
    for (const QJsonValue &value : ids) {
        const QString id = value.toVariant().toString();
        std::shared_ptr<AbstractProjectItem> item = bin->getItemByBinId(id);
        if (!item || item == bin->getRootFolder()) {
            error = QStringLiteral("unknown bin id %1; nothing was deleted").arg(id);
            return false;
        }
        if (item->itemType() == AbstractProjectItem::ClipItem && std::static_pointer_cast<ProjectClip>(item)->clipType() == ClipType::Timeline) {
            error = QStringLiteral("bin id %1 is a sequence (a timeline); deleting one cannot be undone in Kdenlive and is not offered here. Nothing was deleted")
                        .arg(id);
            return false;
        }
        if (item->itemType() == AbstractProjectItem::FolderItem && item->childCount() > 0 && !withContents) {
            error = QStringLiteral("folder %1 is not empty; pass with_contents: true to delete it with everything in it. Nothing was deleted").arg(id);
            return false;
        }
        if (!items.contains(item)) {
            items << item;
        }
    }
    // Every clip that goes, including those inside doomed folders. A folder
    // reports nothing about its contents itself (isIncludedInTimeline is
    // false for a folder), so the checks Bin::slotDeleteClip makes on the
    // whole subtree are made here on each clip.
    QStringList affected;
    for (const QString &clipId : bin->getAllClipIds()) {
        for (std::shared_ptr<AbstractProjectItem> p = bin->getItemByBinId(clipId); p; p = p->parent()) {
            if (items.contains(p)) {
                affected << clipId;
                break;
            }
        }
    }
    for (const QString &clipId : std::as_const(affected)) {
        std::shared_ptr<ProjectClip> clip = bin->getClipByBinID(clipId);
        if (!clip) {
            continue;
        }
        if (clip->clipType() == ClipType::Timeline) {
            error = QStringLiteral("bin id %1 is a sequence (a timeline); deleting one cannot be undone in Kdenlive and is not offered here. Nothing was deleted")
                        .arg(clipId);
            return false;
        }
        if (clip->isIncludedInTimeline() && !fromTimeline) {
            error = QStringLiteral("bin id %1 is used on the timeline; pass remove_from_timeline: true to delete those uses too. Nothing was deleted")
                        .arg(clipId);
            return false;
        }
    }
    // Every clip that goes must be idle first (see waitClipsIdle: deleting a
    // loading clip deadlocks).
    if (!waitClipsIdle(affected, 15000)) {
        error = QStringLiteral("a clip to delete is still loading or building thumbnails; retry in a moment. Nothing was deleted");
        return false;
    }
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    for (const auto &item : std::as_const(items)) {
        if (!bin->requestBinClipDeletion(item, undo, redo)) {
            undo();
            error = QStringLiteral("Kdenlive refused to delete bin id %1 (a use of it on a locked track?); nothing was deleted").arg(item->clipId());
            return false;
        }
    }
    pCore->pushUndo(undo, redo, QStringLiteral("Delete bin clips"));
    result[QStringLiteral("deleted")] = int(items.size());
    return true;
}

bool AiCommands::cmdBinClipInfo(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<ProjectItemModel> bin = currentBin(error);
    if (!bin) {
        return false;
    }
    const QString id = command.value(QStringLiteral("bin_id")).toVariant().toString();
    std::shared_ptr<ProjectClip> clip = id.isEmpty() ? nullptr : bin->getClipByBinID(id);
    if (!clip) {
        error = QStringLiteral("unknown bin_id (bin_list lists clips)");
        return false;
    }
    result[QStringLiteral("bin_id")] = id;
    result[QStringLiteral("name")] = clip->clipName();
    result[QStringLiteral("description")] = clip->getProducerProperty(QStringLiteral("kdenlive:description"));
    result[QStringLiteral("type")] = clipTypeName(clip->clipType());
    result[QStringLiteral("path")] = clip->url();
    result[QStringLiteral("duration")] = qint64(clip->frameDuration());
    result[QStringLiteral("has_video")] = clip->hasVideo();
    result[QStringLiteral("has_audio")] = clip->hasAudio();
    // Switched off in Clip Properties (bin_clip_set video/audio false), read
    // as ProjectClip itself reads it (set.test_image / set.test_audio).
    result[QStringLiteral("video_enabled")] = clip->hasVideo() && clip->getProducerIntProperty(QStringLiteral("set.test_image")) == 0;
    result[QStringLiteral("audio_enabled")] = clip->hasAudio() && clip->getProducerIntProperty(QStringLiteral("set.test_audio")) == 0;
    if (clip->hasVideo()) {
        result[QStringLiteral("width")] = clip->getProducerIntProperty(QStringLiteral("meta.media.width"));
        result[QStringLiteral("height")] = clip->getProducerIntProperty(QStringLiteral("meta.media.height"));
        result[QStringLiteral("fps")] = clip->getOriginalFps();
        result[QStringLiteral("video_codec")] = clip->codec(false);
    }
    if (clip->hasAudio()) {
        result[QStringLiteral("audio_streams")] = clip->audioStreamsCount();
        result[QStringLiteral("audio_codec")] = clip->codec(true);
    }
    const QString proxy = clip->getProducerProperty(QStringLiteral("kdenlive:proxy"));
    result[QStringLiteral("supports_proxy")] = clip->supportsProxy();
    result[QStringLiteral("proxy")] = proxy.length() > 2 ? QJsonValue(proxy) : QJsonValue();
    result[QStringLiteral("proxy_ready")] = clip->hasProxy() && QFileInfo::exists(proxy) && clip->statusReady();
    result[QStringLiteral("used_on_timeline")] = clip->isIncludedInTimeline();
    result[QStringLiteral("folder_id")] = clip->parent() ? clip->parent()->clipId() : QString();
    QJsonObject props;
    for (const ClipPropertySpec &spec : clipPropertySpecs()) {
        const QString key = QString::fromLatin1(spec.key);
        if (clip->hasProducerProperty(key)) {
            props[key] = clip->getProducerProperty(key);
        }
    }
    result[QStringLiteral("properties")] = props;
    return true;
}

bool AiCommands::cmdBinClipSet(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<ProjectItemModel> bin = currentBin(error);
    if (!bin) {
        return false;
    }
    const QString id = command.value(QStringLiteral("bin_id")).toVariant().toString();
    std::shared_ptr<ProjectClip> clip = id.isEmpty() ? nullptr : bin->getClipByBinID(id);
    if (!clip) {
        error = QStringLiteral("unknown bin_id (bin_list lists clips)");
        return false;
    }
    QMap<QString, QString> newProps;
    if (command.contains(QStringLiteral("name"))) {
        const QString name = command.value(QStringLiteral("name")).toString().trimmed();
        if (name.isEmpty()) {
            error = QStringLiteral("name cannot be empty");
            return false;
        }
        newProps.insert(QStringLiteral("kdenlive:clipname"), name);
    }
    if (command.contains(QStringLiteral("description"))) {
        newProps.insert(QStringLiteral("kdenlive:description"), command.value(QStringLiteral("description")).toString());
    }
    if (command.contains(QStringLiteral("duration")) || command.contains(QStringLiteral("duration_seconds"))) {
        const ClipType::ProducerType type = clip->clipType();
        if (type != ClipType::Color && type != ClipType::Image && type != ClipType::Text && type != ClipType::TextTemplate && type != ClipType::QText) {
            error = QStringLiteral("only a colour, image or title clip has a length to set; %1 is a %2 clip").arg(id, clipTypeName(type));
            return false;
        }
        int duration = 0;
        if (!resolveFrames(command, QStringLiteral("duration"), QStringLiteral("duration_seconds"), duration, error)) {
            return false;
        }
        if (duration < 1) {
            error = QStringLiteral("duration must be at least one frame");
            return false;
        }
        // What the panel writes for a still's length (ClipPropertiesController).
        newProps.insert(QStringLiteral("out"), clip->framesToTime(duration - 1));
        newProps.insert(QStringLiteral("kdenlive:duration"), clip->framesToTime(duration));
        newProps.insert(QStringLiteral("length"), QString::number(duration));
    }
    // Video and audio on/off: the panel's two toggles each write several
    // properties together (ClipPropertiesController), and so does this.
    for (const QString &field : {QStringLiteral("video"), QStringLiteral("audio")}) {
        if (!command.contains(field)) {
            continue;
        }
        if (!command.value(field).isBool()) {
            error = QStringLiteral("%1 takes true or false").arg(field);
            return false;
        }
        const bool on = command.value(field).toBool();
        if (field == QLatin1String("video")) {
            int stream = -1;
            if (on) {
                const int count = clip->getProducerIntProperty(QStringLiteral("meta.media.nb_streams"));
                for (int i = 0; i < count && stream < 0; ++i) {
                    if (clip->getProducerProperty(QStringLiteral("meta.media.%1.stream.type").arg(i)) == QLatin1String("video")) {
                        stream = i;
                    }
                }
                if (stream < 0) {
                    error = QStringLiteral("bin clip %1 has no video stream to turn on").arg(id);
                    return false;
                }
            }
            newProps.insert(QStringLiteral("video_index"), QString::number(stream));
            newProps.insert(QStringLiteral("set.test_image"), on ? QStringLiteral("0") : QStringLiteral("1"));
        } else {
            const QMap<int, QString> streams = clip->audioStreams();
            if (on && streams.isEmpty()) {
                error = QStringLiteral("bin clip %1 has no audio stream to turn on").arg(id);
                return false;
            }
            newProps.insert(QStringLiteral("kdenlive:active_streams"), on ? QString() : QStringLiteral("-1"));
            newProps.insert(QStringLiteral("audio_index"), QString::number(on ? streams.firstKey() : -1));
            if (on) {
                newProps.insert(QStringLiteral("astream"), QStringLiteral("0"));
            }
            newProps.insert(QStringLiteral("set.test_audio"), on ? QStringLiteral("0") : QStringLiteral("1"));
        }
    }
    const QJsonObject props = command.value(QStringLiteral("properties")).toObject();
    for (auto it = props.constBegin(); it != props.constEnd(); ++it) {
        const ClipPropertySpec *spec = nullptr;
        for (const ClipPropertySpec &s : clipPropertySpecs()) {
            if (it.key() == QLatin1String(s.key)) {
                spec = &s;
            }
        }
        if (!spec) {
            QStringList keys;
            for (const ClipPropertySpec &s : clipPropertySpecs()) {
                keys << QString::fromLatin1(s.key);
            }
            error = QStringLiteral("property \"%1\" is not one bin_clip_set changes; these are: %2").arg(it.key(), keys.join(QStringLiteral(", ")));
            return false;
        }
        const QString kind = QString::fromLatin1(spec->kind);
        const QJsonValue v = it.value();
        if (v.isNull()) {
            // null: back to the clip's own value (the panel's unchecked box).
            newProps.insert(it.key(), QString());
        } else if (kind == QLatin1String("bool")) {
            if (!v.isBool()) {
                error = QStringLiteral("%1 takes true, false or null").arg(it.key());
                return false;
            }
            newProps.insert(it.key(), v.toBool() ? QStringLiteral("1") : QStringLiteral("0"));
        } else if (kind == QLatin1String("int")) {
            if (!v.isDouble() || v.toDouble() != std::floor(v.toDouble())) {
                error = QStringLiteral("%1 takes a whole number or null").arg(it.key());
                return false;
            }
            newProps.insert(it.key(), QString::number(v.toInt()));
        } else {
            if (!v.isDouble() || !std::isfinite(v.toDouble()) || (it.key() != QLatin1String("video_delay") && v.toDouble() <= 0)) {
                error = QStringLiteral("%1 takes a %2number or null").arg(it.key(), it.key() == QLatin1String("video_delay") ? QString() : QStringLiteral("positive "));
                return false;
            }
            newProps.insert(it.key(), QString::number(v.toDouble(), 'g', 12));
        }
    }
    if (newProps.isEmpty()) {
        error = QStringLiteral("give name, description, duration, video, audio or properties");
        return false;
    }
    QMap<QString, QString> oldProps = clip->currentProperties(newProps);
    pCore->bin()->slotEditClipCommand(id, oldProps, newProps);
    // Most of these properties make ProjectClip::setProperties reload the
    // producer in a background load task; the timeline shows the old
    // picture until it is done. Wait for it (bounded), so the next command
    // sees the change.
    waitClipsIdle({id}, 15000);
    result[QStringLiteral("bin_id")] = id;
    result[QStringLiteral("changed")] = QJsonArray::fromStringList(newProps.keys());
    return true;
}

bool AiCommands::cmdBinProxy(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<ProjectItemModel> bin = currentBin(error);
    KdenliveDoc *doc = currentDoc(error);
    if (!bin || !doc) {
        return false;
    }
    if (!command.value(QStringLiteral("enabled")).isBool()) {
        error = QStringLiteral("enabled (true or false) is required");
        return false;
    }
    const bool enable = command.value(QStringLiteral("enabled")).toBool();
    const QJsonArray ids = command.value(QStringLiteral("bin_ids")).toArray();
    if (ids.isEmpty()) {
        error = QStringLiteral("bin_ids must be a non-empty array");
        return false;
    }
    QList<std::shared_ptr<ProjectClip>> clips;
    for (const QJsonValue &value : ids) {
        const QString id = value.toVariant().toString();
        std::shared_ptr<ProjectClip> clip = id.isEmpty() ? nullptr : bin->getClipByBinID(id);
        if (!clip) {
            error = QStringLiteral("unknown bin id %1; nothing changed").arg(id);
            return false;
        }
        if (!clip->supportsProxy()) {
            error = QStringLiteral("bin clip %1 (%2) cannot have a proxy; nothing changed").arg(id, clipTypeName(clip->clipType()));
            return false;
        }
        clips << clip;
    }
    // With an explicit clip list KdenliveDoc::slotProxyCurrentItem asks
    // nothing (its alpha-channel question is only for the bin selection).
    doc->slotProxyCurrentItem(enable, clips);
    QJsonArray states;
    if (enable) {
        // Proxy generation is a background job; wait for each file, bounded.
        const int timeoutMs = qMax(0, command.contains(QStringLiteral("timeout_ms")) ? command.value(QStringLiteral("timeout_ms")).toInt() : 120000);
        QElapsedTimer timer;
        timer.start();
        auto pending = [&clips]() {
            for (const auto &clip : std::as_const(clips)) {
                // Ready means the clip's producer has switched to the proxy
                // (ClipController::hasProxy), not just that the file exists:
                // until then Kdenlive would skip a request to drop it.
                if (!clip->hasProxy() || !clip->statusReady()) {
                    return true;
                }
            }
            return false;
        };
        while (pending() && timer.elapsed() < timeoutMs) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 100);
        }
    }
    bool allDone = true;
    for (const auto &clip : std::as_const(clips)) {
        const QString proxy = clip->getProducerProperty(QStringLiteral("kdenlive:proxy"));
        const bool ready = clip->hasProxy() && QFileInfo::exists(proxy);
        allDone = allDone && (enable ? ready : !ready);
        states << QJsonObject{{QStringLiteral("bin_id"), clip->clipId()}, {QStringLiteral("proxy"), ready ? QJsonValue(proxy) : QJsonValue()}};
    }
    if (enable && !allDone) {
        error = QStringLiteral("proxies were requested but not all were ready in time; bin_clip_info shows when they are");
        return false;
    }
    result[QStringLiteral("clips")] = states;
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
    if (duration <= 0) {
        error = QStringLiteral("duration must be at least one frame");
        return false;
    }
    const QString parentFolder = model->getRootFolder()->clipId();

    // No-op ready callback, as bin_add_title has: Kdenlive's clip loader
    // stores it and calls it from the event loop after this function has
    // returned, so it must not touch anything on this stack frame.
    const QString id = ClipCreator::createColorClip(color, duration, name, parentFolder, model, [](const QString &) {});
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
    if (duration <= 0) {
        error = QStringLiteral("duration must be at least one frame");
        return false;
    }
    if (command.contains(QStringLiteral("text")) && command.value(QStringLiteral("text")).toString().isEmpty() &&
        !command.contains(QStringLiteral("items"))) {
        error = QStringLiteral("text is required");
        return false;
    }
    QString titleXml;
    if (!buildTitleXml(command, duration, titleXml, error)) {
        return false;
    }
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

std::shared_ptr<ProjectClip> AiCommands::titleClip(const QJsonObject &command, QString &error)
{
    std::shared_ptr<ProjectItemModel> bin = currentBin(error);
    if (!bin) {
        return nullptr;
    }
    const QString binId = command.value(QStringLiteral("bin_id")).toVariant().toString();
    std::shared_ptr<ProjectClip> clip = binId.isEmpty() ? nullptr : bin->getClipByBinID(binId);
    if (!clip) {
        error = QStringLiteral("unknown bin_id (bin_list lists them)");
        return nullptr;
    }
    if (clip->clipType() != ClipType::Text) {
        error = QStringLiteral("bin clip %1 is not a title").arg(binId);
        return nullptr;
    }
    return clip;
}

bool AiCommands::cmdTitleGet(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<ProjectClip> clip = titleClip(command, error);
    if (!clip) {
        return false;
    }
    result[QStringLiteral("bin_id")] = clip->clipId();
    result[QStringLiteral("duration")] = int(clip->frameDuration());
    result[QStringLiteral("xml")] = clip->getProducerProperty(QStringLiteral("xmldata"));
    return true;
}

// Replace a title's content, as the title editor's OK does (Bin::
// showTitleWidget): the new xmldata (and length) through
// Bin::slotEditClipCommand, one undo step, every use of the clip updated.
bool AiCommands::cmdTitleUpdate(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<ProjectClip> clip = titleClip(command, error);
    if (!clip) {
        return false;
    }
    const int current = int(clip->frameDuration());
    int duration = current;
    if ((command.contains(QStringLiteral("duration")) || command.contains(QStringLiteral("duration_seconds"))) &&
        !resolveFrames(command, QStringLiteral("duration"), QStringLiteral("duration_seconds"), duration, error)) {
        return false;
    }
    if (duration <= 0) {
        error = QStringLiteral("duration must be at least one frame");
        return false;
    }
    QString titleXml;
    if (!buildTitleXml(command, duration, titleXml, error)) {
        return false;
    }
    QMap<QString, QString> newProps;
    newProps.insert(QStringLiteral("xmldata"), titleXml);
    if (duration != current) {
        newProps.insert(QStringLiteral("out"), clip->framesToTime(duration - 1));
        newProps.insert(QStringLiteral("kdenlive:duration"), clip->framesToTime(duration));
    }
    QMap<QString, QString> oldProps = clip->currentProperties(newProps);
    newProps.insert(QStringLiteral("force_reload"), QStringLiteral("1"));
    oldProps.insert(QStringLiteral("force_reload"), QStringLiteral("1"));
    pCore->bin()->slotEditClipCommand(clip->clipId(), oldProps, newProps);
    pCore->refreshProjectMonitorOnce();
    result[QStringLiteral("bin_id")] = clip->clipId();
    result[QStringLiteral("duration")] = int(clip->frameDuration());
    return true;
}

// ===========================================================================
// timeline / tracks
// ===========================================================================

// ===========================================================================
// audio mixer: track and master volume / pan
//
// The mixer (src/audiomixer/mixerwidget.cpp) does not use the effect stack:
// it keeps one "volume" and one "panner" MLT filter on each audio track's
// tractor (and on the main tractor for the master), marked internal_added
// 237, disabled while neutral. These tools write the same filters, so the
// mixer's state and these tools are one thing; unlike the mixer's sliders,
// each change is an undo step.
// ===========================================================================

static std::unique_ptr<Mlt::Service> mixerService(const std::shared_ptr<TimelineItemModel> &timeline, const QJsonObject &command, QString &label,
                                                  QString &error)
{
    if (command.value(QStringLiteral("master")).toBool(false)) {
        label = QStringLiteral("master");
        return std::make_unique<Mlt::Service>(*timeline->tractor());
    }
    const int trackId = command.value(QStringLiteral("track_id")).toInt(-1);
    if (!timeline->isTrack(trackId)) {
        error = QStringLiteral("give track_id (an audio track from timeline_list) or master: true");
        return nullptr;
    }
    if (!timeline->isAudioTrack(trackId)) {
        error = QStringLiteral("track %1 is a video track; the mixer is for audio tracks").arg(trackId);
        return nullptr;
    }
    std::unique_ptr<Mlt::Producer> track(timeline->tractor()->track(timeline->getTrackMltIndex(trackId)));
    if (!track || !track->is_valid()) {
        error = QStringLiteral("track %1 has no MLT track").arg(trackId);
        return nullptr;
    }
    label = QStringLiteral("track %1").arg(trackId);
    return std::make_unique<Mlt::Service>(*track);
}

// The mixer's filter of this MLT service on the track, created (disabled,
// neutral) as MixerWidget::setupFilters does when it is not there yet.
static std::shared_ptr<Mlt::Filter> mixerFilter(Mlt::Service &service, const char *name, bool create)
{
    std::shared_ptr<Mlt::Filter> fallback;
    for (int i = 0; i < service.filter_count(); ++i) {
        std::shared_ptr<Mlt::Filter> fl(service.filter(i));
        if (!fl || !fl->is_valid() || QString::fromUtf8(fl->get("mlt_service")) != QLatin1String(name)) {
            continue;
        }
        if (fl->get_int("internal_added") == 237) {
            return fl;
        }
        if (!fallback && !fl->property_exists("kdenlive_id") && !fl->property_exists("kdenlive:id")) {
            fallback = fl;
        }
    }
    if (fallback || !create) {
        return fallback;
    }
    std::shared_ptr<Mlt::Filter> fl(new Mlt::Filter(pCore->getProjectProfile(), name));
    if (!fl->is_valid()) {
        return nullptr;
    }
    fl->set("internal_added", 237);
    if (QLatin1String(name) == QLatin1String("panner")) {
        fl->set("start", 0.5);
    }
    fl->set("disable", 1);
    service.attach(*fl);
    return fl;
}

static void describeMixer(Mlt::Service &service, QJsonObject &entry)
{
    std::shared_ptr<Mlt::Filter> level = mixerFilter(service, "volume", false);
    std::shared_ptr<Mlt::Filter> pan = mixerFilter(service, "panner", false);
    entry[QStringLiteral("volume_db")] = (level && level->get_int("disable") == 0) ? level->get_double("level") : 0.0;
    entry[QStringLiteral("pan")] = (pan && pan->get_int("disable") == 0) ? pan->get_double("start") * 2.0 - 1.0 : 0.0;
}

// Sets one mixer filter property as an undo step: value, and disabled when
// neutral, as the mixer does.
static bool setMixerValue(Mlt::Service &service, const char *name, const char *property, double value, bool neutral, const QString &text,
                          QString &error)
{
    std::shared_ptr<Mlt::Filter> fl = mixerFilter(service, name, true);
    if (!fl) {
        error = QStringLiteral("MLT has no %1 filter").arg(QString::fromLatin1(name));
        return false;
    }
    const QString prop = QString::fromLatin1(property);
    const double oldValue = fl->get_double(property);
    const int oldDisable = fl->get_int("disable");
    Fun redo = [fl, prop, value, neutral]() {
        fl->set(prop.toUtf8().constData(), value);
        fl->set("disable", neutral ? 1 : 0);
        pCore->refreshProjectMonitorOnce();
        return true;
    };
    Fun undo = [fl, prop, oldValue, oldDisable]() {
        fl->set(prop.toUtf8().constData(), oldValue);
        fl->set("disable", oldDisable);
        pCore->refreshProjectMonitorOnce();
        return true;
    };
    redo();
    pCore->pushUndo(undo, redo, text);
    return true;
}

bool AiCommands::cmdTrackVolume(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<TimelineItemModel> timeline = currentTimeline(error);
    if (!timeline) {
        return false;
    }
    if (!command.value(QStringLiteral("db")).isDouble() || !std::isfinite(command.value(QStringLiteral("db")).toDouble())) {
        error = QStringLiteral("db is required: the level in dB (0 is unchanged)");
        return false;
    }
    const double db = command.value(QStringLiteral("db")).toDouble();
    if (db < -100 || db > 24) {
        error = QStringLiteral("db must be from -100 to 24");
        return false;
    }
    QString label;
    std::unique_ptr<Mlt::Service> service = mixerService(timeline, command, label, error);
    if (!service || !setMixerValue(*service, "volume", "level", db, qFuzzyIsNull(db), QStringLiteral("Change %1 volume").arg(label), error)) {
        return false;
    }
    describeMixer(*service, result);
    return true;
}

bool AiCommands::cmdTrackPan(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<TimelineItemModel> timeline = currentTimeline(error);
    if (!timeline) {
        return false;
    }
    if (!command.value(QStringLiteral("pan")).isDouble()) {
        error = QStringLiteral("pan is required: -1 left, 0 centre, 1 right");
        return false;
    }
    const double pan = command.value(QStringLiteral("pan")).toDouble();
    if (!std::isfinite(pan) || pan < -1 || pan > 1) {
        error = QStringLiteral("pan must be from -1 (left) to 1 (right)");
        return false;
    }
    if (pCore->audioChannels() != 2) {
        error = QStringLiteral("panning needs a stereo project (this one has %1 audio channels)").arg(pCore->audioChannels());
        return false;
    }
    QString label;
    std::unique_ptr<Mlt::Service> service = mixerService(timeline, command, label, error);
    if (!service || !setMixerValue(*service, "panner", "start", (pan + 1.0) / 2.0, qFuzzyIsNull(pan), QStringLiteral("Change %1 pan").arg(label), error)) {
        return false;
    }
    describeMixer(*service, result);
    return true;
}

// A track's "hide" property is MLT's: bit 1 hides the picture, bit 2 the
// sound. Kdenlive's own buttons (TimelineController::hideTrack) write "1"
// for a playing audio track and "3" for a muted one, "2" for a visible video
// track and "3" for a hidden one; the same values are written here.
static bool trackMuted(const std::shared_ptr<TimelineItemModel> &timeline, int trackId)
{
    return (timeline->getTrackProperty(trackId, QStringLiteral("hide")).toInt() & 2) != 0;
}

static bool trackHidden(const std::shared_ptr<TimelineItemModel> &timeline, int trackId)
{
    return (timeline->getTrackProperty(trackId, QStringLiteral("hide")).toInt() & 1) != 0;
}

static void describeTrack(const std::shared_ptr<TimelineItemModel> &timeline, int trackId, QJsonObject &entry)
{
    entry[QStringLiteral("id")] = trackId;
    entry[QStringLiteral("name")] = timeline->getTrackTagById(trackId);
    entry[QStringLiteral("label")] = timeline->getTrackProperty(trackId, QStringLiteral("kdenlive:track_name")).toString();
    const bool isAudio = timeline->isAudioTrack(trackId);
    entry[QStringLiteral("audio")] = isAudio;
    entry[QStringLiteral("locked")] = timeline->trackIsLocked(trackId);
    if (isAudio) {
        entry[QStringLiteral("muted")] = trackMuted(timeline, trackId);
        if (std::unique_ptr<Mlt::Producer> track{timeline->tractor()->track(timeline->getTrackMltIndex(trackId))}) {
            Mlt::Service service(*track);
            describeMixer(service, entry);
        }
    } else {
        entry[QStringLiteral("hidden")] = trackHidden(timeline, trackId);
    }
}

static std::shared_ptr<Mlt::Link> remapLink(const std::shared_ptr<TimelineItemModel> &timeline, int clipId);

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
        // "name" is the positional tag (V1, A2, ...); the name given at
        // track_add or typed in the track header is the label. Mute and hide
        // come from the track's MLT "hide" property (see trackMuted).
        QJsonObject trackEntry;
        describeTrack(timeline, trackId, trackEntry);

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
                clipEntry[QStringLiteral("speed")] = 100.0 * timeline->getClipSpeed(itemId);
                if (remapLink(timeline, itemId)) {
                    clipEntry[QStringLiteral("time_remap")] = true;
                }
                if (timeline->isInGroup(itemId)) {
                    QJsonArray groupedWith;
                    QList<int> members(timeline->getGroupElements(itemId).cbegin(), timeline->getGroupElements(itemId).cend());
                    std::sort(members.begin(), members.end());
                    for (int member : std::as_const(members)) {
                        if (member != itemId) {
                            groupedWith << member;
                        }
                    }
                    clipEntry[QStringLiteral("grouped_with")] = groupedWith;
                }
                clips << clipEntry;
            } else if (timeline->isComposition(itemId)) {
                QJsonObject compEntry;
                compEntry[QStringLiteral("id")] = itemId;
                compEntry[QStringLiteral("track_id")] = trackId;
                compEntry[QStringLiteral("position")] = timeline->getCompositionPosition(itemId);
                compEntry[QStringLiteral("duration")] = timeline->getCompositionPlaytime(itemId);
                // The background it blends against, as composition_add takes
                // it: a track id, "background" (Kdenlive's black track) or
                // null for automatic. ItemATrack is the forced MLT index (the
                // timeline QML's own "a_track" role), -1 when automatic.
                const int forced = timeline->data(timeline->makeCompositionIndexFromID(itemId), TimelineModel::ItemATrack).toInt();
                if (forced < 0) {
                    compEntry[QStringLiteral("a_track")] = QJsonValue::Null;
                } else if (forced == 0) {
                    compEntry[QStringLiteral("a_track")] = QStringLiteral("background");
                } else {
                    compEntry[QStringLiteral("a_track")] = timeline->getTrackIndexFromPosition(forced - 1);
                }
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

bool AiCommands::cmdTrackSet(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<TimelineItemModel> timeline = currentTimeline(error);
    if (!timeline) {
        return false;
    }
    const int trackId = command.value(QStringLiteral("track_id")).toInt(-1);
    if (!timeline->isTrack(trackId)) {
        error = QStringLiteral("unknown track_id (timeline_list lists them)");
        return false;
    }
    const bool isAudio = timeline->isAudioTrack(trackId);
    for (const QString &field : {QStringLiteral("locked"), QStringLiteral("muted"), QStringLiteral("hidden")}) {
        if (command.contains(field) && !command.value(field).isBool()) {
            error = QStringLiteral("%1 takes true or false").arg(field);
            return false;
        }
    }
    if (command.contains(QStringLiteral("muted")) && !isAudio) {
        error = QStringLiteral("track %1 is a video track: use hidden (muted is for audio tracks)").arg(trackId);
        return false;
    }
    if (command.contains(QStringLiteral("hidden")) && isAudio) {
        error = QStringLiteral("track %1 is an audio track: use muted (hidden is for video tracks)").arg(trackId);
        return false;
    }
    if (command.contains(QStringLiteral("name")) && !command.value(QStringLiteral("name")).isString()) {
        error = QStringLiteral("name takes a string");
        return false;
    }
    if (!command.contains(QStringLiteral("name")) && !command.contains(QStringLiteral("locked")) && !command.contains(QStringLiteral("muted")) &&
        !command.contains(QStringLiteral("hidden"))) {
        error = QStringLiteral("give name, locked, and muted (audio) or hidden (video)");
        return false;
    }

    // One undo step for everything asked, built from the same calls the track
    // header's own buttons make.
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    if (command.contains(QStringLiteral("name"))) {
        const QString name = command.value(QStringLiteral("name")).toString();
        const QString old = timeline->getTrackProperty(trackId, QStringLiteral("kdenlive:track_name")).toString();
        if (name != old) {
            Fun op = [timeline, trackId, name]() {
                timeline->setTrackProperty(trackId, QStringLiteral("kdenlive:track_name"), name);
                return true;
            };
            Fun rev = [timeline, trackId, old]() {
                timeline->setTrackProperty(trackId, QStringLiteral("kdenlive:track_name"), old);
                return true;
            };
            op();
            UPDATE_UNDO_REDO_NOLOCK(op, rev, undo, redo);
        }
    }
    const QString field = isAudio ? QStringLiteral("muted") : QStringLiteral("hidden");
    // setTrackProperty("hide") itself invalidates the track and refreshes the
    // monitor. The UI also calls TimelineModel::updateDuration, which is
    // protected; the project length catches up at the next edit.
    if (command.contains(field)) {
        const bool off = command.value(field).toBool();
        const QString state = off ? QStringLiteral("3") : (isAudio ? QStringLiteral("1") : QStringLiteral("2"));
        const QString old = timeline->getTrackProperty(trackId, QStringLiteral("hide")).toString();
        if (state != old) {
            Fun op = [timeline, trackId, state]() {
                timeline->setTrackProperty(trackId, QStringLiteral("hide"), state);
                return true;
            };
            Fun rev = [timeline, trackId, old]() {
                timeline->setTrackProperty(trackId, QStringLiteral("hide"), old);
                return true;
            };
            op();
            UPDATE_UNDO_REDO_NOLOCK(op, rev, undo, redo);
        }
    }
    if (command.contains(QStringLiteral("locked"))) {
        const bool lock = command.value(QStringLiteral("locked")).toBool();
        if (lock != timeline->trackIsLocked(trackId)) {
            Fun op = [timeline, trackId, lock]() {
                timeline->lockTrack(trackId, lock);
                return true;
            };
            Fun rev = [timeline, trackId, lock]() {
                timeline->lockTrack(trackId, !lock);
                return true;
            };
            op();
            UPDATE_UNDO_REDO_NOLOCK(op, rev, undo, redo);
        }
    }
    pCore->pushUndo(undo, redo, QStringLiteral("Change track"));
    describeTrack(timeline, trackId, result);
    return true;
}

bool AiCommands::cmdTrackDelete(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<TimelineItemModel> timeline = currentTimeline(error);
    if (!timeline) {
        return false;
    }
    const int trackId = command.value(QStringLiteral("track_id")).toInt(-1);
    if (!timeline->isTrack(trackId)) {
        error = QStringLiteral("unknown track_id (timeline_list lists them)");
        return false;
    }
    if (timeline->trackIsLocked(trackId)) {
        error = QStringLiteral("track %1 is locked; unlock it first (track_set locked: false)").arg(trackId);
        return false;
    }
    const int clips = timeline->getTrackClipsCount(trackId);
    if (!timeline->requestTrackDeletion(trackId)) {
        error = QStringLiteral("Kdenlive refused to delete track %1; nothing changed").arg(trackId);
        return false;
    }
    result[QStringLiteral("deleted")] = trackId;
    result[QStringLiteral("clips_removed")] = clips;
    return true;
}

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

    // Insert as a drop onto track_id does (useTargets = false), not through the
    // timeline's target tracks. The audio targets are per bin clip and the UI
    // only sets them when the clip is opened in the clip monitor, which no MCP
    // caller does — through the targets, an audio+video clip landed as picture
    // only and its sound was silently dropped (seen 2026-10-05 with narrated
    // footage). The drop path puts the sound on the mirror audio track and
    // groups the two.
    int id = -1;
    if (!timeline->requestClipInsertion(binId, trackId, position, id, true, false, false)) {
        // The drop fails as a whole when the sound has nowhere to go: a video
        // track added after the project was made has no mirror audio track,
        // or the mirror is occupied there. Place the picture alone ("V" is
        // Kdenlive's video-only drop prefix) and say the sound was not placed,
        // rather than failing a placeable clip or dropping the sound silently.
        // A picture that itself overlaps still fails here.
        std::shared_ptr<ProjectItemModel> model = pCore->projectItemModel();
        std::shared_ptr<ProjectClip> clip = model ? model->getClipByBinID(binId) : nullptr;
        const bool hasBoth = clip && clip->hasAudioAndVideo() && !timeline->isAudioTrack(trackId);
        if (!hasBoth || !timeline->requestClipInsertion(QStringLiteral("V") + binId, trackId, position, id, true, false, false)) {
            error = QStringLiteral("clip insertion failed (does it overlap another clip?)");
            return false;
        }
        result[QStringLiteral("audio_not_placed")] =
            QStringLiteral("the sound had no free audio track mirroring this video track at this position; "
                           "add an audio track (track_add kind \"audio\") or free the mirror track");
    }
    result[QStringLiteral("clip_id")] = id;
    const int partner = timeline->getClipSplitPartner(id);
    if (partner > -1) {
        result[QStringLiteral("audio_clip_id")] = partner;
        result[QStringLiteral("audio_track_id")] = timeline->getClipTrackId(partner);
    }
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
    // All or nothing: a refusal part-way (a clip on a locked track, say)
    // rolls back the deletions already done, and success is one undo entry.
    // Each deletion gets its own local undo/redo because Kdenlive's failing
    // request* calls roll back everything in the undo they were handed
    // ("Undo is processed in requestClipDeletion"); with a shared pair, our
    // own rollback would then replay it a second time.
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    int deleted = 0;
    for (const QJsonValue &value : clipIds) {
        const int id = value.toInt(-1);
        if (!timeline->isItem(id)) {
            continue; // already gone, e.g. the right half of a just-deleted group
        }
        Fun localUndo = []() { return true; };
        Fun localRedo = []() { return true; };
        if (!timeline->requestItemDeletion(id, localUndo, localRedo, false)) {
            undo(); // the earlier, successful deletions
            error = QStringLiteral("failed to delete clip %1 (is its track locked?); nothing was deleted").arg(id);
            return false;
        }
        PUSH_LAMBDA(localRedo, redo);
        PUSH_FRONT_LAMBDA(localUndo, undo);
        ++deleted;
    }
    pCore->pushUndo(undo, redo, deleted == 1 ? QStringLiteral("Delete clip") : QStringLiteral("Delete clips"));
    result[QStringLiteral("deleted")] = deleted;
    return true;
}

// ===========================================================================
// clip speed
// ===========================================================================

// Speed through TimelineModel::requestClipTimeWarp, the call the Clip Speed
// dialog makes (TimelineController::changeItemSpeed): it takes the split
// partner (the audio half) along, changes the clip's length, and is one undo
// step. Its refusals are silent beyond a status-bar message, so the limits
// the dialog enforces are checked here first, with the reason.
bool AiCommands::cmdClipSpeed(const QJsonObject &command, QJsonObject &result, QString &error)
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
    if (!command.value(QStringLiteral("speed")).isDouble()) {
        error = QStringLiteral("speed is required: a percentage, 100 = normal, 200 = twice as fast, negative = backwards");
        return false;
    }
    const double speed = command.value(QStringLiteral("speed")).toDouble();
    if (!std::isfinite(speed) || std::fabs(speed) < 0.01) {
        error = QStringLiteral("speed must be a non-zero percentage (at least 0.01 either way)");
        return false;
    }
    const ClipType::ProducerType type = timeline->getClipState(clipId).second;
    if (type == ClipType::Color || type == ClipType::Image || type == ClipType::Text || type == ClipType::TextTemplate || type == ClipType::QText) {
        error = QStringLiteral("clip %1 is a %2 clip: it has no fixed length, so Kdenlive cannot change its speed").arg(clipId).arg(clipTypeName(type));
        return false;
    }
    const double current = timeline->getClipSpeed(clipId);
    const int playtime = timeline->getClipPlaytime(clipId);
    const double frames = double(playtime) * std::fabs(current) / std::fabs(speed / 100.0);
    if (frames < 1.0) {
        error = QStringLiteral("at %1% clip %2 would be shorter than one frame").arg(speed).arg(clipId);
        return false;
    }
    const int newDuration = qMax(1, int(qRound64(frames)));
    if (newDuration > playtime) {
        QList<int> ids = {clipId};
        const int partner = timeline->getClipSplitPartner(clipId);
        if (partner > -1) {
            ids << partner;
        }
        for (int id : std::as_const(ids)) {
            const int free = timeline->getBlankSizeNearClip(id, true);
            if (newDuration - playtime > free) {
                error = QStringLiteral("at %1% clip %2 needs %3 frames but has room for %4 before what follows it; move or trim that. Nothing changed.")
                            .arg(speed)
                            .arg(id)
                            .arg(newDuration)
                            .arg(playtime + free);
                return false;
            }
        }
    }
    const bool pitch = command.value(QStringLiteral("pitch_compensate")).toBool(false);
    if (!timeline->requestClipTimeWarp(clipId, speed, pitch, true)) {
        error = QStringLiteral("Kdenlive refused to change the speed of clip %1; nothing changed").arg(clipId);
        return false;
    }
    result[QStringLiteral("clip_id")] = clipId;
    result[QStringLiteral("speed")] = 100.0 * timeline->getClipSpeed(clipId);
    result[QStringLiteral("duration")] = timeline->getClipPlaytime(clipId);
    const int partner = timeline->getClipSplitPartner(clipId);
    if (partner > -1) {
        result[QStringLiteral("audio_clip_id")] = partner;
    }
    return true;
}

// ===========================================================================
// time remap (keyframed speed)
//
// What the Time Remap panel does (src/dialogs/timeremap.cpp): turn remapping
// on through TimelineModel::requestClipTimeRemap (the producer becomes an
// MLT chain with a "timeremap" link, for the clip and its audio half), then
// write the link's time_map. A map key is an output position — the clip
// producer's in point plus the frame — as a clock time; its value is the
// source time in seconds. The last key goes one frame later (the panel's
// "HACK" so the last frame is right; RemapView::getKeyframesData). The clip
// is resized first when the map changes its length.
// ===========================================================================

static std::shared_ptr<Mlt::Link> remapLink(const std::shared_ptr<TimelineItemModel> &timeline, int clipId)
{
    std::shared_ptr<Mlt::Producer> prod = timeline->getClipProducer(clipId);
    if (!prod || !prod->is_valid()) {
        return nullptr;
    }
    Mlt::Producer parent = prod->parent();
    if (parent.type() != mlt_service_chain_type) {
        return nullptr;
    }
    Mlt::Chain chain(parent);
    for (int i = 0; i < chain.link_count(); ++i) {
        std::shared_ptr<Mlt::Link> link(chain.link(i));
        if (link && link->is_valid() && QString::fromUtf8(link->get("mlt_service")) == QLatin1String("timeremap")) {
            return link;
        }
    }
    return nullptr;
}

static QJsonArray readRemap(const std::shared_ptr<TimelineItemModel> &timeline, int clipId)
{
    QJsonArray keys;
    std::shared_ptr<Mlt::Link> link = remapLink(timeline, clipId);
    std::shared_ptr<Mlt::Producer> prod = timeline->getClipProducer(clipId);
    if (!link || !prod) {
        return keys;
    }
    const QString map = QString::fromUtf8(link->get("time_map"));
    if (map.isEmpty()) {
        return keys;
    }
    const int in = prod->get_in();
    const double fps = pCore->getCurrentFps();
    const QStringList parts = map.split(QLatin1Char(';'), Qt::SkipEmptyParts);
    for (int i = 0; i < parts.size(); ++i) {
        int pos = prod->time_to_frames(parts.at(i).section(QLatin1Char('='), 0, 0).toUtf8().constData());
        if (i == parts.size() - 1) {
            pos--; // the panel's one-frame-later last key
        }
        const double seconds = parts.at(i).section(QLatin1Char('='), 1).toDouble();
        keys << QJsonObject{{QStringLiteral("frame"), pos - in}, {QStringLiteral("source_frame"), int(std::lround(seconds * fps))}};
    }
    return keys;
}

bool AiCommands::cmdClipTimeRemap(const QJsonObject &command, QJsonObject &result, QString &error)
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
    const ClipType::ProducerType type = timeline->getClipState(clipId).second;
    if (type != ClipType::AV && type != ClipType::Video && type != ClipType::Audio && type != ClipType::Playlist && type != ClipType::Timeline) {
        error = QStringLiteral("clip %1 is a %2 clip; time remapping needs video or audio media").arg(clipId).arg(clipTypeName(type));
        return false;
    }
    if (!qFuzzyCompare(timeline->getClipSpeed(clipId), 1.0)) {
        error = QStringLiteral("clip %1 plays at %2%; set clip_speed back to 100 before remapping").arg(clipId).arg(100 * timeline->getClipSpeed(clipId));
        return false;
    }
    const int partner = timeline->getClipSplitPartner(clipId);
    if (command.contains(QStringLiteral("enabled")) && !command.value(QStringLiteral("enabled")).toBool(true)) {
        if (!remapLink(timeline, clipId)) {
            error = QStringLiteral("clip %1 is not remapped").arg(clipId);
            return false;
        }
        Fun undo = []() { return true; };
        Fun redo = []() { return true; };
        bool ok = true;
        if (partner > -1) {
            ok = timeline->requestClipTimeRemap(partner, false, undo, redo);
        }
        if (!ok || !timeline->requestClipTimeRemap(clipId, false, undo, redo)) {
            undo();
            error = QStringLiteral("Kdenlive refused to turn remapping off for clip %1; nothing changed").arg(clipId);
            return false;
        }
        const ObjectId owner(KdenliveObjectType::TimelineClip, clipId, pCore->currentTimelineId());
        Fun refresh = [owner]() {
            pCore->refreshProjectItem(owner);
            pCore->invalidateItem(owner);
            return true;
        };
        refresh();
        PUSH_LAMBDA(refresh, undo);
        PUSH_LAMBDA(refresh, redo);
        pCore->pushUndo(undo, redo, QStringLiteral("Disable time remap"));
        result[QStringLiteral("clip_id")] = clipId;
        result[QStringLiteral("remapped")] = false;
        result[QStringLiteral("duration")] = timeline->getClipPlaytime(clipId);
        return true;
    }

    // The map, checked before anything changes: output frames from 0, rising;
    // source frames inside the source.
    const QJsonArray input = command.value(QStringLiteral("keyframes")).toArray();
    if (input.size() < 2) {
        error = QStringLiteral("keyframes needs at least two {frame, source_frame} (or enabled: false)");
        return false;
    }
    const int sourceLength = [&]() {
        std::shared_ptr<ProjectClip> binClip = pCore->projectItemModel()->getClipByBinID(timeline->getClipBinId(clipId));
        return binClip ? int(binClip->frameDuration()) : 0;
    }();
    QMap<int, int> map;
    for (const QJsonValue &value : input) {
        const QJsonObject key = value.toObject();
        if (!key.value(QStringLiteral("frame")).isDouble() || !key.value(QStringLiteral("source_frame")).isDouble()) {
            error = QStringLiteral("every keyframe needs frame and source_frame (whole frames)");
            return false;
        }
        const int frame = key.value(QStringLiteral("frame")).toInt();
        const int source = key.value(QStringLiteral("source_frame")).toInt();
        if (frame < 0 || source < 0 || (sourceLength > 0 && source >= sourceLength)) {
            error = QStringLiteral("frame %1 -> source %2: frames start at 0 and the source has frames 0 to %3").arg(frame).arg(source).arg(sourceLength - 1);
            return false;
        }
        if (map.contains(frame)) {
            error = QStringLiteral("two keyframes at frame %1").arg(frame);
            return false;
        }
        map.insert(frame, source);
    }
    if (map.firstKey() != 0) {
        error = QStringLiteral("the first keyframe must be at frame 0 (the clip's first frame)");
        return false;
    }
    const int length = map.lastKey() + 1;
    const bool pitch = command.value(QStringLiteral("pitch_compensate")).toBool(false);
    const bool blend = command.value(QStringLiteral("blend_frames")).toBool(false);

    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    const bool wasRemapped = remapLink(timeline, clipId) != nullptr;
    if (!wasRemapped) {
        bool ok = true;
        if (partner > -1) {
            ok = timeline->requestClipTimeRemap(partner, true, undo, redo);
        }
        if (!ok || !timeline->requestClipTimeRemap(clipId, true, undo, redo)) {
            undo();
            error = QStringLiteral("Kdenlive refused to remap clip %1; nothing changed").arg(clipId);
            return false;
        }
    }
    if (length != timeline->getClipPlaytime(clipId)) {
        // Resize first so the map is not cut (as the panel does). Room after
        // the clip is checked by the resize itself.
        int size = length;
        int partnerSize = length;
        if (!timeline->requestItemResize(clipId, size, true, true, undo, redo) ||
            (partner > -1 && !timeline->requestItemResize(partner, partnerSize, true, true, undo, redo))) {
            undo();
            error = QStringLiteral("clip %1 cannot become %2 frames long (what follows it is in the way); nothing changed").arg(clipId).arg(length);
            return false;
        }
    }
    std::shared_ptr<Mlt::Link> link = remapLink(timeline, clipId);
    std::shared_ptr<Mlt::Producer> prod = timeline->getClipProducer(clipId);
    if (!link || !prod) {
        undo();
        error = QStringLiteral("clip %1 has no remap link after enabling it; nothing changed").arg(clipId);
        return false;
    }
    std::shared_ptr<Mlt::Link> partnerLink = partner > -1 ? remapLink(timeline, partner) : nullptr;
    const int in = prod->get_in();
    const double fps = pCore->getCurrentFps();
    Mlt::Properties clock;
    clock.set("_profile", pCore->getProjectProfile().get_profile(), 0);
    QStringList parts;
    for (auto it = map.constBegin(); it != map.constEnd(); ++it) {
        const int offset = (it.key() == map.lastKey()) ? 1 : 0;
        parts << QStringLiteral("%1=%2").arg(QString::fromUtf8(clock.frames_to_time(in + it.key() + offset, mlt_time_clock))).arg(GenTime(it.value(), fps).seconds());
    }
    const QString newMap = parts.join(QLatin1Char(';'));
    const QString oldMap = QString::fromUtf8(link->get("time_map"));
    const int oldPitch = link->get_int("pitch");
    const QString oldMode = QString::fromUtf8(link->get("image_mode"));
    Fun apply = [link, partnerLink, newMap, pitch, blend]() {
        for (const auto &l : {link, partnerLink}) {
            if (l) {
                l->set("time_map", newMap.toUtf8().constData());
                l->set("pitch", pitch ? 1 : 0);
                l->set("image_mode", blend ? "blend" : "nearest");
            }
        }
        return true;
    };
    Fun revert = [link, partnerLink, oldMap, oldPitch, oldMode]() {
        for (const auto &l : {link, partnerLink}) {
            if (l) {
                l->set("time_map", oldMap.toUtf8().constData());
                l->set("pitch", oldPitch);
                l->set("image_mode", oldMode.toUtf8().constData());
            }
        }
        return true;
    };
    apply();
    UPDATE_UNDO_REDO_NOLOCK(apply, revert, undo, redo);
    const ObjectId owner(KdenliveObjectType::TimelineClip, clipId, pCore->currentTimelineId());
    Fun refresh = [owner]() {
        pCore->refreshProjectItem(owner);
        pCore->invalidateItem(owner);
        return true;
    };
    refresh();
    PUSH_LAMBDA(refresh, undo);
    PUSH_LAMBDA(refresh, redo);
    pCore->pushUndo(undo, redo, QStringLiteral("Edit time remap"));
    result[QStringLiteral("clip_id")] = clipId;
    result[QStringLiteral("remapped")] = true;
    result[QStringLiteral("duration")] = timeline->getClipPlaytime(clipId);
    result[QStringLiteral("keyframes")] = readRemap(timeline, clipId);
    return true;
}

// ===========================================================================
// ranges: lift / extract, multicam
// ===========================================================================

bool AiCommands::rangeFromCommand(const QJsonObject &command, int &in, int &out, QString &error)
{
    if (!resolveFrames(command, QStringLiteral("in"), QStringLiteral("in_seconds"), in, error) ||
        !resolveFrames(command, QStringLiteral("out"), QStringLiteral("out_seconds"), out, error)) {
        return false;
    }
    if (out <= in) {
        error = QStringLiteral("out must be after in");
        return false;
    }
    return true;
}

// Lift (leave a gap) or extract (close it up, a ripple delete) a range on
// some tracks, as the timeline's zone Lift / Extract do
// (TimelineFunctions::extractZone). All or nothing, one undo step.
bool AiCommands::cmdRangeRemove(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<TimelineItemModel> timeline = currentTimeline(error);
    if (!timeline) {
        return false;
    }
    int in = 0;
    int out = 0;
    if (!rangeFromCommand(command, in, out, error)) {
        return false;
    }
    QVector<int> tracks;
    if (command.contains(QStringLiteral("track_ids"))) {
        for (const QJsonValue &value : command.value(QStringLiteral("track_ids")).toArray()) {
            const int id = value.toInt(-1);
            if (!timeline->isTrack(id)) {
                error = QStringLiteral("unknown track id %1; nothing changed").arg(value.toVariant().toString());
                return false;
            }
            if (timeline->trackIsLocked(id)) {
                error = QStringLiteral("track %1 is locked; nothing changed").arg(id);
                return false;
            }
            tracks << id;
        }
        if (tracks.isEmpty()) {
            error = QStringLiteral("track_ids is empty");
            return false;
        }
    } else {
        for (int id : timeline->getAllTracksIds()) {
            if (!timeline->trackIsLocked(id)) {
                tracks << id;
            }
        }
    }
    const bool ripple = command.value(QStringLiteral("ripple")).toBool(true);
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    if (!TimelineFunctions::extractZoneWithUndo(timeline, tracks, QPoint(in, out), !ripple, -1, {}, undo, redo)) {
        undo();
        error = QStringLiteral("Kdenlive refused to remove frames %1-%2; nothing changed").arg(in).arg(out);
        return false;
    }
    pCore->pushUndo(undo, redo, ripple ? QStringLiteral("Extract zone") : QStringLiteral("Lift zone"));
    result[QStringLiteral("in")] = in;
    result[QStringLiteral("out")] = out;
    result[QStringLiteral("ripple")] = ripple;
    result[QStringLiteral("duration")] = timeline->duration();
    return true;
}

// Multicam: keep one video track's picture for a range by lifting every other
// unlocked video track there, as the multicam tool does
// (TimelineController::processMultitrackOperation).
bool AiCommands::cmdMulticamSelect(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<TimelineItemModel> timeline = currentTimeline(error);
    if (!timeline) {
        return false;
    }
    const int keep = command.value(QStringLiteral("track_id")).toInt(-1);
    if (!timeline->isTrack(keep) || timeline->isAudioTrack(keep)) {
        error = QStringLiteral("track_id must be a video track (the camera to keep)");
        return false;
    }
    int in = 0;
    int out = 0;
    if (!rangeFromCommand(command, in, out, error)) {
        return false;
    }
    QVector<int> tracks;
    for (int id : timeline->getAllTracksIds()) {
        if (id != keep && !timeline->isAudioTrack(id) && !timeline->trackIsLocked(id)) {
            tracks << id;
        }
    }
    if (tracks.isEmpty()) {
        error = QStringLiteral("there is no other unlocked video track to cut away from");
        return false;
    }
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    if (!TimelineFunctions::extractZoneWithUndo(timeline, tracks, QPoint(in, out), true, -1, {}, undo, redo)) {
        undo();
        error = QStringLiteral("Kdenlive refused the multicam cut; nothing changed");
        return false;
    }
    pCore->pushUndo(undo, redo, QStringLiteral("Multicam"));
    QJsonArray lifted;
    for (int id : std::as_const(tracks)) {
        lifted << id;
    }
    result[QStringLiteral("kept")] = keep;
    result[QStringLiteral("lifted_tracks")] = lifted;
    return true;
}

// ===========================================================================
// effects
// ===========================================================================

static void stampEffectTarget(const QJsonObject &command, QJsonObject &result);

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
    int clipId = -1;
    QString label;
    std::shared_ptr<EffectStackModel> stack = effectStackFor(command, clipId, label, error);
    if (!stack) {
        return false;
    }
    const QString effectId = command.value(QStringLiteral("effect_id")).toString();
    if (!EffectsRepository::get()->exists(effectId)) {
        error = QStringLiteral("unknown effect_id: ") + effectId;
        return false;
    }
    if (command.contains(QStringLiteral("track_id"))) {
        // A track's stack takes only its own kind of effect.
        const bool audioTrack = timeline->isAudioTrack(command.value(QStringLiteral("track_id")).toInt());
        const bool audioEffect = EffectsRepository::get()->isAudioEffect(effectId);
        if (audioEffect != audioTrack) {
            error = QStringLiteral("%1 is %2 effect and %3 is %4 track")
                        .arg(effectId, audioEffect ? QStringLiteral("an audio") : QStringLiteral("a video"), label,
                             audioTrack ? QStringLiteral("an audio") : QStringLiteral("a video"));
            return false;
        }
    }
    const QJsonObject params = command.value(QStringLiteral("params")).toObject();
    std::shared_ptr<EffectItemModel> effect = clipId >= 0 ? appendClipEffect(timeline, clipId, effectId, params.keys(), error)
                                                          : appendStackEffect(stack, label, effectId, params.keys(), error);
    if (!effect) {
        return false;
    }
    for (auto it = params.constBegin(); it != params.constEnd(); ++it) {
        setParameterUndoable(effect, it.key(), it.value().toVariant().toString());
    }
    stampEffectTarget(command, result);
    result[QStringLiteral("effect_id")] = effectId;
    result[QStringLiteral("row")] = effect->row();
    return true;
}

bool AiCommands::cmdClipEffects(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<TimelineItemModel> timeline = currentTimeline(error);
    if (!timeline) {
        return false;
    }
    int clipId = -1;
    QString label;
    std::shared_ptr<EffectStackModel> stack = effectStackFor(command, clipId, label, error);
    if (!stack) {
        return false;
    }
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
    int clipId = -1;
    QString label;
    std::shared_ptr<EffectStackModel> stack = effectStackFor(command, clipId, label, error);
    if (!stack) {
        return false;
    }
    const int row = command.value(QStringLiteral("row")).toInt(-1);
    if (row < 0 || row >= stack->rowCount()) {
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
    stampEffectTarget(command, result);
    return true;
}

// The effect stack a command names: a timeline clip's (clip_id), a track's
// (track_id) or the master's (master: true). clipId is -1 unless it is a clip.
std::shared_ptr<EffectStackModel> AiCommands::effectStackFor(const QJsonObject &command, int &clipId, QString &label, QString &error)
{
    std::shared_ptr<TimelineItemModel> timeline = currentTimeline(error);
    if (!timeline) {
        return nullptr;
    }
    clipId = -1;
    std::shared_ptr<EffectStackModel> stack;
    if (command.contains(QStringLiteral("clip_id"))) {
        clipId = command.value(QStringLiteral("clip_id")).toInt(-1);
        if (clipId < 0 || !timeline->isClip(clipId)) {
            error = QStringLiteral("unknown clip_id");
            return nullptr;
        }
        label = QStringLiteral("clip %1").arg(clipId);
        stack = timeline->getClipEffectStackModel(clipId);
    } else if (command.contains(QStringLiteral("track_id"))) {
        const int trackId = command.value(QStringLiteral("track_id")).toInt(-1);
        if (!timeline->isTrack(trackId)) {
            error = QStringLiteral("unknown track_id");
            return nullptr;
        }
        label = QStringLiteral("track %1").arg(trackId);
        stack = timeline->getTrackEffectStackModel(trackId);
    } else if (command.value(QStringLiteral("master")).toBool(false)) {
        label = QStringLiteral("the master");
        stack = timeline->getMasterEffectStackModel();
    } else {
        error = QStringLiteral("give clip_id, track_id, or master: true");
        return nullptr;
    }
    if (!stack) {
        error = QStringLiteral("%1 has no effect stack").arg(label);
    }
    return stack;
}

// Copies the target (clip_id / track_id / master, and row) of command into result.
static void stampEffectTarget(const QJsonObject &command, QJsonObject &result)
{
    for (const QString &key : {QStringLiteral("clip_id"), QStringLiteral("track_id"), QStringLiteral("master")}) {
        if (command.contains(key)) {
            result[key] = command.value(key);
        }
    }
    if (command.contains(QStringLiteral("row"))) {
        result[QStringLiteral("row")] = command.value(QStringLiteral("row")).toInt();
    }
}

std::shared_ptr<EffectItemModel> AiCommands::effectAt(const QJsonObject &command, int &clipId, QString &error)
{
    QString label;
    std::shared_ptr<EffectStackModel> stack = effectStackFor(command, clipId, label, error);
    if (!stack) {
        return nullptr;
    }
    if (!command.value(QStringLiteral("row")).isDouble()) {
        error = QStringLiteral("row is required (the row in clip_effects)");
        return nullptr;
    }
    const int row = command.value(QStringLiteral("row")).toInt(-1);
    if (row < 0 || row >= stack->rowCount()) {
        error = QStringLiteral("%1 has no effect row %2").arg(label).arg(row);
        return nullptr;
    }
    std::shared_ptr<EffectItemModel> effect = std::dynamic_pointer_cast<EffectItemModel>(stack->getEffectStackRow(row));
    if (!effect) {
        error = QStringLiteral("%1 row %2 is an effect group, not an effect").arg(label).arg(row);
        return nullptr;
    }
    return effect;
}

bool AiCommands::cmdEffectParams(const QJsonObject &command, QJsonObject &result, QString &error)
{
    int clipId = -1;
    std::shared_ptr<EffectItemModel> effect = effectAt(command, clipId, error);
    if (!effect) {
        return false;
    }
    QJsonArray params;
    for (int row = 0; row < effect->rowCount(); ++row) {
        params << describeParam(effect, effect->index(row, 0));
    }
    stampEffectTarget(command, result);
    result[QStringLiteral("effect_id")] = effect->getAssetId();
    result[QStringLiteral("name")] = EffectsRepository::get()->getName(effect->getAssetId());
    result[QStringLiteral("enabled")] = effect->isAssetEnabled();
    result[QStringLiteral("params")] = params;
    return true;
}

bool AiCommands::cmdEffectSet(const QJsonObject &command, QJsonObject &result, QString &error)
{
    int clipId = -1;
    std::shared_ptr<EffectItemModel> effect = effectAt(command, clipId, error);
    if (!effect) {
        return false;
    }
    QJsonArray changed;
    if (!setParamsUndoable(effect, command.value(QStringLiteral("params")).toObject(), changed, error)) {
        return false;
    }
    stampEffectTarget(command, result);
    result[QStringLiteral("changed")] = changed;
    return true;
}

bool AiCommands::cmdEffectKeyframes(const QJsonObject &command, QJsonObject &result, QString &error)
{
    int clipId = -1;
    std::shared_ptr<EffectItemModel> effect = effectAt(command, clipId, error);
    if (!effect) {
        return false;
    }
    if (!applyKeyframes(effect, command, result, error)) {
        return false;
    }
    stampEffectTarget(command, result);
    return true;
}

bool AiCommands::applyKeyframes(const std::shared_ptr<AssetParameterModel> &model, const QJsonObject &command, QJsonObject &result, QString &error)
{
    const QString name = command.value(QStringLiteral("param")).toString();
    const QModelIndex idx = paramIndex(model, name);
    if (!idx.isValid()) {
        error = QStringLiteral("no parameter \"%1\"; the _params tool lists them").arg(name);
        return false;
    }
    const ParamType type = paramType(model, idx);
    if (!paramKeyframable(type)) {
        error = QStringLiteral("parameter \"%1\" (%2) cannot be keyframed over MCP").arg(name, paramTypeName(type));
        return false;
    }
    const QJsonArray input = command.value(QStringLiteral("keyframes")).toArray();
    if (input.isEmpty()) {
        error = QStringLiteral("keyframes is required: at least one {frame, value}; to drop the animation, set a single value");
        return false;
    }
    QList<KeyIn> keys;
    for (const QJsonValue &entry : input) {
        const QJsonObject key = entry.toObject();
        int frame = 0;
        if (!key.contains(QStringLiteral("frame")) && !key.contains(QStringLiteral("seconds"))) {
            error = QStringLiteral("every keyframe needs frame (or seconds)");
            return false;
        }
        if (!resolveFrames(key, QStringLiteral("frame"), QStringLiteral("seconds"), frame, error)) {
            return false;
        }
        if (!key.contains(QStringLiteral("value"))) {
            error = QStringLiteral("keyframe at frame %1 has no value").arg(frame);
            return false;
        }
        mlt_keyframe_type kfType = mlt_keyframe_linear;
        if (key.contains(QStringLiteral("type"))) {
            const QString typeName = key.value(QStringLiteral("type")).toString();
            bool found = false;
            for (const auto &known : keyframeTypes()) {
                if (known.first == typeName) {
                    kfType = known.second;
                    found = true;
                }
            }
            if (!found) {
                error = QStringLiteral("unknown keyframe type \"%1\"; one of: %2").arg(typeName, keyframeTypeNames().join(QStringLiteral(", ")));
                return false;
            }
        }
        keys.append({frame, key.value(QStringLiteral("value")), kfType});
    }
    QString anim;
    if (!buildAnimation(model, idx, keys, anim, error)) {
        return false;
    }
    pCore->pushUndo(new AssetUpdateCommand(model, {{name, anim}}));
    result[QStringLiteral("param")] = name;
    result[QStringLiteral("keyframes")] = readKeyframes(model, idx);
    return true;
}

bool AiCommands::cmdEffectEnable(const QJsonObject &command, QJsonObject &result, QString &error)
{
    int clipId = -1;
    std::shared_ptr<EffectItemModel> effect = effectAt(command, clipId, error);
    if (!effect) {
        return false;
    }
    if (!command.value(QStringLiteral("enabled")).isBool()) {
        error = QStringLiteral("enabled (true or false) is required");
        return false;
    }
    const bool enabled = command.value(QStringLiteral("enabled")).toBool();
    const bool changed = effect->isAssetEnabled() != enabled;
    if (changed) {
        Fun undo = []() { return true; };
        Fun redo = []() { return true; };
        effect->markEnabled(enabled, undo, redo);
        pCore->pushUndo(undo, redo, enabled ? QStringLiteral("Enable effect") : QStringLiteral("Disable effect"));
    }
    stampEffectTarget(command, result);
    result[QStringLiteral("enabled")] = effect->isAssetEnabled();
    result[QStringLiteral("changed")] = changed;
    return true;
}

// ===========================================================================
// effect analysis (motion tracking and other analysed effects)
//
// What an effect's "Analyse" button does (ButtonParamWidget): run the
// effect's filter job (FilterTask) over the item with its current settings,
// and store the result in the effect's key parameter (for the motion tracker,
// the tracked rectangle as keyframes). The result lands through
// AssetParameterModel::setParametersFromTask, an undo step.
// ===========================================================================

bool AiCommands::cmdEffectAnalyse(const QJsonObject &command, QJsonObject &result, QString &error)
{
    int clipId = -1;
    std::shared_ptr<EffectItemModel> effect = effectAt(command, clipId, error);
    if (!effect) {
        return false;
    }
    QModelIndex jobIdx;
    for (int row = 0; row < effect->rowCount() && !jobIdx.isValid(); ++row) {
        const QModelIndex idx = effect->index(row, 0);
        if (paramType(effect, idx) == ParamType::Filterjob) {
            jobIdx = idx;
        }
    }
    if (!jobIdx.isValid()) {
        error = QStringLiteral("%1 has nothing to analyse (no analysis job)").arg(effect->getAssetId());
        return false;
    }
    const QVariantList filterData = effect->data(jobIdx, AssetParameterModel::FilterJobParamsRole).toList();
    const QStringList addedParams = effect->data(jobIdx, AssetParameterModel::FilterParamsRole).toString().split(QLatin1Char(' '), Qt::SkipEmptyParts);
    const QStringList consumerParams =
        effect->data(jobIdx, AssetParameterModel::FilterConsumerParamsRole).toString().split(QLatin1Char(' '), Qt::SkipEmptyParts);
    QString keyParam;
    QString keyDefault;
    std::unordered_map<QString, QString> fData;
    for (const QVariant &element : filterData) {
        const QStringList d = element.toStringList();
        if (d.size() == 2) {
            fData.insert({d.at(0), d.at(1)});
            if (d.at(0) == QLatin1String("key")) {
                keyParam = d.at(1);
            } else if (d.at(0) == QLatin1String("keydefault")) {
                keyDefault = d.at(1);
            }
        }
    }
    const QString service = effect->getParam(QStringLiteral("mlt_service"));
    const bool isTracker = service == QLatin1String("opencv.tracker") || effect->getAssetId() == QLatin1String("opencv.tracker");

    // The tracker starts from a rectangle: the one given, or the first
    // keyframe of its results, or the effect's default (as the button does).
    QString initialRect;
    if (isTracker) {
        if (command.contains(QStringLiteral("rect"))) {
            const QStringList parts = command.value(QStringLiteral("rect")).toString().split(QLatin1Char(' '), Qt::SkipEmptyParts);
            bool ok = parts.size() == 4;
            for (const QString &part : parts) {
                bool partOk = false;
                part.toInt(&partOk);
                ok = ok && partOk;
            }
            if (!ok) {
                error = QStringLiteral("rect must be \"x y width height\" in pixels, the area to follow on the item's first frame");
                return false;
            }
            initialRect = parts.join(QLatin1Char(' '));
        } else {
            initialRect = effect->getParam(keyParam);
            if (initialRect.contains(QLatin1Char('='))) {
                initialRect = initialRect.section(QLatin1Char('='), 1);
            }
            initialRect = initialRect.section(QLatin1Char(';'), 0, 0);
            if (initialRect.isEmpty() || initialRect.contains(QLatin1Char('%'))) {
                error = QStringLiteral("give rect: \"x y width height\" in pixels, the area to follow on the item's first frame");
                return false;
            }
        }
    }
    std::unordered_map<QString, QVariant> fParams;
    for (const auto &param : effect->getAllParameters()) {
        if (param.first == keyParam || (isTracker && param.first == QLatin1String("rect"))) {
            continue;
        }
        fParams.insert({param.first, param.second});
    }
    if (isTracker) {
        fParams.insert({QStringLiteral("rect"), initialRect});
    }
    for (const QString &p : addedParams) {
        if (p.contains(QLatin1Char('='))) {
            fParams.insert({p.section(QLatin1Char('='), 0, 0), p.section(QLatin1Char('='), 1)});
        }
    }
    const ObjectId owner = effect->getOwnerId();
    QString binId;
    int in = -1;
    int out = -1;
    if (owner.type == KdenliveObjectType::TimelineClip) {
        binId = pCore->getTimelineClipBinId(owner);
        in = pCore->getItemIn(owner);
        out = in + pCore->getItemDuration(owner);
    } else {
        binId = QStringLiteral("-1");
        in = 0;
        out = pCore->getItemDuration(owner);
    }
    const int undoBefore = pCore->undoStack()->index();
    FilterTask::start(owner, binId, effect, service, in, out, fParams, fData, consumerParams, nullptr);
    const int timeoutMs = qMax(0, command.contains(QStringLiteral("timeout_ms")) ? command.value(QStringLiteral("timeout_ms")).toInt() : 120000);
    QElapsedTimer timer;
    timer.start();
    // Done when the job has finished and its result has been applied (a
    // queued setParametersFromTask, which pushes an undo entry, even when
    // the result equals the old value). A job that ends without one failed.
    auto applied = [undoBefore]() { return pCore->undoStack()->index() != undoBefore; };
    while (pCore->taskManager.hasPendingJob(owner, AbstractTask::FILTERCLIPJOB) && !applied() && timer.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    }
    QElapsedTimer settle;
    settle.start();
    while (!applied() && settle.elapsed() < 1000 && timer.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    }
    if (!applied()) {
        const bool running = pCore->taskManager.hasPendingJob(owner, AbstractTask::FILTERCLIPJOB);
        pCore->taskManager.discardJobs(owner, AbstractTask::FILTERCLIPJOB);
        error = running ? QStringLiteral("the analysis did not finish within %1 ms").arg(timeoutMs)
                        : QStringLiteral("the analysis failed (Kdenlive's status bar says why); nothing changed");
        return false;
    }
    stampEffectTarget(command, result);
    result[QStringLiteral("param")] = keyParam;
    const QModelIndex keyIdx = paramIndex(effect, keyParam);
    if (keyIdx.isValid() && paramKeyframable(paramType(effect, keyIdx))) {
        result[QStringLiteral("keyframes")] = readKeyframes(effect, keyIdx);
    } else {
        result[QStringLiteral("value")] = effect->getParam(keyParam);
    }
    return true;
}

// ---- effect_move (goes after cmdEffectEnable) ----

bool AiCommands::cmdEffectMove(const QJsonObject &command, QJsonObject &result, QString &error)
{
    int clipId = -1;
    std::shared_ptr<EffectItemModel> effect = effectAt(command, clipId, error);
    if (!effect) {
        return false;
    }
    QString label;
    std::shared_ptr<EffectStackModel> stack = effectStackFor(command, clipId, label, error);
    const int row = command.value(QStringLiteral("row")).toInt();
    if (!command.value(QStringLiteral("to_row")).isDouble()) {
        error = QStringLiteral("to_row is required");
        return false;
    }
    const int toRow = command.value(QStringLiteral("to_row")).toInt(-1);
    if (toRow < 0 || toRow >= stack->rowCount()) {
        error = QStringLiteral("to_row must be from 0 to %1").arg(stack->rowCount() - 1);
        return false;
    }
    if (toRow != row) {
        // moveEffectWithUndo takes the insertion row before the effect is
        // taken out (Qt's move convention); to_row is where it ends up.
        const int dest = toRow > row ? toRow + 1 : toRow;
        Fun undo = []() { return true; };
        Fun redo = []() { return true; };
        if (!stack->moveEffectWithUndo(dest, effect, undo, redo)) {
            error = QStringLiteral("Kdenlive refused to move the effect");
            return false;
        }
        pCore->pushUndo(undo, redo, QStringLiteral("Move effect"));
    }
    QJsonArray order;
    for (int r = 0; r < stack->rowCount(); ++r) {
        if (auto item = std::dynamic_pointer_cast<EffectItemModel>(stack->getEffectStackRow(r))) {
            order << item->getAssetId();
        }
    }
    stampEffectTarget(command, result);
    result[QStringLiteral("order")] = order;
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

    if (fadeIn <= 0 && fadeOut <= 0) {
        error = QStringLiteral("give in_frames and/or out_frames (or the _seconds forms), greater than zero");
        return false;
    }
    std::shared_ptr<EffectStackModel> stack = timeline->getClipEffectStackModel(clipId);
    if (!stack) {
        error = QStringLiteral("clip has no effect stack");
        return false;
    }
    // Checked before either fade is touched, so a refusal never leaves one
    // fade applied and the other not. The video half of an A/V clip carries
    // no audio; its audio is the linked clip on an audio track.
    if (timeline->getClipState(clipId).first == PlaylistState::VideoOnly) {
        error = QStringLiteral("clip %1 is video only, it has no audio to fade").arg(clipId);
        const int partner = timeline->getClipSplitPartner(clipId);
        if (partner > -1) {
            error += QStringLiteral(" — its audio is clip %1").arg(partner);
        }
        return false;
    }

    // "fadein"/"fadeout" are the effects EffectStackModel itself appends for
    // the timeline's drag-a-fade handles (data/effects/fadein.xml,
    // fadeout.xml; they only exist once Kdenlive is installed). An existing
    // row is reused; otherwise one is added to THIS clip only.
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
        if (!stack->getAssetModelById(effectId) && !appendClipEffect(timeline, clipId, effectId, {}, error)) {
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
    if (!command.value(QStringLiteral("db")).isDouble() || !std::isfinite(db) || db < -100 || db > 50) {
        error = QStringLiteral("db must be a number from -100 to 50");
        return false;
    }

    std::shared_ptr<EffectStackModel> stack = timeline->getClipEffectStackModel(clipId);
    if (!stack) {
        error = QStringLiteral("clip has no effect stack (is it an audio clip?)");
        return false;
    }
    // One volume row per clip: an existing one (the built-in, possibly
    // disabled, row an audio clip can carry, or one added earlier) is
    // reused and enabled, so repeated calls set the level rather than
    // stacking gains. getBuiltInEffect() only finds the built-in instance,
    // so the row is found by scanning the stack for its asset id.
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
    if (timeline->getClipState(clipId).first == PlaylistState::VideoOnly) {
        error = QStringLiteral("clip %1 is video only, it has no audio").arg(clipId);
        const int partner = timeline->getClipSplitPartner(clipId);
        if (partner > -1) {
            error += QStringLiteral(" — its audio is clip %1").arg(partner);
        }
        return false;
    }
    std::shared_ptr<EffectItemModel> volume = findVolumeRow();
    if (!volume) {
        volume = appendClipEffect(timeline, clipId, QStringLiteral("volume"), {QStringLiteral("level")}, error);
        if (!volume) {
            return false;
        }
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
    if (duration <= 0) {
        error = QStringLiteral("duration must be at least one frame");
        return false;
    }
    // a_track is validated BEFORE the insertion, so a bad one changes
    // nothing. It must be a track below b_track: a composition blends its
    // own track over something underneath it.
    int aTrackMlt = -1;
    if (command.contains(QStringLiteral("a_track"))) {
        const int aTrackId = command.value(QStringLiteral("a_track")).toInt(-1);
        if (aTrackId < 0 || !timeline->isTrack(aTrackId)) {
            error = QStringLiteral("unknown a_track");
            return false;
        }
        if (timeline->getTrackPosition(aTrackId) >= timeline->getTrackPosition(bTrack)) {
            error = QStringLiteral("a_track must be below b_track");
            return false;
        }
        // setCompositionATrack takes the track's MLT index, which is its
        // position + 1 because of the black background track Kdenlive keeps
        // at index 0 (TimelineModel::getTrackMltIndex; setCompositionATrack
        // maps it back with getTrackIndexFromPosition(aTrack - 1)). Passing
        // the bare position blended against the track one below.
        aTrackMlt = timeline->getTrackMltIndex(aTrackId);
    }

    // Direction, as TimelineController::insertComposition decides it for a
    // composition dropped in the UI: when the clip on b_track ends before the
    // clip underneath, the handoff runs top to bottom and the transition must
    // be reversed. Without this a dissolve from an upper clip into a lower one
    // plays backwards (seen 2026-10-05: the incoming scene flashed in at the
    // first frame and the outgoing one faded back). An explicit "reverse"
    // overrides the automatic choice.
    bool reverse = false;
    if (command.contains(QStringLiteral("reverse"))) {
        reverse = command.value(QStringLiteral("reverse")).toBool();
    } else {
        int bottomTid = -1;
        if (aTrackMlt > 0) {
            bottomTid = command.value(QStringLiteral("a_track")).toInt(-1);
        } else {
            const int belowPos = timeline->getPreviousVideoTrackPos(bTrack);
            if (belowPos > 0) {
                bottomTid = timeline->getTrackIndexFromPosition(belowPos - 1);
            }
        }
        const int topClip = timeline->getClipByPosition(bTrack, position);
        const int bottomClip = bottomTid > -1 ? timeline->getClipByPosition(bottomTid, position) : -1;
        if (topClip > -1 && bottomClip > -1) {
            reverse = timeline->getClipPosition(topClip) + timeline->getClipPlaytime(topClip) <
                      timeline->getClipPosition(bottomClip) + timeline->getClipPlaytime(bottomClip);
        }
    }
    if (reverse) {
        if (type == QLatin1String("dissolve")) {
            transProps->set("reverse", 1);
        } else if (type == QLatin1String("composite")) {
            transProps->set("invert", 1);
        } else if (type == QLatin1String("wipe")) {
            transProps->set("geometry", "0=0% 0% 100% 100% 100%;-1=0% 0% 100% 100% 0%");
        } else if (type == QLatin1String("slide")) {
            transProps->set("rect", "0=0% 0% 100% 100% 100%;-1=100% 0% 100% 100% 100%");
        }
    }

    int id = -1;
    if (!timeline->requestCompositionInsertion(type, bTrack, position, duration, std::move(transProps), id)) {
        error = QStringLiteral("composition insertion failed (does it overlap another composition on that track?)");
        return false;
    }
    if (aTrackMlt > 0) {
        TimelineFunctions::setCompositionATrack(timeline, id, aTrackMlt);
    }
    result[QStringLiteral("composition_id")] = id;
    result[QStringLiteral("reversed")] = reverse;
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

// ---- compositions (go after cmdCompositionList) ----

std::shared_ptr<AssetParameterModel> AiCommands::compositionAt(const QJsonObject &command, int &compoId, QString &error)
{
    std::shared_ptr<TimelineItemModel> timeline = currentTimeline(error);
    if (!timeline) {
        return nullptr;
    }
    compoId = command.value(QStringLiteral("composition_id")).toInt(-1);
    if (compoId < 0 || !timeline->isComposition(compoId)) {
        error = QStringLiteral("unknown composition_id (timeline_list lists them)");
        return nullptr;
    }
    std::shared_ptr<AssetParameterModel> model = timeline->getCompositionParameterModel(compoId);
    if (!model) {
        error = QStringLiteral("composition %1 has no parameters").arg(compoId);
    }
    return model;
}

static void describeComposition(const std::shared_ptr<TimelineItemModel> &timeline, int compoId, QJsonObject &result)
{
    result[QStringLiteral("composition_id")] = compoId;
    result[QStringLiteral("track_id")] = timeline->getCompositionTrackId(compoId);
    result[QStringLiteral("position")] = timeline->getCompositionPosition(compoId);
    result[QStringLiteral("duration")] = timeline->getCompositionPlaytime(compoId);
}

bool AiCommands::cmdCompositionParams(const QJsonObject &command, QJsonObject &result, QString &error)
{
    int compoId = -1;
    std::shared_ptr<AssetParameterModel> model = compositionAt(command, compoId, error);
    if (!model) {
        return false;
    }
    QJsonArray params;
    for (int row = 0; row < model->rowCount(); ++row) {
        params << describeParam(model, model->index(row, 0));
    }
    describeComposition(currentTimeline(error), compoId, result);
    result[QStringLiteral("composition")] = model->getAssetId();
    result[QStringLiteral("name")] = TransitionsRepository::get()->getName(model->getAssetId());
    result[QStringLiteral("params")] = params;
    return true;
}

bool AiCommands::cmdCompositionSet(const QJsonObject &command, QJsonObject &result, QString &error)
{
    int compoId = -1;
    std::shared_ptr<AssetParameterModel> model = compositionAt(command, compoId, error);
    if (!model) {
        return false;
    }
    QJsonArray changed;
    if (!setParamsUndoable(model, command.value(QStringLiteral("params")).toObject(), changed, error)) {
        return false;
    }
    result[QStringLiteral("composition_id")] = compoId;
    result[QStringLiteral("changed")] = changed;
    return true;
}

bool AiCommands::cmdCompositionKeyframes(const QJsonObject &command, QJsonObject &result, QString &error)
{
    int compoId = -1;
    std::shared_ptr<AssetParameterModel> model = compositionAt(command, compoId, error);
    if (!model) {
        return false;
    }
    if (!applyKeyframes(model, command, result, error)) {
        return false;
    }
    result[QStringLiteral("composition_id")] = compoId;
    return true;
}

bool AiCommands::cmdCompositionMove(const QJsonObject &command, QJsonObject &result, QString &error)
{
    int compoId = -1;
    if (!compositionAt(command, compoId, error)) {
        return false;
    }
    std::shared_ptr<TimelineItemModel> timeline = currentTimeline(error);
    int position = 0;
    if (!resolveFrames(command, QStringLiteral("position"), QStringLiteral("position_seconds"), position, error)) {
        return false;
    }
    int trackId = timeline->getCompositionTrackId(compoId);
    if (command.contains(QStringLiteral("track_id"))) {
        trackId = command.value(QStringLiteral("track_id")).toInt(-1);
        if (!timeline->isTrack(trackId) || timeline->isAudioTrack(trackId)) {
            error = QStringLiteral("track_id must be a video track (timeline_list)");
            return false;
        }
    }
    if (!timeline->requestCompositionMove(compoId, trackId, position, true, true)) {
        error = QStringLiteral("could not move composition %1 to frame %2 on track %3 (another composition there, or a locked track); nothing changed")
                    .arg(compoId)
                    .arg(position)
                    .arg(trackId);
        return false;
    }
    describeComposition(timeline, compoId, result);
    return true;
}

bool AiCommands::cmdCompositionResize(const QJsonObject &command, QJsonObject &result, QString &error)
{
    int compoId = -1;
    if (!compositionAt(command, compoId, error)) {
        return false;
    }
    std::shared_ptr<TimelineItemModel> timeline = currentTimeline(error);
    int size = 0;
    if (!resolveFrames(command, QStringLiteral("size"), QStringLiteral("size_seconds"), size, error)) {
        return false;
    }
    if (size < 1) {
        error = QStringLiteral("size must be at least one frame");
        return false;
    }
    const bool right = command.value(QStringLiteral("from_right")).toBool(true);
    const int reached = timeline->requestItemResize(compoId, size, right, true, -1, true);
    if (reached < 0) {
        error = QStringLiteral("could not resize composition %1 to %2 frames (it would overlap another composition, or the track is locked); nothing changed")
                    .arg(compoId)
                    .arg(size);
        return false;
    }
    describeComposition(timeline, compoId, result);
    return true;
}

bool AiCommands::cmdCompositionDelete(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<TimelineItemModel> timeline = currentTimeline(error);
    if (!timeline) {
        return false;
    }
    const QJsonArray ids = command.value(QStringLiteral("composition_ids")).toArray();
    if (ids.isEmpty()) {
        error = QStringLiteral("composition_ids must be a non-empty array");
        return false;
    }
    for (const QJsonValue &value : ids) {
        if (!timeline->isComposition(value.toInt(-1))) {
            error = QStringLiteral("%1 is not a composition; nothing was deleted").arg(value.toInt(-1));
            return false;
        }
    }
    return cmdClipDelete(QJsonObject{{QStringLiteral("clip_ids"), ids}}, result, error);
}

// ===========================================================================
// OpenTimelineIO
//
// Kdenlive's own importer and exporter (src/otio), the File > Import/Export
// OpenTimelineIO actions. Both show a KMessageBox when the OTIO library
// reports an error; the checks here come first so they never do.
// ===========================================================================

// OtioImport::resolveFile, which is private: a media path in the OTIO file,
// relative paths taken from the file's own folder.
static QString otioResolveFile(const QString &file, const QFileInfo &timelineFile)
{
    const QUrl url = QUrl::fromLocalFile(file);
    QFileInfo out(url.isValid() ? url.toLocalFile() : file);
    if (out.isRelative()) {
        out = QFileInfo(timelineFile.path(), out.filePath());
    }
    return out.filePath();
}

bool AiCommands::cmdOtioImport(const QJsonObject &command, QJsonObject &result, QString &error)
{
    ProjectManager *pm = pCore->projectManager();
    const QString path = command.value(QStringLiteral("path")).toString();
    const QFileInfo info(path);
    if (path.isEmpty() || !info.isAbsolute() || !info.isFile()) {
        error = QStringLiteral("path must be an absolute path to an .otio file");
        return false;
    }
    OTIO_NS::ErrorStatus otioError;
    OTIO_NS::SerializableObject::Retainer<OTIO_NS::Timeline> timeline(
        dynamic_cast<OTIO_NS::Timeline *>(OTIO_NS::Timeline::from_json_file(path.toStdString(), &otioError)));
    if (!timeline || OTIO_NS::is_error(otioError)) {
        error = QStringLiteral("not an OpenTimelineIO timeline: %1").arg(QString::fromStdString(otioError.details));
        return false;
    }
    QStringList missing;
    int clipCount = 0;
    for (const auto &clip : timeline->find_clips()) {
        ++clipCount;
        if (const auto *ref = dynamic_cast<OTIO_NS::ExternalReference *>(clip->media_reference())) {
            const QString file = otioResolveFile(QString::fromStdString(ref->target_url()), info);
            if (!QFileInfo::exists(file) && !missing.contains(file)) {
                missing << file;
            }
        }
    }
    if (!missing.isEmpty()) {
        // The importer would bring them in as missing clips without a word;
        // refused instead, as project_open refuses missing media, so the
        // caller decides.
        error = QStringLiteral("the timeline uses media that is not there: %1. Nothing was imported").arg(missing.join(QStringLiteral(", ")));
        return false;
    }
    const double otioFps = timeline->duration().rate();
    // Always into a new project, as File > Import does: asked to import into
    // the open project, OtioImport deletes every track that project already
    // had, with no undo step (OtioImport::importTimeline, "Delete the default
    // tracks"), so that is not offered.
    ProjectManager::Unattended unattended;
    if (!checkAutosave(command, ProjectManager::untitledUrl(), true, false, unattended, result, error) || !mayReplaceProject(command, error)) {
        return false;
    }
    if (pCore->window() && pCore->window()->hasRunningTask()) {
        error = QStringLiteral("a running task keeps the project busy; wait for it to finish, then retry. Nothing was imported");
        return false;
    }
    static OtioImport *importer = nullptr;
    if (!importer) {
        importer = new OtioImport(pCore->window());
    }
    // Compared by the active timeline's uuid, not the document pointer: the
    // new KdenliveDoc can be allocated where the old one was freed (seen
    // 2026-10-07, a false "did not start a new project").
    const QUuid before = pCore->currentDoc() ? pCore->currentDoc()->activeUuid : QUuid();
    {
        UnattendedScope scope(pm, unattended);
        importer->importFile(path, true);
    }
    if (!pCore->currentDoc() || pCore->currentDoc()->activeUuid == before) {
        error = QStringLiteral("Kdenlive did not start a new project for the import (a background task may still be running); retry");
        return false;
    }
    // The importer adds the media to the bin, then builds the timeline once
    // every clip has loaded (asynchronously); it clears the document's
    // loading flag when it is done.
    const int timeoutMs = qMax(0, command.contains(QStringLiteral("timeout_ms")) ? command.value(QStringLiteral("timeout_ms")).toInt() : 60000);
    QElapsedTimer timer;
    timer.start();
    while (pCore->currentDoc() && pCore->currentDoc()->loading && timer.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    }
    if (!pCore->currentDoc() || pCore->currentDoc()->loading) {
        error = QStringLiteral("the import did not finish within %1 ms").arg(timeoutMs);
        return false;
    }
    std::shared_ptr<TimelineItemModel> tl = currentTimeline(error);
    if (!tl) {
        return false;
    }
    result[QStringLiteral("fps")] = otioFps;
    result[QStringLiteral("otio_clips")] = clipCount;
    result[QStringLiteral("tracks")] = int(tl->getTracksCount());
    result[QStringLiteral("duration")] = tl->duration();
    return true;
}

bool AiCommands::cmdOtioExport(const QJsonObject &command, QJsonObject &result, QString &error)
{
    if (!currentTimeline(error)) {
        return false;
    }
    QString path = command.value(QStringLiteral("path")).toString();
    if (path.isEmpty() || !QFileInfo(path).isAbsolute()) {
        error = QStringLiteral("path must be an absolute file path");
        return false;
    }
    if (!path.endsWith(QLatin1String(".otio"), Qt::CaseInsensitive)) {
        path += QStringLiteral(".otio");
    }
    const QFileInfo dir(QFileInfo(path).absolutePath());
    if (!dir.isDir() || !dir.isWritable()) {
        error = QStringLiteral("cannot write into %1").arg(dir.filePath());
        return false;
    }
    static OtioExport *exporter = nullptr;
    if (!exporter) {
        exporter = new OtioExport(pCore->window());
    }
    // Overwrites, as project_save does. Success is a file written by this
    // call: present, and new or newer than before.
    const QFileInfo beforeInfo(path);
    const QDateTime beforeTime = beforeInfo.exists() ? beforeInfo.lastModified() : QDateTime();
    exporter->exportFile(path);
    const QFileInfo afterInfo(path);
    if (!afterInfo.exists() || (beforeTime.isValid() && afterInfo.lastModified() <= beforeTime && afterInfo.size() == beforeInfo.size())) {
        error = QStringLiteral("the export did not write %1").arg(path);
        return false;
    }
    result[QStringLiteral("path")] = path;
    result[QStringLiteral("bytes")] = qint64(QFileInfo(path).size());
    return true;
}

// ===========================================================================
// project settings
//
// What Kdenlive's Project Settings dialog changes (MainWindow::
// slotEditProjectSettings), through the same document calls. Like that
// dialog, these are not undo steps; the project is marked modified.
// ===========================================================================

// Metadata keys are stored as "meta.attr.<name>.markup" (ProjectSettings);
// the tools use the bare name.
static QString metadataKey(const QString &name)
{
    return QStringLiteral("meta.attr.%1.markup").arg(name);
}

bool AiCommands::cmdProjectSettingsGet(const QJsonObject &, QJsonObject &result, QString &error)
{
    KdenliveDoc *doc = currentDoc(error);
    if (!doc) {
        return false;
    }
    std::unique_ptr<ProfileModel> &profile = pCore->getCurrentProfile();
    result[QStringLiteral("profile")] = QJsonObject{{QStringLiteral("id"), profile->path()},
                                                    {QStringLiteral("description"), profile->description()},
                                                    {QStringLiteral("width"), profile->width()},
                                                    {QStringLiteral("height"), profile->height()},
                                                    {QStringLiteral("fps"), profile->fps()},
                                                    {QStringLiteral("progressive"), profile->progressive()}};
    QJsonObject meta;
    const QMap<QString, QString> metadata = doc->metadata();
    for (auto it = metadata.constBegin(); it != metadata.constEnd(); ++it) {
        QString name = it.key();
        if (name.startsWith(QLatin1String("meta.attr.")) && name.endsWith(QLatin1String(".markup"))) {
            name = name.mid(10, name.size() - 10 - 7);
        }
        meta[name] = it.value();
    }
    result[QStringLiteral("metadata")] = meta;
    result[QStringLiteral("proxy")] = QJsonObject{
        {QStringLiteral("enabled"), doc->getDocumentProperty(QStringLiteral("enableproxy")).toInt() == 1},
        {QStringLiteral("auto"), doc->getDocumentProperty(QStringLiteral("generateproxy")).toInt() == 1},
        {QStringLiteral("min_size"), doc->getDocumentProperty(QStringLiteral("proxyminsize")).toInt()},
        {QStringLiteral("auto_images"), doc->getDocumentProperty(QStringLiteral("generateimageproxy")).toInt() == 1},
        {QStringLiteral("image_min_size"), doc->getDocumentProperty(QStringLiteral("proxyimageminsize")).toInt()},
        {QStringLiteral("extension"), doc->getDocumentProperty(QStringLiteral("proxyextension"))},
        {QStringLiteral("params"), doc->getDocumentProperty(QStringLiteral("proxyparams"))}};
    result[QStringLiteral("audio_channels")] = doc->getDocumentProperty(QStringLiteral("audioChannels"), QStringLiteral("2")).toInt();
    result[QStringLiteral("project_folder")] = doc->projectTempFolder();
    return true;
}

bool AiCommands::cmdProjectSettingsSet(const QJsonObject &command, QJsonObject &result, QString &error)
{
    KdenliveDoc *doc = currentDoc(error);
    if (!doc) {
        return false;
    }
    // Everything is checked before anything is written.
    QMap<QString, QString> metadata = doc->metadata();
    const QJsonObject meta = command.value(QStringLiteral("metadata")).toObject();
    for (auto it = meta.constBegin(); it != meta.constEnd(); ++it) {
        static const QRegularExpression nameRe(QStringLiteral("^[a-z][a-z0-9_]*$"));
        if (!nameRe.match(it.key()).hasMatch()) {
            error = QStringLiteral("metadata name \"%1\" must be lower-case letters, digits and _ (e.g. title, author, copyright)").arg(it.key());
            return false;
        }
        if (it.value().isNull()) {
            metadata.remove(metadataKey(it.key()));
        } else if (it.value().isString()) {
            metadata.insert(metadataKey(it.key()), it.value().toString());
        } else {
            error = QStringLiteral("metadata %1 takes a string, or null to remove it").arg(it.key());
            return false;
        }
    }
    QMap<QString, QString> docProps;
    const QJsonObject proxy = command.value(QStringLiteral("proxy")).toObject();
    const QList<std::pair<QString, QString>> boolProps = {{QStringLiteral("enabled"), QStringLiteral("enableproxy")},
                                                          {QStringLiteral("auto"), QStringLiteral("generateproxy")},
                                                          {QStringLiteral("auto_images"), QStringLiteral("generateimageproxy")}};
    const QList<std::pair<QString, QString>> intProps = {{QStringLiteral("min_size"), QStringLiteral("proxyminsize")},
                                                         {QStringLiteral("image_min_size"), QStringLiteral("proxyimageminsize")}};
    for (auto it = proxy.constBegin(); it != proxy.constEnd(); ++it) {
        bool known = false;
        for (const auto &p : boolProps) {
            if (p.first == it.key()) {
                if (!it.value().isBool()) {
                    error = QStringLiteral("proxy.%1 takes true or false").arg(it.key());
                    return false;
                }
                docProps.insert(p.second, it.value().toBool() ? QStringLiteral("1") : QStringLiteral("0"));
                known = true;
            }
        }
        for (const auto &p : intProps) {
            if (p.first == it.key()) {
                if (!it.value().isDouble() || it.value().toInt() < 0) {
                    error = QStringLiteral("proxy.%1 takes a whole number of pixels").arg(it.key());
                    return false;
                }
                docProps.insert(p.second, QString::number(it.value().toInt()));
                known = true;
            }
        }
        if (!known) {
            error = QStringLiteral("proxy.%1 is not a setting here; these are enabled, auto, min_size, auto_images, image_min_size").arg(it.key());
            return false;
        }
    }
    QString newProfile;
    if (command.contains(QStringLiteral("profile"))) {
        newProfile = command.value(QStringLiteral("profile")).toString();
        if (!ProfileRepository::get()->profileExists(newProfile)) {
            error = QStringLiteral("unknown profile id \"%1\"").arg(newProfile);
            return false;
        }
        const double oldFps = pCore->getCurrentProfile()->fps();
        const double newFps = ProfileRepository::get()->getProfile(newProfile)->fps();
        if (!qFuzzyCompare(oldFps, newFps)) {
            // A frame-rate change is what the dialog does through
            // ProjectManager::saveWithUpdatedProfile: write a converted copy
            // (<name>-<fps*100>.kdenlive beside the project, or a temporary
            // file for a never-saved one; clip lengths and guides rescaled)
            // and open it. Its questions are refused here first: unsaved
            // changes, an existing converted file.
            if (!meta.isEmpty() || !proxy.isEmpty()) {
                error = QStringLiteral("a frame-rate change reopens the project; change metadata or proxy settings in a separate call");
                return false;
            }
            if (doc->isModified()) {
                error = QStringLiteral("the project has unsaved changes; save it first (project_save): a frame-rate change saves a converted copy and opens it");
                return false;
            }
            const QString current = doc->url().toLocalFile();
            if (current.isEmpty()) {
                // Kdenlive converts from the saved file; an unmodified, never
                // saved project has none (its converter then fails on "").
                error = QStringLiteral("the project has never been saved; save it first (project_save with a path)");
                return false;
            }
            const QString converted = QStringUtils::appendToFilename(current, QStringLiteral("-%1").arg(int(newFps * 100)));
            QString backup;
            if (QFile::exists(converted)) {
                if (!command.value(QStringLiteral("overwrite")).toBool(false)) {
                    error = QStringLiteral("%1 already exists; pass overwrite: true to replace it with the converted project").arg(converted);
                    return false;
                }
                // Kept aside until the conversion has worked, put back if not.
                backup = converted + QStringLiteral(".kdenliveai-backup");
                QFile::remove(backup);
                if (!QFile::rename(converted, backup)) {
                    error = QStringLiteral("cannot move the existing %1 aside; nothing changed").arg(converted);
                    return false;
                }
            }
            ProjectManager::Unattended unattended;
            {
                UnattendedScope scope(pCore->projectManager(), unattended);
                pCore->projectManager()->saveWithUpdatedProfile(newProfile);
            }
            if (!backup.isEmpty()) {
                if (qFuzzyCompare(pCore->getCurrentFps(), newFps)) {
                    QFile::remove(backup);
                } else {
                    QFile::remove(converted);
                    QFile::rename(backup, converted);
                }
            }
            if (!qFuzzyCompare(pCore->getCurrentFps(), newFps)) {
                error = QStringLiteral("Kdenlive did not change the frame rate");
                if (!unattended.notAsked.isEmpty()) {
                    error += QStringLiteral(": ") + unattended.notAsked.join(QStringLiteral("; "));
                }
                return false;
            }
            result[QStringLiteral("converted_project")] = pCore->currentDoc()->url().toLocalFile();
            return cmdProjectSettingsGet(QJsonObject(), result, error);
        }
    }
    if (meta.isEmpty() && docProps.isEmpty() && newProfile.isEmpty()) {
        error = QStringLiteral("give metadata, proxy or profile");
        return false;
    }

    if (!meta.isEmpty() && metadata != doc->metadata()) {
        doc->setMetadata(metadata);
    }
    for (auto it = docProps.constBegin(); it != docProps.constEnd(); ++it) {
        doc->setDocumentProperty(it.key(), it.value());
    }
    if (docProps.contains(QStringLiteral("enableproxy"))) {
        // As the dialog does after a change of enableproxy.
        pCore->bin()->refreshProxySettings();
    }
    if (!newProfile.isEmpty() && newProfile != pCore->getCurrentProfile()->path()) {
        const bool darChanged = !qFuzzyCompare(pCore->getCurrentProfile()->dar(), ProfileRepository::get()->getProfile(newProfile)->dar());
        pCore->setCurrentProfile(newProfile);
        pCore->projectManager()->slotResetProfiles(darChanged);
    }
    doc->setModified(true);
    return cmdProjectSettingsGet(QJsonObject(), result, error);
}

bool AiCommands::cmdProfileList(const QJsonObject &command, QJsonObject &result, QString &)
{
    const bool filter = command.value(QStringLiteral("fps")).isDouble();
    const double fps = command.value(QStringLiteral("fps")).toDouble();
    QJsonArray profiles;
    for (const auto &entry : ProfileRepository::get()->getAllProfiles()) {
        std::unique_ptr<ProfileModel> &profile = ProfileRepository::get()->getProfile(entry.second);
        if (filter && std::fabs(profile->fps() - fps) > 0.005) {
            continue;
        }
        profiles << QJsonObject{{QStringLiteral("id"), entry.second},
                                {QStringLiteral("description"), entry.first},
                                {QStringLiteral("width"), profile->width()},
                                {QStringLiteral("height"), profile->height()},
                                {QStringLiteral("fps"), profile->fps()},
                                {QStringLiteral("progressive"), profile->progressive()}};
    }
    result[QStringLiteral("profiles")] = profiles;
    return true;
}

// ===========================================================================
// guides and clip markers
//
// Timeline guides and a bin clip's markers are the same model
// (MarkerListModel): the project's guide model, or ProjectClip::markerModel().
// One set of helpers serves both; `noun` names the thing in messages. Guide
// positions are timeline frames; marker positions are frames in the clip's
// source, so a marker shows wherever the clip is used.
// ===========================================================================

static QJsonObject markerEntry(const CommentedTime &marker, double fps)
{
    QJsonObject entry;
    entry[QStringLiteral("position")] = marker.time().frames(fps);
    entry[QStringLiteral("comment")] = marker.comment();
    entry[QStringLiteral("category")] = marker.markerType();
    if (marker.hasRange()) {
        entry[QStringLiteral("duration")] = marker.duration().frames(fps);
    }
    return entry;
}

static bool markerCategoryValid(const QJsonValue &value, int &category, QString &error)
{
    category = value.toInt(-1);
    if (!value.isDouble() || !pCore->markerTypes.contains(category)) {
        QStringList known;
        for (auto it = pCore->markerTypes.constBegin(); it != pCore->markerTypes.constEnd(); ++it) {
            known << QStringLiteral("%1 (%2)").arg(it.key()).arg(it.value().displayName);
        }
        error = QStringLiteral("category must be one of: %1").arg(known.join(QStringLiteral(", ")));
        return false;
    }
    return true;
}

static QJsonArray markerCategories()
{
    QJsonArray categories;
    for (auto it = pCore->markerTypes.constBegin(); it != pCore->markerTypes.constEnd(); ++it) {
        categories << QJsonObject{{QStringLiteral("id"), it.key()},
                                  {QStringLiteral("name"), it.value().displayName},
                                  {QStringLiteral("color"), it.value().color.name()}};
    }
    return categories;
}

bool AiCommands::markerAdd(const std::shared_ptr<MarkerListModel> &model, const QJsonObject &command, const QString &noun, int length, QJsonObject &result,
                           QString &error)
{
    int position = 0;
    if (!resolveFrames(command, QStringLiteral("position"), QStringLiteral("position_seconds"), position, error)) {
        return false;
    }
    if (length > 0 && position >= length) {
        error = QStringLiteral("frame %1 is past the end of the clip (frames 0 to %2)").arg(position).arg(length - 1);
        return false;
    }
    const QString comment = command.value(QStringLiteral("comment")).toString();
    int category = -1;
    if (command.contains(QStringLiteral("category")) && !markerCategoryValid(command.value(QStringLiteral("category")), category, error)) {
        return false;
    }
    const double fps = pCore->getCurrentFps();
    // MarkerListModel::addMarker on an occupied position edits that marker
    // (new comment) rather than failing, so the tool checks first: adding
    // must not silently rename one that is already there.
    if (model->hasMarker(GenTime(position, fps))) {
        error = QStringLiteral("a %1 already exists at frame %2").arg(noun).arg(position);
        return false;
    }
    if (!model->addMarker(GenTime(position, fps), comment, category)) {
        error = QStringLiteral("failed to add the %1").arg(noun);
        return false;
    }
    bool exists = false;
    result = markerEntry(model->getMarker(GenTime(position, fps), &exists), fps);
    return true;
}

void AiCommands::markerList(const std::shared_ptr<MarkerListModel> &model, const QString &key, QJsonObject &result)
{
    const double fps = pCore->getCurrentFps();
    QList<CommentedTime> markers = model->getAllMarkers();
    std::sort(markers.begin(), markers.end(), [](const CommentedTime &a, const CommentedTime &b) { return a.time() < b.time(); });
    QJsonArray entries;
    for (const CommentedTime &marker : std::as_const(markers)) {
        entries << markerEntry(marker, fps);
    }
    result[key] = entries;
    result[QStringLiteral("categories")] = markerCategories();
}

bool AiCommands::markerEdit(const std::shared_ptr<MarkerListModel> &model, const QJsonObject &command, const QString &noun, const QString &lister, int length,
                            QJsonObject &result, QString &error)
{
    const double fps = pCore->getCurrentFps();
    int position = 0;
    if (!resolveFrames(command, QStringLiteral("position"), QStringLiteral("position_seconds"), position, error)) {
        return false;
    }
    if (!model->hasMarker(GenTime(position, fps))) {
        error = QStringLiteral("no %1 at frame %2 (%3 lists them)").arg(noun).arg(position).arg(lister);
        return false;
    }
    int newPosition = position;
    if (command.contains(QStringLiteral("new_position")) || command.contains(QStringLiteral("new_position_seconds"))) {
        if (!resolveFrames(command, QStringLiteral("new_position"), QStringLiteral("new_position_seconds"), newPosition, error)) {
            return false;
        }
        if (length > 0 && newPosition >= length) {
            error = QStringLiteral("frame %1 is past the end of the clip (frames 0 to %2)").arg(newPosition).arg(length - 1);
            return false;
        }
        if (newPosition != position && model->hasMarker(GenTime(newPosition, fps))) {
            error = QStringLiteral("a %1 already exists at frame %2").arg(noun).arg(newPosition);
            return false;
        }
    }
    QString comment;
    if (command.contains(QStringLiteral("comment"))) {
        comment = command.value(QStringLiteral("comment")).toString();
        if (comment.isEmpty()) {
            // MarkerListModel::editMarker reads an empty comment as "keep it".
            error = QStringLiteral("comment cannot be empty; Kdenlive keeps a %1's comment when given none").arg(noun);
            return false;
        }
    }
    int category = -1;
    if (command.contains(QStringLiteral("category")) && !markerCategoryValid(command.value(QStringLiteral("category")), category, error)) {
        return false;
    }
    if (newPosition == position && comment.isEmpty() && category == -1) {
        error = QStringLiteral("give new_position, comment or category");
        return false;
    }
    if (!model->editMarker(GenTime(position, fps), GenTime(newPosition, fps), comment, category)) {
        error = QStringLiteral("Kdenlive refused to edit the %1 at frame %2").arg(noun).arg(position);
        return false;
    }
    bool exists = false;
    result = markerEntry(model->getMarker(GenTime(newPosition, fps), &exists), fps);
    return true;
}

bool AiCommands::markerDelete(const std::shared_ptr<MarkerListModel> &model, const QJsonObject &command, const QString &noun, QJsonObject &result,
                              QString &error)
{
    const double fps = pCore->getCurrentFps();
    const QJsonArray positions = command.value(QStringLiteral("positions")).toArray();
    if (positions.isEmpty()) {
        error = QStringLiteral("positions must be a non-empty array of frames");
        return false;
    }
    QList<int> frames;
    for (const QJsonValue &value : positions) {
        const int frame = value.toInt(-1);
        if (!value.isDouble() || frame < 0 || !model->hasMarker(GenTime(frame, fps))) {
            error = QStringLiteral("no %1 at frame %2; nothing was deleted").arg(noun).arg(value.toVariant().toString());
            return false;
        }
        if (!frames.contains(frame)) {
            frames << frame;
        }
    }
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    for (int frame : std::as_const(frames)) {
        if (!model->removeMarker(GenTime(frame, fps), undo, redo)) {
            undo();
            error = QStringLiteral("Kdenlive refused to delete the %1 at frame %2; nothing was deleted").arg(noun).arg(frame);
            return false;
        }
    }
    pCore->pushUndo(undo, redo, frames.size() == 1 ? QStringLiteral("Delete %1").arg(noun) : QStringLiteral("Delete %1s").arg(noun));
    result[QStringLiteral("deleted")] = int(frames.size());
    return true;
}

std::shared_ptr<MarkerListModel> AiCommands::guideModel(QString &error)
{
    if (!currentDoc(error)) {
        return nullptr;
    }
    std::shared_ptr<MarkerListModel> model = pCore->projectManager()->getGuideModel();
    if (!model) {
        error = QStringLiteral("no guide model available");
    }
    return model;
}

bool AiCommands::cmdGuideAdd(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<MarkerListModel> model = guideModel(error);
    return model && markerAdd(model, command, QStringLiteral("guide"), -1, result, error);
}

bool AiCommands::cmdGuideList(const QJsonObject &, QJsonObject &result, QString &error)
{
    std::shared_ptr<MarkerListModel> model = guideModel(error);
    if (!model) {
        return false;
    }
    markerList(model, QStringLiteral("guides"), result);
    return true;
}

bool AiCommands::cmdGuideEdit(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<MarkerListModel> model = guideModel(error);
    return model && markerEdit(model, command, QStringLiteral("guide"), QStringLiteral("guide_list"), -1, result, error);
}

bool AiCommands::cmdGuideDelete(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<MarkerListModel> model = guideModel(error);
    return model && markerDelete(model, command, QStringLiteral("guide"), result, error);
}

// The bin clip a command names by bin_id, its marker model, and its length
// in frames (markers must lie inside it).
std::shared_ptr<MarkerListModel> AiCommands::clipMarkerModel(const QJsonObject &command, int &length, QString &error)
{
    std::shared_ptr<ProjectItemModel> bin = currentBin(error);
    if (!bin) {
        return nullptr;
    }
    const QString binId = command.value(QStringLiteral("bin_id")).toVariant().toString();
    std::shared_ptr<ProjectClip> clip = binId.isEmpty() ? nullptr : bin->getClipByBinID(binId);
    if (!clip) {
        error = QStringLiteral("unknown bin_id (bin_list lists them)");
        return nullptr;
    }
    std::shared_ptr<MarkerListModel> model = clip->markerModel();
    if (!model) {
        error = QStringLiteral("clip %1 has no marker model").arg(binId);
        return nullptr;
    }
    length = int(clip->frameDuration());
    return model;
}

bool AiCommands::cmdClipMarkerAdd(const QJsonObject &command, QJsonObject &result, QString &error)
{
    int length = 0;
    std::shared_ptr<MarkerListModel> model = clipMarkerModel(command, length, error);
    return model && markerAdd(model, command, QStringLiteral("marker"), length, result, error);
}

bool AiCommands::cmdClipMarkerList(const QJsonObject &command, QJsonObject &result, QString &error)
{
    int length = 0;
    std::shared_ptr<MarkerListModel> model = clipMarkerModel(command, length, error);
    if (!model) {
        return false;
    }
    markerList(model, QStringLiteral("markers"), result);
    return true;
}

bool AiCommands::cmdClipMarkerEdit(const QJsonObject &command, QJsonObject &result, QString &error)
{
    int length = 0;
    std::shared_ptr<MarkerListModel> model = clipMarkerModel(command, length, error);
    return model && markerEdit(model, command, QStringLiteral("marker"), QStringLiteral("clip_marker_list"), length, result, error);
}

bool AiCommands::cmdClipMarkerDelete(const QJsonObject &command, QJsonObject &result, QString &error)
{
    int length = 0;
    std::shared_ptr<MarkerListModel> model = clipMarkerModel(command, length, error);
    return model && markerDelete(model, command, QStringLiteral("marker"), result, error);
}

// ===========================================================================
// groups
// ===========================================================================

bool AiCommands::cmdClipGroup(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<TimelineItemModel> timeline = currentTimeline(error);
    if (!timeline) {
        return false;
    }
    std::unordered_set<int> ids;
    for (const QJsonValue &value : command.value(QStringLiteral("clip_ids")).toArray()) {
        const int id = value.toInt(-1);
        if (!timeline->isItem(id)) {
            error = QStringLiteral("unknown clip id %1; nothing was grouped").arg(value.toVariant().toString());
            return false;
        }
        ids.insert(id);
    }
    if (ids.size() < 2) {
        error = QStringLiteral("clip_ids needs at least two different clips or compositions");
        return false;
    }
    const int group = timeline->requestClipsGroup(ids, true);
    if (group < 0) {
        error = QStringLiteral("Kdenlive refused to group them (an item on a locked track?); nothing changed");
        return false;
    }
    QJsonArray members;
    for (int id : timeline->getGroupElements(*ids.begin())) {
        members << id;
    }
    result[QStringLiteral("members")] = members;
    return true;
}

bool AiCommands::cmdClipUngroup(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<TimelineItemModel> timeline = currentTimeline(error);
    if (!timeline) {
        return false;
    }
    const int id = command.value(QStringLiteral("clip_id")).toInt(-1);
    if (!timeline->isItem(id)) {
        error = QStringLiteral("unknown clip_id");
        return false;
    }
    if (!timeline->isInGroup(id)) {
        error = QStringLiteral("clip %1 is not in a group").arg(id);
        return false;
    }
    QJsonArray members;
    for (int member : timeline->getGroupElements(id)) {
        members << member;
    }
    if (!timeline->requestClipUngroup(id, true)) {
        error = QStringLiteral("Kdenlive refused to ungroup clip %1; nothing changed").arg(id);
        return false;
    }
    result[QStringLiteral("ungrouped")] = members;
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

    // SubtitleModel::addSubtitle(start, event, undo, redo) returns true
    // whenever the subtitle track is not locked; it ignores whether the
    // inner add happened. So what it would silently drop is refused here
    // first, and the add is confirmed by the count afterwards.
    if (subtitles->isLocked()) {
        error = QStringLiteral("the subtitle track is locked");
        return false;
    }
    if (layer < 0 || layer > subtitles->getMaxLayer()) {
        error = QStringLiteral("layer must be from 0 to %1 (the subtitle layers this project has)").arg(subtitles->getMaxLayer());
        return false;
    }
    for (const auto &existing : subtitles->getAllSubtitles()) {
        if (existing.first.first != layer) {
            continue;
        }
        const int otherStart = existing.first.second.frames(fps);
        const int otherEnd = existing.second.endTime().frames(fps);
        if (start < otherEnd && otherStart < end) {
            error = QStringLiteral("a subtitle on layer %1 already covers frames %2-%3").arg(layer).arg(otherStart).arg(otherEnd);
            return false;
        }
    }
    const int countBefore = subtitles->count();

    SubtitleEvent event(true, GenTime(end, fps), QString(), QString(), 0, 0, 0, QString(), text);
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    if (!subtitles->addSubtitle({layer, GenTime(start, fps)}, event, undo, redo) || subtitles->count() != countBefore + 1) {
        undo();
        error = QStringLiteral("failed to add subtitle");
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

// ---- subtitles (go after cmdSubtitleList) ----

// The subtitle a command names by layer + start (what subtitle_list shows).
static int subtitleAt(const std::shared_ptr<SubtitleModel> &subtitles, int layer, int start, QString &error)
{
    const int id = subtitles ? subtitles->getIdForStartPos(layer, GenTime(start, pCore->getCurrentFps())) : -1;
    if (id < 0) {
        error = QStringLiteral("no subtitle starts at frame %1 on layer %2 (subtitle_list lists them)").arg(start).arg(layer);
    }
    return id;
}

bool AiCommands::cmdSubtitleEdit(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<TimelineItemModel> timeline = currentTimeline(error);
    if (!timeline) {
        return false;
    }
    std::shared_ptr<SubtitleModel> subtitles = timeline->getSubtitleModel();
    const double fps = pCore->getCurrentFps();
    const int layer = command.value(QStringLiteral("layer")).toInt(0);
    int start = 0;
    if (!resolveFrames(command, QStringLiteral("start"), QStringLiteral("start_seconds"), start, error)) {
        return false;
    }
    const int id = subtitleAt(subtitles, layer, start, error);
    if (id < 0) {
        return false;
    }
    if (subtitles->isLocked()) {
        error = QStringLiteral("the subtitle track is locked");
        return false;
    }
    const SubtitleEvent event = subtitles->getSubtitle(layer, GenTime(start, fps));
    const int end = event.endTime().frames(fps);
    int newStart = start;
    int newEnd = end;
    int newLayer = layer;
    QString newText = event.text();
    bool any = false;
    if (command.contains(QStringLiteral("new_start")) || command.contains(QStringLiteral("new_start_seconds"))) {
        if (!resolveFrames(command, QStringLiteral("new_start"), QStringLiteral("new_start_seconds"), newStart, error)) {
            return false;
        }
        // Moving keeps the length unless new_end is also given.
        newEnd = newStart + (end - start);
        any = true;
    }
    if (command.contains(QStringLiteral("new_end")) || command.contains(QStringLiteral("new_end_seconds"))) {
        if (!resolveFrames(command, QStringLiteral("new_end"), QStringLiteral("new_end_seconds"), newEnd, error)) {
            return false;
        }
        any = true;
    }
    if (command.contains(QStringLiteral("new_layer"))) {
        newLayer = command.value(QStringLiteral("new_layer")).toInt(-1);
        if (newLayer < 0 || newLayer > subtitles->getMaxLayer()) {
            error = QStringLiteral("new_layer must be from 0 to %1").arg(subtitles->getMaxLayer());
            return false;
        }
        any = true;
    }
    if (command.contains(QStringLiteral("text"))) {
        newText = command.value(QStringLiteral("text")).toString();
        any = true;
    }
    if (!any) {
        error = QStringLiteral("give text, new_start, new_end or new_layer");
        return false;
    }
    if (newEnd <= newStart) {
        error = QStringLiteral("the subtitle would end (frame %1) before it starts (frame %2)").arg(newEnd).arg(newStart);
        return false;
    }
    for (const auto &other : subtitles->getAllSubtitles()) {
        if (other.first.first != newLayer || (other.first.first == layer && other.first.second.frames(fps) == start)) {
            continue;
        }
        const int otherStart = other.first.second.frames(fps);
        const int otherEnd = other.second.endTime().frames(fps);
        if (newStart < otherEnd && otherStart < newEnd) {
            error = QStringLiteral("a subtitle on layer %1 already covers frames %2-%3; nothing changed").arg(newLayer).arg(otherStart).arg(otherEnd);
            return false;
        }
    }

    // One undo step: text, then length (resizing the right edge keeps the
    // start), then position and layer. Undo runs them in reverse.
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    if (newText != event.text()) {
        const QString oldText = event.text();
        Fun op = [subtitles, id, newText]() { return subtitles->editSubtitle(id, newText); };
        Fun rev = [subtitles, id, oldText]() { return subtitles->editSubtitle(id, oldText); };
        op();
        UPDATE_UNDO_REDO_NOLOCK(op, rev, undo, redo);
    }
    if (newEnd - newStart != end - start) {
        if (!subtitles->requestResize(id, newEnd - newStart, true, undo, redo, true)) {
            undo();
            error = QStringLiteral("Kdenlive refused to resize the subtitle; nothing changed");
            return false;
        }
    }
    if (newStart != start || newLayer != layer) {
        Fun op = [subtitles, id, newLayer, newStart, fps]() { return subtitles->moveSubtitle(id, newLayer, GenTime(newStart, fps), true, true); };
        Fun rev = [subtitles, id, layer, start, fps]() { return subtitles->moveSubtitle(id, layer, GenTime(start, fps), true, true); };
        if (!op()) {
            undo();
            error = QStringLiteral("Kdenlive refused to move the subtitle; nothing changed");
            return false;
        }
        UPDATE_UNDO_REDO_NOLOCK(op, rev, undo, redo);
    }
    const QPair<int, int> range = {qMin(start, newStart), qMax(end, newEnd)};
    Fun refresh = [range]() {
        pCore->invalidateRange(range);
        pCore->refreshProjectRange(range);
        return true;
    };
    refresh();
    PUSH_LAMBDA(refresh, redo);
    PUSH_LAMBDA(refresh, undo);
    pCore->pushUndo(undo, redo, QStringLiteral("Edit subtitle"));
    const SubtitleEvent now = subtitles->getSubtitle(newLayer, GenTime(newStart, fps));
    result[QStringLiteral("layer")] = newLayer;
    result[QStringLiteral("start")] = newStart;
    result[QStringLiteral("end")] = now.endTime().frames(fps);
    result[QStringLiteral("text")] = now.text();
    return true;
}

bool AiCommands::cmdSubtitleDelete(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<TimelineItemModel> timeline = currentTimeline(error);
    if (!timeline) {
        return false;
    }
    std::shared_ptr<SubtitleModel> subtitles = timeline->getSubtitleModel();
    const double fps = pCore->getCurrentFps();
    const QJsonArray items = command.value(QStringLiteral("subtitles")).toArray();
    if (items.isEmpty()) {
        error = QStringLiteral("subtitles must be a non-empty array of {layer, start}");
        return false;
    }
    if (subtitles && subtitles->isLocked()) {
        error = QStringLiteral("the subtitle track is locked");
        return false;
    }
    struct Doomed
    {
        int id;
        int layer;
        int start;
        SubtitleEvent event;
    };
    QList<Doomed> doomed;
    for (const QJsonValue &value : items) {
        const QJsonObject item = value.toObject();
        const int layer = item.value(QStringLiteral("layer")).toInt(0);
        int start = 0;
        if (!resolveFrames(item, QStringLiteral("start"), QStringLiteral("start_seconds"), start, error)) {
            return false;
        }
        const int id = subtitleAt(subtitles, layer, start, error);
        if (id < 0) {
            error += QStringLiteral("; nothing was deleted");
            return false;
        }
        if (std::none_of(doomed.cbegin(), doomed.cend(), [id](const Doomed &d) { return d.id == id; })) {
            doomed.append({id, layer, start, subtitles->getSubtitle(layer, GenTime(start, fps))});
        }
    }
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    for (const Doomed &d : std::as_const(doomed)) {
        const int endFrame = d.event.endTime().frames(fps);
        Fun op = [subtitles, d, endFrame]() {
            const bool ok = subtitles->removeSubtitle(d.id);
            pCore->refreshProjectRange({d.start, endFrame});
            return ok;
        };
        Fun rev = [subtitles, d, endFrame, fps]() {
            const bool ok = subtitles->addSubtitle(d.id, {d.layer, GenTime(d.start, fps)}, d.event);
            pCore->refreshProjectRange({d.start, endFrame});
            return ok;
        };
        if (!op()) {
            undo();
            error = QStringLiteral("Kdenlive refused to delete the subtitle at frame %1; nothing was deleted").arg(d.start);
            return false;
        }
        UPDATE_UNDO_REDO_NOLOCK(op, rev, undo, redo);
    }
    pCore->pushUndo(undo, redo, doomed.size() == 1 ? QStringLiteral("Delete subtitle") : QStringLiteral("Delete subtitles"));
    result[QStringLiteral("deleted")] = int(doomed.size());
    return true;
}

// ===========================================================================
// speech to text: subtitles from the timeline's speech
//
// What the Speech Recognition dialog does with the Whisper engine
// (SpeechDialog::slotProcessSpeech): mix the range's audio to a WAV (video
// tracks hidden; one audio track, or all), run Kdenlive's whispertosrt.py
// with the speech venv's Python, and import the SRT into the subtitle
// track at the range start (SubtitleModel::importSubtitle, one undo step).
// The model must already be installed: Whisper would otherwise download it
// on its own, and this channel never fetches anything unasked.
// ===========================================================================

bool AiCommands::cmdSubtitlesFromSpeech(const QJsonObject &command, QJsonObject &result, QString &error)
{
    std::shared_ptr<TimelineItemModel> timeline = currentTimeline(error);
    if (!timeline) {
        return false;
    }
    int in = 0;
    int out = timeline->duration();
    if ((command.contains(QStringLiteral("in")) || command.contains(QStringLiteral("in_seconds"))) &&
        !resolveFrames(command, QStringLiteral("in"), QStringLiteral("in_seconds"), in, error)) {
        return false;
    }
    if ((command.contains(QStringLiteral("out")) || command.contains(QStringLiteral("out_seconds"))) &&
        !resolveFrames(command, QStringLiteral("out"), QStringLiteral("out_seconds"), out, error)) {
        return false;
    }
    out = qMin(out, timeline->duration());
    if (out <= in) {
        error = QStringLiteral("nothing to transcribe: the range is empty (the timeline has %1 frames)").arg(timeline->duration());
        return false;
    }
    int trackId = -1;
    if (command.contains(QStringLiteral("audio_track_id"))) {
        trackId = command.value(QStringLiteral("audio_track_id")).toInt(-1);
        if (!timeline->isTrack(trackId) || !timeline->isAudioTrack(trackId)) {
            error = QStringLiteral("audio_track_id must be an audio track (timeline_list)");
            return false;
        }
    }
    std::shared_ptr<SubtitleModel> subtitles = timeline->createSubtitleModel();
    if (!subtitles || subtitles->isLocked()) {
        error = QStringLiteral("the subtitle track is missing or locked");
        return false;
    }

    // The engine and its model, checked before anything is rendered.
    SpeechToTextWhisper stt;
    const QString python = stt.venvPythonExecs().python;
    const QString script = stt.subtitleScript();
    if (python.isEmpty() || script.isEmpty() || !QFileInfo::exists(script)) {
        error = QStringLiteral("speech recognition is not set up: Kdenlive's speech environment (Whisper) is not installed");
        return false;
    }
    const QString model = command.value(QStringLiteral("model")).toString(KdenliveSettings::whisperModel());
    QString modelFile;
    QStringList known;
    for (const QString &entry : KdenliveSettings::whisperAvailableModels()) {
        known << entry.section(QLatin1Char('='), 0, 0);
        if (entry.section(QLatin1Char('='), 0, 0) == model) {
            modelFile = entry.section(QLatin1Char('='), 1);
        }
    }
    if (modelFile.isEmpty()) {
        error = QStringLiteral("unknown Whisper model \"%1\"; one of: %2").arg(model, known.join(QStringLiteral(", ")));
        return false;
    }
    const QString modelPath = QDir(stt.modelFolder()).absoluteFilePath(modelFile);
    if (!QFileInfo::exists(modelPath)) {
        error = QStringLiteral("the Whisper model \"%1\" is not installed (%2); it is not downloaded from here").arg(model, modelPath);
        return false;
    }

    // Mix the range's audio, exactly as the dialog does.
    QTemporaryDir work;
    if (!work.isValid()) {
        error = QStringLiteral("cannot create a temporary folder");
        return false;
    }
    const QString sceneList = work.filePath(QStringLiteral("speech.mlt"));
    const QString audio = work.filePath(QStringLiteral("speech.wav"));
    const QString srtPath = work.filePath(QStringLiteral("speech.srt"));
    timeline->sceneList(work.path(), sceneList);
    {
        QReadLocker lock(&pCore->xmlMutex);
        Mlt::Producer producer(timeline->tractor()->get_profile(), "xml", sceneList.toUtf8().constData());
        const int tracksCount = timeline->tractor()->count();
        std::shared_ptr<Mlt::Service> s(new Mlt::Service(producer));
        std::shared_ptr<Mlt::Multitrack> multi;
        for (int i = 0; i < 10; i++) {
            s.reset(s->producer());
            if (!s || !s->is_valid()) {
                break;
            }
            if (s->type() == mlt_service_multitrack_type) {
                auto candidate = std::make_shared<Mlt::Multitrack>(*s.get());
                if (candidate->count() == tracksCount) {
                    multi = candidate;
                    break;
                }
            }
        }
        if (multi) {
            const int trackPos = trackId > -1 ? timeline->getTrackMltIndex(trackId) : -1;
            for (int i = 0; i < multi->count(); i++) {
                std::shared_ptr<Mlt::Producer> tk(multi->track(i));
                if (tk->get_int("hide") == 1 || i == 0 || (trackPos > -1 && trackPos != i)) {
                    // video tracks, the black background, and other audio tracks
                    tk->set("hide", 3);
                }
            }
        }
        Mlt::Consumer consumer(timeline->tractor()->get_profile(), "avformat", audio.toUtf8().constData());
        if (!consumer.is_valid() || !producer.is_valid()) {
            error = QStringLiteral("the audio export for speech recognition failed");
            return false;
        }
        consumer.set("terminate_on_pause", 1);
        consumer.set("properties", "WAV");
        producer.set_in_and_out(in, out);
        consumer.connect(producer);
        consumer.run();
    }
    if (!QFileInfo::exists(audio)) {
        error = QStringLiteral("the audio export for speech recognition wrote nothing");
        return false;
    }

    QStringList args = {script, audio, model, QStringLiteral("ffmpeg_path=%1").arg(KdenliveSettings::ffmpegpath())};
    if (!KdenliveSettings::whisperDevice().isEmpty()) {
        args << QStringLiteral("device=%1").arg(KdenliveSettings::whisperDevice());
    }
    if (command.contains(QStringLiteral("language"))) {
        args << QStringLiteral("language=%1").arg(command.value(QStringLiteral("language")).toString());
    }
    if (command.value(QStringLiteral("translate")).toBool(false)) {
        args << QStringLiteral("task=translate");
    }
    // CPU has no half precision.
    args << QStringLiteral("fp16=False");
    if (command.value(QStringLiteral("max_chars")).toInt(0) > 0) {
        args << QStringLiteral("max_line_width=%1").arg(command.value(QStringLiteral("max_chars")).toInt());
        args << QStringLiteral("max_line_count=1");
    }
    QProcess job;
    job.setProcessChannelMode(QProcess::MergedChannels);
    job.start(python, args);
    const int timeoutMs = qMax(0, command.contains(QStringLiteral("timeout_ms")) ? command.value(QStringLiteral("timeout_ms")).toInt() : 600000);
    QElapsedTimer timer;
    timer.start();
    while (job.state() != QProcess::NotRunning && timer.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 100);
        job.waitForFinished(50);
    }
    if (job.state() != QProcess::NotRunning) {
        job.kill();
        job.waitForFinished(2000);
        error = QStringLiteral("speech recognition did not finish within %1 ms; nothing changed").arg(timeoutMs);
        return false;
    }
    const QString log = QString::fromUtf8(job.readAll());
    if (job.exitStatus() != QProcess::NormalExit || job.exitCode() != 0 || !QFileInfo::exists(srtPath)) {
        error = QStringLiteral("speech recognition failed; nothing changed: %1").arg(log.right(400).trimmed());
        return false;
    }
    const int before = subtitles->count();
    subtitles->importSubtitle(srtPath, in, true);
    const double fps = pCore->getCurrentFps();
    QJsonArray added;
    for (const auto &item : subtitles->getAllSubtitles()) {
        const int start = item.first.second.frames(fps);
        if (start >= in && start < out) {
            added << QJsonObject{{QStringLiteral("layer"), item.first.first},
                                 {QStringLiteral("start"), start},
                                 {QStringLiteral("end"), item.second.endTime().frames(fps)},
                                 {QStringLiteral("text"), item.second.text()}};
        }
    }
    result[QStringLiteral("model")] = model;
    result[QStringLiteral("added")] = subtitles->count() - before;
    result[QStringLiteral("subtitles")] = added;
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
    std::shared_ptr<TimelineItemModel> timeline = currentTimeline(error);
    if (!timeline) {
        return false;
    }
    int position = monitor->position();
    if (command.contains(QStringLiteral("position")) || command.contains(QStringLiteral("position_seconds"))) {
        if (!resolveFrames(command, QStringLiteral("position"), QStringLiteral("position_seconds"), position, error)) {
            return false;
        }
        monitor->slotSeek(position);
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    }

    // The frame is taken from the timeline itself, sought to the position on
    // this thread, then got: the monitor's own extraction
    // (MonitorProxy::extractFrameToFile) takes the monitor producer's frame
    // wherever its asynchronous seek has got to, and under load that was
    // still the previous position (seen 2026-10-07: an old frame returned).
    // The conversion is the same as the monitor's (KThumb::getFrame).
    const QSize size = pCore->getCurrentFrameSize();
    const QSize display = pCore->getCurrentFrameDisplaySize();
    Mlt::Producer producer(*timeline->tractor());
    producer.seek(position);
    std::unique_ptr<Mlt::Frame> frame(producer.get_frame());
    QImage image = frame ? KThumb::getFrame(frame.get(), size.width(), size.height(), display.width()) : QImage();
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
    // RenderPresetRepository::getPreset quietly substitutes H.264 for a
    // name it does not know (and dereferences begin() of an empty map), so
    // the name is checked here: a typo must not render the wrong format.
    if (!RenderPresetRepository::get()->presetExists(preset)) {
        error = QStringLiteral("unknown render preset: %1 (render_presets lists them)").arg(preset);
        return false;
    }

    // Consumer parameters to override on top of the preset, as the render
    // dialog's custom parameters do: plain key=value pairs for melt.
    QMap<QString, QString> overrides;
    const QJsonObject params = command.value(QStringLiteral("params")).toObject();
    static const QRegularExpression keyRe(QStringLiteral("^[A-Za-z0-9_.:-]+$"));
    for (auto it = params.constBegin(); it != params.constEnd(); ++it) {
        const QString value = it.value().isDouble() ? QString::number(it.value().toDouble(), 'g', 12) : it.value().toString();
        if (!keyRe.match(it.key()).hasMatch() || value.isEmpty() || value.contains(QRegularExpression(QStringLiteral("\\s")))) {
            error = QStringLiteral("params: \"%1\" must be a consumer parameter name with a value that has no spaces").arg(it.key());
            return false;
        }
        overrides.insert(it.key(), value);
    }
    for (const QString &flag : {QStringLiteral("two_pass"), QStringLiteral("embed_subtitles"), QStringLiteral("audio_file_per_track"),
                                QStringLiteral("split_at_guides"), QStringLiteral("export_metadata")}) {
        if (command.contains(flag) && !command.value(flag).isBool()) {
            error = QStringLiteral("%1 takes true or false").arg(flag);
            return false;
        }
    }

    RenderRequest request;
    request.setOutputFile(outputPath);
    request.loadPresetParams(preset);
    // Project metadata (title, author...), as the render dialog's "Export
    // metadata" box adds it (RenderWidget::prepareRendering).
    if (command.value(QStringLiteral("export_metadata")).toBool(true)) {
        request.overridePresetParams(pCore->currentDoc()->metadata());
    }
    request.overridePresetParams(overrides);
    request.setDelayedRendering(false);
    request.setProxyRendering(false);
    request.setEmbedSubtitles(command.value(QStringLiteral("embed_subtitles")).toBool(false));
    request.setTwoPass(command.value(QStringLiteral("two_pass")).toBool(false));
    request.setAudioFilePerTrack(command.value(QStringLiteral("audio_file_per_track")).toBool(false));
    request.setOverlayData(QString());
    if (command.value(QStringLiteral("split_at_guides")).toBool(false)) {
        // One file per section between guides, as the render dialog's
        // "Guide Multi-Export" does; guide_category narrows the guides.
        request.setGuideParams(pCore->projectManager()->getGuideModel(), true, command.value(QStringLiteral("guide_category")).toInt(-1));
    }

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
    if (in >= 0 && out >= 0 && out <= in) {
        error = QStringLiteral("out must be after in");
        return false;
    }
    if (in >= 0 && out < 0) {
        std::shared_ptr<TimelineItemModel> renderTimeline = currentTimeline(error);
        if (!renderTimeline) {
            return false;
        }
        if (in >= renderTimeline->duration()) {
            error = QStringLiteral("in (frame %1) is past the end of the project (%2 frames)").arg(in).arg(renderTimeline->duration());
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
    QStringList started;
    for (const RenderRequest::RenderJob &job : jobs) {
        const QStringList args = RenderRequest::argsByJob(job, false);
        auto *process = new QProcess();
        const QString jobId = newJobId();
        RenderJobEntry &entry = renderJobRegistry()[jobId];
        entry.process = process;
        entry.outputPath = job.outputFile;

        // The output is copied into the registry as it arrives, so the
        // process can be freed once it has finished.
        QObject::connect(process, &QProcess::readyReadStandardOutput, process, [process, jobId]() {
            renderJobRegistry()[jobId].stdoutBuf += process->readAllStandardOutput();
        });
        QObject::connect(process, &QProcess::readyReadStandardError, process, [process, jobId]() {
            renderJobRegistry()[jobId].stderrBuf += process->readAllStandardError();
        });
        QObject::connect(process, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), process,
                          [process, jobId](int exitCode, QProcess::ExitStatus status) {
                              if (!renderJobRegistry().contains(jobId)) {
                                  process->deleteLater();
                                  return;
                              }
                              RenderJobEntry &entry = renderJobRegistry()[jobId];
                              entry.stdoutBuf += process->readAllStandardOutput();
                              entry.stderrBuf += process->readAllStandardError();
                              entry.finished = true;
                              // A crashed renderer is a failure even if its
                              // exit code happens to read 0.
                              entry.exitCode = status == QProcess::CrashExit ? -1 : exitCode;
                              entry.process = nullptr;
                              process->deleteLater();
                          });

        process->start(KdenliveSettings::kdenliverendererpath(), args);
        if (!process->waitForStarted(5000)) {
            error = QStringLiteral("failed to start the renderer process");
            renderJobRegistry().remove(jobId);
            delete process;
            // Stop the jobs of this same render that did start: a partial
            // render the caller was told failed must not keep running.
            for (const QString &startedId : std::as_const(started)) {
                RenderJobEntry stopped = renderJobRegistry().take(startedId);
                if (stopped.process) {
                    stopped.process->kill();
                    stopped.process->waitForFinished(2000);
                    stopped.process->deleteLater();
                }
            }
            return false;
        }
        started << jobId;
        jobIds << jobId;
    }
    result[QStringLiteral("job")] = jobIds.first();
    result[QStringLiteral("job_ids")] = jobIds;
    result[QStringLiteral("output")] = jobs.front().outputFile;
    QJsonArray outputs;
    for (const RenderRequest::RenderJob &job : jobs) {
        outputs << job.outputFile;
    }
    result[QStringLiteral("outputs")] = outputs;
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

QJsonObject keyframeItemsSchema()
{
    QJsonObject key;
    key[QStringLiteral("type")] = QStringLiteral("object");
    QJsonObject props;
    props[QStringLiteral("frame")] = QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                                 {QStringLiteral("description"), QStringLiteral("frames from the clip's first frame")}};
    props[QStringLiteral("seconds")] = QJsonObject{{QStringLiteral("type"), QStringLiteral("number")},
                                                   {QStringLiteral("description"), QStringLiteral("instead of frame")}};
    props[QStringLiteral("value")] = QJsonObject{
        {QStringLiteral("description"), QStringLiteral("a number, or for a rect \"x y w h opacity\", a point \"x y\", a color \"#RRGGBB\"")}};
    QJsonArray typeNames;
    for (const QString &n : keyframeTypeNames()) {
        typeNames << n;
    }
    props[QStringLiteral("type")] = QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                                {QStringLiteral("enum"), typeNames},
                                                {QStringLiteral("description"), QStringLiteral("interpolation from this keyframe to the next (default linear)")}};
    key[QStringLiteral("properties")] = props;
    QJsonObject items;
    items[QStringLiteral("items")] = key;
    return items;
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
                      "command. Stops at the first failure unless keep_going is true. Any failure makes the "
                      "whole call an error (isError), with the per-command results still attached. Commands "
                      "that ran before a failure stay applied: use undo to take them back. Use this for "
                      "anything beyond a couple of edits.",
                      {{"commands", "array", "the commands to run", true, arrayOfObjects()},
                       {"keep_going", "boolean", "run the remaining commands after a failure (default false)"}});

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
         {"profile", "string", "an exact Kdenlive profile id, alternative to width/height/fps"},
         {"discard_changes", "boolean", "drop the open project's unsaved changes; without it, unsaved changes are an error"},
         {"autosave", "string", "\"ignore\": go ahead although an unsaved project's autosave exists, leaving it "
                                "untouched; without it, such an autosave is an error"}});

    tools << toolSpec("project_open",
                      "Open a .kdenlive project file. Refuses a media file (use bin_add) and, unless "
                      "discard_changes is true, refuses while the open project has unsaved changes. Never shows a "
                      "prompt: a newer autosave or missing media is an error naming them (nothing changed) until "
                      "autosave / missing_media says what to do; any other question Kdenlive asks on the way is "
                      "answered Cancel and comes back in the error or as warnings.",
                      {{"path", "string", "path to the .kdenlive file", true},
                       {"discard_changes", "boolean", "drop the open project's unsaved changes"},
                       {"autosave", "string", "when a newer autosave exists: \"recover\" opens the autosave (an error when there "
                                              "is none), \"ignore\" opens the saved file and leaves the autosave untouched"},
                       {"missing_media", "string", "\"placeholder\": open with placeholders for missing clips (missing "
                                                   "proxies are dropped), as Kdenlive's \"Use placeholders\" does"}});

    tools << toolSpec("project_save",
                      "Save the current project. Without a path, saves to the project's existing file "
                      "(an error if it was never saved).",
                      {{"path", "string", "path to save to; creates or overwrites"}});

    tools << toolSpec("project_info", "The open project's url, fps, resolution, duration (frames) and modified flag.", {});

    tools << toolSpec("project_settings_get",
                      "The open project's settings: profile (id, size, fps), metadata (title, author, ... written into "
                      "renders), proxy settings, audio channels, project folder.",
                      {});

    tools << toolSpec("project_settings_set",
                      "Change project settings as the Project Settings dialog does (not undo steps there either; the "
                      "project is marked modified). metadata: name -> text, null removes it. proxy: enabled, auto, "
                      "min_size, auto_images, image_min_size. profile: a profile id from profile_list. A different frame "
                      "rate is what the dialog does too: a converted copy of the saved project (name-<fps x 100>, clip "
                      "lengths and guides rescaled) is written and opened, returned as converted_project; it needs the "
                      "project saved, on its own in the call, and overwrite: true to replace an existing copy. "
                      "Everything is checked first.",
                      {{"metadata", "object", "e.g. {\"title\": ..., \"author\": ..., \"copyright\": ...}", false, objectSchema()},
                       {"proxy", "object", "proxy settings to change", false, objectSchema()},
                       {"profile", "string", "a profile id"},
                       {"overwrite", "boolean", "frame-rate change: replace an existing converted copy"}});

    tools << toolSpec("profile_list", "Kdenlive's video profiles (id, description, size, fps, progressive), optionally only one frame rate.",
                      {{"fps", "number", "only profiles at this frame rate"}});

    tools << toolSpec("otio_import",
                      "Open an OpenTimelineIO (.otio) timeline as a new project, as File > Import does: its media go "
                      "into the bin, its tracks, clips, transitions and markers onto the timeline, with a profile "
                      "matching its frame rate and first video's size. Refused first, with the reason, when the file "
                      "is not OTIO or its media are missing. Replacing the open project follows project_new's rules "
                      "(discard_changes, autosave). Waits for the import, bounded by timeout_ms.",
                      {{"path", "string", "absolute path to the .otio file", true},
                       {"discard_changes", "boolean", "drop the open project's unsaved changes"},
                       {"autosave", "string", "\"ignore\": go ahead although an unsaved project's autosave exists"},
                       {"timeout_ms", "integer", "how long to wait for the import (default 60000)"}});

    tools << toolSpec("otio_export",
                      "Write the timeline as an OpenTimelineIO (.otio) file, as File > Export does (\".otio\" is added if "
                      "missing; an existing file is overwritten), for interchange with other editors.",
                      {{"path", "string", "absolute path of the file to write", true}});

    tools << toolSpec("bin_add",
                      "Add one or more media files to the project bin. Waits until each clip is ready "
                      "(analysed), bounded by timeout_ms.",
                      {{"paths", "array", "absolute file paths to add", true, arrayOf("string")},
                       {"timeout_ms", "integer", "how long to wait for readiness (default 15000)"}});

    tools << toolSpec("bin_list",
                      "Every clip in the project bin (id, name, type, duration in frames, path, folder_id), the folders "
                      "(id, name, parent_id) and the root folder's id.",
                      {});

    tools << toolSpec("bin_folder_add", "Add a bin folder, in the root or inside parent_id. One undo step.",
                      {{"name", "string", "folder name", true}, {"parent_id", "string", "a folder id from bin_list (default: the root)"}});

    tools << toolSpec("bin_rename", "Rename a bin clip or folder. One undo step.",
                      {{"bin_id", "string", "a clip or folder id from bin_list", true}, {"name", "string", "the new name", true}});

    tools << toolSpec("bin_move", "Move bin clips and folders into a folder (a folder never into itself). All or nothing, one undo step.",
                      {{"bin_ids", "array", "clip and folder ids", true, arrayOf("string")},
                       {"folder_id", "string", "the target folder (root_folder_id for the top level)", true}});

    tools << toolSpec("bin_delete",
                      "Delete bin clips and folders, all or nothing, one undo step. Where Kdenlive would ask first, "
                      "this refuses unless told: remove_from_timeline for a clip used on the timeline (its uses go "
                      "too), with_contents for a folder that is not empty. A sequence is never deleted here.",
                      {{"bin_ids", "array", "clip and folder ids", true, arrayOf("string")},
                       {"remove_from_timeline", "boolean", "also delete the clips' uses on the timeline"},
                       {"with_contents", "boolean", "delete non-empty folders with everything in them"}});

    tools << toolSpec("bin_clip_info",
                      "One bin clip in detail: type, path, duration, picture size, fps, codecs, audio streams, proxy "
                      "state, whether the timeline uses it, its folder, and the clip properties bin_clip_set changes.",
                      {{"bin_id", "string", "id from bin_list", true}});

    tools << toolSpec("bin_clip_set",
                      "Change a bin clip as its Clip Properties panel does, one undo step: name, description, the length "
                      "of a colour/image/title clip, video / audio on or off (the panel's two toggles), and properties: "
                      "force_aspect_ratio, force_fps (numbers), force_progressive, force_tff, autorotate (true/false), "
                      "force_colorspace (601, 709, 240), video_index, audio_index (whole numbers), video_delay "
                      "(seconds). null puts a property back to the clip's own value.",
                      {{"bin_id", "string", "id from bin_list", true},
                       {"name", "string", "new name"},
                       {"description", "string", "the clip's description"},
                       {"duration", "integer", "length in frames (colour, image or title clips)"},
                       {"duration_seconds", "number", "instead of duration"},
                       {"video", "boolean", "false turns the clip's picture off, true back on"},
                       {"audio", "boolean", "false turns the clip's sound off, true back on"},
                       {"properties", "object", "property -> value", false, objectSchema()}});

    tools << toolSpec("bin_proxy",
                      "Make (enabled: true) or drop proxy clips, the lighter stand-ins Kdenlive edits with while rendering "
                      "from the originals. Waits for each proxy file, bounded by timeout_ms.",
                      {{"bin_ids", "array", "clip ids", true, arrayOf("string")},
                       {"enabled", "boolean", "true to make proxies, false to drop them", true},
                       {"timeout_ms", "integer", "how long to wait for proxy files (default 120000)"}});

    tools << toolSpec("bin_add_color",
                      "Add a solid color clip to the bin.",
                      {{"color", "string", "\"#RRGGBB\", \"#RRGGBBAA\" or Kdenlive's own \"0xRRGGBBAA\"", true},
                       {"duration", "integer", "length in frames"},
                       {"duration_seconds", "number", "length in seconds, instead of duration"},
                       {"name", "string", "clip name in the bin"}});

    {
        QJsonObject items;
        items[QStringLiteral("items")] = QJsonObject{{QStringLiteral("type"), QStringLiteral("object")}};
        const QList<FieldSpec> titleFields = {
            {"items", "array",
             "drawn in order, each an object. text: {type \"text\", text (\\n for new lines), font (installed family; "
             "default the system font), size (pixels, default 64), color, weight (\"normal\", \"bold\" or 100-900), "
             "italic, underline, align (left|center|right: the lines inside the text box, default center), letter_spacing, "
             "line_spacing, outline {width, color}, shadow {color, blur, x, y}, and either x+y (the box's top-left, "
             "pixels) or h (left|center|right) + v (top|center|bottom) + margin}. rect: {type \"rect\", x, y, width, "
             "height, color, border_color, border_width}. image: {type \"image\", path (absolute), x, y, width/height "
             "to scale}. Colors are \"#RRGGBB\", \"#RRGGBBAA\" or \"r,g,b,a\".",
             false, items},
            {"background", "string", "background color (default transparent)"},
            {"text", "string", "shorthand for one centred text item"},
            {"style", "object", "with text: font, font_size, color", false, objectSchema()},
        };
        QList<FieldSpec> addFields = {{"duration", "integer", "length in frames"},
                                      {"duration_seconds", "number", "length in seconds, instead of duration"},
                                      {"name", "string", "clip name in the bin"}};
        addFields.append(titleFields);
        tools << toolSpec("bin_add_title",
                          "Add a title clip to the bin: text items placed and aligned on the frame, plus rectangles and "
                          "images, over a background, in Kdenlive's own title format (editable later in its title "
                          "editor). Everything is checked first: an uninstalled font, a bad color or a missing image "
                          "adds nothing.",
                          addFields);
        tools << toolSpec("title_get", "A title clip's title document (kdenlivetitle XML) and length.",
                          {{"bin_id", "string", "id from bin_list", true}});
        QList<FieldSpec> updateFields = {{"bin_id", "string", "id from bin_list", true},
                                         {"duration", "integer", "new length in frames (default: unchanged)"},
                                         {"duration_seconds", "number", "instead of duration"}};
        updateFields.append(titleFields);
        tools << toolSpec("title_update",
                          "Replace a title clip's content, as the title editor's OK does: every use of the clip on the "
                          "timeline changes. Same fields as bin_add_title. One undo step.",
                          updateFields);
    }

    tools << toolSpec("timeline_list",
                      "Every track (id, name = positional tag like V1/A2, label = the track's own name, "
                      "audio/video, locked, muted for audio / hidden for video) with its clips (id, bin id, "
                      "position, in = first source frame, out = last timeline frame, duration, name, speed in percent, "
                      "grouped_with when grouped), plus compositions and guides.",
                      {});

    tools << toolSpec("track_add", "Add a track.",
                      {{"kind", "string", "\"audio\" or \"video\"", true},
                       {"name", "string", "track name"},
                       {"position", "integer", "track order position; end of the stack if omitted"}});

    tools << toolSpec("track_set",
                      "Rename, lock/unlock, and mute (audio track) or hide (video track) a track, as the track "
                      "header's buttons do. Everything given is one undo step. timeline_list reports locked, and "
                      "muted or hidden.",
                      {{"track_id", "integer", "id from timeline_list", true},
                       {"name", "string", "the track's name (its label in timeline_list)"},
                       {"locked", "boolean", "lock or unlock"},
                       {"muted", "boolean", "audio tracks only"},
                       {"hidden", "boolean", "video tracks only"}});

    tools << toolSpec("track_delete", "Delete a track and everything on it. One undo step. A locked track is refused.",
                      {{"track_id", "integer", "id from timeline_list", true}});

    tools << toolSpec("track_volume",
                      "Set an audio track's (or, with master: true, the whole mix's) volume in dB, through the same "
                      "filter the audio mixer's fader uses; 0 is unchanged. One undo step. timeline_list reports each "
                      "audio track's volume_db and pan.",
                      {{"track_id", "integer", "an audio track id"}, {"master", "boolean", "the master instead of a track"},
                       {"db", "number", "-100 to 24", true}});

    tools << toolSpec("track_pan",
                      "Pan an audio track (or the master) as the mixer's balance does: -1 left, 0 centre, 1 right. Needs "
                      "a stereo project. One undo step.",
                      {{"track_id", "integer", "an audio track id"}, {"master", "boolean", "the master instead of a track"},
                       {"pan", "number", "-1 to 1", true}});

    tools << toolSpec("range_remove",
                      "Remove the frames in to out from tracks (default: every unlocked track), as the timeline's zone "
                      "Extract (ripple: true, the default: what follows moves up) or Lift (ripple: false: a gap stays) "
                      "do. All or nothing, one undo step.",
                      {{"in", "integer", "first frame"}, {"in_seconds", "number", "instead of in"},
                       {"out", "integer", "frame after the last"}, {"out_seconds", "number", "instead of out"},
                       {"track_ids", "array", "only these tracks", false, arrayOf("integer")},
                       {"ripple", "boolean", "close the gap (default true)"}});

    tools << toolSpec("multicam_select",
                      "Multicam: show one video track (camera) for a range by lifting every other unlocked video track "
                      "there, as the multicam tool does. Cameras are video tracks stacked over the same time. One undo "
                      "step.",
                      {{"track_id", "integer", "the video track to keep", true},
                       {"in", "integer", "first frame"}, {"in_seconds", "number", "instead of in"},
                       {"out", "integer", "frame after the last"}, {"out_seconds", "number", "instead of out"}});

    tools << toolSpec("clip_insert",
                      "Insert a bin clip onto a track at a position. Fails if it would overlap another clip. "
                      "A clip with picture and sound placed on a video track brings its sound onto the mirror "
                      "audio track, grouped, and reports it as audio_clip_id / audio_track_id. When that "
                      "mirror track is missing or occupied the picture is placed alone and audio_not_placed "
                      "says why.",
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

    tools << toolSpec("clip_delete", "Delete one or more timeline clips (or compositions). All or nothing, one undo step.",
                      {{"clip_ids", "array", "ids to delete", true, arrayOf("integer")}});

    tools << toolSpec("clip_speed",
                      "Change a clip's playback speed, as Kdenlive's Clip Speed dialog does: the clip's length "
                      "changes with it (200% = half as long), its audio half follows, and a negative speed plays it "
                      "backwards. One undo step. Refused, with the reason, for a colour/image/title clip, when the "
                      "longer clip would not fit before what follows, or below one frame.",
                      {{"clip_id", "integer", "id of the clip", true},
                       {"speed", "number", "percent: 100 normal, 50 half speed, -100 reversed", true},
                       {"pitch_compensate", "boolean", "keep the audio pitch (default false)"}});

    {
        QJsonObject key{{QStringLiteral("type"), QStringLiteral("object")},
                        {QStringLiteral("properties"),
                         QJsonObject{{QStringLiteral("frame"), QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                                                           {QStringLiteral("description"), QStringLiteral("output frame, from the clip's first frame")}}},
                                     {QStringLiteral("source_frame"), QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                                                                  {QStringLiteral("description"), QStringLiteral("frame of the source shown there")}}}}}};
        tools << toolSpec("clip_time_remap",
                          "Keyframed speed, as the Time Remap panel does: each keyframe says which source frame plays at "
                          "an output frame, and the clip plays straight between them (faster, slower, frozen or "
                          "backwards). The first keyframe is at frame 0; the clip becomes as long as the last keyframe "
                          "+ 1, its audio half too. One undo step. enabled: false turns remapping off. A clip with a "
                          "clip_speed other than 100 is refused. timeline_list marks remapped clips time_remap.",
                          {{"clip_id", "integer", "id of the clip", true},
                           {"keyframes", "array", "[{frame, source_frame}], at least two", false, QJsonObject{{QStringLiteral("items"), key}}},
                           {"enabled", "boolean", "false turns remapping off"},
                           {"pitch_compensate", "boolean", "keep the audio pitch (default false)"},
                           {"blend_frames", "boolean", "blend neighbouring frames instead of the nearest one (default false)"}});
    }

    tools << toolSpec("effect_list", "Available effect ids and names.", {{"filter", "string", "case-insensitive substring filter"}});

    tools << toolSpec("effect_add", "Add an effect to this one timeline clip (not its group), optionally setting its "
                      "parameters on the new effect. An unknown parameter name changes nothing.",
                      {{"clip_id", "integer", "id of the clip", true},
                       {"effect_id", "string", "an id from effect_list", true},
                       {"params", "object", "parameter name -> value, applied after adding", false, objectSchema()}});

    tools << toolSpec("clip_effects", "The effects on a timeline clip, in stack order: row, effect_id, enabled.",
                      {{"clip_id", "integer", "id of the clip", true}});

    tools << toolSpec("effect_remove", "Remove one effect from a timeline clip by its row (from clip_effects).",
                      {{"clip_id", "integer", "id of the clip", true}, {"row", "integer", "row index from clip_effects", true}});

    tools << toolSpec("effect_params",
                      "Every parameter of one effect on a timeline clip: name, label, type, value, whether it can be "
                      "set or keyframed here, min/max/default, list choices, and for a keyframable parameter its "
                      "keyframes [{frame, value, type}] and whether it is animated (more than one keyframe; a fixed "
                      "value is one keyframe at frame 0, and value is the value at the clip's first frame). Values "
                      "are MLT values, the ones effect_add / effect_set take (the UI shows a number times "
                      "display_factor). Keyframe frames count from the clip's first frame (0).",
                      {{"clip_id", "integer", "id of the clip", true}, {"row", "integer", "row index from clip_effects", true}});

    tools << toolSpec("effect_set",
                      "Change parameters of an effect already on a clip, as one undo step. Every name and value is "
                      "checked first; one bad one changes nothing. Setting a single value on an animated parameter "
                      "replaces its keyframes with that fixed value.",
                      {{"clip_id", "integer", "id of the clip", true},
                       {"row", "integer", "row index from clip_effects", true},
                       {"params", "object", "parameter name -> value (number, string, or true/false for a bool)", true, objectSchema()}});

    tools << toolSpec("effect_keyframes",
                      "Animate one parameter of an effect on a clip: replace its keyframes with the ones given, as "
                      "one undo step. Frames count from the clip's first frame (0) and must lie inside the clip; "
                      "before the first keyframe the parameter holds the first value. Values are checked like "
                      "effect_set's. Returns the keyframes the effect now holds.",
                      {{"clip_id", "integer", "id of the clip", true},
                       {"row", "integer", "row index from clip_effects", true},
                       {"param", "string", "parameter name (effect_params shows which are keyframable)", true},
                       {"keyframes", "array", "[{frame|seconds, value, type}]", true, keyframeItemsSchema()}});

    tools << toolSpec("effect_move", "Move one effect to another row in its clip's effect stack (the top row applies first). One undo step.",
                      {{"clip_id", "integer", "id of the clip", true},
                       {"row", "integer", "the effect's row now", true},
                       {"to_row", "integer", "the row it should end up in", true}});

    tools << toolSpec("effect_analyse",
                      "Run an effect's analysis, as its Analyse button does, and wait for the result: for the Motion "
                      "Tracker (opencv.tracker) that follows the area rect on the item's first frame and stores its "
                      "path as keyframes of the effect's results (returned). The effect is named as in effect_params.",
                      {{"clip_id", "integer", "a timeline clip"}, {"track_id", "integer", "or a track"}, {"master", "boolean", "or the master"},
                       {"row", "integer", "the effect's row", true},
                       {"rect", "string", "tracker: \"x y width height\" in pixels to follow, on the item's first frame"},
                       {"timeout_ms", "integer", "how long to wait (default 120000)"}});

    tools << toolSpec("effect_enable", "Turn one effect on a clip off or back on, keeping its settings. One undo step.",
                      {{"clip_id", "integer", "id of the clip", true},
                       {"row", "integer", "row index from clip_effects", true},
                       {"enabled", "boolean", "true to enable, false to bypass", true}});

    tools << toolSpec("audio_fade",
                      "Set an audio clip's fade in and/or fade out length, using Kdenlive's own fadein/"
                      "fadeout effects. A length of 0 (or omitted) leaves that fade untouched. The clip must "
                      "carry audio: for the video half of an A/V clip, the error names its audio clip.",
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
                      "— omit it for Kdenlive's own automatic choice (the next video track down). a_track must "
                      "be below b_track. The direction is chosen as the timeline UI chooses it: when the "
                      "b_track clip ends first the transition runs top to bottom (reported as reversed).",
                      {{"type", "string", "a composition id from composition_list, e.g. \"dissolve\"; default \"dissolve\""},
                       {"reverse", "boolean", "force the direction instead of the automatic choice"},
                       {"b_track", "integer", "the track the composition is planted on", true},
                       {"a_track", "integer", "the background track id; omit for automatic"},
                       {"position", "integer", "frame to insert at"},
                       {"position_seconds", "number", "position in seconds, instead of position"},
                       {"duration", "integer", "length in frames"},
                       {"duration_seconds", "number", "length in seconds, instead of duration"}});

    tools << toolSpec("composition_list", "Available composition/transition ids and names.", {});

    tools << toolSpec("composition_params",
                      "Every parameter of a composition on the timeline (id from timeline_list), described as "
                      "effect_params describes an effect's, plus its track, position and duration. Keyframe frames "
                      "count from the composition's first frame.",
                      {{"composition_id", "integer", "id from timeline_list's compositions", true}});

    tools << toolSpec("composition_set", "Change a composition's parameters as one undo step, checked as effect_set checks them.",
                      {{"composition_id", "integer", "id from timeline_list's compositions", true},
                       {"params", "object", "parameter name -> value", true, objectSchema()}});

    tools << toolSpec("composition_keyframes",
                      "Animate one parameter of a composition (e.g. the Transform composition's rect, for a "
                      "picture-in-picture move): replace its keyframes, one undo step, as effect_keyframes does.",
                      {{"composition_id", "integer", "id from timeline_list's compositions", true},
                       {"param", "string", "parameter name (composition_params shows which are keyframable)", true},
                       {"keyframes", "array", "[{frame|seconds, value, type}]", true, keyframeItemsSchema()}});

    tools << toolSpec("composition_move", "Move a composition to another position, and optionally another video track. One undo step.",
                      {{"composition_id", "integer", "id from timeline_list's compositions", true},
                       {"position", "integer", "frame to move it to"},
                       {"position_seconds", "number", "position in seconds, instead of position"},
                       {"track_id", "integer", "a video track to move it to; default its own"}});

    tools << toolSpec("composition_resize", "Change a composition's length from its right (default) or left edge. One undo step.",
                      {{"composition_id", "integer", "id from timeline_list's compositions", true},
                       {"size", "integer", "the new length in frames"},
                       {"size_seconds", "number", "the new length in seconds, instead of size"},
                       {"from_right", "boolean", "move the right edge (default true); false moves the left edge"}});

    tools << toolSpec("composition_delete", "Delete compositions. All or nothing, one undo step; an id that is a clip is an error.",
                      {{"composition_ids", "array", "ids from timeline_list's compositions", true, arrayOf("integer")}});

    tools << toolSpec("guide_add", "Add a guide (marker) on the timeline. A position that already has one is an error.",
                      {{"position", "integer", "frame position"},
                       {"position_seconds", "number", "position in seconds, instead of position"},
                       {"comment", "string", "guide text"},
                       {"category", "integer", "a category id from guide_list (default: Kdenlive's default category)"}});

    tools << toolSpec("guide_list", "Every timeline guide in order: position, comment, category; and the guide categories (id, name, color).", {});

    tools << toolSpec("guide_edit",
                      "Move, rename or recategorise the guide at position. One undo step. A comment cannot be "
                      "emptied (Kdenlive keeps the old one when given none).",
                      {{"position", "integer", "the guide's frame now"},
                       {"position_seconds", "number", "instead of position"},
                       {"new_position", "integer", "frame to move it to; must be free"},
                       {"new_position_seconds", "number", "instead of new_position"},
                       {"comment", "string", "new text"},
                       {"category", "integer", "a category id from guide_list"}});

    tools << toolSpec("guide_delete", "Delete the guides at these frames. All or nothing, one undo step.",
                      {{"positions", "array", "frames of the guides", true, arrayOf("integer")}});

    tools << toolSpec("clip_marker_add",
                      "Add a marker to a bin clip, at a frame of the clip's source (it shows wherever the clip is "
                      "used). A frame that already has one, or past the clip's end, is an error. One undo step.",
                      {{"bin_id", "string", "id from bin_list", true},
                       {"position", "integer", "frame in the clip"},
                       {"position_seconds", "number", "instead of position"},
                       {"comment", "string", "marker text"},
                       {"category", "integer", "a category id from clip_marker_list"}});

    tools << toolSpec("clip_marker_list", "A bin clip's markers in order (position, comment, category) and the marker categories.",
                      {{"bin_id", "string", "id from bin_list", true}});

    tools << toolSpec("clip_marker_edit", "Move, rename or recategorise one of a bin clip's markers, as guide_edit does for guides.",
                      {{"bin_id", "string", "id from bin_list", true},
                       {"position", "integer", "the marker's frame now"},
                       {"position_seconds", "number", "instead of position"},
                       {"new_position", "integer", "frame to move it to; must be free"},
                       {"new_position_seconds", "number", "instead of new_position"},
                       {"comment", "string", "new text"},
                       {"category", "integer", "a category id"}});

    tools << toolSpec("clip_marker_delete", "Delete a bin clip's markers at these frames. All or nothing, one undo step.",
                      {{"bin_id", "string", "id from bin_list", true}, {"positions", "array", "frames of the markers", true, arrayOf("integer")}});

    tools << toolSpec("clip_group",
                      "Group timeline clips and compositions so they move and delete together, as Ctrl+G does. "
                      "timeline_list then shows each member's grouped_with. One undo step.",
                      {{"clip_ids", "array", "two or more clip/composition ids", true, arrayOf("integer")}});

    tools << toolSpec("clip_ungroup",
                      "Dissolve the group a clip belongs to (its top-level group, as Ctrl+Shift+G does). A picture "
                      "and its sound inserted together are a group too: ungrouping that unlinks them. One undo step.",
                      {{"clip_id", "integer", "any member of the group", true}});

    tools << toolSpec("subtitle_add", "Add a subtitle entry. Refused if it overlaps another on the same layer.",
                      {{"start", "integer", "start frame"},
                       {"start_seconds", "number", "start in seconds, instead of start"},
                       {"end", "integer", "end frame"},
                       {"end_seconds", "number", "end in seconds, instead of end"},
                       {"text", "string", "subtitle text", true},
                       {"layer", "integer", "subtitle layer, default 0; must be an existing layer"}});

    tools << toolSpec("subtitle_list", "Every subtitle entry: layer, start, end (frames), text.", {});

    tools << toolSpec("subtitle_edit",
                      "Change the subtitle that starts at start on layer: its text, start (the length is kept unless "
                      "new_end is given), end, or layer. Everything is checked first (no overlap on the target "
                      "layer); one undo step.",
                      {{"start", "integer", "the subtitle's start frame now"},
                       {"start_seconds", "number", "instead of start"},
                       {"layer", "integer", "its layer now, default 0"},
                       {"text", "string", "new text"},
                       {"new_start", "integer", "new start frame"},
                       {"new_start_seconds", "number", "instead of new_start"},
                       {"new_end", "integer", "new end frame"},
                       {"new_end_seconds", "number", "instead of new_end"},
                       {"new_layer", "integer", "move it to this existing layer"}});

    tools << toolSpec("subtitle_delete", "Delete subtitles, each named by {layer, start}. All or nothing, one undo step.",
                      {{"subtitles", "array", "[{layer (default 0), start | start_seconds}]", true, arrayOfObjects()}});

    tools << toolSpec("subtitles_from_speech",
                      "Transcribe the timeline's speech into subtitles, as the Speech Recognition dialog does with "
                      "Whisper: the range's audio (all audio tracks, or one) is mixed, transcribed, and imported into the "
                      "subtitle track as one undo step. Returns what was added. Needs Kdenlive's speech environment and "
                      "the model already installed (nothing is downloaded from here). Runs on the CPU here: allow time.",
                      {{"in", "integer", "first frame (default 0)"}, {"in_seconds", "number", "instead of in"},
                       {"out", "integer", "end frame (default the end)"}, {"out_seconds", "number", "instead of out"},
                       {"audio_track_id", "integer", "only this audio track"},
                       {"model", "string", "a Whisper model name (default Kdenlive's setting, e.g. base)"},
                       {"language", "string", "e.g. en (default: detected)"},
                       {"translate", "boolean", "translate into English"},
                       {"max_chars", "integer", "split subtitle lines at this width"},
                       {"timeout_ms", "integer", "how long to wait (default 600000)"}});

    tools << toolSpec("monitor_seek", "Move the project monitor's playhead to a frame.",
                      {{"position", "integer", "frame position"}, {"position_seconds", "number", "position in seconds, instead of position"}});

    tools << toolSpec("frame_screenshot",
                      "Render a project-monitor frame through MLT and return it as a PNG image. Works on "
                      "a hidden display; this is not a screen grab.",
                      {{"position", "integer", "frame to render; current playhead position if omitted"},
                       {"position_seconds", "number", "position in seconds, instead of position"},
                       {"width", "integer", "scale the PNG to this width, keeping aspect"}});

    tools << toolSpec("render_presets", "Available render preset names.", {});

    tools << toolSpec("render_start",
                      "Start a render job (runs kdenlive_render as a subprocess). Returns a job id to poll with "
                      "render_status; with split_at_guides, one job and output per section between guides (job_ids, "
                      "outputs).",
                      {{"output_path", "string", "file to render to", true},
                       {"params", "object", "consumer parameters over the preset, e.g. {\"s\": \"1280x720\", \"crf\": 20}", false, objectSchema()},
                       {"two_pass", "boolean", "two-pass encoding (presets that support it)"},
                       {"embed_subtitles", "boolean", "put the subtitle track into the file as a subtitle stream"},
                       {"audio_file_per_track", "boolean", "also write one audio file per audio track"},
                       {"split_at_guides", "boolean", "one file per section between guides"},
                       {"export_metadata", "boolean", "write the project metadata (project_settings_set) into the file; default true"},
                       {"guide_category", "integer", "with split_at_guides: only guides of this category"},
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
