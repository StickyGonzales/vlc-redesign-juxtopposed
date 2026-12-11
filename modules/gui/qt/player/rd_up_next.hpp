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

#ifndef RD_UP_NEXT_HPP
#define RD_UP_NEXT_HPP

#include <QElapsedTimer>
#include <QHash>
#include <QObject>
#include <QString>
#include <QThreadPool>
#include <QTimer>
#include <QUrl>

#include <functional>
#include <memory>

#include "qt.hpp"
#include "player/rd_credits_point.hpp"
#include "player/rd_credits_scans.hpp"
#include "player/rd_episode_parser.hpp"
#include "player/rd_up_next_mode.hpp"
#include "playlist/media.hpp"
#include "util/shared_input_item.hpp"

class RdStorage;

class MainCtx;
class PlayerController;
class RdCreditsSubtitles;
class RdEffects;
namespace vlc { namespace playlist { class PlaylistController; } }
class PlaylistItem;
struct vlc_preparser_t;
struct vlc_preparser_req;

/**
 * Cone extra (Decision 71, redesign/UP_NEXT_PLAN.md): "Autoplay next episode", a QML singleton
 * ("RdUpNext").
 *
 * When the file playing is an episode of a show folder (rd_episode_parser, strict), the next
 * episode is put in the queue right after it as the "autoplay item", so Next, the queue and the
 * mini queue show it; near the end an Up Next card counts down, and the queue moves on to it by
 * itself (or at once with Play now). Only a queue Cone made is ever filled: the single file the
 * user opened plus autoplay items. Anything the user adds, removes or reorders makes the queue
 * theirs and autoplay steps back (UP_NEXT_PLAN.md 4.2). The guards of the conflict matrix
 * (shuffle, repeat one, a stop or quit at the end, pause on the last frame, an A-B loop, the
 * command-line flow options) take the autoplay item out and keep the card away.
 *
 * Settings (qt.cpp): qt-autoplay-next ("When an episode ends": play the next episode / show Up
 * Next and wait for a click / do nothing, rd_up_next_mode.hpp), qt-autoplay-countdown
 * (5 / 10 / 15 s), qt-autoplay-credits-lead (the card's fallback point: the last 30 / 60 / 120 s)
 * and qt-autoplay-still-watching. The answer per show (yes / no) and the credits point learned
 * per show are kept per show root folder in rd-shows.json in VLC's user data folder, read and
 * written on a worker thread.
 *
 * The card shows when the credits start (rd_credits_point, UP_NEXT_PLAN.md 5.4 and
 * UP_NEXT_CREDITS_SCAN_NOTES.md): never before the credits window, at the point fixed for the
 * show, a credits chapter, the credits music matched across episodes (RdCreditsScans, local
 * video files of a show folder of 3 or more only), where the subtitles, black frames and the
 * learned point agree, or at the set point. There it offers Next episode and Cancel; the
 * countdown only runs in the last `countdown` seconds, as before.
 *
 * Nothing runs while the setting is "Do nothing": no scan, no card, no item. With "Show Up Next,
 * I'll click" every show behaves as a plain-numbered one always did: no autoplay item, the card
 * offers the next episode and waits for a click.
 */
class RdUpNext : public QObject
{
    Q_OBJECT

    // the setting "When an episode ends": 0 do nothing, 1 play the next episode, 3 show Up Next and
    // wait for a click (rd_up_next_mode.hpp)
    Q_PROPERTY(int mode READ mode NOTIFY settingsChanged FINAL)
    Q_PROPERTY(int countdown READ countdown NOTIFY settingsChanged FINAL)

    // a show is playing (the sidebar row shows), its name and whether autoplay is on for it
    Q_PROPERTY(bool showActive READ showActive NOTIFY stateChanged FINAL)
    Q_PROPERTY(QString showName READ showName NOTIFY stateChanged FINAL)
    Q_PROPERTY(bool showEnabled READ showEnabled NOTIFY stateChanged FINAL)
    // why autoplay waits although it is on for the show ("Shuffle is on"), empty when it does not
    Q_PROPERTY(QString blockedReason READ blockedReason NOTIFY stateChanged FINAL)

    // the next episode (set while autoplay is on for the show and nothing blocks it)
    Q_PROPERTY(bool hasNext READ hasNext NOTIFY nextChanged FINAL)
    Q_PROPERTY(QString nextCode READ nextCode NOTIFY nextChanged FINAL)
    Q_PROPERTY(QString nextTitle READ nextTitle NOTIFY nextChanged FINAL)
    Q_PROPERTY(QString nextLine READ nextLine NOTIFY nextChanged FINAL)
    // the episode the card names: the next one, or with "Still watching?" the one waiting paused
    Q_PROPERTY(QString cardLine READ cardLine NOTIFY nextChanged FINAL)
    Q_PROPERTY(QUrl nextUrl READ nextUrl NOTIFY nextChanged FINAL)
    Q_PROPERTY(bool nextIsNewSeason READ nextIsNewSeason NOTIFY nextChanged FINAL)
    Q_PROPERTY(int nextSeason READ nextSeason NOTIFY nextChanged FINAL)
    Q_PROPERTY(QUrl nextThumbnail READ nextThumbnail NOTIFY thumbnailChanged FINAL)
    // the autoplay item waiting in the queue (its row's "Autoplay" label, the library's "Up
    // next" tag), empty when none
    Q_PROPERTY(QUrl queuedUrl READ queuedUrl NOTIFY queuedChanged FINAL)
    // the show has an episode before the one playing and the queue is Cone's: Previous goes to it
    // when the queue holds nothing before the episode (a fresh session)
    Q_PROPERTY(bool hasPrevious READ hasPrevious NOTIFY stateChanged FINAL)

    // the Up Next card: shown, its kind (0 next, 1 still watching) and the countdown
    Q_PROPERTY(bool cardVisible READ cardVisible NOTIFY cardChanged FINAL)
    Q_PROPERTY(int cardMode READ cardMode NOTIFY cardChanged FINAL)
    Q_PROPERTY(int secondsLeft READ secondsLeft NOTIFY countdownChanged FINAL)
    // the countdown runs (the last seconds); false while the card shows during the credits
    Q_PROPERTY(bool counting READ counting NOTIFY countdownChanged FINAL)
    Q_PROPERTY(double countdownProgress READ countdownProgress NOTIFY countdownChanged FINAL)

    // the next episode plays by itself at the end (a strong name pattern: S01E02, 1x02 ...);
    // false for weak patterns (01 02, "Part 2", "Episode 2"): the card waits for a click
    Q_PROPERTY(bool autoplays READ autoplays NOTIFY nextChanged FINAL)

    // a subtitle track is on: the card sits above the subtitle band (plan 7.1)
    Q_PROPERTY(bool subtitlesOn READ subtitlesOn NOTIFY subtitlesChanged FINAL)

    // remembered answers (Settings > Playback > Episodes)
    Q_PROPERTY(int rememberedYes READ rememberedYes NOTIFY storeChanged FINAL)
    Q_PROPERTY(int rememberedNo READ rememberedNo NOTIFY storeChanged FINAL)
    // shows with a learned or fixed credits point (Forget all clears them too)
    Q_PROPERTY(int rememberedCredits READ rememberedCredits NOTIFY storeChanged FINAL)
    // shows with a remembered audio or subtitle track (Forget all clears them too)
    Q_PROPERTY(int rememberedTracks READ rememberedTracks NOTIFY storeChanged FINAL)

    // the sidebar row "Up Next for <show>": Fixed (the user's time before the end) or Automatic,
    // the point used now as seconds before the end (-1 none yet) and where it comes from
    Q_PROPERTY(bool creditsFixed READ creditsFixed NOTIFY creditsChanged FINAL)
    Q_PROPERTY(int creditsLeadSeconds READ creditsLeadSeconds NOTIFY creditsChanged FINAL)
    Q_PROPERTY(QString creditsSource READ creditsSource NOTIFY creditsChanged FINAL)

public:
    enum Mode { ModeOff = rdupnext::ModeOff, ModeOn = rdupnext::ModeOn, ModeClick = rdupnext::ModeClick };
    enum CardMode { CardNext = 0, CardStillWatching = 1 };
    Q_ENUM(CardMode)

    RdUpNext(qt_intf_t* intf, MainCtx* ctx, RdEffects* effects, QObject* parent = nullptr);
    ~RdUpNext() override;

    int mode() const { return m_mode; }
    int countdown() const { return m_countdown; }
    bool showActive() const;
    QString showName() const;
    bool showEnabled() const;
    QString blockedReason() const { return m_blockedReason; }
    bool hasNext() const { return m_nextIndex >= 0; }
    QString nextCode() const;
    QString nextTitle() const;
    QString nextLine() const;
    QString cardLine() const;
    QUrl nextUrl() const;
    bool nextIsNewSeason() const;
    int nextSeason() const;
    QUrl nextThumbnail() const { return m_thumbnail; }
    QUrl queuedUrl() const { return m_queuedUrl; }
    bool hasPrevious() const;
    bool cardVisible() const { return m_cardVisible; }
    int cardMode() const { return m_cardMode; }
    int secondsLeft() const { return m_secondsLeft; }
    bool counting() const { return m_counting; }
    double countdownProgress() const;
    bool autoplays() const;
    bool subtitlesOn() const { return m_subtitlesOn; }
    int rememberedYes() const;
    int rememberedNo() const;
    int rememberedCredits() const;
    int rememberedTracks() const { return int(m_trackChoices.size()); }
    bool creditsFixed() const;
    int creditsLeadSeconds() const;
    QString creditsSource() const;

    // the card's buttons
    Q_INVOKABLE void playNow();
    Q_INVOKABLE void cancel();
    Q_INVOKABLE void keepWatching();
    Q_INVOKABLE void stopWatching();
    // the card's "Turn off autoplay": the setting becomes "Show Up Next, I'll click" (the countdown
    // goes, the card stays and waits)
    Q_INVOKABLE void turnOffAutoplay();
    // the Previous buttons when the queue holds nothing before the episode: the episode before
    // starts from its beginning as a fresh open (the one left is queued again as the next)
    Q_INVOKABLE void playPrevious();
    // the sidebar toggle: the remembered answer for the show playing
    Q_INVOKABLE void setShowEnabled(bool enabled);
    // Settings > Playback > Episodes > Remembered shows
    Q_INVOKABLE void forgetAll();
    // the sidebar row: a fixed time before the end for the show playing (all its seasons), and
    // back to Automatic
    Q_INVOKABLE void setCreditsFixed(int secondsBeforeEnd);
    Q_INVOKABLE void resetCredits();
    // a seek bar is hovered or dragged (true), or no longer (false): the background queue
    // (RdBackgroundQueue) waits while any is (seek previews stay fast)
    Q_INVOKABLE void setSeekBarBusy(bool busy);

    // Cone's own data kept tidy (STORAGE_CLEANUP_NOTES.md): a show found at another place
    // takes its answer, credits and track choice along; a forgotten one drops them
    void setStorage(RdStorage* storage);

public slots:
    // the options were written (a settings row, a profile switch)
    void reloadSettings();

signals:
    void settingsChanged();
    void stateChanged();
    void nextChanged();
    void thumbnailChanged();
    void cardChanged();
    void countdownChanged();
    void storeChanged();
    void subtitlesChanged();
    void queuedChanged();
    void creditsChanged();

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    // an item Cone inserted: the options it was queued with, queued paused or not
    struct OwnItem
    {
        SharedInputItem item;
        QStringList options;
        bool paused = false;
    };

    struct Answer
    {
        bool yes = false;
        QString name;
        QString updated;
    };

    // true when an option changed
    bool readSettings();
    void onInputChanged(bool hasInput);
    void startDetection();
    void onDetected(int generation, const rdepisode::Show& show);
    // decides everything from the current state: the item in the queue and the card
    void evaluate();
    void updateEndPause();
    // the last item paused on its last frame (qt-end-pause): Play there plays on
    void onEndPauseState();
    bool nearEnd() const;
    // the current file is an episode Up Next acts on: a show, and not shorter than the show's
    // shortest episode (a short clip is never autoplayed, so it is not asked about either)
    bool longEnough() const;
    // the player's length is the playing file's (after Next it still gives the previous one's
    // until the new file's first update: STATUS #127 retest)
    bool lengthKnown() const;
    QString guardReason() const;
    bool queueIsCones() const;
    void updateCard();
    // the player's time belongs to the episode playing (not the previous one's last time)
    bool timeFresh();

    // the audio and subtitle track a show is watched with (SHOW_TRACKS_NOTES.md): the episode
    // playing is one of a detected show (a plain film never is)
    bool isShowEpisode() const;
    // the episode's tracks are listed (or the show is known): its saved tracks are applied once
    // the list settles
    void onTracksListed();
    void applyTrackChoice();
    // a track was picked (or the subtitles turned off) while the episode plays
    void onTrackSelectionChanged(bool audio);
    void recordTrackChoice();
    void setCard(bool visible, int mode);
    void setSecondsLeft(int seconds);
    void setCounting(bool counting);
    // where the credits of the episode playing start (rd_credits_point), -1 when unknown
    qint64 creditsPoint(qint64 lengthMs);
    // the text subtitle lines of the credits window, read once per episode in the background
    void startSubtitleScan(qint64 lengthMs);
    // the background credits scans of the episode playing and the next one (a local video file
    // of a show folder with kMinShowVideos video files or more)
    void requestCreditsScans();
    // the user went on to another episode of the show: inside the credits window, the point is
    // learned for the show
    void learnCreditsPoint(const QString& newPath);
    void setLearnedLead(const QString& key, qint64 leadMs);

    // the autoplay item
    void queueNext(bool startPaused);
    void removeQueued();
    bool queuedPresent() const;
    // forgets the autoplay item (it left the queue, or it is the media playing now)
    void clearQueued();
    // an item Cone put in the queue (the waiting one or one already played)
    bool isOwn(input_item_t* input) const;
    const OwnItem* ownItem(input_item_t* input) const;
    void pruneOwnItems();
    // the user is there after all: "Still watching?" goes, the next episode is queued playing
    void leaveStillWatching();
    // after a change of the mode: a mode in which nothing plays by itself drops the countdown,
    // the "Still watching?" state and the card
    void dropAutoplayState();
    void refreshQueued();
    QStringList itemOptions(bool startPaused) const;

    // queue changes made by the user
    void onItemsAdded(size_t index, const QVector<PlaylistItem>& items);
    void onItemsRemoved(size_t index, size_t count);
    void onItemsMovedOrReset();
    void onStopped();

    void markWatched(const QUrl& url);
    // the next episode's saved position (media library), read in the background when the next
    // episode is known: one watched to its end starts from the beginning, not at its last frame
    void requestNextProgress();
    void requestThumbnail();
    void submitThumbnail(const QString& target, const QString& episodePath, int generation);
    void finishThumbnailJob();
    void onThumbnailDone(int generation, const QString& path);
    void onRelocated(const QString& oldRoot, const QString& newRoot, const QHash<QString, QString>& media);
    void onForgetEntries(const QStringList& paths);
    void importLegacyShows();

    // the show answers
    QString showKey() const;
    bool hasAnswer() const;
    void setAnswer(bool yes);
    void loadStore(const QJsonObject& data);
    void saveStore();

    qt_intf_t* m_intf = nullptr;
    MainCtx* m_ctx = nullptr;
    RdEffects* m_effects = nullptr;
    PlayerController* m_player = nullptr;
    vlc::playlist::PlaylistController* m_playlist = nullptr;
    // play-and-pause as updateEndPause last set it, and a pause it made at the end of the file
    bool m_endPauseOn = false;
    bool m_pausedAtEnd = false;
    // how close to the end a pause counts as the pause at the end (the time the player reports
    // there is the last frame's, a little before the length)
    static constexpr qint64 kEndPauseMarginMs = 1000;

    // settings
    int m_mode = ModeOff;
    int m_countdown = 10;
    qint64 m_creditsLeadMs = 60 * 1000;
    // the next episode whose saved position was read (its MRL), and whether it was watched to its end
    QString m_progressMrl;
    bool m_nextWatched = false;
    quint64 m_progressGeneration = 0;
    bool m_stillWatching = true;

    // the media playing and its show
    QString m_path;
    QUrl m_url;
    rdepisode::Show m_show;
    bool m_showKnown = false;
    int m_nextIndex = -1;
    int m_generation = 0;

    // the autoplay item: the media handed to the queue (held to recognise it)
    SharedInputItem m_queued;
    input_item_t* m_queuedInput = nullptr;
    QUrl m_queuedUrl;
    bool m_queuedPaused = false;
    int m_ownRemovals = 0;
    // every item Cone inserted that may still be in the queue (held, so no address is reused)
    QVector<OwnItem> m_ownItems;
    // the media playing came from the autoplay item, and how many in a row without the user
    bool m_currentIsAutoplay = false;
    int m_autoStreak = 0;
    // the user built the queue (several items at once, a remove, a move, a sort ...)
    bool m_userQueue = false;
    // the last item the user added alone (a single-file open plays it at once)
    SharedInputItem m_lastSingleAdd;
    // Cancel (or the autoplay row removed) for the episode playing
    bool m_cancelled = false;
    // the next episode was queued paused: "Still watching?" stays on it
    bool m_stillPending = false;
    // "Still watching?" shows over the next episode, loaded paused
    bool m_stillOnPaused = false;
    // that paused episode has reported PAUSED (its start may report PLAYING first)
    bool m_stillSeenPaused = false;
    // the episode "Still watching?" names (the next one once it is loaded)
    QString m_stillLine;
    // the options the autoplay item was queued with (refreshed at the card point)
    QStringList m_queuedOptions;

    bool m_subtitlesOn = false;
    // counts the media changes (a stop is only acted on for the media it was reported for)
    int m_inputSerial = 0;
    // Next episode was clicked: the episode chosen, when, and whether the player still has to
    // switch to it (FIX_UP_NEXT_NEXT_STOP_NOTES.md: no queue change until it has, and a stop of
    // it right after the click starts it again)
    SharedInputItem m_playNowItem;
    QElapsedTimer m_playNowClock;
    bool m_switching = false;
    bool switchGuarded() const;

    QString m_blockedReason;
    bool m_cardVisible = false;
    int m_cardMode = CardNext;
    int m_secondsLeft = 0;
    bool m_counting = false;

    // the credits point of the episode playing (logged when it changes)
    qint64 m_creditsPointMs = -1;
    rdcredits::Source m_creditsSourceKind = rdcredits::Source::None;
    qint64 m_creditsLengthMs = -1;
    // the background scans (owned; shut down first when the interface goes)
    RdCreditsScans* m_scans = nullptr;
    // what the scans found in the episode playing (read again when a result comes)
    RdCreditsScans::Found m_found;
    // the seek bars hovered or dragged now (the scans wait while any is)
    int m_seekBarsBusy = 0;
    RdStorage* m_storage = nullptr;
    // learning (UP_NEXT_CREDITS_SCAN_NOTES.md section 1), per episode: the credits card showed,
    // Cancel was pressed on it, its Next episode button moved on
    bool m_cardShownEpisode = false;
    bool m_cardCancelled = false;
    bool m_nextFromCard = false;
    // the end of the dialogue the subtitle scan found in the window, -1 none
    qint64 m_dialogueEndMs = -1;
    bool m_subtitleScanStarted = false;
    std::shared_ptr<RdCreditsSubtitles> m_subtitleScan;
    // after the input changes, the player keeps reporting the previous episode's time until the
    // new one sends its first position: that time is not used (it put the card of the next
    // episode up for a moment, the retest of #87). The time the previous episode was at
    qint64 m_staleTimeMs = -1;
    qint64 m_staleLengthMs = -1;
    bool m_timeFresh = true;
    // where the episode playing was last (the time and length the player reported), for learning
    qint64 m_lastTimeMs = -1;
    qint64 m_lastLengthMs = -1;
    QString m_lastShowKey;
    // the next episode at that time: only a move to it is learned
    QString m_lastNextPath;
    QString m_lastShowRoot;
    QString m_lastShowName;
    // the credits point learned per show (time before the end), keyed like the answers
    struct Learned
    {
        qint64 leadMs = 0;
        QString name;
    };
    QHash<QString, Learned> m_learned;

    // the tracks picked per show, by language (rd_show_tracks), keyed like the answers
    struct TrackChoice
    {
        // a language key, or empty for no saved choice
        QString audio;
        QString subtitles;
        // the subtitles were turned off
        bool subtitlesOff = false;
        QString name;
    };
    QHash<QString, TrackChoice> m_trackChoices;
    // after an input change: the saved tracks are applied once the track lists settle, then the
    // selection settles before a change counts as the user's
    QTimer* m_trackApplyTimer = nullptr;
    QTimer* m_trackSettleTimer = nullptr;
    QTimer* m_trackRecordTimer = nullptr;
    bool m_tracksSettled = false;
    bool m_applyingTracks = false;
    bool m_recordAudio = false;
    bool m_recordSubtitles = false;
    // the selected tracks once settled (and after each saved change): a list update that changes
    // no selection is not a pick
    QString m_audioSelection;
    QString m_subtitleSelection;
    // every track of each list once settled: a change of the list itself (a stop, the end, a quit
    // or a file switch clears it; a subtitle file adds one) is not a pick (1.5.0 test pass bug 2)
    QString m_audioList;
    QString m_subtitleList;
    // the input (m_generation) a selection change was seen on: the pick belongs to that file
    int m_recordGeneration = -1;


    // remembered answers, keyed by the show root folder
    QHash<QString, Answer> m_answers;
    // rd-shows.json is read; until then nothing is written and Always answers nothing
    bool m_storeLoaded = false;
    bool m_storeDirty = false;
    // Forget all before the file was read: its answers are not merged
    bool m_forgotten = false;
    QThreadPool m_storePool;

    // the next episode's picture (one-shot thumbnailer request)
    QUrl m_thumbnail;
    vlc_preparser_t* m_preparser = nullptr;
    vlc_preparser_req* m_thumbReq = nullptr;
    int m_thumbGeneration = 0;
    // the next episode's picture waits for the playing file's length: a file shorter than an
    // episode shows no card, so no picture is made for it (STATUS #127 retest)
    bool m_thumbWaitsLength = false;
    // the picture's request holds a slot of the background queue until it is answered
    std::function<void()> m_thumbFinish;
    QString m_thumbEpisode;
};

#endif
