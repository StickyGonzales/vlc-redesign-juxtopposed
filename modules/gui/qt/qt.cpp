/*****************************************************************************
 * qt.cpp : Qt interface
 ****************************************************************************
 * Copyright © 2006-2009 the VideoLAN team
 *
 * Authors: Clément Stenac <zorglub@videolan.org>
 *          Jean-Baptiste Kempf <jb@videolan.org>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston MA 02110-1301, USA.
 *****************************************************************************/

#ifdef HAVE_CONFIG_H
# include "config.h"
#endif

#include <qconfig.h>
#include <QtPlugin>
#include <QQuickStyle>

QT_BEGIN_NAMESPACE
#include "plugins.hpp"
QT_END_NAMESPACE

#define VLC_MODULE_LICENSE VLC_LICENSE_GPL_2_PLUS

#include <stdlib.h>
#include <unistd.h>
#ifndef _POSIX_SPAWN
# define _POSIX_SPAWN (-1)
#endif
#if (_POSIX_SPAWN >= 0)
# include <spawn.h>
# include <sys/wait.h>

extern "C" char **environ;
#endif

#ifdef __APPLE__
# include <TargetConditionals.h>
#endif

#include <QApplication>
#include <QDate>
#include <QMutex>
#include <QtQuickControls2/QQuickStyle>
#include <QLoggingCategory>
#include <QQmlError>
#include <QList>
#include <QTranslator>

#if __has_include(<rhi/qrhi.h>) // Qt 6.6
#define RHI_HEADER_AVAILABLE
#include <rhi/qrhi.h>
#elif __has_include(<QtGui/private/qrhi_p.h>) && \
      QT_VERSION >= QT_VERSION_CHECK(6, 4, 0) // `QRhi::probe()` is available since Qt 6.4
#define RHI_HEADER_AVAILABLE
#include <QtGui/private/qrhi_p.h>
#include <QtGui/private/qrhigles2_p.h> // for `QRhiGles2InitParams`
#endif
#ifdef RHI_HEADER_AVAILABLE
#include <QOffscreenSurface>
#include <QThreadPool>
#include <QThread>
#include "util/asynctask.hpp"
#endif

#ifdef _WIN32
#include <QOperatingSystemVersion>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "qt.hpp"

#include "player/player_controller.hpp"    /* THEMIM destruction */
#include "player/rd_effects.hpp"           /* the hidden Subtitle Duration Factor */
#include "playlist/playlist_controller.hpp" /* THEMPL creation */
#include "dialogs/dialogs_provider.hpp" /* THEDP creation */
#include "dialogs/dialogs/dialogmodel.hpp"
#ifdef _WIN32
# include "maininterface/mainctx_win32.hpp"
#include "maininterface/win32windoweffects_module.hpp"
#include "util/csdmenu_win32.h"
#else
# include "maininterface/mainctx.hpp"   /* MainCtx creation */
#endif
#include "style/defaultthemeproviders.hpp"
#ifdef __APPLE__
# include <QFileOpenEvent>
# include <QTimer>
# include <QUrl>
#endif
#include "style/rdfonts.hpp"
#include "util/brand.hpp"
#include "util/quit_watchdog.hpp"
#include "dialogs/extensions/extensions_manager.hpp" /* Extensions manager */
#include "dialogs/help/help.hpp"     /* Launch Update */
#include "util/dismiss_popup_event_filter.hpp"
#include "maininterface/compositor.hpp"
#include "util/vlctick.hpp"
#include "util/shared_input_item.hpp"
#include "util/model_recovery_agent.hpp"
#include "util/vlcqtmessagehandler.hpp"
#include "network/networkmediamodel.hpp"
#include "network/devicesourceprovider.hpp"
#include "playlist/playlist_common.hpp"
#include "playlist/playlist_item.hpp"
#include "dialogs/dialogs/dialogmodel.hpp"
#include "medialibrary/mlqmltypes.hpp"

#include <QVector>
#include "playlist/playlist_item.hpp"

#include <vlc_interface.h>
#include <vlc_plugin.h>
#include <vlc_window.h>
#include <vlc_player.h>
#include <vlc_threads.h>
#include <vlc_messages.h>

#include <QQuickWindow>
#include <QOpenGLContext> // Available in Qt GUI, no need for Qt OpenGL module

#ifndef X_DISPLAY_MISSING
# include <vlc_xlib.h>
#endif

/*****************************************************************************
 * Local prototypes.
 *****************************************************************************/
static int  OpenInternal ( qt_intf_t * );
static void CloseInternal( qt_intf_t * );
static int  OpenIntf     ( vlc_object_t * );
static int  OpenDialogs  ( vlc_object_t * );
static void Close        ( vlc_object_t * );
static int  WindowOpen   ( vlc_window_t * );
static void ShowDialog   ( intf_thread_t *, int, int, intf_dialog_args_t * );


/*****************************************************************************
 * Module descriptor
 *****************************************************************************/
#define INITIAL_PREFS_VIEW_TEXT N_( "Select the initial preferences view" )
#define INITIAL_PREFS_VIEW_LONGTEXT N_( "Select which preferences view to show upon "\
                                        "opening the preferences dialog." )

#define SYSTRAY_TEXT N_( "Systray icon" )
#define SYSTRAY_LONGTEXT N_( "Show an icon in the systray " \
                             "allowing you to control VLC media player " \
                             "for basic actions." )

#define MINIMIZED_TEXT N_( "Start VLC with only a systray icon" )
#define MINIMIZED_LONGTEXT N_( "VLC will start with just an icon in " \
                               "your taskbar." )

#define KEEPSIZE_TEXT N_( "Resize interface to the native video size" )
#define KEEPSIZE_LONGTEXT N_( "You have two choices:\n" \
            " - The interface will resize to the native video size\n" \
            " - The video will fit to the interface size\n " \
            "By default, interface resize to the native video size." )

#define REMEMBER_WINDOW_TEXT N_( "Remember window size and position" )
#define REMEMBER_WINDOW_LONGTEXT N_( "Reopen the main window at the size, position, " \
            "screen and maximized state it had when VLC was closed. When off, it opens " \
            "at the default size, centered on the main screen." )

#define TITLE_TEXT N_( "Show playing item name in window title" )
#define TITLE_LONGTEXT N_( "Show the name of the song or video in the " \
                           "controller window title." )

#define NOTIFICATION_TEXT N_( "Show notification popup on track change" )
#define NOTIFICATION_LONGTEXT N_( \
    "Show a notification popup with the artist and track name when " \
    "the current play queue item changes, when VLC is minimized or hidden." )

#define NOTIFICATION_DURATION_TEXT N_( "Popup duration" )
#define NOTIFICATION_DURATION_LONGTEXT N_( \
    "How long the track change popup stays on the screen, in milliseconds." )

#define SYSTEM_NOTIFICATION_TEXT N_( "Use the system's notification for the track change popup" )
#define SYSTEM_NOTIFICATION_LONGTEXT N_( \
    "Show the track change popup as a notification of the system instead of VLC's own. " \
    "Windows may keep it for its own time instead of the popup duration." )

#define OPACITY_TEXT N_( "Windows opacity between 0.1 and 1" )
#define OPACITY_LONGTEXT N_( "Sets the windows opacity between 0.1 and 1 " \
                             "for main interface, play queue and extended panel."\
                             " This option only works with Windows and " \
                             "X11 with composite extensions." )

#define OPACITY_FS_TEXT N_( "Fullscreen controller opacity between 0.1 and 1" )
#define OPACITY_FS_LONGTEXT N_( "Sets the fullscreen controller opacity between 0.1 and 1 " \
                             "for main interface, play queue and extended panel."\
                             " This option only works with Windows and " \
                             "X11 with composite extensions." )

#define INTERFACE_SCALE_TEXT N_( "Initial user scale factor for the interface, between 0.3 and 3.0" )

#define ERROR_TEXT N_( "Show unimportant error and warnings dialogs" )

#define UPDATER_TEXT N_( "Activate the updates availability notification" )
#define UPDATER_LONGTEXT N_( "Activate the automatic notification of new " \
                            "versions of the software. It runs once every " \
                            "two weeks." )

/* redesign: a close button in the fullscreen top bar (player/qml/TopBar.qml, issue #98) */
#define FULLSCREEN_CLOSE_TEXT N_( "Show a close button in fullscreen" )
#define FULLSCREEN_CLOSE_LONGTEXT N_( "Show a close button at the right end of the top bar "                                      "in fullscreen. It works like the close button of the window." )

/* redesign: Cone's update notice (util/rd_update_check.cpp) */
#define CONE_UPDATE_CHECK_TEXT N_( "Check for updates" )
#define CONE_UPDATE_CHECK_LONGTEXT N_( "Once a day at most, when Cone starts, ask GitHub " \
                                      "for the latest release of Cone and tell when a newer " \
                                      "one is available. Nothing is downloaded or installed." )

#define QT_QML_DEBUG_TEXT N_( "set the options for qml debugger" )
#define QT_QML_DEBUG_LONGTEXT N_( "set the options for qml debugger (see http://doc.qt.io/qt-5/qtquick-debugging.html#starting-applications)" )

#define UPDATER_DAYS_TEXT N_("Number of days between two update checks")

#define PRIVACY_TEXT N_( "Ask for network policy at start" )

#define RECENTPLAY_TEXT N_( "Save the recently played items in the menu" )

#define RECENTPLAY_FILTER_TEXT N_( "List of words separated by | to filter" )
#define RECENTPLAY_FILTER_LONGTEXT N_( "Regular expression used to filter " \
        "the recent items played in the player." )

#define QT_MODE_TEXT N_( "Selection of the starting mode and look" )
#define QT_MODE_LONGTEXT N_( "Start VLC with:\n" \
                             " - normal mode\n"  \
                             " - a zone always present to show information " \
                                  "as lyrics, album arts...\n" \
                             " - minimal mode with limited controls" )

#define QT_FULLSCREEN_TEXT N_( "Show a controller in fullscreen mode" )
#define QT_NATIVEOPEN_TEXT N_( "Embed the file browser in open dialog" )

#define FULLSCREEN_NUMBER_TEXT N_( "Define which screen fullscreen goes" )
#define FULLSCREEN_NUMBER_LONGTEXT N_( "Screennumber of fullscreen, instead of " \
                                       "same screen where interface is." )

#define QT_AUTOLOAD_EXTENSIONS_TEXT N_( "Load extensions on startup" )
#define QT_AUTOLOAD_EXTENSIONS_LONGTEXT N_( "Automatically load the "\
                                            "extensions module on startup." )

#define QT_MINIMAL_MODE_TEXT N_("Start in minimal view (without menus)" )

#define QT_BGCONE_TEXT N_( "Display background cone or art" )
#define QT_BGCONE_LONGTEXT N_( "Display background cone or current album art " \
                            "when not playing. " \
                            "Can be disabled to prevent burning screen." )
#define QT_BGCONE_EXPANDS_TEXT N_( "Expanding background cone or art" )
#define QT_BGCONE_EXPANDS_LONGTEXT N_( "Background art fits window's size." )

#define QT_DISABLE_VOLUME_KEYS_TEXT N_( "Ignore keyboard volume buttons." )
#define QT_DISABLE_VOLUME_KEYS_LONGTEXT N_(                                             \
    "With this option checked, the volume up, volume down and mute buttons on your "    \
    "keyboard will always change your system volume. With this option unchecked, the "  \
    "volume buttons will change VLC's volume when VLC is selected and change the "      \
    "system volume when VLC is not selected." )

#define QT_PAUSE_MINIMIZED_TEXT N_( "Pause the video playback when minimized" )
#define QT_PAUSE_MINIMIZED_LONGTEXT N_( \
    "With this option enabled, the playback will be automatically paused when minimizing the window." )

#define ICONCHANGE_TEXT N_( "Allow automatic icon changes")
#define ICONCHANGE_LONGTEXT N_( \
    "This option allows the interface to change its icon on various occasions.")

#define VOLUME_MAX_TEXT N_( "Maximum Volume displayed" )

#define AUTORAISE_ON_PLAYBACK_TEXT N_( "When to raise the interface" )
#define AUTORAISE_ON_PLAYBACK_LONGTEXT N_( "This option allows the interface to be shown and raised automatically " \
    "when a video/audio playback starts, or never." )

#define QT_CLIENT_SIDE_DECORATION_TEXT N_( "Enable window titlebar" )
#define QT_CLIENT_SIDE_DECORATION_LONGTEXT N_( "This option enables the title bar. Disabling it will remove " \
    "the titlebar and move window buttons within the interface (Client Side Decoration)" )


#define QT_MENUBAR_TEXT N_( "Show the menu bar" )
#define QT_MENUBAR_LONGTEXT N_( "This option displays the classic menu bar" )

#define QT_PIN_CONTROLS_TEXT N_("Pin video controls")
#define QT_PIN_CONTROLS_LONGTEXT N_("Place video controls above and below the video instead of above")

#define FULLSCREEN_CONTROL_PIXELS N_( "Fullscreen controller mouse sensitivity" )
#define FULLSCREEN_CONTROL_PIXELS_LONGTEXT N_( "How near the top or bottom edge of the screen " \
    "the mouse shows the bars in fullscreen, in pixels at 100% scale." )

#define QT_COMPOSITOR_TEXT N_("Select Qt video integration backend")
#define QT_COMPOSITOR_LONGTEXT N_("Select Qt video integration backend. Use with care, the interface may not start if an incompatible compositor is selected")

#define SMOOTH_SCROLLING_TEXT N_( "Use smooth scrolling in Flickable based views" )
#define SMOOTH_SCROLLING_LONGTEXT N_( "Deactivating this option will disable smooth scrolling in Flickable based views (such as the Play Queue). " \
                                      "This option is only respected with a scroll handler, see option `qt-use-scroll-handler`." )

#define SCROLL_HANDLER_TEXT N_( "Use Kirigami scroll handler for Flickable based views" )
#define SCROLL_HANDLER_LONGTEXT N_( "Using Kirigami scroll handler may improve scrolling behavior." )

#define SAFE_AREA_TEXT N_( "Safe area for the user interface" )
#define SAFE_AREA_LONGTEXT N_( "Sets the safe area percentage between 0.0 and 100 when you want " \
                               "to ensure the visibility of the user interface on a constrained " \
                               "viewport" )

#define VERBOSE_TEXT N_( "Print Qt's important internal messages" )
#define VERBOSE_LONGTEXT N_( "Enable Qt's all own messaging categories except the debug category." )

#define HIDE_WINDOW_ON_CLOSE_TEXT N_( "Hide the window on close" )
#define HIDE_WINDOW_ON_CLOSE_LONGTEXT N_( "Instead of closing the application, hide the window. This setting is only applicable when system tray icon is enabled." )

#define BACKDROP_BLUR_FILTER_TEXT N_( "Enable backdrop blur filter for the main window if possible" )
#define BACKDROP_BLUR_FILTER_LONGTEXT N_( "If backdrop blur filter is available, use translucency in the backgrounds of certain parts of the user interface " \
    "instead of a solid color. This setting impairs readibility of text." )

#define PIP_MODE_TEXT N_( "Enable picture-in-picture (PiP) mode" )
#define PIP_MODE_LONGTEXT N_( "Picture-in-picture mode allows playing video contained in a smaller area so that the interface remains usable." )

#define SEEK_THUMBNAILS_TEXT N_( "Show thumbnail while scrubbing" )
#define SEEK_THUMBNAILS_LONGTEXT N_( "Hovering or dragging the seek bar shows a frame of the video at that position. " \
    "Only for video files on this computer; other media show the time only." )

#define SEEK_WAVEFORM_TEXT N_( "Show waveform on seek bar" )
#define SEEK_WAVEFORM_LONGTEXT N_( "The seek bar draws the audio waveform of the file playing. " \
    "Only for files on this computer: their audio is scanned once in the background and kept in " \
    "the user data folder." )

#define SEEK_SUBTITLE_TIMELINE_TEXT N_( "Show subtitle timeline on seek bar" )
#define SEEK_SUBTITLE_TIMELINE_LONGTEXT N_( "The seek bar shows when each subtitle line appears, " \
    "around the playing time. Drag the lines to shift the subtitles' timing. Only for subtitles " \
    "loaded from a text file (SubRip, WebVTT, SSA / ASS)." )

#define ACCENT_COLOR_TEXT N_( "Accent color" )
#define ACCENT_COLOR_LONGTEXT N_( "Adjusts the accent color, special values are 'default' and 'system' (requires Qt 6.6) ." )

#define VIDEO_DOUBLE_CLICK_TEXT N_( "Double click on the video" )
#define VIDEO_DOUBLE_CLICK_LONGTEXT N_( "What a double click on the video does. " \
    "With Play / Pause, a single click on the video does not pause, so it never " \
    "waits for a second click (from the next file)." )

#define PROCESS_PRIORITY_TEXT N_( "Process priority" )
#define PROCESS_PRIORITY_LONGTEXT N_( "How much processor time the system gives VLC " \
    "next to other programs. High and Highest help playback on a busy computer, " \
    "Lowest and Low leave more to other programs. \"Give VLC high priority\" " \
    "keeps it at High or above." )

#define CAST_DISCOVERY_TEXT N_( "Discover cast devices" )
#define CAST_DISCOVERY_LONGTEXT N_( "Look for Chromecast and other cast devices on the " \
    "network while the Render list is open. When off, the list offers only this computer." )

#define NIGHT_MODE_RESTORE_TEXT N_( "Compressor settings to restore after night mode" )
#define NIGHT_MODE_RESTORE_LONGTEXT N_( "The compressor's state and settings before " \
    "Settings > Audio > Night mode turned it on, put back when night mode is turned off." )

#define HISTORY_FILTER_TEXT N_( "Never remember items matching" )
#define HISTORY_FILTER_LONGTEXT N_( "Files and streams that match one of these patterns, " \
    "separated by ';', are kept out of the history (Recent, Continue Watching) and their " \
    "position is not kept. A pattern with * or ? matches a whole path, file name or " \
    "title (*.part; C:/Private/*), other words match any part of them (Family)." )

static const int initial_prefs_view_list[] = { 0, 1, 2 };
static const char *const initial_prefs_view_list_texts[] =
    { N_("Simple"), N_("Advanced"), N_("Expert") };

static const int i_notification_list[] =
    { NOTIFICATION_NEVER, NOTIFICATION_MINIMIZED, NOTIFICATION_ALWAYS };

static const char *const psz_notification_list_text[] =
    { N_("Never"), N_("When minimized"), N_("Always") };

static const int i_raise_list[] =
    { MainCtx::RAISE_NEVER, MainCtx::RAISE_VIDEO, \
      MainCtx::RAISE_AUDIO, MainCtx::RAISE_AUDIOVIDEO,  };

static const char *const psz_raise_list_text[] =
    { N_( "Never" ), N_( "Video" ), N_( "Audio" ), _( "Audio/Video" ) };

/* redesign (S2-05): VideoSurfaceProvider::DoubleClickAction */
static const int i_video_double_click_list[] = { 0, 1, 2 };
static const char *const psz_video_double_click_text[] =
    { N_( "Toggle fullscreen" ), N_( "Play / Pause" ), N_( "Nothing" ) };

/* redesign (S2-07, Decision 35): SettingsCatalog::setPriority */
static const int i_process_priority_list[] = { -2, -1, 0, 1, 2 };
static const char *const psz_process_priority_text[] =
    { N_( "Lowest" ), N_( "Low" ), N_( "Normal" ), N_( "High" ), N_( "Highest" ) };

/* redesign: Settings > Playback "When playback finishes" > "Pause on the last frame"
 * (player/rd_up_next.cpp, RdUpNext::updateEndPause) */
#define END_PAUSE_TEXT N_( "Pause on the last frame at the end of the queue" )
#define END_PAUSE_LONGTEXT N_( "When the last item of the queue ends, pause on its last frame " \
    "instead of stopping: the player stays open and you can go back in the file. Items with " \
    "more to play after them move on as usual." )

/* Cone extra (Decision 71, redesign/UP_NEXT_PLAN.md): RdUpNext */
#define AUTOPLAY_NEXT_TEXT N_( "When an episode ends" )
#define AUTOPLAY_NEXT_LONGTEXT N_( "What happens at the end of an episode of a show folder " \
    "(S01E02, 1x02 ...). Play the next episode: the Up Next card counts down, then the next " \
    "episode plays. Show Up Next, I'll click: the card offers the next episode and waits for " \
    "your click. Do nothing: no card. With plain numbers or Part 2, the card always waits for a " \
    "click. Single videos, clips and music are never treated as shows." )
#define AUTOPLAY_COUNTDOWN_TEXT N_( "Countdown" )
#define AUTOPLAY_COUNTDOWN_LONGTEXT N_( "How long the Up Next card counts down before the next " \
    "episode starts." )
#define AUTOPLAY_CREDITS_LEAD_TEXT N_( "Show Up Next" )
#define AUTOPLAY_CREDITS_LEAD_LONGTEXT N_( "When the Up Next card appears if Cone does not know " \
    "where the credits start. A credits chapter, or where you went on to the next episode of the " \
    "show before, comes first. The card never shows before the last 8 minutes." )
#define AUTOPLAY_STILL_WATCHING_TEXT N_( "Ask if I'm still watching after 3 episodes" )
#define AUTOPLAY_STILL_WATCHING_LONGTEXT N_( "After 3 episodes in a row without a key press or " \
    "a click, the next episode waits paused until you answer." )

/* the values are rdupnext::Mode (player/rd_up_next_mode.hpp): 1 and 0 are the old switch's On
 * and Off, so a saved switch keeps its meaning; click mode is 3, a value the option never had */
static const int i_autoplay_next_list[] = { 1, 3, 0 };
static const char *const psz_autoplay_next_text[] =
    { N_( "Play the next episode" ), N_( "Show Up Next, I'll click" ), N_( "Do nothing" ) };
static const int i_autoplay_countdown_list[] = { 5, 10, 15 };
static const char *const psz_autoplay_countdown_text[] =
    { N_( "5 seconds" ), N_( "10 seconds" ), N_( "15 seconds" ) };
static const int i_autoplay_credits_lead_list[] = { 30, 60, 120 };
static const char *const psz_autoplay_credits_lead_text[] =
    { N_( "Last 30 s" ), N_( "Last 1 min" ), N_( "Last 2 min" ) };

static const char *const compositor_vlc[] = {
    "auto",
#ifdef _WIN32
    "dcomp",
    "platform",
    "win7",
#endif
#ifdef QT_HAS_WAYLAND_COMPOSITOR
    "wayland",
#endif
#ifdef QT_HAS_X11_COMPOSITOR
    "x11",
#endif
    "dummy"
};
static const char *const compositor_user[] = {
    N_("Automatic"),
#ifdef _WIN32
    "Direct Composition",
    "Platform Composition",
    "Windows 7",
#endif
#ifdef QT_HAS_WAYLAND_COMPOSITOR
    "Wayland",
#endif
#ifdef QT_HAS_X11_COMPOSITOR
    N_("X11"),
#endif
    N_("Dummy"),
};

/**********************************************************************/
vlc_module_begin ()
    set_shortname( "Qt" )
    set_description( N_("Qt interface") )
    set_subcategory( SUBCAT_INTERFACE_MAIN )
    set_capability( "interface", 151 )
    set_callbacks( OpenIntf, Close )

    add_shortcut("qt")

    add_bool( "qt-minimal-view", false, QT_MINIMAL_MODE_TEXT,
              nullptr )

    add_bool( "qt-system-tray", true, SYSTRAY_TEXT, SYSTRAY_LONGTEXT)

    add_integer( "qt-notification", NOTIFICATION_MINIMIZED,
                 NOTIFICATION_TEXT,
                 NOTIFICATION_LONGTEXT )
            change_integer_list( i_notification_list, psz_notification_list_text )
    /* redesign: Settings > Interface > Notifications and System Tray (S2-03) */
    add_integer_with_range( "qt-notification-duration", 4000, 1000, 10000,
                            NOTIFICATION_DURATION_TEXT, NOTIFICATION_DURATION_LONGTEXT )
    add_bool( "qt-system-notification", false, SYSTEM_NOTIFICATION_TEXT,
              SYSTEM_NOTIFICATION_LONGTEXT )

    add_bool( "qt-start-minimized", false, MINIMIZED_TEXT,
              MINIMIZED_LONGTEXT)
    add_bool( "qt-pause-minimized", false, QT_PAUSE_MINIMIZED_TEXT,
              QT_PAUSE_MINIMIZED_LONGTEXT )

    add_float_with_range( "qt-opacity", 1., 0.1, 1., OPACITY_TEXT,
                          OPACITY_LONGTEXT )
    add_float_with_range( "qt-fs-opacity", 0.8, 0.1, 1., OPACITY_FS_TEXT,
                          OPACITY_FS_LONGTEXT )

    //qt-interface-scale is stored in Qt config file
    //this option is here to force an initial scale factor at startup
    add_float_with_range( "qt-interface-scale", -1.0, 0.3, 3.0, INTERFACE_SCALE_TEXT,
                          nullptr )
        change_volatile()

    add_bool( "qt-video-autoresize", true, KEEPSIZE_TEXT,
              KEEPSIZE_LONGTEXT )
    /* redesign: Settings > Interface > Window (S2-02) */
    add_bool( "qt-remember-window", true, REMEMBER_WINDOW_TEXT,
              REMEMBER_WINDOW_LONGTEXT )
    add_bool( "qt-name-in-title", true, TITLE_TEXT,
              TITLE_LONGTEXT )
    add_bool( "qt-fs-controller", true, QT_FULLSCREEN_TEXT,
              nullptr )
    add_bool( "qt-fullscreen-close", false, FULLSCREEN_CLOSE_TEXT,
              FULLSCREEN_CLOSE_LONGTEXT )

    add_string("qt-compositor", "auto", QT_COMPOSITOR_TEXT, QT_COMPOSITOR_LONGTEXT)
            change_string_list(compositor_vlc, compositor_user)

    add_obsolete_bool( "qt-recentplay" )
    add_obsolete_string( "qt-recentplay-filter" )
    /* redesign: Settings > Privacy > History (S2-04) */
    add_string( "qt-history-filter", "", HISTORY_FILTER_TEXT, HISTORY_FILTER_LONGTEXT )
    add_obsolete_integer( "qt-continue" )

#ifdef UPDATE_CHECK
    add_bool( "qt-updates-notif", true, UPDATER_TEXT,
              UPDATER_LONGTEXT )
    add_integer_with_range( "qt-updates-days", 3, 0, 180,
              UPDATER_DAYS_TEXT, nullptr )
#endif
#ifdef VLC_BRAND_PUBLIC
    /* redesign: Cone never builds VLC's checker (configure.ac); it has its own notice */
    add_bool( "qt-cone-update-check", true, CONE_UPDATE_CHECK_TEXT,
              CONE_UPDATE_CHECK_LONGTEXT )
#endif

#ifdef QT_QML_DEBUG
    add_string( "qt-qmljsdebugger", NULL,
                QT_QML_DEBUG_TEXT, QT_QML_DEBUG_LONGTEXT )
#endif

#ifdef _WIN32
    add_bool( "qt-disable-volume-keys"             /* name */,
              true                                 /* default value */,
              QT_DISABLE_VOLUME_KEYS_TEXT          /* text */,
              QT_DISABLE_VOLUME_KEYS_LONGTEXT      /* longtext */)
#endif

    add_bool( "qt-titlebar",
#if defined(_WIN32) || defined(VLC_BRAND_PUBLIC)
              /* use CSD by default on windows; redesign: and in Cone on Linux too, whose top
               * bar holds the window buttons (redesign/LINUX_NOTES.md, Decisions (Sticky)) */
              false,
#else
              true                               /* but not on linux */,
#endif
              QT_CLIENT_SIDE_DECORATION_TEXT, QT_CLIENT_SIDE_DECORATION_LONGTEXT )

    add_bool( "qt-menubar", false, QT_MENUBAR_TEXT, QT_MENUBAR_LONGTEXT )

    add_bool( "qt-embedded-open", false, QT_NATIVEOPEN_TEXT,
               nullptr )

    add_bool( "qt-pin-controls", false, QT_PIN_CONTROLS_TEXT, QT_PIN_CONTROLS_LONGTEXT )

    /* redesign: Settings > Controls > Mouse (S2-05) */
    add_integer( "qt-video-double-click", 0, VIDEO_DOUBLE_CLICK_TEXT,
                 VIDEO_DOUBLE_CLICK_LONGTEXT )
            change_integer_list( i_video_double_click_list, psz_video_double_click_text )


    add_obsolete_bool( "qt-advanced-pref" ) /* since 4.0.0 */
    add_integer( "qt-initial-prefs-view", 0, INITIAL_PREFS_VIEW_TEXT, INITIAL_PREFS_VIEW_LONGTEXT )
        change_integer_range( 0, 2 )
        change_integer_list( initial_prefs_view_list, initial_prefs_view_list_texts )
    add_bool( "qt-error-dialogs", true, ERROR_TEXT,
              nullptr )

    add_obsolete_string( "qt-slider-colours")

    add_bool( "qt-privacy-ask", true, PRIVACY_TEXT, nullptr )
        change_private ()

    add_integer( "qt-fullscreen-screennumber", -1, FULLSCREEN_NUMBER_TEXT,
               FULLSCREEN_NUMBER_LONGTEXT )

    add_bool( "qt-autoload-extensions", true,
              QT_AUTOLOAD_EXTENSIONS_TEXT, QT_AUTOLOAD_EXTENSIONS_LONGTEXT )

    add_bool( "qt-bgcone", true, QT_BGCONE_TEXT, QT_BGCONE_LONGTEXT )
    add_bool( "qt-bgcone-expands", false, QT_BGCONE_EXPANDS_TEXT,
              QT_BGCONE_EXPANDS_LONGTEXT )

    add_bool( "qt-icon-change", true, ICONCHANGE_TEXT, ICONCHANGE_LONGTEXT )

    /* redesign: volume range 0 to 200% by default (Decision 7) */
    add_integer_with_range( "qt-max-volume", 200, 60, 300, VOLUME_MAX_TEXT, nullptr)

    /* redesign: the distance from an edge (dp) at which the fullscreen bars show (Player.qml);
     * Settings > Interface offers 16 / 40 / 96 */
    add_integer_with_range( "qt-fs-sensitivity", 40, 0, 4000, FULLSCREEN_CONTROL_PIXELS,
            FULLSCREEN_CONTROL_PIXELS_LONGTEXT)

    add_integer( "qt-auto-raise", MainCtx::RAISE_VIDEO, AUTORAISE_ON_PLAYBACK_TEXT,
                 AUTORAISE_ON_PLAYBACK_LONGTEXT )
            change_integer_list( i_raise_list, psz_raise_list_text )

    add_bool( "qt-smooth-scrolling", true, SMOOTH_SCROLLING_TEXT, SMOOTH_SCROLLING_LONGTEXT )

    add_bool( "qt-use-scroll-handler", true, SCROLL_HANDLER_TEXT, SCROLL_HANDLER_LONGTEXT )

    add_bool( "qt-verbose", false, VERBOSE_TEXT, VERBOSE_LONGTEXT )

    /* redesign: Settings > Audio > Loudness "Night mode" (S2-06), set by the page */
    add_string( "qt-night-mode-restore", "", NIGHT_MODE_RESTORE_TEXT, NIGHT_MODE_RESTORE_LONGTEXT )
        change_private()

    /* redesign: Settings > Recording > Casting (S2-10) */
    add_bool( "qt-cast-discovery", true, CAST_DISCOVERY_TEXT, CAST_DISCOVERY_LONGTEXT )

    /* redesign: Settings > Performance > Smooth Playback (S2-07) */
    add_integer( "qt-process-priority", 0, PROCESS_PRIORITY_TEXT, PROCESS_PRIORITY_LONGTEXT )
        change_integer_range( -2, 2 )
        change_integer_list( i_process_priority_list, psz_process_priority_text )

    add_bool( "qt-close-to-system-tray", false, HIDE_WINDOW_ON_CLOSE_TEXT, HIDE_WINDOW_ON_CLOSE_LONGTEXT )

    add_bool( "qt-backdrop-blur", true, BACKDROP_BLUR_FILTER_TEXT, BACKDROP_BLUR_FILTER_LONGTEXT )

    add_bool( "qt-pip-mode", true, PIP_MODE_TEXT, PIP_MODE_LONGTEXT )

    add_float_with_range( "qt-safe-area", 0, 0, 100.0, SAFE_AREA_TEXT, SAFE_AREA_LONGTEXT )

    add_string( "qt-accent-color", "default", ACCENT_COLOR_TEXT, ACCENT_COLOR_LONGTEXT )

    /* redesign: seek bar preview card (P2-04; Figma "Settings - playback": on) */
    add_bool( "qt-seek-thumbnails", true, SEEK_THUMBNAILS_TEXT, SEEK_THUMBNAILS_LONGTEXT )

    /* redesign: waveform seek bar (P6-06; the Playback tab's "Show Waveform on Seekbar": off) */
    add_bool( "qt-seek-waveform", false, SEEK_WAVEFORM_TEXT, SEEK_WAVEFORM_LONGTEXT )

    /* redesign: subtitle timeline seek bar (P3-16; the Playback tab's "Show Subtitle Timeline on
     * Seekbar", P4-35: off) */
    add_bool( "qt-seek-subtitle-timeline", false, SEEK_SUBTITLE_TIMELINE_TEXT,
              SEEK_SUBTITLE_TIMELINE_LONGTEXT )

    /* redesign: the last item of the queue pauses on its last frame (Cone's default), or stops
     * and the player goes back to the library (the vlc profile's default, like stock VLC) */
#ifdef VLC_BRAND_PUBLIC
    add_bool( "qt-end-pause", true, END_PAUSE_TEXT, END_PAUSE_LONGTEXT )
#else
    add_bool( "qt-end-pause", false, END_PAUSE_TEXT, END_PAUSE_LONGTEXT )
#endif

    /* Cone extra (Decision 71): when an episode ends, play the next one (Cone's default), show
     * Up Next and wait for a click, or do nothing (the vlc profile's default, like stock VLC);
     * UP_NEXT_PLAN.md 2.3. It was a switch (0 / 1) and, before 1.0, 0 Off / 1 Ask / 2 Always:
     * rdupnext::modeFromOption reads all of them */
#ifdef VLC_BRAND_PUBLIC
    add_integer( "qt-autoplay-next", 1, AUTOPLAY_NEXT_TEXT, AUTOPLAY_NEXT_LONGTEXT )
#else
    add_integer( "qt-autoplay-next", 0, AUTOPLAY_NEXT_TEXT, AUTOPLAY_NEXT_LONGTEXT )
#endif
        change_integer_list( i_autoplay_next_list, psz_autoplay_next_text )
    add_integer( "qt-autoplay-countdown", 10, AUTOPLAY_COUNTDOWN_TEXT, AUTOPLAY_COUNTDOWN_LONGTEXT )
        change_integer_list( i_autoplay_countdown_list, psz_autoplay_countdown_text )
    add_integer( "qt-autoplay-credits-lead", 60, AUTOPLAY_CREDITS_LEAD_TEXT,
                 AUTOPLAY_CREDITS_LEAD_LONGTEXT )
        change_integer_list( i_autoplay_credits_lead_list, psz_autoplay_credits_lead_text )
    add_bool( "qt-autoplay-still-watching", true, AUTOPLAY_STILL_WATCHING_TEXT,
              AUTOPLAY_STILL_WATCHING_LONGTEXT )

    cannot_unload_broken_library()

    add_submodule ()
        set_description( "Dialogs provider" )
        set_capability( "dialogs provider", 51 )

        set_callbacks( OpenDialogs, Close )

    add_submodule ()
        set_capability( "vout window", 0 )
        set_callback( WindowOpen )

#ifdef _WIN32
    add_submodule ()
        set_capability( "qt theme provider", 10 )
        set_callback( WindowsThemeProviderOpen )
        set_description( "Qt Windows theme" )
        add_shortcut("qt-themeprovider-windows")

    add_submodule ()
        add_shortcut( "QtWin32WindowEffects" )
        set_description( "Provides window effects on Windows." )
        set_capability( "qtwindoweffects", 10 )
        set_callback( QtWin32WindowEffectsOpen )
    add_submodule ()
        add_shortcut( "QtWin32CSDMenu" )
        set_description( "Provides csd menu on Windows." )
        set_capability( "qtcsdmenu", 10 )
        set_callback( QtWin32CSDMenuOpen )
#endif
    add_submodule()
        set_capability("qt theme provider", 1)
        set_description( "Qt basic system theme" )
        set_callback( SystemPaletteThemeProviderOpen )
        add_shortcut("qt-themeprovider-systempalette")
vlc_module_end ()

/*****************************************/

Q_DECLARE_METATYPE(QQmlError)

/* Ugly, but the Qt interface assumes single instance anyway */
static qt_intf_t* g_qtIntf = nullptr;
static vlc::threads::condition_variable wait_ready;
static vlc::threads::mutex lock;
static bool busy = false;
static enum {
    OPEN_STATE_INIT,
    OPEN_STATE_OPENED,
    OPEN_STATE_ERROR,
} open_state = OPEN_STATE_INIT;


enum CleanupReason {
    CLEANUP_ERROR,
    CLEANUP_APP_TERMINATED,
    CLEANUP_INTF_CLOSED
};

static inline void triggerQuit()
{
    QMetaObject::invokeMethod(qApp, []() {
            qApp->closeAllWindows();
            //at this point both UI and Vout have ended, stop Qt mainloop
            qApp->exit();
        }, Qt::QueuedConnection);
}

class Translator : public QTranslator
{
public:
    explicit Translator(QObject* parent) : QTranslator(parent) { }

    bool isEmpty() const override { return false; };

    QString translate(const char *context,
                      const char *sourceText,
                      const char *disambiguation = nullptr,
                      int n = -1) const override
    {
        Q_UNUSED(context);

        const char* text = (n >= 0 && disambiguation != nullptr) ? vlc_ngettext(sourceText, disambiguation, n)
                                                                 : vlc_gettext(sourceText);

        assert(text);
        return QString::fromUtf8(text);
    }
};

/*****************************************************************************
 * Module callbacks
 *****************************************************************************/

static void *Thread( void * );
static void *ThreadCleanup( qt_intf_t *p_intf, CleanupReason cleanupReason );

#ifdef Q_OS_MAC
#ifdef __APPLE__
/* redesign (macOS, issue #69): Finder opens files (double-click, Open With, a file dropped on
 * the Dock icon) with an "open documents" Apple event, not on the command line; Qt turns it
 * into QEvent::FileOpen on the application, at the start (before the interface exists, so the
 * filter is installed right after the QApplication) as when Cone already runs. VLC's own
 * macOS interface handles these, the Qt interface did not: the file was ignored. The files of
 * one event batch (several selected in Finder arrive one by one) go to the play queue
 * together and the first one plays, as the command line does. */
class MacFileOpenFilter : public QObject
{
public:
    MacFileOpenFilter(qt_intf_t* intf, QObject* parent)
        : QObject(parent)
        , m_intf(intf)
    {
        msg_Dbg(m_intf, "macOS: listening for files opened from Finder");
        m_batch.setSingleShot(true);
        m_batch.setInterval(150);
        connect(&m_batch, &QTimer::timeout, this, &MacFileOpenFilter::flush);
    }

protected:
    bool eventFilter(QObject* watched, QEvent* event) override
    {
        if (event->type() != QEvent::FileOpen)
            return QObject::eventFilter(watched, event);

        const auto* open = static_cast<QFileOpenEvent*>(event);
        QUrl url = open->url();
        if (!url.isValid() || url.isEmpty())
            url = QUrl::fromLocalFile(open->file());
        // a file already waiting is not added twice (a start's file can come through Cone's own
        // handler, bin/darwinvlc.m, and AppKit's delivery to Qt)
        const QString mrl = url.toString(QUrl::FullyEncoded);
        if (url.isValid() && !url.isEmpty() && !m_urls.contains(mrl))
        {
            msg_Dbg(m_intf, "macOS: open %s from Finder", qtu(url.toString()));
            m_urls.append(mrl);
            m_batch.start();
        }
        return true;
    }

private:
    void flush()
    {
        if (m_urls.isEmpty())
            return;
        // a start from Finder: the files wait until the interface is open (its window and video
        // surface made), as the command line's files do (libvlc_InternalPlay after the open).
        // Started as soon as MainCtx existed, playback raced the video window: on the Intel runner
        // the video output stalled at its start (build-macos run 29)
        bool open;
        {
            vlc::threads::mutex_locker locker(lock);
            open = (open_state == OPEN_STATE_OPENED);
        }
        if (!open || !m_intf->p_mainPlaylistController)
        {
            m_batch.start();
            return;
        }
        QVector<vlc::playlist::Media> medias;
        for (const QString& mrl : std::as_const(m_urls))
            medias.push_back(vlc::playlist::Media{ mrl, QString {} });
        m_urls.clear();
        m_intf->p_mainPlaylistController->append(medias, true);
    }

    qt_intf_t* const m_intf;
    QStringList m_urls;
    QTimer m_batch;
};
#endif

/* Used to abort the app.exec() on OSX after libvlc_Quit is called */
#include <CoreFoundation/CFRunLoop.h>
#endif

/* Open Interface */
static int OpenInternal( qt_intf_t *p_intf )
{
#ifndef X_DISPLAY_MISSING
    if (!vlc_xlib_init(&p_intf->obj))
        return VLC_EGENERIC;
#endif

#if (_POSIX_SPAWN >= 0) && !defined(__APPLE__)
    /* Check if QApplication works */
    /* Note: Disabled on iOS/tvOS/visionOS as process spawning is not allowed.
     * redesign (macOS, issue #69): also not on macOS. The check program sits in the app bundle
     * (Contents/MacOS), so its QApplication checks in with LaunchServices as the app itself and
     * takes the "open documents" request of a start from Finder, then exits with it: the file
     * never reached Cone (build-macos runs 18 to 31; a minimal Cocoa app gets it). A Mac app that
     * LaunchServices starts always has the window server, and the bundle ships its own Qt. */
    char *path = config_GetSysPath(VLC_PKG_LIBEXEC_DIR, "vlc-qt-check");
    if (unlikely(path == NULL))
        return VLC_ENOMEM;

    char *argv[] = { path, NULL };
    pid_t pid;

    int val = posix_spawn(&pid, path, NULL, NULL, argv, environ);
    free(path);
    if (val)
        return VLC_ENOMEM;

    int status;
    while (waitpid(pid, &status, 0) == -1);

    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
    {
        msg_Dbg(p_intf, "Qt check failed (%d). Skipping.", status);
        return VLC_EGENERIC;
    }
#endif

    /* Get the playlist before the lock to avoid a lock-order-inversion */
    vlc_playlist_t *playlist = vlc_intf_GetMainPlaylist(p_intf->intf);

    vlc::threads::mutex_locker locker (lock);
    if (busy || open_state == OPEN_STATE_ERROR)
    {
        if (busy)
            msg_Err (p_intf, "cannot start Qt multiple times");
        return VLC_EGENERIC;
    }

    p_intf->p_mi = NULL;

    /* set up the playlist to work on */
    p_intf->p_playlist = playlist;
    p_intf->p_player = vlc_playlist_GetPlayer( p_intf->p_playlist );

    /* redesign: a saved Subtitle Duration Factor is reset before VLC can start playback below
     * (the first video output would start the "subsdelay" filter from the settings) */
    RdEffects::resetSavedSubtitleDurationFactor(p_intf);

    /* */
#ifdef Q_OS_MAC
    /* Run mainloop on the main thread as Cocoa requires */
    CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopDefaultMode, ^{
        Thread(static_cast<void*>(p_intf));
        vlc_sem_post(&p_intf->wait_quit);
    });
    CFRunLoopWakeUp(CFRunLoopGetMain());
#else
    if( vlc_clone( &p_intf->thread, Thread, p_intf ) )
    {
        return VLC_ENOMEM;
    }
#endif

    /* Wait for the interface to be ready. This prevents the main
     * LibVLC thread from starting video playback before we can create
     * an embedded video window. */
    while (open_state == OPEN_STATE_INIT)
        wait_ready.wait(lock);

    if (open_state == OPEN_STATE_ERROR)
    {
#ifndef Q_OS_MAC
        vlc_join (p_intf->thread, NULL);
#endif
        return VLC_EGENERIC;
    }

    busy = true;
    return VLC_SUCCESS;
}


static void CloseInternal( qt_intf_t *p_intf )
{
    /* And quit */
    msg_Dbg( p_intf, "requesting exit..." );

    triggerQuit();

    msg_Dbg( p_intf, "waiting for UI thread..." );
#ifndef Q_OS_MAC
    vlc_join (p_intf->thread, NULL);
#else
    vlc_sem_wait(&p_intf->wait_quit);
#endif


    //mutex scope
    {
        vlc::threads::mutex_locker locker (lock);
        assert (busy);
        assert (open_state == OPEN_STATE_INIT);
        busy = false;
    }
    vlc_LogDestroy(p_intf->obj.logger);
    vlc_object_delete(p_intf);
}


/* Open Qt interface */
static int OpenIntfCommon( vlc_object_t *p_this, bool dialogProvider )
{
    auto intfThread = reinterpret_cast<intf_thread_t*>(p_this);
    libvlc_int_t *libvlc = vlc_object_instance( p_this );

    /* Ensure initialization of objects in qt_intf_t. */
    auto p_intf = vlc_object_create<qt_intf_t>( libvlc );
    if (!p_intf)
        return VLC_ENOMEM;
    p_intf->obj.logger = vlc_LogHeaderCreate(libvlc->obj.logger, "qt");
    if (!p_intf->obj.logger)
    {
        vlc_object_delete(p_intf);
        return VLC_EGENERIC;
    }
    vlc_sem_init(&p_intf->wait_quit, 0);
    p_intf->intf = intfThread;
    p_intf->b_isDialogProvider = dialogProvider;
    p_intf->isShuttingDown = false;
    p_intf->refCount = 1;

    int ret = OpenInternal(p_intf);
    if (ret != VLC_SUCCESS)
    {
        vlc_LogDestroy(p_intf->obj.logger);
        vlc_object_delete(p_intf);
        return VLC_EGENERIC;
    }
    intfThread->pf_show_dialog = p_intf->pf_show_dialog;
    intfThread->p_sys = reinterpret_cast<intf_sys_t*>(p_intf);

    //mutex scope
    {
        vlc::threads::mutex_locker locker (lock);
        g_qtIntf = p_intf;
    }
    return VLC_SUCCESS;
}

static int OpenIntf( vlc_object_t *p_this )
{
    return OpenIntfCommon(p_this, false);
}

/* Open Dialog Provider */
static int OpenDialogs( vlc_object_t *p_this )
{
    return OpenIntfCommon(p_this, false);
}

/* close interface */
static void Close( vlc_object_t *p_this )
{
    intf_thread_t* intfThread = (intf_thread_t*)(p_this);
    auto p_intf = reinterpret_cast<qt_intf_t*>(intfThread->p_sys);
    if (p_intf)
    {
        QuitWatchdog::interfaceClosing(p_intf);
        // redesign: the interface closes at quit only (video windows are not interfaces)
        QuitWatchdog::armWithoutSaving(p_intf);

        //cleanup the interface
        QMetaObject::invokeMethod( p_intf->p_mi, [p_intf] () {
            // redesign: a quit that started outside the interface (vlc://quit, play-and-exit)
            QuitWatchdog::discardForQuit();
            ThreadCleanup(p_intf, CLEANUP_INTF_CLOSED);
        }, Qt::BlockingQueuedConnection);

        bool shutdown = false;
        //mutex scope
        {
            vlc::threads::mutex_locker locker(lock);
            assert(g_qtIntf == p_intf);
            p_intf->refCount -= 1;
            if (p_intf->refCount == 0)
            {
                shutdown = true;
                g_qtIntf = nullptr;
            }
            else
                p_intf->isShuttingDown = true;
        }

        if (shutdown)
            CloseInternal(p_intf);
    }
}

static inline void registerMetaTypes()
{
    qRegisterMetaType<size_t>();
    qRegisterMetaType<ssize_t>();
    qRegisterMetaType<vlc_tick_t>();

    qRegisterMetaType<VLCTime>();
    qRegisterMetaType<VLCDuration>();
    qRegisterMetaType<QList<TimedText>>("QList<TimedText>");
    qRegisterMetaType<SharedInputItem>();
    qRegisterMetaType<NetworkTreeItem>();
    qRegisterMetaType<Playlist>();
    qRegisterMetaType<PlaylistItem>();
    qRegisterMetaType<DialogId>();
    qRegisterMetaType<MLItemId>();
    qRegisterMetaType<QVector<MLItemId>>();
    qRegisterMetaType<QList<QQmlError>>();
    qRegisterMetaType<VLCDialog::QuestionType>();
}

static void *Thread( void *obj )
{
    qt_intf_t *p_intf = (qt_intf_t *)obj;

    auto vlcQtMessageHandler = VlcQtMessageHandlerRegisterer{VLC_OBJECT(p_intf)};

#if defined(VLC_BRAND_PUBLIC) && !defined(_WIN32)
    /* redesign (brand layer): Cone's own window class on X11, the name of its desktop file */
    char vlc_name[] = BRAND_DESKTOP_FILE; /* for WM_CLASS */
#else
    char vlc_name[] = "vlc"; /* for WM_CLASS */
#endif
    char *argv[3] = { nullptr };
    int argc = 0;

#if !defined(__APPLE__)
    vlc_thread_set_name("vlc-qt");
#endif

    auto argvReleaser = vlc::wrap_carray<char*>(argv, [](char* ptr[]) {
        for ( int i = 0; ptr[i] != nullptr; ++i )
            free(ptr[i]);
    });
    argv[argc++] = strdup(vlc_name);

#ifdef QT_QML_DEBUG
    char* qmlJsDebugOpt = var_InheritString(p_intf, "qt-qmljsdebugger");
    if (qmlJsDebugOpt)
    {
        msg_Dbg(p_intf, "option qt-qmljsdebugger is %s", qmlJsDebugOpt);
        char* psz_debug_opt;
        if (asprintf(&psz_debug_opt, "-qmljsdebugger=%s", qmlJsDebugOpt) < 0)
        {
            free(qmlJsDebugOpt);
            return NULL;
        }
        argv[argc++] = psz_debug_opt;
        free(qmlJsDebugOpt);
    }
#endif
    argv[argc] = NULL;

    //qml modules are always statically linked
    Q_INIT_RESOURCE( dialogs_assets );
    Q_INIT_RESOURCE( maininterface_assets );
    Q_INIT_RESOURCE( menus_assets );
    Q_INIT_RESOURCE( maininterface_assets );
    Q_INIT_RESOURCE( medialibrary_assets );
    Q_INIT_RESOURCE( network_assets );
    Q_INIT_RESOURCE( player_assets );
    Q_INIT_RESOURCE( playercontrols_assets );
    Q_INIT_RESOURCE( playlist_assets );
    Q_INIT_RESOURCE( style_assets );
    Q_INIT_RESOURCE( util_assets );
    Q_INIT_RESOURCE( widgets_assets );

#ifdef QT_USE_QMLCACHEGEN
    Q_INIT_RESOURCE( dialogs_cachegen );
    Q_INIT_RESOURCE( maininterface_cachegen );
    Q_INIT_RESOURCE( menus_cachegen );
    Q_INIT_RESOURCE( maininterface_cachegen );
    Q_INIT_RESOURCE( medialibrary_cachegen );
    Q_INIT_RESOURCE( network_cachegen );
    Q_INIT_RESOURCE( player_cachegen );
    Q_INIT_RESOURCE( playercontrols_cachegen );
    Q_INIT_RESOURCE( playlist_cachegen );
    Q_INIT_RESOURCE( style_cachegen );
    Q_INIT_RESOURCE( util_cachegen );
    Q_INIT_RESOURCE( widgets_cachegen );
#endif

#ifdef QT_STATIC
    Q_INIT_RESOURCE( assets );
#ifdef _WIN32
    Q_INIT_RESOURCE( windows );
#endif
    Q_INIT_RESOURCE( shaders );

    // Qt Widgets uses shaders with RHI, which is
    // enabled with `QT_WIDGETS_RHI`. Currently the
    // shaders are pre-baked, so we don't need to
    // require Qt shader tools when building qtbase.
    Q_INIT_RESOURCE( gui_shaders );

    // NOTE:  Qt declarative 6.8.0 initializes scenegraph_shaders,
    //        but not scenegraph_curve_shaders. Curve shaders
    //        are used in particular cases even when curve
    //        rendering is not explicitly enabled, this was
    //        observed with underlined text on Windows which lead
    //        access violation in the scene graph thread.
    Q_INIT_RESOURCE( scenegraph_curve_shaders );

    Q_INIT_RESOURCE( qmake_QtQml );
    Q_INIT_RESOURCE( qmake_QtQml_Models );
    Q_INIT_RESOURCE( qmake_QtQml_WorkerScript );
    Q_INIT_RESOURCE( qmake_QtQuick );
    Q_INIT_RESOURCE( qmake_QtQuick_Window );
    Q_INIT_RESOURCE( qmake_QtQuick_Controls );
    Q_INIT_RESOURCE( qmake_QtQuick_Controls_impl );
    Q_INIT_RESOURCE( qmake_QtQuick_Controls_Basic );
    Q_INIT_RESOURCE( qmake_QtQuick_Controls_Basic_impl );
    Q_INIT_RESOURCE( qmake_QtQuick_Layouts );
    Q_INIT_RESOURCE( qmake_QtQuick_Templates );

    Q_INIT_RESOURCE( QuickControls2Basic_raw_qml_0 );
    Q_INIT_RESOURCE( qtquickcontrols2basicstyle );

    // Q_INIT_RESOURCE( qtquickshapes_shaders );
#endif

    auto compositor = var_InheritString(p_intf, "qt-compositor");
    vlc::CompositorFactory compositorFactory(p_intf, compositor);
    free(compositor);

    // at the moment, the vout is created in another thread than the rendering thread
    QApplication::setAttribute( Qt::AA_DontCheckOpenGLContextThreadAffinity );
    QQuickWindow::setDefaultAlphaBuffer(true);

    /* Start the QApplication here */
    QApplication app( argc, argv );
    app.setProperty("initialStyle", app.style()->name());
#ifdef __APPLE__
    // as early as possible: a start from Finder delivers its file before the interface exists
    // (build-macos run 17: installed after the main interface, the file of the start was lost)
    if( !p_intf->b_isDialogProvider )
        app.installEventFilter(new MacFileOpenFilter(p_intf, &app));
#endif

    {
        // Install custom translator:
        const auto translator = new Translator(&app);
        const auto ret = QCoreApplication::installTranslator(translator);
        assert(ret);
    }

    /* Ctrl+Q, or more specifically Command+Q on MacOS is going
     * through the NSApplication/NSApplicationDelegate selector
     * applicationShouldTerminate:, which is catched by Qt and
     * trigger termination of the app.exec() runloop.
     * We don't want to quit right now and instead trigger
     * libvlc_Quit() to unload the interface from Close and avoid
     * racing the window by removing the eventloop before it's
     * destroyed. */
    class QuitSpy : public QObject
    {
        qt_intf_t *m_intf;
    public:
        QuitSpy(QObject *parent, qt_intf_t *intf)
             : QObject(parent), m_intf(intf)
        {
            qGuiApp->installEventFilter(this);
        }
        bool eventFilter(QObject *o, QEvent *e) override
        {
            (void)o;
            if (e->type() == QEvent::Quit)
            {
             DialogsProvider::getInstance(m_intf)->quit();
                return true;
            }
            return false;
        }
    };
    QuitSpy quitSpy(&app, p_intf);

    registerMetaTypes();

    //app.setAttribute(Qt::AA_DontCreateNativeWidgetSiblings);

    /* Set application direction to locale direction,
     * necessary for  RTL locales */
    app.setLayoutDirection(QLocale().textDirection());

    /* All the settings are in the .conf/.ini style */
#ifdef _WIN32
    char *cConfigDir = config_GetUserDir( VLC_CONFIG_DIR );
    if (likely(cConfigDir != nullptr))
    {
        QString configDir = cConfigDir;
        free( cConfigDir );
        /* redesign (brand layer): the app's own folder ("vlc" or "Cone") */
        if( configDir.endsWith( "\\" BRAND_CONFIG_DIR ) )
            configDir.chop( sizeof( BRAND_CONFIG_DIR ) ); /* the app dir is added again by QSettings */
        QSettings::setPath( QSettings::IniFormat, QSettings::UserScope, configDir );
    }
#endif

    p_intf->mainSettings = new QSettings(
#ifdef _WIN32
            QSettings::IniFormat,
#else
            QSettings::NativeFormat,
#endif
            QSettings::UserScope, BRAND_CONFIG_DIR, "vlc-qt-interface" );

#if !defined(_WIN32) && !defined(__APPLE__)
    /* redesign (P8-03): the interface language chosen in Settings > General, as Windows reads
     * it from the registry when VLC starts (bin/winvlc.c). gettext takes LANGUAGE over the
     * system locale (unless the locale is "C"); set here, before the interface translates its
     * first text. It replaces a LANGUAGE the desktop set (Ubuntu sets one for every app). */
    {
        const QByteArray language =
                p_intf->mainSettings->value( "Interface/language" ).toString().toUtf8();
        if( !language.isEmpty() && language != "auto" )
            qputenv( "LANGUAGE", language );
    }
#endif

    // It is guaranteed that the returned format is supported, if a format is returned.
    static const auto createCompatibleOpenGLFormat = []() -> std::optional<QSurfaceFormat> {
        QOpenGLContext defaultCtx;

        QSurfaceFormat defaultFormat = defaultCtx.format();

        /// <QSGDefaultContext::defaultSurfaceFormat()>
        /// This is copied from `QSGDefaultContext::defaultSurfaceFormat()`, since
        /// it is not public. The default `QSurfaceFormat::defaultFormat()` that is
        /// provided by Qt Gui naturally does not consider the default format of
        /// Qt Quick:
        // These depend solely on the env.vars., not QQuickGraphicsConfiguration
        // since that does not have a flag that maps 100% to QSG_NO_xx_BUFFER.
        static bool useDepth = qEnvironmentVariableIsEmpty("QSG_NO_DEPTH_BUFFER");
        static bool useStencil = qEnvironmentVariableIsEmpty("QSG_NO_STENCIL_BUFFER");
        static bool enableDebug = qEnvironmentVariableIsSet("QSG_OPENGL_DEBUG");
        static bool disableVSync = qEnvironmentVariableIsSet("QSG_NO_VSYNC");
        if (useDepth && defaultFormat.depthBufferSize() == -1)
            defaultFormat.setDepthBufferSize(24);
        else if (!useDepth)
            defaultFormat.setDepthBufferSize(0);
        if (useStencil && defaultFormat.stencilBufferSize() == -1)
            defaultFormat.setStencilBufferSize(8);
        else if (!useStencil)
            defaultFormat.setStencilBufferSize(0);
        if (enableDebug)
            defaultFormat.setOption(QSurfaceFormat::DebugContext);
        if (QQuickWindow::hasDefaultAlphaBuffer())
            defaultFormat.setAlphaBufferSize(8);
        defaultFormat.setSwapBehavior(QSurfaceFormat::DoubleBuffer);
        if (disableVSync) // swapInterval defaults to 1, it has no -1 special value
            defaultFormat.setSwapInterval(0);
        /// </QSGDefaultContext::defaultSurfaceFormat()>

        defaultCtx.setFormat(defaultFormat);

        // This is really unnecessary to check, since Qt should not be using unavailable contexts, but nevertheless.
        if (Q_UNLIKELY(!defaultCtx.create()))
            return std::nullopt;

        const QSurfaceFormat format = defaultCtx.format();

        if (format.majorVersion() >= 3) // We need OpenGL (ES) 3.0 since our shaders use `textureSize()`.
            return format;

        QSurfaceFormat compatibleFormat = format;
        compatibleFormat.setMajorVersion(3);
        compatibleFormat.setMinorVersion(0);

        // OpenGL ES does not have core/compatibility profiles:
        if (compatibleFormat.renderableType() == QSurfaceFormat::OpenGL)
            compatibleFormat.setProfile(QSurfaceFormat::CoreProfile);

        QOpenGLContext ctx;
        ctx.setFormat(compatibleFormat);

        if (!ctx.create() || ctx.format().majorVersion() < 3)
        {
            qCritical() << "OpenGL (ES) 3.0 context creation failed.";
            return std::nullopt;
        }
        else
        {
            return compatibleFormat;
        }
    };

#ifdef RHI_HEADER_AVAILABLE
    // NOTE: Qt Quick does not have a cross-API RHI fallback procedure (as of Qt 6.7.1).
    //       We have to manually pick a graphics api here, since the default graphics
    //       api (Direct3D 11.2) may not be supported.
    static const auto probeRhi = []() -> QPair<QSGRendererInterface::GraphicsApi,
                                               bool /* software through rhi, such as d3d warp */> {
#if defined(_WIN32)
        // TODO: Investigate if we should use D3D12. Currently it is not the default by
        //       Qt (as of Qt 6.8), and is not as battle tested as the default D3D11.
#ifndef NDEBUG
        const bool d3d11SdkLayersAvailable = []() {
            std::unique_ptr<std::remove_pointer_t<HMODULE>, BOOL WINAPI (*)(HMODULE)>
                d3d11sdklayerslib(::LoadLibraryEx(TEXT("d3d11_1sdklayers.dll"), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32), ::FreeLibrary);

            if (d3d11sdklayerslib)
                return true;
            else
                return false;
        }();
#endif

        {
            QRhiD3D11InitParams params;
#ifndef NDEBUG
            if (d3d11SdkLayersAvailable)
                params.enableDebugLayer = true;
#endif
            if (QRhi::probe(QRhi::D3D11, &params))
            {
                return {QSGRendererInterface::Direct3D11, false};
            }
        }
#endif

        if (const std::optional<QSurfaceFormat> format = createCompatibleOpenGLFormat())
        {
            QRhiGles2InitParams params;
            QOffscreenSurface *surface = nullptr; // This is needed to not use explicit cast.

            params.format = *format;

            // Caller takes the ownership of the created fallback surface:
            const auto initializeFallbackSurface = [&params, &surface, &format]() {
                // Due to offscreen surface involvement, this has to be done in the
                // gui thread only:
                surface = new QOffscreenSurface;
                params.fallbackSurface = surface;
                surface->setFormat(*format);
                surface->create();
                assert(surface->isValid()); // The provided format is guaranteed to be valid (see `createCompatibleOpenGLFormat()`).
            };

            const auto isGuiThread = QThread::currentThread() == qApp->thread();

            if (isGuiThread)
                initializeFallbackSurface();
            else
                QMetaObject::invokeMethod(qApp, initializeFallbackSurface, Qt::BlockingQueuedConnection);

            const bool probe = QRhi::probe(QRhi::OpenGLES2, &params);

            if (isGuiThread)
                delete surface;
            else
                surface->deleteLater(); // No need to be blocking.

            if (probe)
            {
                QSurfaceFormat::setDefaultFormat(*format);
                return {QSGRendererInterface::OpenGL, false};
            }
        }

        // TODO: Investigate if using Vulkan makes sense on Windows.
        // TODO: Investigate if it makes sense to try D3D12 when probing D3D11 failed.

#if defined(_WIN32)
        {
            // D3D11 Warp:

            // `QRhi::probe()` does not accept rhi flags, but we can use `QRhi::create()`
            // to see if DirectX Warp would be functional. This is essentially the same
            // as what `::probe()` does, at least for DirectX:
            QRhiD3D11InitParams params;
#ifndef NDEBUG
            if (d3d11SdkLayersAvailable)
                params.enableDebugLayer = true;
#endif
            QRhi *rhi = QRhi::create(QRhi::D3D11, &params, QRhi::PreferSoftwareRenderer);
            if (rhi)
            {
                delete rhi;
                return {QSGRendererInterface::Direct3D11, true};
            }
        }
#endif

        // Qt's own software renderer, it can not display shader effects and is very
        // primitive. Used as last resort:
        return {QSGRendererInterface::Software, false};
    };

    static const char* const asyncRhiProbeCompletedProperty = "asyncRhiProbeCompleted";
    // NOTE: `QSettings` accepts `QAnyStringView` starting from Qt 6.4, use `QLatin1String(View)`:
    static constexpr QLatin1String graphicsApiKey {"graphics-api"};
    static constexpr QLatin1String graphicsApiRhiSoftwareKey {"graphics-api-rhi-software"};
    if (qEnvironmentVariableIsEmpty("QSG_RHI_BACKEND") &&
        qEnvironmentVariableIsEmpty("QT_QUICK_BACKEND") &&
        !uint(qEnvironmentVariableIntValue("QSG_RHI_PREFER_SOFTWARE_RENDERER")))
    {
        const auto enableRhiSoftwareRenderer = []() {
            // We could use `QQuickGraphicsConfiguration::setPreferSoftwareDevice()`, but this
            // is more convenient. We do not need to check if it is already explicitly set by
            // the user, because that is already done above.
            qWarning() << "Qt RHI can not use hardware acceleration, software renderer (such "
                          "as D3D Warp) through rhi is going to be used.";
            qputenv("QSG_RHI_PREFER_SOFTWARE_RENDERER", QByteArrayLiteral("1"));
        };

        const QVariant graphicsApiValue = p_intf->mainSettings->value(graphicsApiKey);
        // settings value can be string (ini file), do not use `typeId()`:
        if (graphicsApiValue.isValid() && Q_LIKELY(graphicsApiValue.canConvert<int>()))
        {

            //some part of the probing needs to be executed on the GUI thread and some part will be ran in a background thread,
            //so we defer the execution of this once the app is started. We can't start the task directly as qApp isn't set yet
            //and there are scenarios where the main loop will never be run.
            // redesign: graphicsApiValue and enableRhiSoftwareRenderer by value: this runs from the
            // event loop, after this block has ended (ASan: stack-use-after-scope at every start
            // after the first; redesign/upstream/qt-rhi-probe-stale-read.md)
            QMetaObject::invokeMethod(&app, [&, graphicsApiValue, enableRhiSoftwareRenderer](){
                // A cached (by then) valid graphics api is found, use it:
                QQuickWindow::setGraphicsApi(static_cast<QSGRendererInterface::GraphicsApi>(graphicsApiValue.value<int>()));
                if (p_intf->mainSettings->value(graphicsApiRhiSoftwareKey).value<bool>())
                    enableRhiSoftwareRenderer();

                // Asynchronous re-probe to see if the cached graphics api is still applicable.
                // If not, QQuickWindow is going to emit scene graph error, and the application is
                // likely going to terminate. However, when the user starts the application again
                // there will not be an error thanks to this. We can not prevent the error, as
                // it is decided to not make compositor initializaation wait to not reduce the startup
                // speed. Startup time is defined as the time it takes to start playing the initial
                // item. Currently the player waits for the interface, and QQuickWindow initialization
                // is therefore not enforced to be synchronous (`QWindow::setVisible(true)` which
                // initializes the scene graph thus rhi is asynchronous).

                class RhiProbeTask : public AsyncTask<QPair<QSGRendererInterface::GraphicsApi, bool>>
                {
                public:
                    RhiProbeTask() = default;

                    QPair<QSGRendererInterface::GraphicsApi, bool> execute() override
                    {
                        return probeRhi();
                    }

                    //prevent the main loop (qApp) from exiting until the task is complete
                    //the lock is taken on RhiProbeTask creation which occurs in the main loop
                    QEventLoopLocker m_applocker;
                };

                const auto rhiProbeTask = QPointer(new RhiProbeTask);
                QObject::connect(rhiProbeTask, &BaseAsyncTask::result, qApp, [rhiProbeTask, settings = QPointer(p_intf->mainSettings)]() {
                    // We can not use `QQuickWindow::setGraphicsApi()` here, as QQuickWindow
                    // may have already tried to initialize the scene graph hence rhi. If the
                    // cached graphics api is not optimal or not available anymore, the next
                    // startup will use the refreshed value. That's the best we can do here
                    // without forcing QQuickWindow to wait (hence delaying startup).
                    assert(settings);
                    const QPair<QSGRendererInterface::GraphicsApi, bool> rhiResult = rhiProbeTask->takeResult();
                    settings->setValue(graphicsApiKey, static_cast<int>(rhiResult.first));
                    settings->setValue(graphicsApiRhiSoftwareKey, rhiResult.second);
                    settings->sync();
                    qApp->setProperty(asyncRhiProbeCompletedProperty, true);
                    qDebug() << "Asynchronous rhi re-probe completed. Graphics api (QSGRendererInterface::GraphicsApi):"
                             << rhiResult.first
                             << "Prefer software renderer:"
                             << rhiResult.second;
                    rhiProbeTask->abandon();
                }, Qt::QueuedConnection);

                const auto globalThreadPool = QThreadPool::globalInstance();
                assert(globalThreadPool);

                if (graphicsApiValue.toInt() == QSGRendererInterface::OpenGL)
                {
                    // Due to asynchronous probing, we need to set the default
                    // format before the main interface window's (`::create()`)
                    // is called. Since previous probe result succeeded with
                    // OpenGL and required version, we can assume that the there
                    // will be again a compatible OpenGL format, rather than
                    // storing and re-using the version (considering that it
                    // takes negligible time to re-create the compatible format):
                    if (const auto format = createCompatibleOpenGLFormat()) /* [[likely]] */
                        QSurfaceFormat::setDefaultFormat(*format);
                }

                rhiProbeTask->start(*globalThreadPool, -1);
            }, Qt::QueuedConnection);
        }
        else
        {
            const auto rhiResult = probeRhi();
            if (rhiResult.second)
                enableRhiSoftwareRenderer();

            const QSGRendererInterface::GraphicsApi graphicsApi = rhiResult.first;
            QQuickWindow::setGraphicsApi(graphicsApi);
            p_intf->mainSettings->setValue(graphicsApiKey, static_cast<int>(graphicsApi));
            p_intf->mainSettings->sync();
        }
    }
#else
    if (qEnvironmentVariable("QT_QUICK_BACKEND", QStringLiteral("rhi")) == QLatin1String("rhi"))
    {
        if (QQuickWindow::graphicsApi() == QSGRendererInterface::OpenGL)
        {
            // At least set the default format without RHI probing if RHI headers are not available:
            if (std::optional<QSurfaceFormat> format = createCompatibleOpenGLFormat())
            {
                QSurfaceFormat::setDefaultFormat(*format);
            }
            else
            {
                qCritical() << "Falling back to software mode...";
                QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
            }
        }
    }
#endif

    /* the display name ends every window title */
    app.setApplicationDisplayName( qtr( BRAND_NAME ) );
    app.setApplicationVersion( QString::fromUtf8(VERSION_MESSAGE) );

    app.setWindowIcon( brand::windowIcon( p_intf ) );

    app.setDesktopFileName( BRAND_DESKTOP_FILE );
#if defined(VLC_BRAND_PUBLIC) && !defined(_WIN32)
    /* redesign (brand layer): Qt's own caches (QML, graphics pipelines) in Cone's cache folder
     * (~/.cache/Cone), not VLC's ~/.cache/vlc; the settings name their folder themselves */
    app.setApplicationName( BRAND_CONFIG_DIR );
#endif

    loadRedesignFonts( app );

    DialogErrorModel::getInstance( p_intf );
    VLCDialogModel::getInstance( p_intf );

    /* Initialize the Dialog Provider and the Main Input Manager */
    DialogsProvider::getInstance( p_intf );
    p_intf->p_mainPlayerController = new PlayerController(p_intf);
    p_intf->p_mainPlaylistController = new vlc::playlist::PlaylistController(p_intf->p_playlist);

    std::optional playlistModelRecoveryAgent = std::unique_ptr<ModelRecoveryAgent>();
    QMetaObject::invokeMethod(&app, [&playlistModelRecoveryAgent, settings = QPointer(p_intf->mainSettings), mpc = QPointer(p_intf->p_mainPlaylistController)]() {
        if (Q_UNLIKELY(!playlistModelRecoveryAgent)) // std::optional is nullopt, reset() was already called
            return;
        if (Q_UNLIKELY(!settings || !mpc))
            return;
        try {
            auto agent = std::make_unique<ModelRecoveryAgent>(settings.get(),
                                                              QStringLiteral("Playlist"),
                                                              mpc.get());
            // redesign: a quit while the restore question was open dropped the agent already
            // (QuitWatchdog::setDiscardOnQuit): nothing was answered, the recovery data stays
            // for the next start, which asks again
            if (!playlistModelRecoveryAgent)
            {
                agent->keepForNextStart();
                return;
            }
            playlistModelRecoveryAgent = std::move(agent);
        } catch (...){ }
    }, Qt::QueuedConnection);
#ifdef VLC_BRAND_PUBLIC
    // redesign: a quit drops the queue's crash recovery at once (QuitWatchdog::setDiscardOnQuit):
    // a quit the watchdog ends must not offer "restore the playlist" at the next start
    QuitWatchdog::setDiscardOnQuit([&playlistModelRecoveryAgent]() {
        playlistModelRecoveryAgent.reset();
    });
#endif

    /* Create the normal interface in non-DP mode */
#ifdef _WIN32
    p_intf->p_mi = new MainCtxWin32(p_intf);
#else
    p_intf->p_mi = new MainCtx(p_intf);
#endif

    if( !p_intf->b_isDialogProvider )
    {
        class TouchObserver : public QObject
        {
            const QPointer<MainCtx> m_mainCtx;
            const bool m_persistent;

        public:
            TouchObserver(MainCtx *mainCtx, bool persistent = true)
                : QObject(mainCtx)
                , m_mainCtx(mainCtx)
                , m_persistent(persistent)
            {
                // Touch events can not be filtered through QQuickWindow,
                // that is why the filter is installed on the application
                // instead:
                assert(qApp);
                qApp->installEventFilter(this);
            }

        protected:
            bool eventFilter(QObject*, QEvent* event) override
            {
                if (event->type() == QEvent::TouchBegin)
                {
                    assert(m_mainCtx);

                    m_mainCtx->setUsingTouch(true);

                    if (m_persistent)
                        deleteLater(); // There will be no more use, we can delete it.
                }
                else if (!m_persistent)
                {
                    if (event->type() == QEvent::TouchEnd)
                    {
                        assert(m_mainCtx);

                        m_mainCtx->setUsingTouch(false);
                    }
                }

                return false;
            }
        };

        new TouchObserver(p_intf->p_mi);

        static const auto gracefulExitHandler = [&app, mainCtx = QPointer(p_intf->p_mi), settings = QPointer(p_intf->mainSettings)](QQuickWindow *window) {
            // Graceful exit on error, as if this signal is not connected
            // Qt uses `qFatal()`. With `MainCtx::askToQuit()`, the event loop
            // would be cleared first:
            assert(window);
            QObject::connect(window,
                             &QQuickWindow::sceneGraphError,
                             &app,
                             [&app, mainCtx, settings](QQuickWindow::SceneGraphError error, const QString &message) {
                                 qCritical() << "Compositor: Scene Graph Error: " << error << ", Message: " << message;
                                 assert(mainCtx);
#ifdef _WIN32
                                // This is not really important, as with graceful exit the events in the queue should
                                // be cleared first. This means that in the worst case the application should wait
                                // until asynchronous probing is completed before exiting.
                                 if (!app.property(asyncRhiProbeCompletedProperty).toBool())
                                 {
                                     assert(settings);
                                     settings->remove(graphicsApiKey);
                                     settings->sync();
                                 }
#endif
                                 mainCtx->askToQuit();
                             });
        };

        bool ret = false;
        do {
            p_intf->p_compositor.reset(compositorFactory.createCompositor());
            if (! p_intf->p_compositor)
                break;
            ret = p_intf->p_compositor->makeMainInterface(p_intf->p_mi, gracefulExitHandler);
            if (!ret)
            {
                p_intf->p_compositor->destroyMainInterface();
                p_intf->p_compositor.reset();
            }
        } while(!ret);

        if (!ret)
        {
            msg_Err(p_intf, "unable to create main interface");
            delete p_intf->p_mi;
            p_intf->p_mi = nullptr;
            //process deleteLater events as the main loop will never run
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            return ThreadCleanup( p_intf, CLEANUP_ERROR );
        }

        /* Check window type from the Qt platform back-end */
        bool known_type = true;

        const QString& platform = app.platformName();
        if( platform == QLatin1String("xcb") ) { }
        else if( platform.startsWith( QLatin1String("wayland") ) ) {
            // Workaround for popup widgets not closing on mouse press on wayland:
            app.installEventFilter(new DismissPopupEventFilter(&app));
        }
        else if( platform == QLatin1String("windows") || platform == QLatin1String("direct2d") ) { }
        else if( platform == QLatin1String("cocoa") || platform == QLatin1String("ios") ) { }
        else
        {
            msg_Err( p_intf, "unknown Qt platform: %s", qtu(platform) );
            known_type = false;
        }

        /* FIXME: Temporary, while waiting for a proper window provider API */
        libvlc_int_t *libvlc = vlc_object_instance( p_intf );
        if( known_type )
            var_SetString( libvlc, "window", "qt,any" );
    }

    /* Explain how to show a dialog :D */
    p_intf->pf_show_dialog = ShowDialog;

    /* Tell the main LibVLC thread we are ready */
    {
        vlc::threads::mutex_locker locker (lock);
        assert(g_qtIntf == nullptr);
        g_qtIntf = p_intf;
        open_state = OPEN_STATE_OPENED;
        wait_ready.signal();
    }

    /* Last settings */
    app.setQuitOnLastWindowClosed( false );

    /* Loads and tries to apply the preferred QStyle */
#define QTSTYLE_KEY "MainWindow/QtStyle"
    QString s_style = getSettings()->value( QTSTYLE_KEY, "" ).toString();
    if( s_style.compare("") != 0 )
    {
        if ( !QApplication::setStyle( s_style ) )
        {
            // With VLC 3.0 we provide the Fusion style, but not with VLC 4.0.
            // Since we use the same setting key, if the style is no longer
            // available, we clear the setting so that we don't unnecessarily
            // try the style at every start:
            getSettings()->remove( QTSTYLE_KEY );
        }
    }
#undef QTSTYLE_KEY

    /* Launch */
    app.exec();

    msg_Dbg( p_intf, "QApp exec() finished" );

    QuitWatchdog::setDiscardOnQuit({});
    playlistModelRecoveryAgent.reset();
    return ThreadCleanup( p_intf, CLEANUP_APP_TERMINATED );
}

static void *ThreadCleanup( qt_intf_t *p_intf, CleanupReason cleanupReason )
{
    {
        vlc::threads::mutex_locker locker (lock);
        if( cleanupReason == CLEANUP_ERROR )
        {
            open_state = OPEN_STATE_ERROR;
            wait_ready.signal();
        }
        else
            open_state = OPEN_STATE_INIT;
    }

    if ( p_intf->p_compositor )
    {
        if (cleanupReason == CLEANUP_INTF_CLOSED)
            p_intf->p_compositor->unloadGUI();
        else // CLEANUP_APP_TERMINATED
            p_intf->p_compositor->destroyMainInterface();
    }

    /* */
    ExtensionsManager::killInstance();

    /* Destroy all remaining windows,
       because some are connected to some slots
       in the MainInputManager
       Settings must be destroyed after that.
     */
    DialogsProvider::killInstance();
    VLCDialogModel::killInstance();
    DialogErrorModel::killInstance();
    MediaSourceCache::killInstance();

    //destroy MainCtx, Compositor shouldn't not use MainCtx after `unloadGUI`
    if (p_intf->p_mi) {
        delete p_intf->p_mi;
        p_intf->p_mi = nullptr;
    }

    if ( p_intf->p_compositor &&  cleanupReason == CLEANUP_APP_TERMINATED)
    {
        p_intf->p_compositor.reset();

        delete p_intf->mainSettings;
        p_intf->mainSettings = nullptr;
    }

    /* Destroy the main playlist controller */
    if (p_intf->p_mainPlaylistController)
    {
        delete p_intf->p_mainPlaylistController;
        p_intf->p_mainPlaylistController = nullptr;
    }

    /* Destroy the main InputManager */
    if (p_intf->p_mainPlayerController)
    {
        delete p_intf->p_mainPlayerController;
        p_intf->p_mainPlayerController = nullptr;
    }

    /* Delete the application automatically */
    return NULL;
}

/*****************************************************************************
 * Callback to show a dialog
 *****************************************************************************/
static void ShowDialog( intf_thread_t *p_intf, int i_dialog_event, int i_arg,
                        intf_dialog_args_t *p_arg )
{
    VLC_UNUSED( p_intf );
    DialogEvent *event = new DialogEvent( i_dialog_event, i_arg, p_arg );
    QApplication::postEvent( THEDP, event );
}

static void WindowCloseCb( vlc_window_t * )
{
    qt_intf_t *p_intf = nullptr;
    bool shutdown = false;
    //mutex scope
    {
        vlc::threads::mutex_locker locker(lock);
        assert(g_qtIntf != nullptr);
        p_intf = g_qtIntf;

        p_intf->refCount -= 1;
        if (p_intf->refCount == 0)
            shutdown = true;
    }
    if (shutdown)
        CloseInternal(p_intf);
}

/**
 * Video output window provider
 */
static int WindowOpen( vlc_window_t *p_wnd ) try
{
    if( !var_InheritBool( p_wnd, "embedded-video" ) )
        return VLC_EGENERIC;

    qt_intf_t *p_intf = nullptr;
    //mutex scope
    {
        vlc::threads::mutex_locker locker(lock);

        p_intf = g_qtIntf;
        if( !p_intf )
        {   /* If another interface is used, this plugin cannot work */
            msg_Dbg( p_wnd, "Qt interface not found" );
            return VLC_EGENERIC;
        }

        if (unlikely(open_state != OPEN_STATE_OPENED))
            return VLC_EGENERIC;

        if (p_intf->isShuttingDown)
            return VLC_EGENERIC;

        {
            const QString& platform = qApp->platformName();
            if (platform == QLatin1String("windows") || platform == QLatin1String("direct2d"))
            {
                if( var_InheritBool( p_wnd, "video-wallpaper" ) )
                    return VLC_EGENERIC;
            }
        }

        bool ret = p_intf->p_compositor->setupVoutWindow( p_wnd, &WindowCloseCb );
        if (ret)
            p_intf->refCount += 1;
        return ret ? VLC_SUCCESS : VLC_EGENERIC;
    }
}
catch (std::bad_alloc&)
{
    return VLC_ENOMEM;
}
