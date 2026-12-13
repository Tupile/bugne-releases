// lang: tiny UI internationalization (i18n) for the on-screen text.
//
// String IDs index a [language][id] table. T(id) returns the string in the current
// language. Adding a language later = add a column in lang.c (a new lang_def_t with
// its strings) and bump nothing else; adding a string = add an STR_* id plus its
// translations. Log messages are NOT translated (they stay English).
#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    STR_NOW_PLAYING,
    STR_WEBRADIOS,
    STR_PODCASTS,
    STR_LIBRARY,
    STR_ARTISTS,
    STR_ALBUMS,
    STR_EPISODES,
    STR_SDCARD,
    STR_SETTINGS,
    STR_CONFIG_PAGE,
    STR_SETUP_WIFI,
    STR_BY_ARTIST,
    STR_BY_ALBUM,
    STR_CONFIG_PAGE_QR,
    STR_SETUP_HOTSPOT_QR,
    STR_ORIENTATION,
    STR_NO_SD,
    STR_NO_EPISODES,
    STR_EMPTY_LIBRARY,
    STR_REFRESHING_FEED,
    STR_REFRESHING,
    STR_SCAN_JOIN_WIFI,
    STR_CONFIG_AFTER_JOIN,
    STR_SCAN_CONFIG_PAGE,
    STR_SCAN_HOTSPOT,
    STR_ACTIVE_DURING_SETUP,
    STR_STOP_PLAYBACK_FIRST,
    STR_SETUP_HEADER_FMT,   // printf with one %s (device id)
    STR_LANGUAGE,
    STR_NO_WEBRADIOS,
    STR_NO_PODCASTS,
    STR_EMPTY_FOLDER,
    STR_TRACKS_INDEXED_FMT, // printf with one %u (track count)
    STR_CONNECTING,
    STR_RECONNECTING,
    STR_STREAM_FAILED,
    STR_PLAYBACK_FAILED,
    STR_REFRESH_FAILED,
    STR_END_OF_LIST,
    STR_WAITING_WIFI,
    STR_GAME,
    STR_SCORE_FMT,
    STR_BEST_FMT,
    STR_CORRECT_FMT,
    STR_TRY_AGAIN,
    STR_NEW_BEST,
    STR_GAME_PICK_TABLES,   // game setup screen title
    STR_GAME_ALL,           // game setup: check every table
    STR_GAME_NONE,          // game setup: uncheck every table
    STR_GAME_PICK_ONE,      // toast: tried to start with no table checked
    STR_GAME_REVISIONS,     // game setup: Leitner review mode chip
    STR_GAME_EXPRESS,       // game setup: express 20-question review chip
    STR_GAME_SESSION_DONE,  // toast: express session complete
    STR_REV_TABLE_FMT,      // forced revision header: the table of the week
    STR_REV_NEEDED,         // toast: questions to solve before listening
    STR_REV_DONE,           // toast: solved, the child can pick a content
    STR_GAME_MASTERED_FMT,  // game header: mastered count in review mode
    STR_THEME,
    STR_THEME_LIGHT,
    STR_THEME_DARK,
    STR_THEME_BLUE,
    STR_THEME_OCEAN,
    STR_THEME_PINK,
    STR_THEME_FOREST,
    STR_THEME_ORANGE,
    STR_ALARM,
    STR_ALARM_ENABLED,
    STR_ALARM_VOLUME,
    STR_ALARM_SOURCE,
    STR_ALARM_SD_UNSET,
    STR_ALARM_NONE,         // alarm source dropdown: no favorite, no SD track, no radio
    STR_ALARM_BEEP,
    STR_ALARM_N_FMT,        // printf with one %d (1-based alarm index), e.g. "Alarm %d"
    STR_ALARM_OFF,          // alarm list row: shown instead of the day letters when disabled
    STR_QUIET_HOURS,
    STR_LIMIT_REACHED,      // toast: the parental daily usage limit is used up
    STR_LIMIT_5MIN,         // toast: 5 minutes of daily quota remain
    STR_DAY_LETTERS,        // 7 chars, one per weekday, Monday first
    STR_SNOOZE_UNTIL_FMT,   // printf with two %02d (hour, minute)
    STR_TIME_NOT_SET,
    STR_SLEEP_OFF,          // toast: sleep timer turned off
    STR_SLEEP_SET_FMT,      // toast: printf with one %d (minutes armed)
    STR_SLEEP_SET_EOT,      // toast: sleep timer armed for end-of-track
    STR_SLEEP_REMAIN_FMT,   // now-playing label: printf with one %d (minutes left)
    STR_SLEEP_REMAIN_EOT,   // now-playing label: end-of-track mode
    STR_SLEEP_STOPPED,      // toast: the sleep timer just stopped playback
    STR_FAVORITES,          // home tile + favorites screen title
    STR_NO_FAVORITES,       // favorites screen empty state
    STR_FAV_ADDED,          // toast: current content added to favorites
    STR_FAV_REMOVED,        // toast: current content removed from favorites
    STR_FAV_LIST_FULL,      // toast: favorites list at CFG_MAX_FAVORITES
    STR_FAV_MISSING,        // toast: favorite's radio/file no longer exists
    STR_FAV_OFFLINE,        // toast: radio favorite tapped without Wi-Fi
    STR_STREAK_FMT,
    STR_MAX_STREAK_FMT,
    STR_RESET_MSG,
    STR_TUNER,              // home tile + tuner screen title
    STR_TUNER_PLAY_NOTE,    // tuner idle state: waiting for a note
    STR_MEMOS,              // home tile + memo list screen title
    STR_MEMO_RECORD,        // record screen title
    STR_MEMO_KEEP,          // preview action: keep the recording
    STR_MEMO_SEND,          // preview action: send to another Bugne
    STR_MEMO_DISCARD,       // preview action: drop the recording
    STR_MEMO_TAP_RECORD,    // record screen idle hint
    STR_MEMO_SEARCHING,     // peer picker: mDNS browse running
    STR_MEMO_NO_PEERS,      // peer picker: no other Bugne found
    STR_MEMO_SEND_ALL,      // peer picker: send to all peers
    STR_MEMO_SENDING,       // send in progress
    STR_MEMO_SENT,          // toast: send succeeded
    STR_MEMO_SENT_NOT_KEPT, // toast: send succeeded, local copy dropped (box full)
    STR_MEMO_SEND_FAILED,   // toast: send failed
    STR_MEMO_NEW_FROM_FMT,  // toast: new memo received, %s = sender
    STR_MEMO_FROM_FMT,      // list row title of a received memo, %s = sender
    STR_MEMO_MINE_FMT,      // list row title of an own memo, %d = number
    STR_MEMO_FULL,          // toast: stored-memo cap reached
    STR_MEMO_EMPTY,         // memo list empty state
    STR_MEMO_REC_FAILED,    // toast: recording failed (SD error, mic busy)
    STR_TALKIE,             // talkie screen title (correspondent picker)
    STR_TALKIE_HOLD,        // talkie status line: idle, hold the button to talk
    STR_TALKIE_HOLD_HINT,   // toast: tap too short to capture anything
    STR_TALKIE_LEFT_MEMO,   // toast: peer not in talkie mode, stored as a memo
    STR_LAMP,               // home tile + lamp screen title
    STR_HA_TITLE,           // home assistant section title
    STR_LISTEN_TIME,        // settings menu row + usage screen title
    STR_TODAY,              // usage screen: overline above today's figure
    STR_NO_LIMIT,           // usage screen: daily limit disabled
    STR_REMAINING_FMT,      // usage screen: printf with one %s (formatted duration left)
    STR_RESUME_PROMPT,
    STR_RESUME_AT_FMT,
    STR_RESUME_ACTION,
    STR_RESUME_FROM_START,
    STR_UPDATE,             // settings menu row + update screen title
    STR_UPD_CURRENT_FMT,    // printf with one %s (running version)
    STR_UPD_CHECK,          // button: check GitHub for a new release
    STR_UPD_CHECKING,       // status: check in progress
    STR_UPD_UPTODATE,       // status: running version is the latest release
    STR_UPD_AVAIL_FMT,      // printf with one %s (new version)
    STR_UPD_INSTALL,        // button: install and restart
    STR_UPD_CONFIRM_FMT,    // modal title, printf with one %s (new version)
    STR_UPD_CONFIRM_BODY,   // modal body
    STR_CANCEL,
    STR_UPD_INSTALLING,     // status: download/flash in progress
    STR_UPD_REBOOTING,      // status: installed, restarting now
    STR_UPD_FAILED,         // status: check failed
    STR_UPD_INSTALL_FAILED, // status: install failed
    STR_UPD_NEED_WIFI,      // status: offline
    STR_UPD_UNAVAILABLE,    // status: web_config not up (fn pointers NULL)
    STR_UPD_BUSY,           // status: another update (web page) is already running
    STR_ALARM_SNOOZE_BTN,   // alarm-ringing snooze button label
    // Home tile labels: short on purpose (a landscape tile leaves ~62 px of
    // text), the full names stay the screen titles.
    STR_UPD_HINT,           // update screen, before the first check
    STR_TILE_RADIOS,
    STR_TILE_PODCASTS,
    STR_TILE_LIBRARY,
    STR_TILE_SD,
    STR_TILE_GAME,
    STR_TILE_FAVORITES,
    STR_TILE_TUNER,
    STR_TILE_LAMP,
    STR_TILE_MEMOS,
    STR_SAVE_FAILED,
    STR_METRONOME,          // tuner screen button + metronome screen title
    STR_DRONE,              // tuner screen button + reference tone screen title
    STR_METRO_BEATS_FMT,    // metronome beats chip, %d = beats per bar
    STR_METRO_TAP,          // metronome tap-tempo button
    STR_SD_LOW_FMT,         // home toast: printf with one %d (MB free on the SD card)
    STR_TILE_CHRONO,        // home tile + chrono chooser title
    STR_STOPWATCH,          // chooser tile + stopwatch screen title
    STR_TIMER,              // chooser tile + timer screen title
    STR_TIMER_MIN_FMT,      // timer preset chip, %d = minutes
    STR_TIMER_DONE,         // timer ring screen, toast and playback title
    STR_TUNER_MODE_CHROMATIC, // tuner mode line: every note
    STR_TUNER_MODE_GUITAR,    // tuner mode line: guitar strings
    STR_TUNER_MODE_BASS,      // tuner mode line: bass and double bass strings
    STR_PLAYLISTS,          // SD screen row and playlists screen title
    STR_NO_PLAYLISTS,       // playlists screen, empty state
    STR_AGENDA,             // agenda + weather screen title
    STR_AGENDA_EMPTY,       // agenda screen: no upcoming event
    STR_NOTIF,              // notification screen title when none was sent
    STR_NOTIF_NEW,          // toast: a notification without a title arrived
    STR_NOTIF_SENDING,      // notification screen: the answer is being sent
    STR_NOTIF_SENT,         // toast: the answer reached Home Assistant
    STR_NOTIF_FAIL,         // toast: the answer could not be sent
    STR_NOTIF_OK,           // button closing a notification without answers
    STR_LYRICS_SEARCHING,   // lyrics view: lookup running
    STR_LYRICS_NONE,        // lyrics view: no lyrics for this song
    STR_LYRICS_INSTRUMENTAL,// lyrics view: the song has no words
    STR_LYRICS_OFFLINE,     // lyrics view: nothing on the card and no Wi-Fi
    STR_LYRICS_ERROR,       // lyrics view: the lookup failed
    // Music Assistant browse screens
    STR_TILE_MA,
    STR_MA_TITLE,
    STR_MA_TRACKS,
    STR_MA_GENRES,
    STR_MA_LOADING,
    STR_MA_EMPTY,
    STR_MA_MORE,
    STR_MA_CUT,
    STR_MA_STARTING,
    STR_MA_ERR_AUTH,
    STR_MA_ERR_DENIED,
    STR_MA_ERR_NET,
    STR_MA_ERR_PLAYER,
    STR_MA_ERR_OTHER,
    STR__COUNT
} str_id_t;

// The translated string for id in the current language.
const char *T(str_id_t id);

// Select the active language by ISO code ("en", "fr", "de"). Unknown codes fall back to
// the first language (English). Safe to call from the UI task.
void lang_set_code(const char *code);

// The active language's ISO code.
const char *lang_code(void);

// Languages available, for building a selector.
size_t lang_count(void);
const char *lang_code_at(size_t i);   // "en", "fr", "de"
const char *lang_name_at(size_t i);   // "English", "Français", "Deutsch" (in their own language)

#ifdef __cplusplus
}
#endif
