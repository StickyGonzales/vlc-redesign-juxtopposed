/*****************************************************************************
 * Copyright (C) 2026 VLC authors and VideoLAN
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * ( at your option ) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston MA 02110-1301, USA.
 *****************************************************************************/

#ifdef HAVE_CONFIG_H
# include "config.h"
#endif

#include "rd_up_next.hpp"

#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QRegularExpression>
#include <QSettings>

#include <cmath>
#include <memory>

#include <vlc_common.h>
#include <vlc_block.h>
#include <vlc_configuration.h>
#include <vlc_input_item.h>
#include <vlc_media_library.h>
#include <vlc_picture.h>
#include <vlc_player.h>
#include <vlc_preparser.h>
#include <vlc_url.h>
#include <vlc_variables.h>

#include "maininterface/mainctx.hpp"
#include "medialibrary/medialib.hpp"
#include "medialibrary/mlhelper.hpp"
#include "player/input_models.hpp"
#include "player/player_controller.hpp"
#include "player/rd_credits_point.hpp"
#include "player/rd_credits_scans.hpp"
#include "util/rd_background_queue.hpp"
#include "util/rd_storage.hpp"
#include "player/rd_credits_subtitles.hpp"
#include "player/rd_show_tracks.hpp"
#include "player/rd_effects.hpp"
#include "playlist/playlist_controller.hpp"
#include "playlist/playlist_item.hpp"

using vlc::playlist::Media;
using vlc::playlist::PlaylistController;
using vlc::playlist::vlc_playlist_locker;

namespace {

// the next episode's picture: at this part of the file, this wide
constexpr double kThumbnailPosition = 0.15;
constexpr int kThumbnailWidth = 320;
// a next episode saved at least this far in counts as watched: it starts from the beginning
constexpr double kWatchedProgress = 0.95;
// "Still watching?" after this many episodes in a row without the user
constexpr int kStillWatchingAfter = 3;
// after Next episode: how long the switch to the next episode is guarded
constexpr qint64 kSwitchGuardMs = 3000;

QString storePath()
{
    char* dir = config_GetUserDir(VLC_USERDATA_DIR);
    if (!dir)
        return {};
    const QString path = QString::fromUtf8(dir) + QStringLiteral("/rd-shows.json");
    free(dir);
    return path;
}

QString thumbnailDir()
{
    char* dir = config_GetUserDir(VLC_CACHE_DIR);
    if (!dir)
        return {};
    const QString path = QString::fromUtf8(dir) + QStringLiteral("/up-next");
    free(dir);
    return path;
}

// Windows paths do not tell case apart
QString normalizedPath(const QString& path)
{
    const QString clean = QDir::cleanPath(QDir::fromNativeSeparators(path));
#ifdef _WIN32
    return clean.toLower();
#else
    return clean;
#endif
}

// the MRL VLC and the media library give a local file (vlc_path2uri encodes the sub-delims
// "( ) ' ! & , ; =" that QUrl leaves as they are), so the library finds the episode
QString episodeMrl(const QString& path)
{
    char* uri = vlc_path2uri(qtu(QDir::toNativeSeparators(path)), "file");
    if (!uri)
        return {};
    const QString mrl = QString::fromUtf8(uri);
    free(uri);
    return mrl;
}

// the audio and subtitle track per show (SHOW_TRACKS_NOTES.md): Cone only
#ifdef VLC_BRAND_PUBLIC
constexpr bool kTrackMemory = true;
#else
constexpr bool kTrackMemory = false;
#endif
// the track lists of a starting file are complete this long after their last change
constexpr int kTrackApplyDelayMs = 400;
// the selection settles this long after the saved tracks are applied; changes after it are the
// user's (the tracks popup, the hotkeys)
constexpr int kTrackSettleMs = 1500;
// an exclusive switch is an unselect and a select: they are read together
constexpr int kTrackRecordDelayMs = 300;

// a track list's rows: language tag, VLC's name and whether it is selected
struct TrackRow
{
    rdtracks::Track track;
    bool selected = false;
};

QVector<TrackRow> trackRows(const TrackListModel* model)
{
    QVector<TrackRow> rows;
    for (int i = 0; i < model->rowCount(); ++i)
    {
        const QModelIndex index = model->index(i);
        TrackRow row;
        row.track.tag = model->data(index, TrackListModel::LanguageRole).toString();
        row.track.title = model->data(index, TrackListModel::TitleRole).toString();
        row.selected = model->data(index, Qt::CheckStateRole).toBool();
        rows.append(row);
    }
    return rows;
}

// the selected tracks of a list, as a text to compare: their languages and names
QString selectionOf(const QVector<TrackRow>& rows)
{
    QStringList selected;
    for (const TrackRow& row : rows)
    {
        if (row.selected)
            selected.append(row.track.tag + QLatin1Char('|') + row.track.title);
    }
    return selected.join(QLatin1Char('\n'));
}

// every track of a list, selected or not, as a text to compare: a list that changed is no pick
QString listOf(const QVector<TrackRow>& rows)
{
    QStringList all;
    for (const TrackRow& row : rows)
        all.append(row.track.tag + QLatin1Char('|') + row.track.title);
    return all.join(QLatin1Char('\n'));
}

QVector<rdtracks::Track> tracksOf(const QVector<TrackRow>& rows)
{
    QVector<rdtracks::Track> tracks;
    for (const TrackRow& row : rows)
        tracks.append(row.track);
    return tracks;
}

QString localPath(const QUrl& url)
{
    if (!url.isLocalFile())
        return {};
    return QDir::cleanPath(url.toLocalFile());
}

// the language of the track selected in a category, empty when none
QString selectedLanguage(vlc_player_t* player, es_format_category_e cat, bool* selected)
{
    vlc_player_locker lock{ player };
    const vlc_player_track* track = vlc_player_GetSelectedTrack(player, cat);
    if (selected)
        *selected = track != nullptr;
    if (!track || !track->fmt.psz_language)
        return {};
    return QString::fromUtf8(track->fmt.psz_language);
}

} // namespace

RdUpNext::RdUpNext(qt_intf_t* intf, MainCtx* ctx, RdEffects* effects, QObject* parent)
    : QObject(parent)
    , m_intf(intf)
    , m_ctx(ctx)
    , m_effects(effects)
    , m_player(intf->p_mainPlayerController)
    , m_playlist(intf->p_mainPlaylistController)
{
    m_storePool.setMaxThreadCount(1);

    m_scans = new RdCreditsScans(VLC_OBJECT(intf), this);
    connect(m_scans, &RdCreditsScans::resultReady, this, [this](const QString& path) {
        if (m_path.isEmpty() || normalizedPath(path) != normalizedPath(m_path))
            return;
        m_found = m_scans->found(m_path);
        updateCard();
    });
    connect(m_scans, &RdCreditsScans::changed, this, &RdUpNext::saveStore);

    readSettings();
    connect(effects, &RdEffects::changed, this, &RdUpNext::reloadSettings);

    connect(m_player, &PlayerController::inputChanged, this, &RdUpNext::onInputChanged);
    connect(m_player, &PlayerController::timeChanged, this, &RdUpNext::updateCard);
    connect(m_player, &PlayerController::lengthChanged, this, &RdUpNext::evaluate);
    // the new file's first time makes a length equal to the previous file's its own
    connect(m_player, &PlayerController::timeChanged, this, [this]() {
        if (m_thumbWaitsLength && timeFresh() && lengthKnown())
            evaluate();
    });
    connect(m_player, &PlayerController::rateChanged, this, &RdUpNext::updateCard);
    connect(m_player, &PlayerController::playingStateChanged, this, &RdUpNext::onEndPauseState);
    connect(m_player, &PlayerController::playingStateChanged, this, [this]() {
        if (m_player->getPlayingState() == PlayerController::PLAYING_STATE_STOPPED)
        {
            // the episode Next episode chose stopped right after the click: it plays again (a
            // safety net for the switch above; logged so a PC log shows it)
            if (m_playNowItem && m_playNowClock.isValid() && m_playNowClock.elapsed() < kSwitchGuardMs)
            {
                const PlaylistItem current = m_playlist->getCurrentItem();
                if (current && current.inputItem() == m_playNowItem.get())
                {
                    msg_Warn(m_intf, "up next: the next episode stopped right after Next episode; starting it again");
                    m_playNowItem = SharedInputItem();
                    QTimer::singleShot(0, this, [this]() { m_playlist->play(); });
                }
            }
            setCard(false, CardNext);
            // between two episodes the player stops for a moment too: only a stop that lasts counts,
            // and only while the same media is current (a stop of the episode left behind, once the
            // next one is current, must not take the following autoplay item out)
            const int serial = m_inputSerial;
            QTimer::singleShot(300, this, [this, serial]() {
                if (serial == m_inputSerial)
                    onStopped();
            });
        }
        // the episode loaded paused under "Still watching?" plays (Space, the play button); only
        // once it has been paused, as it may report STARTED and PLAYING before it pauses
        if (m_stillOnPaused)
        {
            if (m_player->getPlayingState() == PlayerController::PLAYING_STATE_PAUSED)
                m_stillSeenPaused = true;
            else if (m_stillSeenPaused && m_player->getPlayingState() == PlayerController::PLAYING_STATE_PLAYING)
                leaveStillWatching();
        }
        updateCard();
    });
    connect(m_player, &PlayerController::ABLoopStateChanged, this, &RdUpNext::evaluate);

    // a subtitle track switched on or off (the track model changes its selection role)
    const auto updateSubtitles = [this]() {
        bool selected = false;
        selectedLanguage(m_player->getPlayer(), SPU_ES, &selected);
        if (selected == m_subtitlesOn)
            return;
        m_subtitlesOn = selected;
        emit subtitlesChanged();
    };
    TrackListModel* subtitles = m_player->getSubtitleTracks();
    connect(subtitles, &QAbstractItemModel::dataChanged, this, updateSubtitles);
    connect(subtitles, &QAbstractItemModel::modelReset, this, updateSubtitles);
    connect(subtitles, &QAbstractItemModel::rowsInserted, this, updateSubtitles);
    connect(subtitles, &QAbstractItemModel::rowsRemoved, this, updateSubtitles);
    connect(m_player, &PlayerController::playbackRestoreQueried, this, &RdUpNext::updateCard);

    // the audio and subtitle track per show
    m_trackApplyTimer = new QTimer(this);
    m_trackApplyTimer->setSingleShot(true);
    m_trackApplyTimer->setInterval(kTrackApplyDelayMs);
    connect(m_trackApplyTimer, &QTimer::timeout, this, &RdUpNext::applyTrackChoice);
    m_trackSettleTimer = new QTimer(this);
    m_trackSettleTimer->setSingleShot(true);
    m_trackSettleTimer->setInterval(kTrackSettleMs);
    connect(m_trackSettleTimer, &QTimer::timeout, this, [this]() {
        m_tracksSettled = true;
        const QVector<TrackRow> audioRows = trackRows(m_player->getAudioTracks());
        const QVector<TrackRow> subtitleRows = trackRows(m_player->getSubtitleTracks());
        m_audioSelection = selectionOf(audioRows);
        m_subtitleSelection = selectionOf(subtitleRows);
        m_audioList = listOf(audioRows);
        m_subtitleList = listOf(subtitleRows);
    });
    m_trackRecordTimer = new QTimer(this);
    m_trackRecordTimer->setSingleShot(true);
    m_trackRecordTimer->setInterval(kTrackRecordDelayMs);
    connect(m_trackRecordTimer, &QTimer::timeout, this, &RdUpNext::recordTrackChoice);
    if (kTrackMemory)
    {
        for (TrackListModel* model : { m_player->getAudioTracks(), subtitles })
        {
            const bool audio = model == m_player->getAudioTracks();
            connect(model, &QAbstractItemModel::rowsInserted, this, &RdUpNext::onTracksListed);
            connect(model, &QAbstractItemModel::rowsRemoved, this, &RdUpNext::onTracksListed);
            connect(model, &QAbstractItemModel::modelReset, this, &RdUpNext::onTracksListed);
            connect(model, &QAbstractItemModel::dataChanged, this,
                    [this, audio](const QModelIndex&, const QModelIndex&, const QList<int>& roles) {
                if (roles.isEmpty() || roles.contains(Qt::CheckStateRole))
                    onTrackSelectionChanged(audio);
            });
        }
    }

    connect(m_playlist, &PlaylistController::randomChanged, this, &RdUpNext::evaluate);
    connect(m_playlist, &PlaylistController::repeatModeChanged, this, &RdUpNext::evaluate);
    connect(m_playlist, &PlaylistController::mediaStopActionChanged, this, &RdUpNext::evaluate);
    connect(m_playlist, &PlaylistController::itemsAdded, this, &RdUpNext::onItemsAdded);
    connect(m_playlist, &PlaylistController::itemsRemoved, this, &RdUpNext::onItemsRemoved);
    connect(m_playlist, &PlaylistController::itemsMoved, this, &RdUpNext::onItemsMovedOrReset);
    connect(m_playlist, &PlaylistController::itemsReset, this, &RdUpNext::onItemsMovedOrReset);

    // "When playback finishes" > "Pause on the last frame" (qt-end-pause): which item is the
    // last one changes with the queue, its repeat and stop modes and the setting itself
    connect(m_playlist, &PlaylistController::currentIndexChanged, this, &RdUpNext::updateEndPause);
    connect(m_playlist, &PlaylistController::hasNextChanged, this, &RdUpNext::updateEndPause);
    connect(m_playlist, &PlaylistController::countChanged, this, &RdUpNext::updateEndPause);
    connect(m_playlist, &PlaylistController::randomChanged, this, &RdUpNext::updateEndPause);
    connect(m_playlist, &PlaylistController::repeatModeChanged, this, &RdUpNext::updateEndPause);
    connect(m_playlist, &PlaylistController::mediaStopActionChanged, this, &RdUpNext::updateEndPause);
    connect(effects, &RdEffects::changed, this, &RdUpNext::updateEndPause);
    updateEndPause();

    // a key, a click or the wheel: the user is there ("Still watching?" counts from here)
    qApp->installEventFilter(this);

    // the remembered answers, read in the background
    auto data = std::make_shared<QJsonObject>();
    QPointer<RdUpNext> self(this);
    m_storePool.start([self, data]() {
        QFile file(storePath());
        if (file.open(QIODevice::ReadOnly))
            *data = QJsonDocument::fromJson(file.readAll()).object();
        QMetaObject::invokeMethod(self.data(), [self, data]() {
            if (self)
                self->loadStore(*data);
        }, Qt::QueuedConnection);
    });

    // a media already playing when the interface starts
    if (m_player->hasInput())
        onInputChanged(true);
}

RdUpNext::~RdUpNext()
{
    qApp->removeEventFilter(this);
    // a credits scan in progress stops at once: the quit never waits for it
    m_scans->shutdown();
    if (m_subtitleScan)
        m_subtitleScan->cancel();
    m_storePool.waitForDone();
    // ends the thumbnailer thread; the callback of a request in flight runs before this
    // returns, and its result (queued to this object) is dropped with it
    if (m_preparser)
        vlc_preparser_Delete(m_preparser);
    if (m_thumbReq)
        vlc_preparser_req_Release(m_thumbReq);
}

// ------------------------------------------------------------------------------- settings

bool RdUpNext::readSettings()
{
    // inherited: an option on the command line wins for the session, else the saved one; the old
    // switch's 0 / 1 and the pre-1.0 values read as before (rd_up_next_mode.hpp)
#ifdef VLC_BRAND_PUBLIC
    constexpr int defaultMode = ModeOn;
#else
    constexpr int defaultMode = ModeOff;
#endif
    const int mode = rdupnext::modeFromOption(var_InheritInteger(m_intf, "qt-autoplay-next"), defaultMode);
    // a saved value the list does not have (the pre-1.0 "Always", 2) is saved once as what it
    // means, so Settings shows that choice; only the saved value, never a command-line one (which
    // would be read back unchanged after every write)
    const int64_t saved = config_GetInt("qt-autoplay-next");
    const int savedMode = rdupnext::modeFromOption(saved, defaultMode);
    if (saved != savedMode && m_effects)
        m_effects->setOption(QStringLiteral("qt-autoplay-next"), savedMode);
    const int countdown = int(var_InheritInteger(m_intf, "qt-autoplay-countdown"));
    const int lead = int(var_InheritInteger(m_intf, "qt-autoplay-credits-lead"));
    const bool still = var_InheritBool(m_intf, "qt-autoplay-still-watching");
    const int clampedCountdown = (countdown == 5 || countdown == 15) ? countdown : 10;
    const qint64 leadMs = qint64(lead == 30 || lead == 120 ? lead : 60) * 1000;
    if (mode == m_mode && clampedCountdown == m_countdown && leadMs == m_creditsLeadMs && still == m_stillWatching)
        return false;
    m_mode = mode;
    m_countdown = clampedCountdown;
    m_creditsLeadMs = leadMs;
    m_stillWatching = still;
    emit settingsChanged();
    return true;
}

void RdUpNext::reloadSettings()
{
    // RdEffects::changed comes with every effect applied (a slider drag): only a change of
    // these options does something
    const int mode = m_mode;
    if (!readSettings())
        return;
    if (mode != m_mode)
    {
        dropAutoplayState();
        startDetection();
    }
    else
    {
        evaluate();
    }
}

void RdUpNext::dropAutoplayState()
{
    // a mode in which nothing plays by itself has no countdown and no "Still watching?" (Q10): a
    // card or a count from the mode before goes, detection then shows the card the new mode wants
    if (rdupnext::autoplays(m_mode, true))
        return;
    m_autoStreak = 0;
    m_stillPending = false;
    m_stillOnPaused = false;
    m_stillSeenPaused = false;
    setCounting(false);
    setCard(false, CardNext);
}

// ------------------------------------------------------------------------------ properties

bool RdUpNext::showActive() const
{
    return m_mode != ModeOff && m_showKnown && m_show.isShow;
}

QString RdUpNext::showName() const
{
    return showActive() ? m_show.name : QString();
}

bool RdUpNext::showEnabled() const
{
    if (!showActive())
        return false;
    // on, once the stored answers are known: a show turned off in the Playback tab (or answered
    // No to the old "Looks like a show" question) stays off
    const auto it = m_answers.constFind(showKey());
    if (it != m_answers.cend())
        return it->yes;
    return m_storeLoaded;
}

QString RdUpNext::nextCode() const
{
    if (m_nextIndex < 0)
        return {};
    const rdepisode::Episode& next = m_show.episodes.at(m_nextIndex);
    // the parser's words are English: translated here
    if (next.part)
        return qtr("Part %1").arg(next.episode);
    if (next.seasonDefaulted || next.season < 0)
        return qtr("Episode %1").arg(next.episode);
    return rdepisode::code(next);
}

QString RdUpNext::nextTitle() const
{
    if (m_nextIndex < 0)
        return {};
    return m_show.episodes.at(m_nextIndex).title;
}

QString RdUpNext::nextLine() const
{
    if (m_nextIndex < 0)
        return {};
    const QString title = nextTitle();
    return title.isEmpty() ? nextCode() : nextCode() + QStringLiteral(" · ") + title;
}

QUrl RdUpNext::nextUrl() const
{
    if (m_nextIndex < 0)
        return {};
    return QUrl(episodeMrl(m_show.episodes.at(m_nextIndex).path));
}

QString RdUpNext::cardLine() const
{
    return (m_cardVisible && m_cardMode == CardStillWatching && !m_stillLine.isEmpty()) ? m_stillLine : nextLine();
}

bool RdUpNext::nextIsNewSeason() const
{
    return m_nextIndex >= 0 && m_show.nextIsNewSeason();
}

int RdUpNext::nextSeason() const
{
    return m_nextIndex >= 0 ? m_show.episodes.at(m_nextIndex).season : -1;
}

double RdUpNext::countdownProgress() const
{
    return m_countdown > 0 ? std::clamp(double(m_secondsLeft) / m_countdown, 0.0, 1.0) : 0.0;
}

int RdUpNext::rememberedYes() const
{
    int n = 0;
    for (const Answer& a : m_answers)
        n += a.yes ? 1 : 0;
    return n;
}

int RdUpNext::rememberedNo() const
{
    return int(m_answers.size()) - rememberedYes();
}

// ------------------------------------------------------------------------------ the media

void RdUpNext::onInputChanged(bool hasInput)
{
    ++m_inputSerial;
    // the player switched: queue changes are safe again
    m_switching = false;
    const PlaylistItem current = m_playlist->getCurrentItem();
    input_item_t* input = current ? current.inputItem() : nullptr;

    // the user (or the queue) went on to the next episode during the credits of this one
    learnCreditsPoint(hasInput ? localPath(m_player->getUrl()) : QString());

    // the time the player reports is still the previous episode's until the new one starts
    {
        const VLCTime time = m_player->getTime();
        m_staleTimeMs = time.valid() ? time.toMilliseconds() : -1;
        m_timeFresh = false;
        const VLCDuration length = m_player->getLength();
        m_staleLengthMs = length.valid() ? length.toMilliseconds() : -1;
    }

    const bool fromAutoplay = input && input == m_queuedInput;
    if (fromAutoplay)
    {
        // the queue moved on to the autoplay item: it is the episode playing now
        m_currentIsAutoplay = true;
        ++m_autoStreak;
        clearQueued();
    }
    else
    {
        m_currentIsAutoplay = false;
        // a file the user opened on its own (added alone and played at once): a fresh queue
        if (input && input == m_lastSingleAdd.get())
            m_userQueue = false;
        m_autoStreak = 0;
        m_stillPending = false;
    }
    m_lastSingleAdd = SharedInputItem();
    m_cancelled = false;
    m_cardShownEpisode = false;
    m_cardCancelled = false;
    m_nextFromCard = false;
    m_creditsPointMs = -1;
    m_creditsSourceKind = rdcredits::Source::None;
    m_creditsLengthMs = -1;
    m_found = RdCreditsScans::Found();
    emit creditsChanged();
    m_dialogueEndMs = -1;
    m_subtitleScanStarted = false;
    if (m_subtitleScan)
        m_subtitleScan->cancel();
    m_subtitleScan.reset();

    // "Still watching?" stays on the next episode, which starts paused under it
    m_stillOnPaused = m_stillPending && fromAutoplay;
    m_stillSeenPaused = m_stillOnPaused && m_player->getPlayingState() == PlayerController::PLAYING_STATE_PAUSED;
    if (m_stillOnPaused)
        setCard(true, CardStillWatching);
    else
        setCard(false, CardNext);
    m_stillPending = false;
    // after the card is hidden: the card keeps "Playing in" while it fades out
    setCounting(false);

    // the new file's tracks: the saved ones are applied once its lists settle, and only later
    // changes are the user's
    m_tracksSettled = false;
    m_recordAudio = false;
    m_recordSubtitles = false;
    m_trackSettleTimer->stop();
    m_trackRecordTimer->stop();
    m_trackApplyTimer->start();

    m_url = hasInput ? m_player->getUrl() : QUrl();
    m_path = localPath(m_url);
    startDetection();
}

void RdUpNext::startDetection()
{
    ++m_generation;
    // a scan of the subtitles runs again for the new detection (its result names the generation)
    m_subtitleScanStarted = false;
    m_dialogueEndMs = -1;
    if (m_subtitleScan)
        m_subtitleScan->cancel();
    m_subtitleScan.reset();
    m_showKnown = false;
    m_show = rdepisode::Show();
    m_nextIndex = -1;
    // the next episode's saved position is read again (it may have been watched since)
    m_progressMrl.clear();
    m_nextWatched = false;
    ++m_progressGeneration;
    // the old next episode's picture goes, and a request still running for it is dropped
    requestThumbnail();
    emit stateChanged();
    emit nextChanged();

    // autoplay off: the show is still detected for its tracks (Cone only)
    if ((m_mode == ModeOff && !kTrackMemory) || m_path.isEmpty())
    {
        // nothing runs while Up Next is off: a scan in progress stops, the queue goes
        if (m_mode == ModeOff)
            m_scans->stop();
        evaluate();
        return;
    }

    rdepisode::Options options;
    const QStringList musicMrls = m_intf->mainSettings
            ? m_intf->mainSettings->value(QStringLiteral("RdLibrary/musicFolders")).toStringList()
            : QStringList();
    for (const QString& mrl : musicMrls)
    {
        const QString path = localPath(QUrl(mrl));
        if (!path.isEmpty())
            options.musicRoots.append(path);
    }

    RdBackgroundQueue* queue = RdBackgroundQueue::instance();
    if (!queue)
        return;
    const int generation = m_generation;
    const QString path = m_path;
    QPointer<RdUpNext> self(this);
    // a job of the background queue, urgent and light (one folder listing): the track choice
    // and the card wait for it. With it, the show's or movie's fingerprint (the sizes of its
    // files) and volume for the storage cleanup
    auto show = std::make_shared<rdepisode::Show>();
    auto seen = std::make_shared<RdStorage::Seen>();
    queue->post(QStringLiteral("show detection"), RdBackgroundQueue::Weight::Light, RdBackgroundQueue::Urgent,
        [path, options, show, seen](const std::shared_ptr<RdBackgroundQueue::Control>&) {
            *show = rdepisode::detect(path, options);
            if (show->isShow)
            {
                QStringList episodes;
                for (const rdepisode::Episode& episode : show->episodes)
                    episodes.append(episode.path);
                *seen = RdStorage::describeShow(show->root, episodes);
            }
            else
                *seen = RdStorage::describeMovie(path);
        },
        [self, generation, show, seen]() {
            if (!self || generation != self->m_generation)
                return;
            // first: a show found at another place brings its answer and track choice along
            if (self->m_storage)
                self->m_storage->seen(*seen);
            self->onDetected(generation, *show);
        });
}

void RdUpNext::onDetected(int generation, const rdepisode::Show& show)
{
    if (generation != m_generation)
        return;
    m_show = show;
    m_showKnown = true;
    if (!m_show.isShow)
        msg_Dbg(m_intf, "up next: not a show (%s)", qtu(m_show.reason));
    requestCreditsScans();
    m_found = m_path.isEmpty() ? RdCreditsScans::Found() : m_scans->found(m_path);
    // the saved tracks wait for the show
    if (!m_tracksSettled)
        m_trackApplyTimer->start();
    evaluate();
    emit creditsChanged();
}

void RdUpNext::requestCreditsScans()
{
    // local video files of a show folder with enough videos only: never a movie, a small folder,
    // an audio file or a stream (m_path is empty for anything but a local file)
    if (!m_show.isShow || m_path.isEmpty() || !rdcredits::isScannableVideo(m_path))
        return;
    // a show the user said No to gets no card, so nothing is read for it
    if (!showEnabled())
        return;
    int videos = 0;
    for (const rdepisode::Episode& episode : m_show.episodes)
        videos += rdcredits::isScannableVideo(episode.fileName) ? 1 : 0;
    if (videos < rdcredits::kMinShowVideos)
    {
        msg_Dbg(m_intf, "up next: no credits scans (%d video files in the show)", videos);
        return;
    }

    // the episode playing (with the subtitle files VLC loaded for it), then the next one
    QStringList slaves;
    {
        vlc_player_t* player = m_player->getPlayer();
        vlc_player_locker lock{ player };
        input_item_t* item = vlc_player_GetCurrentMedia(player);
        if (item)
        {
            vlc_mutex_locker itemLock{ &item->lock };
            for (int i = 0; i < item->i_slaves; ++i)
            {
                if (item->pp_slaves[i]->i_type != SLAVE_TYPE_SPU)
                    continue;
                const QString path = localPath(QUrl::fromEncoded(QByteArray(item->pp_slaves[i]->psz_uri)));
                if (!path.isEmpty())
                    slaves.append(path);
            }
        }
    }
    const QString key = showKey();
    m_scans->request(key, m_show.name, m_path, slaves, true);
    const int next = m_show.next();
    if (next >= 0 && rdcredits::isScannableVideo(m_show.episodes.at(next).fileName))
        m_scans->request(key, m_show.name, m_show.episodes.at(next).path, {}, false);
}

// ---------------------------------------------------------------------------- show tracks

bool RdUpNext::isShowEpisode() const
{
    return kTrackMemory && m_showKnown && m_show.isShow && !showKey().isEmpty();
}

void RdUpNext::onTracksListed()
{
    // tracks that come and go while the file starts; once settled, a list change (an external
    // subtitle added by hand) is not a reason to apply again
    if (!m_tracksSettled)
        m_trackApplyTimer->start();
}

void RdUpNext::applyTrackChoice()
{
    // the show is not known yet: onDetected() starts the timer again
    if (!m_showKnown && !m_path.isEmpty())
        return;
    // again for tracks that arrive while the file starts (an external subtitle file a moment
    // after the embedded tracks, which VLC selects by itself): only what differs is changed
    const auto it = isShowEpisode() ? m_trackChoices.constFind(showKey()) : m_trackChoices.cend();
    if (it != m_trackChoices.cend())
    {
        m_applyingTracks = true;
        QStringList done;
        TrackListModel* audio = m_player->getAudioTracks();
        if (!it->audio.isEmpty())
        {
            const QVector<TrackRow> rows = trackRows(audio);
            const int row = rdtracks::matchTrack(tracksOf(rows), it->audio);
            if (row >= 0 && !rows.at(row).selected)
                audio->setData(audio->index(row), true, Qt::CheckStateRole);
            done.append(row >= 0 ? QStringLiteral("audio %1 (track %2)").arg(it->audio).arg(row + 1)
                                 : QStringLiteral("audio %1 not in this episode").arg(it->audio));
        }
        TrackListModel* subtitles = m_player->getSubtitleTracks();
        const QVector<TrackRow> rows = trackRows(subtitles);
        if (it->subtitlesOff)
        {
            for (int i = 0; i < rows.size(); ++i)
            {
                if (rows.at(i).selected)
                    subtitles->setData(subtitles->index(i), false, Qt::CheckStateRole);
            }
            done.append(QStringLiteral("subtitles off"));
        }
        else if (!it->subtitles.isEmpty())
        {
            const int row = rdtracks::matchTrack(tracksOf(rows), it->subtitles);
            if (row >= 0 && !rows.at(row).selected)
                subtitles->setData(subtitles->index(row), true, Qt::CheckStateRole);
            done.append(row >= 0 ? QStringLiteral("subtitles %1 (track %2)").arg(it->subtitles).arg(row + 1)
                                 : QStringLiteral("subtitles %1 not in this episode").arg(it->subtitles));
        }
        m_applyingTracks = false;
        msg_Dbg(m_intf, "up next: tracks for the show applied: %s", qtu(done.join(QStringLiteral(", "))));
    }
    // the selection the apply caused (and VLC's own) settles before changes count
    m_trackSettleTimer->start();
}

void RdUpNext::onTrackSelectionChanged(bool audio)
{
    if (!m_tracksSettled || m_applyingTracks || !isShowEpisode())
        return;
    if (audio)
        m_recordAudio = true;
    else
        m_recordSubtitles = true;
    m_recordGeneration = m_generation;
    m_trackRecordTimer->start();
}

void RdUpNext::recordTrackChoice()
{
    if (!isShowEpisode())
        return;
    const QString key = showKey();
    TrackChoice choice = m_trackChoices.value(key);
    QStringList saved;
    const QVector<TrackRow> audioRows = trackRows(m_player->getAudioTracks());
    const QVector<TrackRow> subtitleRows = trackRows(m_player->getSubtitleTracks());
    // a pick is the user's: on the file it was seen on, while it plays or is paused. A stop, the
    // end of the episode, a quit or a file switch empties the track lists, which is no pick: it
    // saved "subtitles off" for the show (1.5.0 test pass, TEST_PASS_1.5.0_LINUX_MAC.md bug 2)
    const auto state = m_player->getPlayingState();
    if (m_recordGeneration != m_generation
        || (state != PlayerController::PLAYING_STATE_PLAYING && state != PlayerController::PLAYING_STATE_PAUSED))
    {
        m_recordAudio = false;
        m_recordSubtitles = false;
        return;
    }
    // only a selection that changed, in a list that did not, is a pick
    const QString audioList = listOf(audioRows);
    const QString subtitleList = listOf(subtitleRows);
    if (m_recordAudio && (audioRows.isEmpty() || audioList != m_audioList || selectionOf(audioRows) == m_audioSelection))
        m_recordAudio = false;
    if (m_recordSubtitles && (subtitleRows.isEmpty() || subtitleList != m_subtitleList
                              || selectionOf(subtitleRows) == m_subtitleSelection))
        m_recordSubtitles = false;
    m_audioSelection = selectionOf(audioRows);
    m_subtitleSelection = selectionOf(subtitleRows);
    m_audioList = audioList;
    m_subtitleList = subtitleList;
    if (m_recordAudio)
    {
        const QVector<TrackRow>& rows = audioRows;
        for (const TrackRow& row : rows)
        {
            if (!row.selected)
                continue;
            // a track without a language can not be found again: the old choice goes
            choice.audio = rdtracks::trackLanguage(row.track.tag, row.track.title);
            saved.append(QStringLiteral("audio %1").arg(choice.audio.isEmpty() ? QStringLiteral("(no language)") : choice.audio));
            break;
        }
    }
    if (m_recordSubtitles)
    {
        const QVector<TrackRow>& rows = subtitleRows;
        choice.subtitlesOff = true;
        choice.subtitles.clear();
        for (const TrackRow& row : rows)
        {
            if (!row.selected)
                continue;
            choice.subtitlesOff = false;
            choice.subtitles = rdtracks::trackLanguage(row.track.tag, row.track.title);
            break;
        }
        saved.append(choice.subtitlesOff ? QStringLiteral("subtitles off")
                     : QStringLiteral("subtitles %1").arg(choice.subtitles.isEmpty() ? QStringLiteral("(no language)") : choice.subtitles));
    }
    m_recordAudio = false;
    m_recordSubtitles = false;
    if (saved.isEmpty())
        return;
    choice.name = m_show.name;
    if (choice.audio.isEmpty() && choice.subtitles.isEmpty() && !choice.subtitlesOff)
        m_trackChoices.remove(key);
    else
        m_trackChoices.insert(key, choice);
    msg_Dbg(m_intf, "up next: tracks for the show saved: %s", qtu(saved.join(QStringLiteral(", "))));
    saveStore();
    emit storeChanged();
}

// --------------------------------------------------------------------------------- guards

// the rules of UP_NEXT_PLAN.md section 8 that keep autoplay away; empty when none applies
QString RdUpNext::guardReason() const
{
    if (m_playlist->isRandom())
        return qtr("Shuffle is on");
    if (m_playlist->getRepeatMode() == PlaylistController::PLAYBACK_REPEAT_CURRENT)
        return qtr("Repeat one is on");
    switch (m_playlist->getMediaStopAction())
    {
    case PlaylistController::MEDIA_STOPPED_STOP:
        if (var_InheritBool(m_intf, "play-and-stop"))
            return qtr("Stop after each item is on");
        return qtr("Playback stops after this file");
    case PlaylistController::MEDIA_STOPPED_EXIT:
        return qtr("Quit at the end of the queue is on");
    default:
        break;
    }
    if (var_InheritBool(m_intf, "play-and-pause"))
        return qtr("Pause on the last frame is on");
    if (var_InheritBool(m_intf, "start-paused") || var_InheritInteger(m_intf, "input-repeat") > 0
            || var_InheritFloat(m_intf, "start-time") > 0 || var_InheritFloat(m_intf, "stop-time") > 0
            || var_InheritFloat(m_intf, "run-time") > 0)
        return qtr("A command line option is set");
    if (m_player->getABloopState() != PlayerController::ABLOOP_STATE_NONE)
        return qtr("An A-B loop is set");
    if (!queueIsCones())
        return qtr("You built the queue");
    return {};
}

// only a queue Cone made is ever filled: nothing the user added after the episode playing
bool RdUpNext::queueIsCones() const
{
    if (m_userQueue)
        return false;
    vlc_playlist_t* playlist = m_playlist->getPlaylist().m_playlist;
    vlc_playlist_locker lock{ playlist };
    const ssize_t current = vlc_playlist_GetCurrentIndex(playlist);
    if (current < 0)
        return false;
    const size_t count = vlc_playlist_Count(playlist);
    for (size_t i = size_t(current) + 1; i < count; ++i)
    {
        // Cone's items only (the waiting one, or one queued before and gone back to with Previous)
        if (!isOwn(vlc_playlist_item_GetMedia(vlc_playlist_Get(playlist, i))))
            return false;
    }
    return true;
}

// ------------------------------------------------------------------------------- decision

bool RdUpNext::lengthKnown() const
{
    const VLCDuration length = m_player->getLength();
    if (!length.valid() || length.toMilliseconds() <= 0)
        return false;
    // a length other than the previous file's is the new one's; the same is, once the new file's
    // time came (it comes with its length): a time before the previous file's (its clock may
    // still tick a moment after the switch)
    if (length.toMilliseconds() != m_staleLengthMs)
        return true;
    const VLCTime time = m_player->getTime();
    return m_timeFresh && time.valid() && (m_staleTimeMs < 0 || time.toMilliseconds() < m_staleTimeMs);
}

bool RdUpNext::longEnough() const
{
    // a short clip or a weak pattern on a short file is not an episode (plan 3.3)
    if (m_show.minDurationSec <= 0 || !lengthKnown())
        return true;
    return m_player->getLength().toSeconds() >= m_show.minDurationSec;
}

// "When playback finishes" > "Pause on the last frame" (qt-end-pause, on in Cone): the last item
// of the queue pauses on its last frame instead of stopping, so the player stays open and the
// seek bar can go back in it; stopping left the player for the home page. A queue with more to
// play moves on as before (VLC's own play-and-pause, still read here for the command line,
// pauses after every item). Not with Repeat, "Stop after each item" or "Quit at the end"
void RdUpNext::updateEndPause()
{
    vlc_playlist_t* playlist = m_playlist->getPlaylist().m_playlist;
    if (!playlist)
        return;

    const bool everyItem = var_InheritBool(m_intf, "play-and-pause");
    // (--input-repeat repeats the file at its end: the core would pause instead)
    const bool lastItem = var_InheritBool(m_intf, "qt-end-pause")
            && m_playlist->getMediaStopAction() == PlaylistController::MEDIA_STOPPED_CONTINUE
            && var_InheritInteger(m_intf, "input-repeat") <= 0;

    vlc_playlist_Lock(playlist);
    const bool last = lastItem && vlc_playlist_Count(playlist) > 0
            && vlc_playlist_GetPlaybackRepeat(playlist) == VLC_PLAYLIST_PLAYBACK_REPEAT_NONE
            && !vlc_playlist_HasNext(playlist);
    m_endPauseOn = everyItem || last;
    vlc_player_SetPlayAndPause(vlc_playlist_GetPlayer(playlist), m_endPauseOn);
    vlc_playlist_Unlock(playlist);
}

bool RdUpNext::nearEnd() const
{
    const VLCDuration length = m_player->getLength();
    const VLCTime time = m_player->getTime();
    if (!length.valid() || !time.valid() || length.toMilliseconds() <= 0)
        return false;
    return length.toMilliseconds() - time.toMilliseconds() <= kEndPauseMarginMs;
}

// paused on the last frame, the file has nothing more to play: Play (the button, Space, a media
// key) resumed a player that stays at its end and shows "playing" without moving. Play there
// starts the next item when one was added since, otherwise the file again from its start
void RdUpNext::onEndPauseState()
{
    switch (m_player->getPlayingState())
    {
    case PlayerController::PLAYING_STATE_PAUSED:
        m_pausedAtEnd = m_endPauseOn && nearEnd();
        break;
    case PlayerController::PLAYING_STATE_PLAYING:
        if (m_pausedAtEnd && nearEnd())
        {
            QTimer::singleShot(0, this, [this]() {
                if (m_playlist->hasNext())
                    m_playlist->next();
                else
                    m_player->setPosition(0.0);
            });
        }
        m_pausedAtEnd = false;
        break;
    default:
        m_pausedAtEnd = false;
        break;
    }
}

void RdUpNext::evaluate()
{
    const QString oldReason = m_blockedReason;
    const int oldNext = m_nextIndex;

    const bool active = showActive() && longEnough();

    const bool enabled = active && showEnabled();
    m_blockedReason = enabled ? guardReason() : QString();

    const int next = (active && enabled) ? m_show.next() : -1;
    if (next != oldNext && next < 0 && showActive() && !longEnough())
        msg_Dbg(m_intf, "up next: not an episode: shorter than %d s", m_show.minDurationSec);
    m_nextIndex = next;
    requestNextProgress();

    // a weak name pattern gets no autoplay item: the card offers the next episode, nothing plays
    // by itself (UP_NEXT_PLAN.md 2.3)
    const bool wantItem = next >= 0 && m_blockedReason.isEmpty() && !m_cancelled && autoplays();
    if (wantItem)
    {
        const QUrl url = nextUrl();
        if (!queuedPresent() || m_queuedUrl != url)
        {
            removeQueued();
            queueNext(false);
        }
    }
    else
    {
        removeQueued();
    }

    if (oldReason != m_blockedReason || oldNext != m_nextIndex)
        emit nextChanged();
    emit stateChanged();
    if (oldNext != m_nextIndex || (m_thumbWaitsLength && lengthKnown()))
        requestThumbnail();
    updateCard();
}

// ---------------------------------------------------------------------------------- card

bool RdUpNext::timeFresh()
{
    if (!m_timeFresh)
    {
        const VLCTime time = m_player->getTime();
        if (time.valid() && time.toMilliseconds() != m_staleTimeMs)
            m_timeFresh = true;
    }
    return m_timeFresh;
}

void RdUpNext::updateCard()
{
    const bool started = m_player->isStarted();
    const bool fresh = timeFresh();

    // where the episode playing is: learned from when the user goes on to the next one
    {
        const VLCDuration length = m_player->getLength();
        const VLCTime time = m_player->getTime();
        if (started && fresh && length.valid() && time.valid() && !showKey().isEmpty() && m_player->getUrl() == m_url)
        {
            m_lastTimeMs = time.toMilliseconds();
            m_lastLengthMs = length.toMilliseconds();
            m_lastShowKey = showKey();
            m_lastShowRoot = m_show.root;
            m_lastShowName = m_show.name;
            m_lastNextPath = localPath(nextUrl());
            // the sidebar row shows the point in use, also while the card is not armed
            if (showActive())
                creditsPoint(length.toMilliseconds());
        }
    }

    if (m_cardMode == CardStillWatching && m_cardVisible)
    {
        // over the paused episode it waits for an answer (or for playback, above)
        if (m_stillOnPaused)
            return;
        // in the episode before it: a seek back out of the end means the user is there (the
        // same point the card opens at, in real seconds at any speed)
        const VLCDuration length = m_player->getLength();
        const VLCTime time = m_player->getTime();
        if (!length.valid() || !time.valid())
            return;
        const double rate = std::max(0.01f, m_player->getRate());
        const qint64 timeMs = time.toMilliseconds();
        if (std::ceil(double(length.toMilliseconds() - timeMs) / 1000.0 / rate) > m_countdown + 1)
            leaveStillWatching();
        return;
    }

    // a weak pattern has no autoplay item: its card waits for a click (no countdown)
    const bool armed = m_nextIndex >= 0 && m_blockedReason.isEmpty() && !m_cancelled
                       && (autoplays() ? queuedPresent() : true);
    if (!armed || !started || !fresh)
    {
        if (!m_stillPending)
            setCard(false, CardNext);
        return;
    }

    const VLCDuration length = m_player->getLength();
    const VLCTime time = m_player->getTime();
    if (!length.valid() || !time.valid())
        return;
    const qint64 lengthMs = length.toMilliseconds();
    const qint64 timeMs = time.toMilliseconds();
    const double rate = std::max(0.01f, m_player->getRate());

    // the subtitle lines of the credits window, read once in the background, shortly before it
    if (timeMs >= rdcredits::windowStart(lengthMs) - rdcredits::kScanLeadMs)
        startSubtitleScan(lengthMs);

    // the end of the episode: the last `countdown` seconds, in real seconds at any speed
    const qint64 remainingMs = lengthMs - timeMs;
    const int seconds = int(std::ceil(double(remainingMs) / 1000.0 / rate));
    if (remainingMs > 0 && seconds <= m_countdown && autoplays())
    {
        if (m_autoStreak >= kStillWatchingAfter && m_stillWatching)
        {
            if (!m_queuedPaused)
            {
                removeQueued();
                queueNext(true);
            }
            m_stillPending = true;
            setCard(true, CardStillWatching);
            return;
        }
        setSecondsLeft(std::max(1, seconds));
        setCounting(true);
        setCard(true, CardNext);
        return;
    }

    // the credits (UP_NEXT_PLAN.md 5.4): the card waits with Next episode and Cancel, no countdown
    // (a post-credits scene is never skipped by itself); never before the credits window
    const qint64 point = creditsPoint(lengthMs);
    setCounting(false);
    if (point >= 0 && timeMs >= point && remainingMs > 0 && rdcredits::inWindow(timeMs, lengthMs))
        setCard(true, CardNext);
    else if (!m_stillPending)
        setCard(false, CardNext);
}

qint64 RdUpNext::creditsPoint(qint64 lengthMs)
{
    rdcredits::Inputs inputs;
    ChapterListModel* model = m_player->getChapters();
    for (int i = 0; model && i < model->rowCount(); ++i)
    {
        const QModelIndex index = model->index(i);
        const VLCTime start = model->data(index, ChapterListModel::TimeRole).value<VLCTime>();
        if (start.valid())
            inputs.chapters.append({ model->data(index, Qt::DisplayRole).toString(), start.toMilliseconds() });
    }
    const QString key = showKey();
    const auto learned = m_learned.constFind(key);
    inputs.learnedLeadMs = learned != m_learned.constEnd() ? learned->leadMs : -1;
    inputs.fixedLeadMs = m_scans->fixedLead(key);
    inputs.settingLeadMs = m_creditsLeadMs;
    // the background scans of this file, else the subtitle lines read for the card
    inputs.audioMs = m_found.audioMs;
    inputs.blackMs = m_found.blackMs;
    inputs.dialogueEndMs = m_found.scanned && m_found.dialogueEndMs >= 0 ? m_found.dialogueEndMs : m_dialogueEndMs;

    const rdcredits::Point point = rdcredits::decide(lengthMs, inputs);
    if (point.timeMs != m_creditsPointMs || point.source != m_creditsSourceKind || lengthMs != m_creditsLengthMs)
    {
        const bool logged = point.timeMs != m_creditsPointMs || point.source != m_creditsSourceKind;
        m_creditsPointMs = point.timeMs;
        m_creditsSourceKind = point.source;
        m_creditsLengthMs = lengthMs;
        if (logged)
            msg_Dbg(m_intf, "up next: credits point %lld ms of %lld (%s), window from %lld ms",
                    static_cast<long long>(point.timeMs), static_cast<long long>(lengthMs),
                    qtu(rdcredits::sourceName(point.source)),
                    static_cast<long long>(rdcredits::windowStart(lengthMs)));
        emit creditsChanged();
    }
    return point.timeMs;
}

void RdUpNext::startSubtitleScan(qint64 lengthMs)
{
    if (m_subtitleScanStarted || m_path.isEmpty() || lengthMs <= 0)
        return;
    // the full credits scan read the subtitles already
    if (m_found.scanned && m_found.dialogueEndMs >= 0)
        return;
    m_subtitleScanStarted = true;

    // the subtitle files VLC loaded for the episode
    QStringList slaves;
    {
        vlc_player_t* player = m_player->getPlayer();
        vlc_player_locker lock{ player };
        input_item_t* item = vlc_player_GetCurrentMedia(player);
        if (item)
        {
            vlc_mutex_locker itemLock{ &item->lock };
            for (int i = 0; i < item->i_slaves; ++i)
            {
                if (item->pp_slaves[i]->i_type != SLAVE_TYPE_SPU)
                    continue;
                const QString path = localPath(QUrl::fromEncoded(QByteArray(item->pp_slaves[i]->psz_uri)));
                if (!path.isEmpty())
                    slaves.append(path);
            }
        }
    }

    auto scan = std::make_shared<RdCreditsSubtitles>(VLC_OBJECT(m_intf), m_path, episodeMrl(m_path).toUtf8(),
                                                     slaves, lengthMs);
    m_subtitleScan = scan;
    const int generation = m_generation;
    QPointer<RdUpNext> self(this);
    vlc_object_t* log = VLC_OBJECT(m_intf);
    RdBackgroundQueue* queue = RdBackgroundQueue::instance();
    if (!queue)
        return;
    // a job of the background queue: the episode's subtitles, read once
    auto end = std::make_shared<qint64>(-1);
    // heavy: an embedded text track is read from the episode itself
    queue->post(QStringLiteral("credits subtitles"), RdBackgroundQueue::Weight::Heavy, RdBackgroundQueue::Normal,
        [scan, lengthMs, log, end](const std::shared_ptr<RdBackgroundQueue::Control>& control) {
            control->setCancelHook([scan]() { scan->cancel(); });
            const QVector<rdcredits::Line> lines = scan->run();
            control->setCancelHook({});
            if (scan->cancelled())
                return;
            *end = rdcredits::dialogueEnd(lines, lengthMs);
            msg_Dbg(log, "up next: subtitles for the credits: %s, %lld lines, end of dialogue %lld ms",
                    qtu(scan->origin()), static_cast<long long>(lines.size()), static_cast<long long>(*end));
        },
        [self, scan, generation, end]() {
            if (!self || scan->cancelled() || generation != self->m_generation)
                return;
            self->m_dialogueEndMs = *end;
            self->updateCard();
        });
}

void RdUpNext::learnCreditsPoint(const QString& newPath)
{
    const QString key = m_lastShowKey;
    const QString root = m_lastShowRoot;
    const QString nextPath = m_lastNextPath;
    rdcredits::Move move;
    move.timeMs = m_lastTimeMs;
    move.lengthMs = m_lastLengthMs;
    move.fromCard = m_nextFromCard;
    move.cardShown = m_cardShownEpisode;
    move.cancelled = m_cardCancelled;
    move.countdownSec = m_countdown;
    m_lastShowKey.clear();
    m_lastShowRoot.clear();
    m_lastNextPath.clear();
    m_lastTimeMs = -1;
    m_lastLengthMs = -1;
    if (key.isEmpty() || newPath.isEmpty() || root.isEmpty())
        return;
    // only a move on to the next episode of the show (Next, the card, the queue), not Previous,
    // another episode picked in the library or the file starting again
    if (nextPath.isEmpty() || normalizedPath(newPath) != normalizedPath(nextPath)
            || !normalizedPath(newPath).startsWith(normalizedPath(QDir::cleanPath(root) + QLatin1Char('/'))))
        return;
    // the drift fix (UP_NEXT_CREDITS_SCAN_NOTES.md section 1): a click on the card is never
    // learned, a move before the card showed only moves the point earlier, Cancel then a later
    // move moves it later; the countdown and the episode simply ending are never learned
    const auto saved = m_learned.constFind(key);
    move.savedLeadMs = saved != m_learned.constEnd() ? saved->leadMs : -1;
    const qint64 leadMs = rdcredits::learnedLead(move);
    if (leadMs < 0)
        return;
    msg_Dbg(m_intf, "up next: credits point learned for the show: %lld ms before the end (%s)",
            static_cast<long long>(leadMs),
            move.cancelled ? "after Cancel" : "before the card showed");
    setLearnedLead(key, leadMs);
}

void RdUpNext::setLearnedLead(const QString& key, qint64 leadMs)
{
    Learned& learned = m_learned[key];
    if (learned.leadMs == leadMs)
        return;
    learned.leadMs = leadMs;
    learned.name = m_lastShowName.isEmpty() ? m_show.name : m_lastShowName;
    saveStore();
}

// the languages may have changed since the item was queued: queue it again with the current ones
void RdUpNext::refreshQueued()
{
    if (!queuedPresent() || itemOptions(m_queuedPaused) == m_queuedOptions)
        return;
    const bool paused = m_queuedPaused;
    removeQueued();
    queueNext(paused);
}

void RdUpNext::setCard(bool visible, int mode)
{
    if (visible && !m_cardVisible)
        refreshQueued();
    if (visible == m_cardVisible && mode == m_cardMode)
        return;
    // "Still watching?" keeps naming the episode it holds back, also once that one is loaded
    if (visible && mode == CardStillWatching && !(m_cardVisible && m_cardMode == CardStillWatching))
        m_stillLine = nextLine();
    if (!visible || mode != CardStillWatching)
    {
        m_stillLine.clear();
        m_stillOnPaused = false;
        m_stillSeenPaused = false;
    }
    m_cardVisible = visible;
    m_cardMode = mode;
    if (visible && mode == CardNext)
        m_cardShownEpisode = true;
    emit cardChanged();
    emit nextChanged();
}

void RdUpNext::leaveStillWatching()
{
    m_autoStreak = 0;
    m_stillPending = false;
    m_stillOnPaused = false;
    m_stillSeenPaused = false;
    setCard(false, CardNext);
    if (m_queuedPaused)
    {
        removeQueued();
        queueNext(false);
    }
    evaluate();
}

void RdUpNext::setSecondsLeft(int seconds)
{
    if (seconds == m_secondsLeft)
        return;
    m_secondsLeft = seconds;
    emit countdownChanged();
}

void RdUpNext::setCounting(bool counting)
{
    if (counting == m_counting)
        return;
    m_counting = counting;
    emit countdownChanged();
}

// ------------------------------------------------------------------------------- actions

bool RdUpNext::hasPrevious() const
{
    // the same conditions as the next episode: a show Up Next acts on, nothing blocking it
    return showActive() && longEnough() && showEnabled() && m_blockedReason.isEmpty()
        && m_show.previous() >= 0;
}

void RdUpNext::playPrevious()
{
    // with something before the episode in the queue, Previous is the queue's (MainPlaylistController)
    if (!hasPrevious() || switchGuarded() || m_playlist->hasPrev())
        return;
    const rdepisode::Episode& previous = m_show.episodes.at(m_show.previous());
    const QString mrl = episodeMrl(previous.path);
    if (mrl.isEmpty())
        return;
    // the languages picked carry over like for the next episode; it starts from its beginning
    // (an episode watched to its end would resume at its last frame)
    QStringList options;
    for (const QString& option : itemOptions(false))
        if (!option.startsWith(QStringLiteral(":restore-playback-pos=")))
            options << option;
    if (var_InheritInteger(m_intf, "restore-playback-pos") != 0)
        options << QStringLiteral(":restore-playback-pos=0");
    Media media;
    try
    {
        media = Media(mrl, previous.fileName, options);
    }
    catch (const std::bad_alloc&)
    {
        return;
    }
    msg_Dbg(m_intf, "up next: Previous, opening the episode before");
    // a fresh open of that episode: the queue is Cone's again, and the episode left comes back
    // as its autoplay item
    setCard(false, CardNext);
    // the show detected for the episode left is dropped first: until the player switches, the
    // queue signals would queue that episode's next one, and the player would open it instead
    // of the episode before (the old input stops slowly, the new one only waits as its next media)
    ++m_generation;
    m_showKnown = false;
    m_show = rdepisode::Show();
    m_nextIndex = -1;
    m_playlist->clear();
    m_playlist->append(QVector<Media>{ media }, true);
}

void RdUpNext::playNow()
{
    // a weak name pattern has no autoplay item until the user asks for the next episode
    const bool queueWeak = !queuedPresent() && !autoplays() && m_nextIndex >= 0 && m_blockedReason.isEmpty();
    if (!queueWeak && !queuedPresent())
        return;
    // the card hides before the queue changes, so it never shows a changed episode while it fades
    setCard(false, CardNext);
    // a move from the card is never learned (UP_NEXT_CREDITS_SCAN_NOTES.md section 1)
    m_nextFromCard = true;
    if (queueWeak)
        queueNext(false);
    if (!queuedPresent())
        return;
    // the rest of the episode is skipped: it counts as watched
    markWatched(m_url);
    msg_Dbg(m_intf, "up next: Next episode, moving on to the autoplay item");
    m_playNowItem = m_queued;
    m_playNowClock.start();
    m_switching = true;
    m_playlist->next();
}

void RdUpNext::cancel()
{
    m_cancelled = true;
    // only when the card showed: a later move to the next episode then moves the point later
    if (m_cardVisible && m_cardMode == CardNext)
        m_cardCancelled = true;
    m_stillPending = false;
    setCard(false, CardNext);
    removeQueued();
    emit nextChanged();
}

void RdUpNext::keepWatching()
{
    const bool onPaused = m_stillOnPaused;
    leaveStillWatching();
    if (onPaused && m_player->getPlayingState() == PlayerController::PLAYING_STATE_PAUSED)
        m_playlist->togglePlayPause();
}

void RdUpNext::stopWatching()
{
    m_stillPending = false;
    setCard(false, CardNext);
    removeQueued();
    m_playlist->stop();
}

void RdUpNext::turnOffAutoplay()
{
    // the countdown goes and the setting becomes "Show Up Next, I'll click": the card stays, waits
    // for a click (Q10, UP_NEXT_PLAN.md 2.3)
    const int mode = rdupnext::afterTurnOff(m_mode);
    if (mode == m_mode)
        return;
    msg_Dbg(m_intf, "up next: autoplay turned off from the card, Up Next waits for a click");
    // written like a settings row, then taken at once (RdEffects writes it a moment later)
    m_effects->setOption(QStringLiteral("qt-autoplay-next"), mode);
    m_mode = mode;
    dropAutoplayState();
    emit settingsChanged();
    // as after a change in Settings (reloadSettings): the autoplay item leaves the queue and the
    // card comes back as the waiting one
    startDetection();
}

bool RdUpNext::autoplays() const
{
    if (m_show.current < 0 || m_show.current >= m_show.episodes.size())
        return false;
    const bool strong = m_show.episodes.at(m_show.current).strength == rdepisode::Strength::Strong;
    return rdupnext::autoplays(m_mode, strong);
}

void RdUpNext::setShowEnabled(bool enabled)
{
    if (!showActive())
        return;
    if (enabled)
        m_cancelled = false;
    setAnswer(enabled);
    if (enabled)
        requestCreditsScans();
    evaluate();
}

void RdUpNext::forgetAll()
{
    // before the file is read: its answers are dropped when they arrive
    if (!m_storeLoaded)
        m_forgotten = true;
    if (m_answers.isEmpty() && m_learned.isEmpty() && m_trackChoices.isEmpty() && !m_scans->hasData()
        && m_storeLoaded)
    {
        // nothing of the shows: the pictures and the downloaded subtitles still go
        if (m_storage)
            m_storage->forgetAll();
        return;
    }
    m_answers.clear();
    m_learned.clear();
    m_trackChoices.clear();
    // the credits scans' results and the fixed points go too (saveStore() follows)
    {
        const QSignalBlocker blocker(m_scans);
        m_scans->clear();
    }
    m_found = RdCreditsScans::Found();
    m_creditsPointMs = -1;
    m_creditsSourceKind = rdcredits::Source::None;
    emit creditsChanged();
    saveStore();
    emit storeChanged();
    evaluate();
    // the pictures and the downloaded subtitles go too
    if (m_storage)
        m_storage->forgetAll();
}

int RdUpNext::rememberedCredits() const
{
    QStringList shows = m_learned.keys();
    for (const QString& key : m_scans->fixedShows())
    {
        if (!shows.contains(key))
            shows.append(key);
    }
    return int(shows.size());
}

bool RdUpNext::creditsFixed() const
{
    return showActive() && m_scans->fixedLead(showKey()) > 0;
}

int RdUpNext::creditsLeadSeconds() const
{
    if (m_creditsPointMs < 0 || m_creditsLengthMs <= 0)
        return -1;
    return int((m_creditsLengthMs - m_creditsPointMs + 500) / 1000);
}

QString RdUpNext::creditsSource() const
{
    const int lead = creditsLeadSeconds();
    if (lead < 0)
        return {};
    const QString time = QStringLiteral("%1:%2").arg(lead / 60).arg(lead % 60, 2, 10, QLatin1Char('0'));
    switch (m_creditsSourceKind)
    {
    case rdcredits::Source::Fixed:
        return qtr("Fixed: %1 before the end").arg(time);
    case rdcredits::Source::Chapter:
        return qtr("from the credits chapter: %1 before the end").arg(time);
    case rdcredits::Source::Audio:
        return qtr("from audio match: %1 before the end").arg(time);
    case rdcredits::Source::Agreement:
        return qtr("from subtitles, black frames and your past choices: %1 before the end").arg(time);
    case rdcredits::Source::Learned:
        return qtr("from your past choices: %1 before the end").arg(time);
    case rdcredits::Source::Subtitles:
        return qtr("from the end of the dialogue: %1 before the end").arg(time);
    case rdcredits::Source::Setting:
        return qtr("from the setting: %1 before the end").arg(time);
    case rdcredits::Source::None:
        break;
    }
    return {};
}

void RdUpNext::setCreditsFixed(int secondsBeforeEnd)
{
    if (!showActive() || secondsBeforeEnd <= 0)
        return;
    msg_Dbg(m_intf, "up next: credits point fixed for the show: %d s before the end", secondsBeforeEnd);
    m_scans->setFixedLead(showKey(), m_show.name, qint64(secondsBeforeEnd) * 1000);
    emit storeChanged();
    emit creditsChanged();
    updateCard();
}

void RdUpNext::resetCredits()
{
    if (!showActive())
        return;
    m_scans->setFixedLead(showKey(), m_show.name, -1);
    emit storeChanged();
    emit creditsChanged();
    updateCard();
}

void RdUpNext::setSeekBarBusy(bool busy)
{
    // each seek bar (the player's, the mini player's) says when it starts and stops
    m_seekBarsBusy = std::max(0, m_seekBarsBusy + (busy ? 1 : -1));
    if (RdBackgroundQueue* queue = RdBackgroundQueue::instance())
    {
        if (m_seekBarsBusy > 0)
            queue->hold(QStringLiteral("seek bar"));
        else
            queue->release(QStringLiteral("seek bar"));
    }
}

void RdUpNext::setStorage(RdStorage* storage)
{
    m_storage = storage;
    connect(storage, &RdStorage::relocated, this, &RdUpNext::onRelocated);
    connect(storage, &RdStorage::forgetEntries, this, &RdUpNext::onForgetEntries);
    if (m_storeLoaded)
        importLegacyShows();
}

void RdUpNext::importLegacyShows()
{
    // the shows remembered before the fingerprints: known by their folder until they play; an
    // answer's date counts as its last play
    if (!m_storage)
        return;
    for (auto it = m_answers.cbegin(); it != m_answers.cend(); ++it)
    {
        const QDateTime updated = QDateTime::fromString(it->updated, Qt::ISODate);
        m_storage->importLegacy({ it.key() }, rdstorage::Kind::Show,
                                updated.isValid() ? updated.toMSecsSinceEpoch() : 0);
    }
    QStringList others = m_learned.keys() + m_trackChoices.keys() + m_scans->showKeys();
    others.removeDuplicates();
    m_storage->importLegacy(others, rdstorage::Kind::Show, 0);
}

void RdUpNext::onRelocated(const QString& oldRoot, const QString& newRoot, const QHash<QString, QString>& media)
{
    const QString from = normalizedPath(oldRoot);
    const QString to = normalizedPath(newRoot);
    if (from == to)
        return;
    bool changed = false;
    if (m_answers.contains(from))
    {
        m_answers.insert(to, m_answers.take(from));
        changed = true;
    }
    if (m_learned.contains(from))
    {
        m_learned.insert(to, m_learned.take(from));
        changed = true;
    }
    if (m_trackChoices.contains(from))
    {
        m_trackChoices.insert(to, m_trackChoices.take(from));
        changed = true;
    }
    m_scans->relocate(from, to, media);
    msg_Dbg(m_intf, "up next: %s found again at %s, its answer, credits and tracks follow",
            qtu(oldRoot), qtu(newRoot));
    if (changed)
    {
        saveStore();
        emit storeChanged();
    }
}

void RdUpNext::onForgetEntries(const QStringList& paths)
{
    bool changed = false;
    for (const QString& path : paths)
    {
        const QString key = normalizedPath(path);
        changed |= m_answers.remove(key) > 0;
        changed |= m_learned.remove(key) > 0;
        changed |= m_trackChoices.remove(key) > 0;
        m_scans->forgetShow(key);
    }
    if (changed)
    {
        saveStore();
        emit storeChanged();
    }
}

// ------------------------------------------------------------------------- autoplay item

QStringList RdUpNext::itemOptions(bool startPaused) const
{
    QStringList options;
    // the next episode resumes at its saved spot without the prompt; "Never" is kept. One watched to
    // its end starts from the beginning: resumed, it began at its last frame, ended at once and
    // autoplay ran on through the show (1.5.0 test pass, TEST_PASS_1.5.0_LINUX_MAC.md bug 1)
    if (var_InheritInteger(m_intf, "restore-playback-pos") != 0)
    {
        const bool watched = m_nextWatched && m_nextIndex >= 0
            && m_progressMrl == episodeMrl(m_show.episodes.at(m_nextIndex).path);
        options << (watched ? QStringLiteral(":restore-playback-pos=0")
                            : QStringLiteral(":restore-playback-pos=2"));
    }
    // the languages picked in the episode carry over (a show preset can still change them)
    vlc_player_t* player = m_player->getPlayer();
    const QString audio = selectedLanguage(player, AUDIO_ES, nullptr);
    if (!audio.isEmpty())
        options << QStringLiteral(":audio-language=") + audio;
    bool subSelected = false;
    const QString sub = selectedLanguage(player, SPU_ES, &subSelected);
    if (!sub.isEmpty())
        options << QStringLiteral(":sub-language=") + sub;
    // subtitles turned off in an episode that has some: the next one starts without them
    else if (!subSelected && m_player->getSubtitleTracks()->getCount() > 0)
        options << QStringLiteral(":sub-language=none");
    if (startPaused)
        options << QStringLiteral(":start-paused");
    return options;
}

void RdUpNext::queueNext(bool startPaused)
{
    if (m_nextIndex < 0 || switchGuarded())
        return;
    const rdepisode::Episode& next = m_show.episodes.at(m_nextIndex);
    const QString mrl = episodeMrl(next.path);
    if (mrl.isEmpty())
        return;
    const QByteArray mrl8 = mrl.toUtf8();

    vlc_playlist_t* playlist = m_playlist->getPlaylist().m_playlist;
    ssize_t current;
    SharedInputItem after;
    QByteArray afterUri;
    {
        vlc_playlist_locker lock{ playlist };
        current = vlc_playlist_GetCurrentIndex(playlist);
        if (current < 0)
            return;
        if (size_t(current) + 1 < vlc_playlist_Count(playlist))
        {
            after = SharedInputItem(vlc_playlist_item_GetMedia(vlc_playlist_Get(playlist, size_t(current) + 1)));
            char* uri = input_item_GetURI(after.get());
            afterUri = uri;
            free(uri);
        }
    }
    // Previous inside an autoplay run: the episode Cone queued before is still next, it is taken
    // again instead of a second row (not one queued paused for "Still watching?")
    const OwnItem* own = after ? ownItem(after.get()) : nullptr;
    if (!startPaused && own && !own->paused && afterUri == mrl8)
    {
        m_queued = after;
        m_queuedInput = after.get();
        m_queuedUrl = QUrl(mrl);
        m_queuedPaused = false;
        m_queuedOptions = own->options;
        emit queuedChanged();
        return;
    }

    m_queuedOptions = itemOptions(startPaused);
    Media media;
    try
    {
        media = Media(mrl, next.fileName, m_queuedOptions);
    }
    catch (const std::bad_alloc&)
    {
        return;
    }
    m_queued = SharedInputItem(media.raw());
    m_queuedInput = media.raw();
    m_queuedUrl = QUrl(mrl);
    m_queuedPaused = startPaused;
    m_ownItems.append(OwnItem{ m_queued, m_queuedOptions, startPaused });
    emit queuedChanged();

    try
    {
        m_playlist->insert(size_t(current) + 1, QVector<Media>{ media }, false);
    }
    catch (const std::bad_alloc&)
    {
        m_ownItems.removeLast();
        clearQueued();
    }
}

// forgets the inserted items that left the queue
void RdUpNext::pruneOwnItems()
{
    if (m_ownItems.isEmpty())
        return;
    QVector<input_item_t*> present;
    {
        vlc_playlist_t* playlist = m_playlist->getPlaylist().m_playlist;
        vlc_playlist_locker lock{ playlist };
        const size_t count = vlc_playlist_Count(playlist);
        for (size_t i = 0; i < count; ++i)
            present.append(vlc_playlist_item_GetMedia(vlc_playlist_Get(playlist, i)));
    }
    m_ownItems.erase(std::remove_if(m_ownItems.begin(), m_ownItems.end(), [&present](const OwnItem& own) {
        return !present.contains(own.item.get());
    }), m_ownItems.end());
}

bool RdUpNext::isOwn(input_item_t* input) const
{
    if (!input)
        return false;
    return ownItem(input) != nullptr;
}

const RdUpNext::OwnItem* RdUpNext::ownItem(input_item_t* input) const
{
    if (!input)
        return nullptr;
    for (const OwnItem& own : m_ownItems)
        if (own.item.get() == input)
            return &own;
    return nullptr;
}

void RdUpNext::clearQueued()
{
    const bool had = !m_queuedUrl.isEmpty();
    m_queued = SharedInputItem();
    m_queuedInput = nullptr;
    m_queuedUrl.clear();
    m_queuedPaused = false;
    if (had)
        emit queuedChanged();
}

bool RdUpNext::queuedPresent() const
{
    if (!m_queuedInput)
        return false;
    vlc_playlist_t* playlist = m_playlist->getPlaylist().m_playlist;
    vlc_playlist_locker lock{ playlist };
    const size_t count = vlc_playlist_Count(playlist);
    for (size_t i = 0; i < count; ++i)
        if (vlc_playlist_item_GetMedia(vlc_playlist_Get(playlist, i)) == m_queuedInput)
            return true;
    return false;
}

// a queue change while the player still has to switch to the episode Next episode chose makes
// VLC's playlist hand the player another next media (vlc_playlist_UpdateNextMedia), which can
// replace the chosen one: the player then stopped, and Cone went to the home page, whose start
// stops playback (seen on Windows, where the episode left behind takes longer to stop)
bool RdUpNext::switchGuarded() const
{
    if (!m_switching || !m_playNowClock.isValid() || m_playNowClock.elapsed() > kSwitchGuardMs)
        return false;
    msg_Dbg(m_intf, "up next: queue left as it is while the player switches to the next episode");
    return true;
}

void RdUpNext::removeQueued()
{
    if (!m_queuedInput || switchGuarded())
        return;
    vlc_playlist_t* playlist = m_playlist->getPlaylist().m_playlist;
    QVector<PlaylistItem> items;
    ssize_t index = -1;
    {
        vlc_playlist_locker lock{ playlist };
        const size_t count = vlc_playlist_Count(playlist);
        for (size_t i = 0; i < count; ++i)
        {
            vlc_playlist_item_t* item = vlc_playlist_Get(playlist, i);
            if (vlc_playlist_item_GetMedia(item) == m_queuedInput)
            {
                items.append(PlaylistItem(item));
                index = ssize_t(i);
            }
        }
    }
    clearQueued();
    if (items.isEmpty())
        return;
    ++m_ownRemovals;
    try
    {
        m_playlist->remove(items, index);
    }
    catch (const std::bad_alloc&)
    {
        --m_ownRemovals;
    }
}

// the Stop button, or the end of the queue: the waiting autoplay item goes like with Cancel
void RdUpNext::onStopped()
{
    if (m_player->getPlayingState() != PlayerController::PLAYING_STATE_STOPPED)
        return;
    m_stillPending = false;
    setCard(false, CardNext);
    if (!queuedPresent())
        return;
    const PlaylistItem current = m_playlist->getCurrentItem();
    if (current && current.inputItem() == m_queuedInput)
        return;
    m_cancelled = true;
    removeQueued();
    emit nextChanged();
}

// ------------------------------------------------------------------------- queue changes

void RdUpNext::onItemsAdded(size_t, const QVector<PlaylistItem>& items)
{
    QVector<input_item_t*> foreign;
    for (const PlaylistItem& item : items)
        if (!isOwn(item.inputItem()))
            foreign.append(item.inputItem());
    if (foreign.isEmpty())
        return;
    // several at once (a folder, several files, a playlist): the user's queue
    if (foreign.size() > 1)
        m_userQueue = true;
    else
        m_lastSingleAdd = SharedInputItem(foreign.first());
    evaluate();
}

void RdUpNext::onItemsRemoved(size_t, size_t)
{
    pruneOwnItems();
    if (m_ownRemovals > 0)
    {
        --m_ownRemovals;
        return;
    }
    // the autoplay row taken out by the user is a Cancel; any other remove makes it theirs
    if (m_queuedInput && !queuedPresent())
    {
        clearQueued();
        m_cancelled = true;
        setCard(false, CardNext);
    }
    else if (!m_playlist->isEmpty())
    {
        m_userQueue = true;
    }
    evaluate();
}

void RdUpNext::onItemsMovedOrReset()
{
    if (m_playlist->isEmpty())
    {
        // the queue was cleared: a new start
        m_userQueue = false;
        m_ownItems.clear();
        clearQueued();
        return;
    }
    pruneOwnItems();
    // a move, a sort, a shuffle, or the queue Cone found when it started with several items
    if (m_playlist->count() > 1)
        m_userQueue = true;
    evaluate();
}

// ------------------------------------------------------------------------------ library

void RdUpNext::markWatched(const QUrl& url)
{
    MediaLib* mediaLib = m_ctx ? m_ctx->getMediaLibrary() : nullptr;
    if (!mediaLib || url.isEmpty())
        return;
    const QByteArray mrl = url.toString(QUrl::FullyEncoded).toUtf8();
    mediaLib->runOnMLThread(this, [mrl](vlc_medialibrary_t* ml) {
        ml_unique_ptr<vlc_ml_media_t> media(vlc_ml_get_media_by_mrl(ml, mrl.constData()));
        if (media)
            vlc_ml_media_set_played(ml, media->i_id, true);
    });
}

void RdUpNext::requestNextProgress()
{
    const QString mrl = m_nextIndex >= 0 ? episodeMrl(m_show.episodes.at(m_nextIndex).path) : QString();
    if (mrl == m_progressMrl)
        return;
    m_progressMrl = mrl;
    m_nextWatched = false;
    const quint64 generation = ++m_progressGeneration;
    MediaLib* mediaLib = m_ctx ? m_ctx->getMediaLibrary() : nullptr;
    if (!mediaLib || mrl.isEmpty())
        return;
    struct Ctx
    {
        bool found = false;
        double progress = 0.;
        qint64 durationMs = 0;
    };
    const QByteArray mrl8 = mrl.toUtf8();
    const qint64 leadMs = m_creditsLeadMs;
    mediaLib->runOnMLThread<Ctx>(this,
        [mrl8](vlc_medialibrary_t* ml, Ctx& ctx) {
            ml_unique_ptr<vlc_ml_media_t> media(vlc_ml_get_media_by_mrl(ml, mrl8.constData()));
            if (!media)
                return;
            ctx.found = true;
            ctx.progress = media->f_progress;
            ctx.durationMs = media->i_duration;
        },
        [this, generation, leadMs](quint64, Ctx& ctx) {
            if (generation != m_progressGeneration || !ctx.found || ctx.progress <= 0.)
                return;
            // 95 % in, or no more left than where the Up Next card appears (the credits)
            const bool watched = ctx.progress >= kWatchedProgress
                || (ctx.durationMs > 0 && (1. - ctx.progress) * double(ctx.durationMs) <= double(leadMs));
            if (!watched)
                return;
            m_nextWatched = true;
            msg_Dbg(m_intf, "up next: the next episode was watched to its end (%.1f %%): it starts from the "
                    "beginning", ctx.progress * 100.);
            refreshQueued();
        });
}

// the next episode's picture: one thumbnailer request at 15 %, saved as a PNG in the cache
void RdUpNext::requestThumbnail()
{
    ++m_thumbGeneration;
    if (m_thumbReq)
    {
        vlc_preparser_Cancel(m_preparser, m_thumbReq);
        vlc_preparser_req_Release(m_thumbReq);
        m_thumbReq = nullptr;
    }
    // a request dropped: its slot of the background queue is free
    finishThumbnailJob();
    m_thumbWaitsLength = false;
    if (!m_thumbnail.isEmpty())
    {
        m_thumbnail.clear();
        emit thumbnailChanged();
    }
    if (m_nextIndex < 0)
        return;

    const QFileInfo file(m_show.episodes.at(m_nextIndex).path);
    const QString dir = thumbnailDir();
    if (dir.isEmpty() || !QDir().mkpath(dir))
        return;
    // named after the episode's path and last change (RdStorage moves it with its show)
    const QString target = RdStorage::pictureFile(file.absoluteFilePath());
    if (QFile::exists(target))
    {
        m_thumbnail = QUrl::fromLocalFile(target);
        emit thumbnailChanged();
        if (m_storage)
            m_storage->pictureWritten(target, file.absoluteFilePath());
        return;
    }

    // the playing file's length decides whether a card can show at all (longEnough): until it is
    // known, nothing is made (evaluate() asks again once it is)
    if (m_show.minDurationSec > 0 && !lengthKnown())
    {
        m_thumbWaitsLength = true;
        return;
    }

    // a job of the background queue: one at a time with the others; it holds its slot until the
    // picture is made. Light (one frame decoded at low resolution): the card can show in Cone's
    // first minute (a short episode, a file opened near its end), and a heavy job would wait for
    // that minute to pass, leaving the card without its picture (PC retest of #127)
    RdBackgroundQueue* queue = RdBackgroundQueue::instance();
    if (!queue)
        return;
    const int generation = m_thumbGeneration;
    const QString episode = file.absoluteFilePath();
    QPointer<RdUpNext> self(this);
    queue->postAsync(QStringLiteral("up next picture"), RdBackgroundQueue::Weight::Light, RdBackgroundQueue::Normal,
        [self, target, episode, generation](const RdBackgroundQueue::Finish& finish) {
            if (!self || generation != self->m_thumbGeneration)
            {
                // another episode plays now, or Up Next no longer offers this one (the file is
                // shorter than an episode, the show was turned off)
                if (self)
                    msg_Dbg(self->m_intf, "up next: no picture for \"%s\": no longer the next episode",
                            qtu(QFileInfo(episode).fileName()));
                finish();
                return;
            }
            self->m_thumbFinish = finish;
            self->m_thumbEpisode = episode;
            self->submitThumbnail(target, episode, generation);
        }, 30000);
}

void RdUpNext::finishThumbnailJob()
{
    if (m_thumbFinish)
    {
        const std::function<void()> finish = std::move(m_thumbFinish);
        m_thumbFinish = nullptr;
        finish();
    }
}

void RdUpNext::submitThumbnail(const QString& target, const QString& episodePath, int generation)
{
    const QFileInfo file(episodePath);
    if (!m_preparser)
    {
        struct vlc_preparser_cfg cfg{};
        cfg.types = VLC_PREPARSER_TYPE_THUMBNAIL;
        cfg.max_parser_threads = 0;
        cfg.max_thumbnailer_threads = 1;
        cfg.timeout = VLC_TICK_FROM_SEC(10);
        cfg.external_process = false;
        m_preparser = vlc_preparser_New(VLC_OBJECT(vlc_object_instance(m_intf)), &cfg);
        if (!m_preparser)
        {
            msg_Warn(m_intf, "up next: no picture: the thumbnailer did not start");
            finishThumbnailJob();
            return;
        }
    }

    const QByteArray mrl = episodeMrl(file.absoluteFilePath()).toUtf8();
    input_item_t* item = input_item_New(mrl.constData(), nullptr);
    if (!item)
    {
        finishThumbnailJob();
        return;
    }

    struct vlc_thumbnailer_arg arg{};
    arg.seek.type = vlc_thumbnailer_arg::seek::VLC_THUMBNAILER_SEEK_POS;
    arg.seek.pos = kThumbnailPosition;
    arg.seek.speed = vlc_thumbnailer_arg::seek::VLC_THUMBNAILER_SEEK_FAST;
    arg.hw_dec = false;

    struct Job
    {
        QPointer<RdUpNext> self;
        vlc_object_t* obj;
        QString target;
        int generation;
    };
    static const struct vlc_thumbnailer_cbs cbs = {
        [](vlc_preparser_req*, int status, picture_t* picture, void* data) {
            std::unique_ptr<Job> job(static_cast<Job*>(data));
            QString saved;
            if (status == VLC_SUCCESS && picture)
            {
                block_t* block = nullptr;
                video_format_t fmt;
                video_format_Init(&fmt, 0);
                const int width = kThumbnailWidth;
                const int height = picture->format.i_visible_width > 0
                        ? int(double(width) * picture->format.i_visible_height / picture->format.i_visible_width) : width * 9 / 16;
                if (picture_Export(job->obj, &block, &fmt, picture, VLC_CODEC_PNG, width, height, false) == VLC_SUCCESS && block)
                {
                    QFile out(job->target);
                    if (out.open(QIODevice::WriteOnly) && out.write(reinterpret_cast<const char*>(block->p_buffer), qint64(block->i_buffer)) == qint64(block->i_buffer))
                        saved = job->target;
                    block_Release(block);
                }
                video_format_Clean(&fmt);
            }
            QPointer<RdUpNext> self = job->self;
            const int generation = job->generation;
            QMetaObject::invokeMethod(self.data(), [self, generation, saved]() {
                if (self)
                    self->onThumbnailDone(generation, saved);
            }, Qt::QueuedConnection);
        }
    };

    Job* job = new Job{ this, VLC_OBJECT(vlc_object_instance(m_intf)), target, generation };
    vlc_preparser_req* req = vlc_preparser_req_NewThumbnail(m_preparser, item, &arg, &cbs, job);
    input_item_Release(item);
    if (!req)
    {
        delete job;
        finishThumbnailJob();
        return;
    }
    if (vlc_preparser_Submit(m_preparser, req) != VLC_SUCCESS)
    {
        msg_Warn(m_intf, "up next: no picture for \"%s\": the request was refused", qtu(file.fileName()));
        vlc_preparser_req_Release(req);
        delete job;
        finishThumbnailJob();
        return;
    }
    m_thumbReq = req;
}

void RdUpNext::onThumbnailDone(int generation, const QString& path)
{
    if (generation != m_thumbGeneration)
        return;
    if (m_thumbReq)
    {
        vlc_preparser_req_Release(m_thumbReq);
        m_thumbReq = nullptr;
    }
    finishThumbnailJob();
    if (path.isEmpty())
    {
        msg_Warn(m_intf, "up next: no picture for \"%s\": no frame could be read or saved",
                 qtu(QFileInfo(m_thumbEpisode).fileName()));
        return;
    }
    m_thumbnail = QUrl::fromLocalFile(path);
    emit thumbnailChanged();
    // the storage cleanup knows its episode (the cap, a show that moves or goes)
    if (m_storage)
        m_storage->pictureWritten(path, m_thumbEpisode);
}

// ------------------------------------------------------------------------------ answers

QString RdUpNext::showKey() const
{
    return m_show.root.isEmpty() ? QString() : normalizedPath(m_show.root);
}

bool RdUpNext::hasAnswer() const
{
    return m_answers.contains(showKey());
}

void RdUpNext::setAnswer(bool yes)
{
    const QString key = showKey();
    if (key.isEmpty())
        return;
    Answer& answer = m_answers[key];
    answer.yes = yes;
    answer.name = m_show.name;
    answer.updated = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
    saveStore();
    emit storeChanged();
    emit stateChanged();
}

void RdUpNext::loadStore(const QJsonObject& data)
{
    const QJsonObject shows = m_forgotten ? QJsonObject() : data.value(QStringLiteral("shows")).toObject();
    for (auto it = shows.begin(); it != shows.end(); ++it)
    {
        const QJsonObject entry = it.value().toObject();
        const QString choice = entry.value(QStringLiteral("choice")).toString();
        if (choice != QLatin1String("yes") && choice != QLatin1String("no"))
            continue;
        // an answer the user gave while the file was read wins
        if (m_answers.contains(it.key()))
            continue;
        Answer answer;
        answer.yes = choice == QLatin1String("yes");
        answer.name = entry.value(QStringLiteral("name")).toString();
        answer.updated = entry.value(QStringLiteral("updated")).toString();
        m_answers.insert(it.key(), answer);
    }
    const QJsonObject credits = m_forgotten ? QJsonObject() : data.value(QStringLiteral("credits")).toObject();
    for (auto it = credits.begin(); it != credits.end(); ++it)
    {
        const QJsonObject entry = it.value().toObject();
        const qint64 lead = entry.value(QStringLiteral("leadMs")).toInteger(-1);
        // a point learned while the file was read wins
        if (lead <= 0 || m_learned.contains(it.key()))
            continue;
        m_learned.insert(it.key(), { lead, entry.value(QStringLiteral("name")).toString() });
    }
    m_scans->load(m_forgotten ? QJsonObject() : data.value(QStringLiteral("creditsScan")).toObject());
    if (!m_path.isEmpty())
        m_found = m_scans->found(m_path);
    const QJsonObject tracks = m_forgotten ? QJsonObject() : data.value(QStringLiteral("tracks")).toObject();
    for (auto it = tracks.begin(); it != tracks.end(); ++it)
    {
        // a choice made while the file was read wins
        if (m_trackChoices.contains(it.key()))
            continue;
        const QJsonObject entry = it.value().toObject();
        TrackChoice choice;
        choice.audio = entry.value(QStringLiteral("audio")).toString();
        const QString subtitles = entry.value(QStringLiteral("subtitles")).toString();
        choice.subtitlesOff = subtitles == QLatin1String("off");
        if (!choice.subtitlesOff)
            choice.subtitles = subtitles;
        choice.name = entry.value(QStringLiteral("name")).toString();
        if (!choice.audio.isEmpty() || !choice.subtitles.isEmpty() || choice.subtitlesOff)
            m_trackChoices.insert(it.key(), choice);
    }
    m_storeLoaded = true;
    importLegacyShows();
    // a show detected before the answers were known is scanned now (if it is on)
    if (m_showKnown)
        requestCreditsScans();
    // answers given before the file was read are written now, with the stored ones
    if (m_storeDirty)
        saveStore();
    emit storeChanged();
    evaluate();
}

void RdUpNext::saveStore()
{
    // writing before the file is read would lose the other shows
    if (!m_storeLoaded)
    {
        m_storeDirty = true;
        return;
    }
    m_storeDirty = false;
    QJsonObject shows;
    for (auto it = m_answers.cbegin(); it != m_answers.cend(); ++it)
    {
        QJsonObject entry;
        entry.insert(QStringLiteral("choice"), it->yes ? QStringLiteral("yes") : QStringLiteral("no"));
        entry.insert(QStringLiteral("name"), it->name);
        entry.insert(QStringLiteral("updated"), it->updated);
        shows.insert(it.key(), entry);
    }
    QJsonObject credits;
    for (auto it = m_learned.cbegin(); it != m_learned.cend(); ++it)
    {
        QJsonObject entry;
        entry.insert(QStringLiteral("leadMs"), it->leadMs);
        entry.insert(QStringLiteral("name"), it->name);
        credits.insert(it.key(), entry);
    }
    QJsonObject tracks;
    for (auto it = m_trackChoices.cbegin(); it != m_trackChoices.cend(); ++it)
    {
        QJsonObject entry;
        if (!it->audio.isEmpty())
            entry.insert(QStringLiteral("audio"), it->audio);
        if (it->subtitlesOff)
            entry.insert(QStringLiteral("subtitles"), QStringLiteral("off"));
        else if (!it->subtitles.isEmpty())
            entry.insert(QStringLiteral("subtitles"), it->subtitles);
        entry.insert(QStringLiteral("name"), it->name);
        tracks.insert(it.key(), entry);
    }
    QJsonObject root;
    root.insert(QStringLiteral("version"), 1);
    root.insert(QStringLiteral("shows"), shows);
    root.insert(QStringLiteral("credits"), credits);
    root.insert(QStringLiteral("creditsScan"), m_scans->toJson());
    root.insert(QStringLiteral("tracks"), tracks);
    const QByteArray json = QJsonDocument(root).toJson(QJsonDocument::Indented);
    m_storePool.start([json]() {
        const QString path = storePath();
        if (path.isEmpty())
            return;
        QDir().mkpath(QFileInfo(path).absolutePath());
        QFile file(path);
        if (file.open(QIODevice::WriteOnly | QIODevice::Truncate))
            file.write(json);
    });
}

// --------------------------------------------------------------------------- user input

bool RdUpNext::eventFilter(QObject* watched, QEvent* event)
{
    switch (event->type())
    {
    case QEvent::KeyPress:
    case QEvent::MouseButtonPress:
    case QEvent::Wheel:
        m_autoStreak = 0;
        break;
    default:
        break;
    }
    return QObject::eventFilter(watched, event);
}
