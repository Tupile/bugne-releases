// ui: ILI9341V display, FT6336G touch, LVGL. Setup QR screen, source menus,
// now-playing, and screen sleep. Playback runs on a worker task because the
// source _play() calls block until the track ends.
#include "ui.h"
#include "lang.h"
#include "board_pins.h"
#include "board.h"
#include "net.h"
#include "config_store.h"
#include "source_sd.h"
#include "source_stream.h"
#include "source_sendspin.h"
#include "podcast.h"
#include "played.h"
#include "podcast_new.h"
#include "art.h"  // cover art bitmap for the current track
#include "audio.h"
#include "audio_arbiter.h"
#include "decode.h"
#include "tags.h"  // tags_utf8_trim_partial
#include "epmeta.h"
#include "library.h"
#include "quiet.h"
#include "usage.h"
#include "revision.h"
#include "sleep_fade.h"
#include "tone.h"
#include "updcheck.h"
#include "chrono.h"
#include "agenda.h"
#include "notif.h"
#include "lyrics.h"
#include "ma_client.h"
#include "ha_reply.h"
#include "alarm_next.h"
#include "stats.h"
#include "pitch.h"
#include "memo.h"
#include "playlist.h"
#include "ha_client.h"
#include "podcast_resume.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <math.h>
#include <time.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/idf_additions.h"  // xTaskCreateWithCaps (tuner task, PSRAM stack)
#include "esp_check.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_app_desc.h"
#include "esp_system.h"  // esp_restart (device-side update install)
#include "esp_random.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_ili9341.h"
#include "esp_lcd_touch_ft5x06.h"
#include "esp_lvgl_port.h"
#include "lvgl.h"
#include "lvgl_private.h"  // full lv_theme_t, for the child-theme extension pattern
#include "podcast_keep.h"
#include "button_pins.h"
#include "buttons.h"

static const char *TAG = "ui";

// Latin-1 text font (DejaVuSans, generated) so accented titles render. Its
// fallback is the built-in Montserrat, which carries the LV_SYMBOL_* icons.
LV_FONT_DECLARE(bugne_font_14);
LV_FONT_DECLARE(bugne_font_20);
// Big clock digits (digits, colon, space only) for the alarm-ringing screen.
LV_FONT_DECLARE(bugne_font_48);
// Tile icon fonts: three Font Awesome glyphs the built-in symbol font lacks,
// with montserrat_28/_20 as fallback so every LV_SYMBOL_* still renders
// through them (fonts/bugne_icons_28.c header has the regeneration command).
LV_FONT_DECLARE(bugne_icons_28);
LV_FONT_DECLARE(bugne_icons_20);
#define BUGNE_SYM_STAR  "\xEF\x80\x85"  // U+F005
#define BUGNE_SYM_TOWER "\xEF\x94\x99"  // U+F519 broadcast tower
#define BUGNE_SYM_CALC  "\xEF\x87\xAC"  // U+F1EC calculator
#define BUGNE_SYM_CHRONO "\xEF\x8B\xB2" // U+F2F2 stopwatch

#define LCD_HRES        240
#define LCD_VRES        320
#define LCD_SPI_HOST    SPI2_HOST
#define LCD_PCLK_HZ     (40 * 1000 * 1000)
#define LCD_CMD_BITS    8
#define LCD_PARAM_BITS  8

#define SD_LIST_MAX     32

static esp_lcd_panel_handle_t s_panel;
static lv_display_t *s_disp;
static lv_indev_t *s_touch_indev;
static bool s_landscape;  // orientation currently applied
static bool s_asleep;

// Color theme = two independent choices: dark/light mode plus an accent
// color. The LVGL default theme only shows its primary color on slider/bar
// indicators and focus rings (backgrounds, buttons and text depend on the
// dark flag alone), so a thin style layer of our own makes the accent
// visible: accent-colored buttons always, plus a pastel screen wash in light
// mode (dark mode keeps the stock dark background). Attached by the child
// theme's apply_cb below.
typedef struct { str_id_t name; lv_palette_t primary; } accent_def_t;
static const accent_def_t ACCENTS[] = {
    { STR_THEME_BLUE,   LV_PALETTE_BLUE   },  // 0: default
    { STR_THEME_OCEAN,  LV_PALETTE_TEAL   },
    { STR_THEME_PINK,   LV_PALETTE_PINK   },
    { STR_THEME_FOREST, LV_PALETTE_GREEN  },
    { STR_THEME_ORANGE, LV_PALETTE_ORANGE },
};
#define ACCENT_COUNT ((int)(sizeof(ACCENTS) / sizeof(ACCENTS[0])))
static int s_dark_applied = -1;    // 0/1 currently applied, -1 = none yet
static int s_accent_applied = -1;
static char s_tz_applied[CFG_TZ_MAX];  // TZ string currently applied via apply_tz
static int s_block_applied = -1;   // parental block (quiet hours or daily limit) currently applied, -1 = none yet
static int s_limit_warn_date;      // yyyymmdd of the last "5 minutes left" warning (one per day)

// Design tokens ("playful tiles" redesign). The mini bar floats as a rounded
// card; every bottom clearance in the layout code derives from these three so
// a bar size change stays a one-line edit.
#define MINI_BAR_H    48
#define MINI_BAR_GAP  8   // gap between the bar and the screen edges
#define MINI_CLEAR    (MINI_BAR_H + MINI_BAR_GAP + 8)  // 64: content stays above the bar
#define RADIUS_TILE   18  // home tiles
#define RADIUS_BTN    12  // buttons, list rows, keypad keys
#define RADIUS_BAR    16  // mini bar
#define RADIUS_TOAST  14
#define PAD_SIDE      12  // screen side margin (list insets)

// Per-theme style layer. Every style here is init'ed once (ui_start) and
// reset + refilled by apply_theme, via the THEME_STYLES loop below, so a live
// theme switch can never leave one stale.
static lv_style_t s_th_scr;                                        // screen wash
static lv_style_t s_th_btn, s_th_btn_pr, s_th_btn_dis;             // plain buttons
static lv_style_t s_th_list, s_th_row, s_th_row_pr;                // lists + rounded rows
static lv_style_t s_th_lrow, s_th_lrow_pr, s_th_ltext;             // list_add_row/_text only
static lv_style_t s_th_table, s_th_table_items;                    // episodes table
static lv_style_t s_th_btnm, s_th_btnm_items, s_th_btnm_items_pr;  // game keypad
static lv_style_t s_th_muted;                                      // secondary text, see muted()
// Filled by apply_theme but attached by builders (home tiles, round transport
// buttons): the theme apply_cb cannot identify those objects by class.
static lv_style_t s_tile, s_tile_pr, s_tile_dis;
static lv_style_t s_round_accent, s_round_accent_pr;
static lv_style_t s_round_surface, s_round_surface_pr;
// Alarm settings day-chip checked look: accent bg + white text, layered over
// s_round_surface's SURFACE default at LV_STATE_CHECKED (see build_settings_alarm).
static lv_style_t s_chip_ck;
static lv_style_t *const THEME_STYLES[] = {
    &s_th_scr, &s_th_btn, &s_th_btn_pr, &s_th_btn_dis, &s_th_list, &s_th_row,
    &s_th_row_pr, &s_th_table, &s_th_table_items, &s_th_btnm, &s_th_btnm_items,
    &s_th_btnm_items_pr, &s_th_muted, &s_tile, &s_tile_pr, &s_tile_dis,
    &s_round_accent, &s_round_accent_pr, &s_round_surface, &s_round_surface_pr,
    &s_chip_ck, &s_th_lrow, &s_th_lrow_pr, &s_th_ltext,
};
#define THEME_STYLE_COUNT ((int)(sizeof(THEME_STYLES) / sizeof(THEME_STYLES[0])))

static lv_theme_t s_bugne_theme;       // child of the LVGL default theme
static uint32_t s_sleep_ms;
static net_state_t s_last_net = NET_STATE_BOOT;  // to rebuild home when it changes
// Sendspin now-playing widgets, refreshed live from the sleep_timer_cb while the
// screen is shown.
static lv_obj_t *s_ss_title_lbl;
static lv_obj_t *s_ss_artist_lbl;
static lv_obj_t *s_ss_bar;
static lv_obj_t *s_ss_time_lbl;
static lv_obj_t *s_ss_pause_lbl;
static bool s_ss_prev;  // previous Sendspin session state, for edge detection

// Listening-time screen widgets, refreshed at 1 Hz while the screen is shown
// (guarded by s_active_builder, same convention as the s_ss_* set above).
// s_usage_bar doubles as the "limit enabled when built" flag: it is NULL when
// the screen was built with the daily limit off.
static lv_obj_t *s_usage_fig;   // today's big figure
static lv_obj_t *s_usage_bar;   // quota bar (NULL when the limit is off)
static lv_obj_t *s_usage_sub;   // "used / limit" line under the bar
static lv_obj_t *s_usage_rem;   // muted remaining-time line

// Current LVGL resolution, follows the display rotation: 240x320 portrait,
// 320x240 landscape. Layout code must use these, never LCD_HRES/LCD_VRES
// (those stay native-panel, for the SPI/DMA/touch configs only).
static inline int32_t scr_w(void) { return lv_display_get_horizontal_resolution(s_disp); }
static inline int32_t scr_h(void) { return lv_display_get_vertical_resolution(s_disp); }

// Remote screenshot (GET /api/screenshot on the web server). Rendering must stay
// on the LVGL task, so the web task sets s_shot_req and blocks on s_shot_done;
// sleep_timer_cb (inside the LVGL task) takes the snapshot and gives the
// semaphore. s_shot_lock serializes clients. The RGB565 pixel buffer is kept
// allocated (screen area is orientation-invariant, 240*320*2 either way).
static volatile bool s_shot_req;
static SemaphoreHandle_t s_shot_done;
static SemaphoreHandle_t s_shot_lock;
static uint8_t *s_shot_buf;   // w*h*2 RGB565, PSRAM, allocated on first use
static int s_shot_w, s_shot_h;
static bool s_shot_ok;

// Remote navigation (POST /api/debug/nav). ui_remote_nav validates the name
// synchronously (a safe string compare from the web task) and stores it here;
// sleep_timer_cb applies it via show(). Empty = no request pending.
static char s_nav_req[24];

// Listening-stats reset (POST /api/stats/reset). The web task sets the flag;
// sleep_timer_cb performs stats_reset() on the LVGL task, which owns both the
// stats RAM and the stats file (no cross-task races).
static volatile bool s_stats_reset_req;
static volatile bool s_usage_reset_req;  // POST /api/usage/reset, applied by tick_usage_reset

// Persistent now-playing mini bar on the top layer (survives screen changes),
// shown while something plays and we are not on a full now-playing screen.
static lv_obj_t *s_mini;
static lv_obj_t *s_mini_title;
static lv_obj_t *s_mini_pause;  // the label inside the mini pause/play button
static lv_obj_t *s_np_icy_lbl;  // web radio ICY "now playing" line on the local now-playing screen
static lv_obj_t *s_np_prog;     // SD file progress slider (draggable to seek)
static lv_obj_t *s_np_prog_time;// elapsed/total time label under the progress slider
static bool      s_np_seeking;  // user is dragging the progress slider
static bool      s_ss_seeking;  // same, for the Sendspin screen's progress slider

// Cover art of the current track, owned by the LVGL task once taken from the
// art module (see art.h's ownership rule). The bitmap outlives the screen, so
// it is freed only when a new cover replaces it or playback ends: an
// lv_image's source must stay valid as long as the widget exists.
static uint8_t     *s_art_px;
static lv_image_dsc_t s_art_dsc;
static uint32_t     s_art_gen_seen;
// The Music Assistant cover: its own bitmap, fed by the art module's second
// slot (art_ss_*), drawn only by build_sendspin_playing. Kept apart from the
// local cover above so neither screen can show the other source's art.
static uint8_t     *s_ss_art_px;
static lv_image_dsc_t s_ss_art_dsc;
static uint32_t     s_ss_art_gen_seen;
static void ss_art_set(uint8_t *px, uint16_t w, uint16_t h);  // defined with tick_ss_art
// Cover file the worker should load for the next play (podcast episodes,
// whose art is a file on the SD card rather than a tag). Written on the LVGL
// task before req_post, read by the worker when it picks the request up.
static char         s_art_pending_path[PODCAST_PATH_MAX];
static uint32_t  s_np_dur_override_ms;  // exact duration (podcasts from RSS); 0 = use decoder's
static lv_obj_t *s_np_name;     // main title label (SD: tag title, else file name)
static lv_obj_t *s_np_artist;   // SD: artist from the tag (empty if none)

// Lyrics view (see "Lyrics" further down). LVGL task only.
#define LYR_ROWS 5                   // synced view: two before, current, two after
typedef enum { LYR_V_STATUS, LYR_V_SYNCED, LYR_V_PLAIN } lyr_view_mode_t;
static bool s_lyrics_on;             // the person turned lyrics on (RAM, off at boot)
static bool s_lyr_view;              // the screen on display is the lyrics view
static bool s_lyr_btn;               // the screen on display has the lyrics button
static lyrics_doc_t *s_lyr_doc;      // last result, owned here, kept as the cache
static lv_obj_t *s_lyr_box;          // content area of the view
static lv_obj_t *s_lyr_title_lbl;
static lv_obj_t *s_lyr_row[LYR_ROWS];
static lyr_view_mode_t s_lyr_mode;
static str_id_t s_lyr_status;        // text shown in LYR_V_STATUS
static int s_lyr_idx_shown;          // synced line on display
static char s_lyr_title_txt[96];     // title on display (never read back from a LONG_DOT label)
static uint64_t s_lyr_key;           // song the view shows or asked for
static bool s_lyr_key_valid;
static uint64_t s_lyr_seen_key;      // last 1 Hz reading of the identity
static bool s_lyr_seen_valid;
static int64_t s_lyr_next_check_us;
static bool s_lyr_asked;             // a lookup was asked and its result not seen yet
static lv_obj_t *s_np_vol;      // volume slider on the current screen (NULL if none)
static lv_obj_t *s_sleep_lbl;   // sleep timer remaining-time label, shared like s_np_vol
static lv_obj_t *s_ep_msg;      // episodes-screen status line (refresh errors/hints)
static lv_obj_t *s_home_clock;  // home screen wall-clock label (NULL if not built, or net offline)
// Agenda + weather pushed by Home Assistant (agenda.h). RAM only: the
// integration pushes again after a reboot. s_agenda and its companions are
// LVGL-task-only; the httpd task writes s_agenda_pending under the mux and
// only READS s_agenda_fresh.
static lv_obj_t *s_home_card;   // clickable card around the clock when the agenda is fresh, else NULL
static lv_obj_t *s_agenda_date; // today's date line on the agenda screen, else NULL
// Home header, two forms built side by side (home_header_sync picks one):
// the big device name before the time is known, then a two-line block.
// Idle: small name, big short date. Playing (the mini bar hides the bottom
// clock): small short date, then time and weather.
static lv_obj_t *s_home_title;
static lv_obj_t *s_home_hdr;
static lv_obj_t *s_home_hdr_top;   // line 1: device name or short date
static lv_obj_t *s_home_hdr_date;  // line 2 when idle: big short date
static lv_obj_t *s_home_hdr_row;   // line 2 when playing: time | weather
static lv_obj_t *s_home_hdr_time;
static char s_home_name[40];       // device name shown on home (set by build_home)
static bool s_home_top_is_name;    // line 1 currently holds the name
static agenda_t s_agenda;
static bool s_agenda_have;      // s_agenda holds something to show
static int64_t s_agenda_rx_s;   // monotonic seconds of the last push
static volatile bool s_agenda_fresh;
static agenda_t s_agenda_pending;
static bool s_agenda_pending_set;
static portMUX_TYPE s_agenda_mux = portMUX_INITIALIZER_UNLOCKED;
static void on_open_agenda(lv_event_t *e);
// Notification pushed by Home Assistant (notif.h), one at a time, RAM only.
// Same hand-off as the agenda: the httpd task writes s_notif_pending under
// the mux and only READS s_notif_have; everything else is LVGL-task-only.
static notif_t s_notif;
static volatile bool s_notif_have;   // s_notif holds a notification
static notif_t s_notif_pending;
static bool s_notif_pending_set;
static portMUX_TYPE s_notif_mux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_notif_gen;         // bumped each time s_notif changes
static bool s_notif_sending;         // an answer is on its way (ha_reply)
static uint32_t s_notif_send_gen;    // s_notif_gen when that answer was sent
static lv_obj_t *s_notif_status_lbl; // "sending" line of the open screen, else NULL
static lv_obj_t *s_notif_btn[NOTIF_ACTIONS_MAX];
static void on_open_notif(lv_event_t *e);
// Which now-playing source owns the mini bar (np_current is defined with the
// mini bar; declared here because build_agenda needs it earlier in the file).
typedef enum { NP_NONE, NP_LOCAL, NP_SENDSPIN } np_source_t;
static np_source_t np_current(void);
static char s_meta_title[64];   // tag title of the playing SD file (empty if none yet)

// build_alarm_ringing: big clock label, refreshed by the 1 Hz tick in sleep_timer_cb.
static lv_obj_t *s_alarm_time_lbl;
// build_alarm_ringing: muted source line. Kept so the engine can switch it to
// STR_ALARM_BEEP if the beep takes over mid-ring. NULL'd in show().
static lv_obj_t *s_alarm_src_lbl;

// build_alarm_edit widgets, read by alarm_settings_save() on every control
// change. NULL'd in show(); s_as_src_mode/s_as_src_radio_id are not widgets but
// track the pending source selection (set by the source dropdown's callback).
// s_alarm_edit_idx selects which alarms[] the list screen opened the editor on.
static bool s_alarm_rebuild_pending;
static int       s_alarm_edit_idx;
static lv_obj_t *s_as_switch;
static lv_obj_t *s_as_hour_roller;
static lv_obj_t *s_as_min_roller;
static lv_obj_t *s_as_day_btn[7];
static lv_obj_t *s_as_vol_slider;
static lv_obj_t *s_as_status_lbl;
static int       s_as_src_mode;      // 0 = web radio, 1 = SD track
static int       s_as_src_radio_id;
// Pending SD path/title for mode 1: initialized from the stored alarm at build
// time and overwritten when a favorite pointing at an SD file is picked, so
// the device can aim the alarm at a favorite's track (arbitrary SD browsing
// stays web-only).
static char s_as_src_path[CFG_URL_MAX];
static char s_as_src_title[CFG_ALARM_SD_TITLE_MAX];

// Source dropdown backing store: LVGL keeps only a pointer to the options
// string (set_options_static), so it lives here, next to a parallel map from
// option index to what picking it snapshots into the pending state. Rebuilt by
// build_alarm_edit, read by its VALUE_CHANGED callback (same task).
enum { AS_DD_FAV_RADIO, AS_DD_FAV_SD, AS_DD_SD, AS_DD_RADIO };
#define AS_DD_MAX      (CFG_MAX_FAVORITES + 1 + CFG_MAX_WEBRADIOS)
#define AS_DD_NAME_MAX 36  // name bytes after the icon
#define AS_DD_OPTS_SIZE (AS_DD_MAX * (AS_DD_NAME_MAX + 5))  // ~2.3 KB: PSRAM, allocated in ui_start
static char   *s_as_dd_opts;
static uint8_t s_as_dd_kind[AS_DD_MAX];
static int     s_as_dd_ref[AS_DD_MAX];
static int     s_as_dd_n;
// build_settings_update widgets, NULL'd in show(). The rest of the update
// screen's state (state machine, latest version, busy guard) lives with the
// update screen block further down.
static lv_obj_t *s_upd_status_lbl;
static lv_obj_t *s_upd_check_btn;
static lv_obj_t *s_upd_install_btn;
static char s_meta_artist[64];  // tag artist of the playing SD file

// Playback worker: source_*_play() block, so run them off the UI task.
// The worker task handles blocking operations off the UI task: track playback
// and podcast RSS refresh (network fetch + parse).
typedef enum { REQ_PLAY, REQ_REFRESH, REQ_REFRESH_ALL, REQ_DOWNLOAD_JOB, REQ_BEEP,
               REQ_MEMO_RECORD, REQ_MEMO_PLAY, REQ_MEMO_PEERS, REQ_MEMO_SEND,
               REQ_TALKIE_SEND, REQ_TALKIE_PLAY, REQ_TONE, REQ_UPDATE_CHECK } req_kind_t;
typedef struct {
    req_kind_t kind;
    uint32_t generation;
    uint32_t source_generation;
    uint32_t refresh_generation;
    int play_ctx;
    char cover[PODCAST_PATH_MAX];
    bool is_file;
    int id;                        // podcast id (REQ_REFRESH / REQ_DOWNLOAD), peer index (REQ_MEMO_SEND)
    int skip_ms;                   // intro to skip at playback (REQ_PLAY)
    bool force;                    // REQ_DOWNLOAD: re-download episodes already on SD
    char target[PODCAST_URL_MAX];  // play target, or RSS url for REQ_REFRESH
} play_req_t;
static QueueHandle_t s_play_q;

// ---- Voice memo worker state ----
// The engine and the screens live after the tuner section; declared this early
// because play_task dispatches the runners and ui_play/ui_stop/beep_start set
// s_memo_stop (same takeover discipline as the beep).
typedef enum { MEMO_UI_IDLE, MEMO_UI_RECORDING, MEMO_UI_PREVIEW,
               MEMO_UI_PICK_PEER, MEMO_UI_SENDING } memo_ui_state_t;
#define MEMO_PEERS_MAX 8
static volatile int  s_memo_state;       // memo_ui_state_t; worker advances, UI resets
static volatile bool s_memo_stop;        // ends the memo record AND playback loops
static volatile int  s_memo_rec_ms;      // live elapsed capture time, worker -> UI tick
static volatile int  s_memo_result;      // one-shot: 1 sent, 3 sent but not kept (box full), -1 send failed, -2 record failed
static volatile bool s_memo_playing;     // worker is inside the memo playback loop
static volatile bool s_memo_rx_flag;     // set by ui_memo_received (httpd task)
static char s_memo_rx_from[MEMO_SENDER_MAX];   // sender behind s_memo_rx_flag
static net_peer_t s_memo_peers[MEMO_PEERS_MAX];
static volatile int s_memo_peer_count;   // -1 = mDNS browse running on the worker
static lv_obj_t *s_memo_time_lbl, *s_memo_prog_bar, *s_memo_play_btn;  // reset in show()
static void memo_record_run(void);
static void memo_play_run(const char *path);
static void memo_send_run(int peer);

// ---- Chrono: stopwatch and countdown timer (chrono.c holds the arithmetic) ----
// Both run on esp_timer_get_time, so they keep going when their screen is left
// or the panel sleeps; tick_chrono fires the timer from any screen. RAM only.
static chrono_sw_t  s_sw;
static chrono_tmr_t s_tmr;               // zero-init = CHRONO_TMR_SET
static int          s_tmr_set_s = 300;   // setting (seconds) shown while CHRONO_TMR_SET
static bool         s_tmr_sec_field;     // -/+ edit the seconds (else minutes)
static bool         s_tmr_ringing;       // the "time is up" beep is ours and sounding
static int64_t      s_tmr_ring_start_us;
#define TIMER_RING_MAX_US (60LL * 1000000)  // the beep stops by itself after 1 min
static lv_obj_t *s_sw_lbl, *s_sw_btn, *s_tmr_lbl, *s_tmr_btn;  // reset in show()
static lv_obj_t *s_tmr_min_lbl, *s_tmr_sec_lbl;               // setting digits, same

// ---- Walkie-talkie session state (push-to-talk over the memo pipeline) ----
// A session = the talkie screen is shown; the correspondent is picked at the
// start and pinned for the whole session. Incoming talkie messages (ephemeral
// tk- files stored by web_config's memo_post) auto-play only while the screen
// is up; s_talkie_active is read by the httpd task (ui_talkie_active).
static net_peer_t s_talkie_peer;           // session correspondent (name + ip pinned)
static bool s_talkie_have_peer;
static volatile bool s_talkie_active;      // talkie screen shown right now
static volatile bool s_talkie_rx_pending;  // an ephemeral tk file awaits auto-play
static char s_talkie_rx_from[MEMO_SENDER_MAX];  // sender behind the pending file
static char s_talkie_rx_path[96];               // absolute path of the pending file
// Guards the two strings above: written by the httpd task (ui_talkie_received),
// read by the tick on the LVGL task. Only bounded copies run inside it.
static portMUX_TYPE s_talkie_rx_mux = portMUX_INITIALIZER_UNLOCKED;
static lv_obj_t *s_talkie_status_lbl;      // updated in place by the tick; reset in show()
static int s_talkie_peers_shown;           // peer count build_talkie last rendered
static void talkie_send_run(void);
static char s_now_title[64];
// Current play target as passed to ui_play, so the now-playing star button
// (B2 favorites) can resolve a stable identity: a stream URL matching a
// configured webradio, or a local /sdcard/ path. Cleared by beep_start (the
// alarm beep has no identity to star).
static char s_now_target[PODCAST_URL_MAX];
static bool s_now_is_file;

// Current local playback context, so the now-playing screen can skip to the
// next/previous item in the same list. Web radio has no list (PLAY_CTX_NONE).
typedef enum { PLAY_CTX_NONE, PLAY_CTX_SD, PLAY_CTX_PODCAST, PLAY_CTX_LIBRARY } play_ctx_t;
static play_ctx_t s_play_ctx;
static int s_play_index;  // index in s_sd_names / s_episodes of the playing item
static volatile bool s_advance;  // a track ended on its own: UI task moves to the next item
static volatile int s_remote_cmd = -1;  // pending web command (ui_remote_t), -1 = none
static volatile int s_remote_arg;
static char s_remote_path[LIB_PATH_MAX];   // pending UI_REMOTE_PLAY_PATH argument (or the playlist name)
static char s_remote_title[LIB_NAME_MAX];  // its display title ("" = use file name)

// Navigation data buffers (single screen shown at a time).
static int s_nav_podcast_id;
static char s_nav_podcast_rss[PODCAST_URL_MAX];
static volatile bool s_refreshing;    // a podcast refresh is running on the worker
static volatile bool s_refresh_done;  // refresh finished; the UI should reload episodes
static volatile bool s_refresh_ok;    // result of the last refresh, valid with s_refresh_done
// Playback ended abnormally (stream unreachable, connection lost, decode error).
// Set by the worker, shown on the now-playing screen by sleep_timer_cb, cleared
// on the next play request. s_play_failed_local distinguishes a local-file
// failure (bad/corrupt file) from a stream failure, for the right message.
static volatile bool s_play_failed;
static volatile bool s_play_failed_local;
static volatile bool s_play_retrying;  // stream reconnect in progress (play_task retry loop)
// A stop was requested (Stop button, web stop, or a new play taking over), so the
// current play call returning is expected, not a failure. s_user_stopped cannot
// serve here: it self-clears from the UI timer as soon as audio goes idle, which
// can happen before the worker gets to check it.
static volatile bool s_stop_requested;
static uint32_t s_play_generation = 1;
static uint32_t s_advance_generation;
static uint32_t s_worker_generation;
static volatile bool s_play_worker_busy;
static portMUX_TYPE s_play_mux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_refresh_generation;
static uint32_t s_refresh_owner_generation;
static volatile bool s_refresh_cancel;
static portMUX_TYPE s_refresh_mux = portMUX_INITIALIZER_UNLOCKED;
// Background download engine. A single job (persisted in NVS so it survives a
// reboot) is run on the worker, gated by the scheduler in sleep_timer_cb: it runs
// only when audio has been idle >5 min and Wi-Fi is up, and pauses the moment the
// user plays something. s_downloading = worker running now; s_dl_cancel = stop the
// worker (PAUSE keeps the job, user CANCEL clears it).
// Ownership (closes the old peek/overwrite TOCTOU where req_abandoned could
// clear s_downloading for a job the worker had just started serving):
//  - s_dl_queued: LVGL task only. Set when REQ_DOWNLOAD_JOB is posted, cleared
//    on drop (req_abandoned) -- both happen on this task.
//  - s_downloading: WORKER task only. Set right before worker_run_job, cleared
//    by every exit path. LVGL reads it to pause/cancel; it never writes it.
static volatile bool s_downloading;
static volatile bool s_dl_queued;
static volatile bool s_dl_cancel;
static volatile bool s_podnew_flag;   // worker marked a new episode: rebuild home / podcast list
static volatile int  s_dl_done;       // episodes handled so far this job
static volatile int  s_dl_total;      // episodes in scope this job
static config_dljob_t s_dljob;        // the persisted job; s_dljob.active == pending
static volatile ui_dl_phase_t s_dl_phase;  // for the web status view
static int64_t s_audio_idle_since_us; // esp_timer time audio last went idle (0 = since boot)
static volatile bool s_played_since_maint;  // audio played since the last auto-maintenance
static volatile bool s_maint_done_since_boot; // one auto-maintenance has run since boot
#define DL_IDLE_RESUME_US (5LL * 60 * 1000000)   // resume only after 5 min idle
#define DL_MIN_FREE_BYTES (150ULL * 1024 * 1024) // stop downloading below this SD free space
// Low SD space message (tick_sd_low_alert): next check time, last time shown.
static int64_t s_sd_alert_next_us = 20LL * 1000000;
static int64_t s_sd_alert_shown_us = -1;
// Daily GitHub firmware update check. It is its own worker request
// (REQ_UPDATE_CHECK), queued by tick_download_scheduler when the device is
// idle: it needs Wi-Fi but no SD card, unlike auto-maintenance.
// web_config already depends on ui, so ui cannot REQUIRE web_config back
// (circular); bugne_main wires this function pointer to web_config_gh_check
// once web_config_start() succeeds. NULL means web_config is not up, so the
// check is never queued.
// Ownership: the two throttle variables are LVGL-task-only. They are set
// when the request is posted; a dropped request clears s_ghota_checked_once
// (req_abandoned) so the check is due again. The worker reads neither.
static ui_ghota_check_fn_t s_ghota_check_fn;
static bool s_ghota_checked_once;      // false until an auto-check has been queued
static int64_t s_ghota_last_check_us;  // esp_timer time the last auto-check was queued
#define GHOTA_CHECK_INTERVAL_US (24LL * 60 * 60 * 1000000) // at most once per day
static int s_play_podcast_skip_s;     // skip_seconds of the podcast currently playing
static int s_play_podcast_id;         // id of the podcast currently playing (0 = none)
// Podcast playback resume point (last interrupted episode only), persisted in
// NVS so it survives a reboot (there is no shutdown hook: the device can lose
// power at any time). Written immediately when an episode starts, then updated
// on a throttle while it plays; cleared on explicit Stop or natural end.
static config_resume_t s_resume;
static uint32_t s_resume_last_pos_ms;
static int64_t  s_resume_last_write_us;
#define RESUME_WRITE_INTERVAL_US (12LL * 1000000)  // throttle NVS writes during playback

static uint32_t s_generic_resume_last_pos_ms;
static int64_t  s_generic_resume_last_write_us;

typedef struct {
    play_ctx_t play_ctx;
    int index;
    // Full PODCAST_URL_MAX+1: this key must match what the tick writer hashed,
    // and episode URLs reach 512 chars.
    char path_or_url[PODCAST_URL_MAX + 1];
    uint32_t pos_ms;
} resume_dialog_ctx_t;

static resume_dialog_ctx_t s_resume_dlg;
// Set when the user presses Stop. The audio layer takes a moment to actually tear
// down (a source can hold seconds of buffered PCM), so the mini bar would linger.
// This hides it at once; it self-clears once playback has really gone idle.
static volatile bool s_user_stopped;
// Alarm engine (all on the LVGL task, driven by the 1 Hz block in
// sleep_timer_cb). IDLE waits for the wall clock to hit any of the
// CFG_MAX_ALARMS configured time/days (lowest index wins on a same-minute
// tie); RINGING plays the source with a volume ramp and auto-stops; SNOOZED
// re-fires after +10 min. Only one alarm rings/snoozes at a time:
// s_alarm_active_idx records which, and RINGING/SNOOZED code reads that one
// alarm's config. Snooze is RAM-only (a reboot forgets it).
typedef enum { ALARM_IDLE, ALARM_RINGING, ALARM_SNOOZED } alarm_state_t;
static alarm_state_t s_alarm_state;
static alarm_state_t s_alarm_state_shown;  // last state the home screen reflects
static int s_alarm_active_idx;         // which alarms[] is ringing/snoozed
static int64_t s_alarm_fired_min[CFG_MAX_ALARMS]; // per-alarm fire latch, see alarm_latch_key
static bool s_alarm_ramp_done;          // the 60 s ramp landed on the target volume
static time_t  s_alarm_snooze_until;   // absolute epoch of the snooze re-fire
static int64_t s_alarm_ring_start_us;  // esp_timer clock: ramp + auto-stop timing
static int     s_alarm_saved_vol;      // user volume, restored at alarm end
static bool    s_alarm_beeping;        // the beep fallback took over this ring
static bool    s_alarm_beep_confirmed; // the beep was observed actually sounding
                                       // (arbiter == BEEP): only then stop retrying
static volatile bool s_beep_stop;      // set by ui_play/ui_stop: end the beep loop
static time_t  s_last_wall;            // previous 1 Hz wall clock (SNTP jump guard)

// Sunrise light (C1): progressive backlight ramp during an alarm's sunrise
// minutes before it fires. Only entered from the asleep + nothing-playing
// state. While the ramp runs, s_asleep STAYS true on purpose: the sleep
// countdown in the 50 ms tick is neutralized for free (it only arms when
// !s_asleep), and a touch rides the normal wake path (exit_sleep: backlight
// 100%), which the 1 Hz sunrise block then detects as the cancel edge.
// The percent is recomputed from the wall clock every tick, never
// accumulated. s_sunrise_block_* latch one canceled occurrence (alarm index
// + fire epoch minute) so a touch-cancel does not re-enter seconds later.
static bool    s_sunrise_active;
static int     s_sunrise_idx;           // which alarms[] the ramp is for
static int     s_sunrise_pct;           // last percent handed to bl_set
static int     s_sunrise_log_tick;      // 30 s ramp log divider
static int     s_sunrise_block_idx = -1;
static int64_t s_sunrise_block_min;     // fire epoch minute of the canceled occurrence

// Sleep timer (A2, RAM only, never persisted). esp_timer based, like the alarm
// ramp, so it is immune to an SNTP wall-clock jump. s_sleep_choice mirrors the
// web API's "value" (0=off, -1=end-of-track, else minutes armed): it is what the
// device button cycles and what a custom test value from the web looks like, but
// the engine and the auto-advance block only ever read s_sleep_stop_at_us /
// s_sleep_end_of_track (see sleep_arm).
static int     s_sleep_choice;       // 0=off, -1=end-of-track, else minutes armed
static int64_t s_sleep_stop_at_us;   // esp_timer deadline, 0 = off or end-of-track mode
static bool    s_sleep_end_of_track; // stop when the current track ends instead of a deadline
// Fade-out over the last SLEEP_FADE_MS of a deadline. s_sleep_fade_saved is
// the volume at fade start (-1 = no fade running), restored by sleep_clear and
// sleep_arm. s_sleep_fade_last is the value the fade last set: any other
// volume means the user moved it, which ends the fade and keeps their value.
#define SLEEP_FADE_MS 30000
static int     s_sleep_fade_saved = -1;
static int     s_sleep_fade_last;
static bool    s_sleep_fade_off;     // user overrode this deadline's fade
static podcast_episode_t *s_episodes;  // browse buffer (last opened podcast), PSRAM
static size_t s_ep_count;
static bool  *s_ep_new;     // per browse row: red "new" dot (podcast_new), PSRAM
static size_t s_ep_new_n;   // valid entries in s_ep_new
// Snapshot of the episode list of the podcast that is playing, so next/previous
// and auto-advance follow that podcast even after the user browses to a different
// one (which overwrites s_episodes above). PSRAM-backed: the array is ~23 KB.
static podcast_episode_t *s_play_eps;
static size_t s_play_ep_count;
// The episode buffers are sized to the actual episode count (PSRAM), grown as
// needed, so a feed with many episodes is held without a fixed 30-entry cap.
static size_t s_episodes_cap;
static size_t s_play_eps_cap;

// Ensure *ptr holds at least `need` episode slots in PSRAM. Returns false on OOM.
static bool ensure_eps(podcast_episode_t **ptr, size_t *cap, size_t need)
{
    if (need == 0) need = 1;
    if (*ptr && *cap >= need) return true;
    free(*ptr);
    *ptr = heap_caps_malloc(sizeof(podcast_episode_t) * need, MALLOC_CAP_SPIRAM);
    *cap = *ptr ? need : 0;
    return *ptr != NULL;
}
#define SD_DIR_MAX      256
#define SD_BROWSE_MAX   256
static char s_sd_dir[SD_DIR_MAX];   // directory being browsed on the SD screen ("" = root)
static source_sd_entry_t *s_sd_entries;  // PSRAM listing of s_sd_dir (folders + files)
static size_t s_sd_entry_count;
static char (*s_sd_names)[SOURCE_SD_NAME_MAX];  // playable files in s_sd_dir (PSRAM, ui_start)
static size_t s_sd_count;
// Snapshot of the folder that is playing, so next/previous and auto-advance stay
// in it even if the user browses elsewhere (mirrors the podcast snapshot above).
static char s_play_sd_dir[SD_DIR_MAX];
static char (*s_play_sd_names)[SOURCE_SD_NAME_MAX];  // PSRAM
static size_t s_play_sd_count;

// Library (tag-based) browse + playback. Names buffer holds artists or albums;
// the track title/path buffers (PSRAM) hold the album being browsed, snapshotted
// into the play buffers when a track starts so auto-advance stays on that album.
#define LIB_DISP_MAX 128
static char (*s_lib_names)[LIB_NAME_MAX];  // PSRAM, allocated in ui_start
static size_t s_lib_name_count;
static char s_lib_artist[LIB_NAME_MAX];
static char s_lib_album[LIB_NAME_MAX];
static char (*s_lib_titles)[LIB_NAME_MAX];   // PSRAM: browsed album's track titles
static char (*s_lib_paths)[LIB_PATH_MAX];    // PSRAM: browsed album's track paths
static size_t s_lib_track_count;
static char (*s_play_lib_titles)[LIB_NAME_MAX];  // PSRAM: playing album snapshot
static char (*s_play_lib_paths)[LIB_PATH_MAX];   // PSRAM
static size_t s_play_lib_count;

static bool get_current_playing_path_or_url(char *out_path, size_t max_len)
{
    if (s_play_ctx == PLAY_CTX_SD) {
        if (!s_play_sd_names || s_play_index < 0 || (size_t)s_play_index >= s_play_sd_count) return false;
        char tmp[16 + SD_DIR_MAX + SOURCE_SD_NAME_MAX];
        if (s_play_sd_dir[0]) {
            snprintf(tmp, sizeof(tmp), "/sdcard/%s/%s", s_play_sd_dir, s_play_sd_names[s_play_index]);
        } else {
            snprintf(tmp, sizeof(tmp), "/sdcard/%s", s_play_sd_names[s_play_index]);
        }
        strlcpy(out_path, tmp, max_len);
        return true;
    } else if (s_play_ctx == PLAY_CTX_PODCAST) {
        if (!s_play_eps || s_play_index < 0 || (size_t)s_play_index >= s_play_ep_count) return false;
        const podcast_episode_t *ep = &s_play_eps[s_play_index];
        const char *p = ep->cached ? ep->cache_path : ep->episode_url;
        if (!p || p[0] == '\0') return false;
        strlcpy(out_path, p, max_len);
        return true;
    }
    return false;
}

static void podcast_resume_save_current_position(void)
{
    if (s_play_ctx == PLAY_CTX_PODCAST || s_play_ctx == PLAY_CTX_SD) {
        char path_or_url[PODCAST_URL_MAX + 1];  // full-length: the reader hashes the same string
        if (get_current_playing_path_or_url(path_or_url, sizeof(path_or_url))) {
            uint32_t pos = 0, dur = 0;
            decode_progress(&pos, &dur);
            uint32_t total_dur = (s_play_ctx == PLAY_CTX_PODCAST && s_np_dur_override_ms > 0)
                                 ? s_np_dur_override_ms : dur;
            podcast_resume_set(path_or_url, pos, total_dur);
            s_generic_resume_last_pos_ms = pos;
            s_generic_resume_last_write_us = esp_timer_get_time();
        }
    }
}

// ---- Backlight (LEDC PWM) ----
// The backlight pin used to be a plain GPIO; it is driven by LEDC PWM so the
// sunrise light (C1) can ramp it. Static here on purpose: every caller lives
// in this file and there is no host-testable logic, so a separate component
// would be an abstraction for single-use code.

#define BL_LEDC_MODE     LEDC_LOW_SPEED_MODE
#define BL_LEDC_TIMER    LEDC_TIMER_0
#define BL_LEDC_CHANNEL  LEDC_CHANNEL_0
#define BL_LEDC_FREQ_HZ  25000  // above the audible range (no PWM whine)
#define BL_DUTY_MAX      1023   // 10-bit resolution

// Set the backlight brightness 0..100. Gamma: perceived brightness follows
// roughly the square root of the duty, so duty proportional to percent
// squared makes the sunrise ramp look linear to the eye.
static void bl_set(int percent)
{
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    uint32_t duty = (uint32_t)BL_DUTY_MAX * percent * percent / 10000;
    if (percent > 0 && duty == 0) duty = 1;  // never fully dark when asked lit
    ledc_set_duty(BL_LEDC_MODE, BL_LEDC_CHANNEL, duty);
    ledc_update_duty(BL_LEDC_MODE, BL_LEDC_CHANNEL);
}

// Bring up the LEDC channel dark. Order matters for the boot no-flash rule:
// first drive the pin low as a plain GPIO (same as the pre-C1 code), then
// configure the timer, then attach the channel with duty 0, so the pin never
// sees a high level between power-on and ui_start's first-frame bl_set(100).
static esp_err_t bl_init(void)
{
    gpio_config_t bl = {
        .pin_bit_mask = 1ULL << BOARD_LCD_BL_GPIO,
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&bl), TAG, "backlight gpio failed");
    gpio_set_level(BOARD_LCD_BL_GPIO, 0);

    ledc_timer_config_t tcfg = {
        .speed_mode = BL_LEDC_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = BL_LEDC_TIMER,
        .freq_hz = BL_LEDC_FREQ_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_RETURN_ON_ERROR(ledc_timer_config(&tcfg), TAG, "backlight ledc timer failed");
    ledc_channel_config_t ccfg = {
        .gpio_num = BOARD_LCD_BL_GPIO,
        .speed_mode = BL_LEDC_MODE,
        .channel = BL_LEDC_CHANNEL,
        .timer_sel = BL_LEDC_TIMER,
        .duty = 0,     // attach dark: duty 0 keeps the pin at a constant low
        .hpoint = 0,
    };
    ESP_RETURN_ON_ERROR(ledc_channel_config(&ccfg), TAG, "backlight ledc channel failed");
    return ESP_OK;
}

// ---- Display / touch bring-up ----

static esp_err_t init_display(esp_lcd_panel_io_handle_t *out_io, esp_lcd_panel_handle_t *out_panel)
{
    // Keep the backlight OFF through init: it turns on in ui_start only after
    // the first screen has rendered, so boot shows no white/garbage flash.
    ESP_RETURN_ON_ERROR(bl_init(), TAG, "backlight init failed");
    bl_set(0);

    spi_bus_config_t bus = {
        .sclk_io_num = BOARD_LCD_SCLK_GPIO,
        .mosi_io_num = BOARD_LCD_MOSI_GPIO,
        .miso_io_num = BOARD_LCD_MISO_GPIO,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = LCD_HRES * 80 * sizeof(uint16_t),
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(LCD_SPI_HOST, &bus, SPI_DMA_CH_AUTO), TAG, "spi init failed");

    esp_lcd_panel_io_spi_config_t io_cfg = {
        .cs_gpio_num = BOARD_LCD_CS_GPIO,
        .dc_gpio_num = BOARD_LCD_DC_GPIO,
        .spi_mode = 0,
        .pclk_hz = LCD_PCLK_HZ,
        .trans_queue_depth = 10,
        .lcd_cmd_bits = LCD_CMD_BITS,
        .lcd_param_bits = LCD_PARAM_BITS,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_SPI_HOST, &io_cfg, out_io),
                        TAG, "panel io failed");

    esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = -1,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_BGR,
        .bits_per_pixel = 16,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_ili9341(*out_io, &panel_cfg, out_panel), TAG, "ili9341 failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(*out_panel), TAG, "panel reset failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(*out_panel), TAG, "panel init failed");
    // This LCDWIKI ILI9341V panel needs color inversion (kidpod's ESPHome
    // config uses invert_colors: true for the same module). Without it every
    // color renders complemented: white shows black, orange shows blue. The
    // pre-theme UI unknowingly ran that way (LVGL light theme looked dark).
    // ui.panel_invert (default 1) lets another panel batch turn it off from
    // the web page; boot-applied only.
    esp_lcd_panel_invert_color(*out_panel, config_store_get()->ui.panel_invert != 0);
    // Mirror is applied via the esp_lvgl_port rotation config (see ui_start),
    // because the port re-applies orientation when the display is added.
    esp_lcd_panel_disp_on_off(*out_panel, true);
    return ESP_OK;
}

static esp_err_t init_touch(i2c_master_bus_handle_t i2c_bus, esp_lcd_touch_handle_t *out_touch)
{
    esp_lcd_panel_io_handle_t tio;
    esp_lcd_panel_io_i2c_config_t tio_cfg = ESP_LCD_TOUCH_IO_I2C_FT5x06_CONFIG();
    tio_cfg.scl_speed_hz = 400000;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_i2c(i2c_bus, &tio_cfg, &tio), TAG, "touch io failed");

    esp_lcd_touch_config_t tcfg = {
        .x_max = LCD_HRES,
        .y_max = LCD_VRES,
        .rst_gpio_num = BOARD_TOUCH_RST_GPIO,
        .int_gpio_num = BOARD_TOUCH_INT_GPIO,
        // Touch X is already aligned to the (X-mirrored) panel image; no extra
        // touch mirror, otherwise off-center targets land on the wrong side.
    };
    return esp_lcd_touch_new_i2c_ft5x06(tio, &tcfg, out_touch);
}

// Apply an orientation. The display side is hardware (ILI9341 MADCTL): setting
// the LVGL rotation fires LV_EVENT_RESOLUTION_CHANGED and esp_lvgl_port combines
// it with the base config ({mirror_x=1}) into the panel swap/mirror. ROTATION_270
// is the right-side-up landscape for this enclosure (ROTATION_90 renders upside
// down, checked on the device).
// Touch: nothing to do. This LVGL version rotates pointer input itself
// (lv_display_rotate_point, called from lv_indev.c), so the esp_lcd_touch
// swap/mirror flags MUST stay off: setting them double-transforms the taps
// (verified on the device by logging raw vs LVGL points).
static void apply_orientation(bool landscape)
{
    lv_display_set_rotation(s_disp, landscape ? LV_DISPLAY_ROTATION_270
                                              : LV_DISPLAY_ROTATION_0);
    s_landscape = landscape;
}

// Apply the configured POSIX TZ string to the C library, so localtime_r
// converts SNTP's UTC epoch to local wall time (DST included).
static void apply_tz(const char *tz)
{
    setenv("TZ", tz, 1);
    tzset();
}

// True once the system clock holds a plausible time (SNTP has synced at least
// once). Gates the home clock display and, later, alarm firing.
static bool time_valid(void)
{
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    return (tmv.tm_year + 1900) >= 2025;
}

// Parental quiet hours: true while a configured no-playback window is open.
// Fail-open without valid time (same gate philosophy as the alarm).
static bool quiet_active(void)
{
    if (!time_valid()) return false;
    const config_t *c = config_store_get();
    if (!c) return false;
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    int now_min = tmv.tm_hour * 60 + tmv.tm_min;
    int today = (tmv.tm_wday + 6) % 7;  // 0=Monday, same mapping as the alarm
    for (int i = 0; i < CFG_QUIET_WINDOWS; i++) {
        const config_quiet_window_t *w = &c->quiet[i];
        if (quiet_window_hit(w->enabled, w->days,
                             w->start_hour * 60 + w->start_minute,
                             w->end_hour * 60 + w->end_minute, now_min, today))
            return true;
    }
    return false;
}

// Local calendar day as yyyymmdd, or 0 before the first SNTP sync (usage.c
// drops ticks and queries on 0, so nothing is counted with an invalid clock).
static int date_today(void)
{
    if (!time_valid()) return 0;
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    return (tmv.tm_year + 1900) * 10000 + (tmv.tm_mon + 1) * 100 + tmv.tm_mday;
}

// Parental daily usage limit: true once today's counted usage (listening +
// game time, accumulated in the 1 Hz block) has consumed the configured
// quota. Fail-open without valid time, same gate philosophy as quiet hours.
static bool limit_hit(void)
{
    const config_t *c = config_store_get();
    if (!c || !c->daily_limit.enabled) return false;
    int today = date_today();
    if (today == 0) return false;
    return usage_today(today) >= c->daily_limit.minutes * 60;
}

// Any parental block active (quiet hours or exhausted daily limit). Used
// where a toast is not wanted (home tile greying, debug-nav refusal).
static bool parental_blocked(void)
{
    return quiet_active() || limit_hit();
}

// Token colors, derived from the applied dark flag and accent palette so all
// five accents keep working. Read s_dark_applied/s_accent_applied, which
// apply_theme sets first, so the mini bar and toast can reuse them.
static lv_palette_t th_palette(void)
{
    int a = (s_accent_applied >= 0 && s_accent_applied < ACCENT_COUNT) ? s_accent_applied : 0;
    return ACCENTS[a].primary;
}
static bool th_dark(void) { return s_dark_applied == 1; }
static lv_color_t col_accent(void)     { return lv_palette_main(th_palette()); }
static lv_color_t col_surface(void)    { return th_dark() ? lv_color_hex(0x23262C) : lv_color_white(); }
static lv_color_t col_surface_pr(void) { return th_dark() ? lv_color_hex(0x2E323A) : lv_palette_lighten(th_palette(), 4); }
static lv_color_t col_hairline(void)   { return th_dark() ? lv_color_hex(0x32363E) : lv_palette_lighten(LV_PALETTE_GREY, 4); }
static lv_color_t col_muted(void)      { return th_dark() ? lv_color_hex(0x9AA0A8) : lv_color_hex(0x6A6F76); }

// Child-theme callback: after the default theme styles an object, add our
// per-theme layer. Screens (no parent) get the wash; buttons, list rows,
// tables and buttonmatrices get the "playful tiles" look. Builder-set local
// styles (e.g. the theme picker swatches) still override this layer.
// lv_obj_check_type matches the exact class. List rows are plain buttons, so
// list_add_row strips this layer and attaches the row styles itself (rows must
// stay readable, not white-on-accent).
static void bugne_theme_apply(lv_theme_t *th, lv_obj_t *obj)
{
    (void)th;
    if (lv_obj_get_parent(obj) == NULL) {
        lv_obj_add_style(obj, &s_th_scr, 0);
    } else if (lv_obj_check_type(obj, &lv_button_class)) {
        lv_obj_add_style(obj, &s_th_btn, 0);
        lv_obj_add_style(obj, &s_th_btn_pr, LV_STATE_PRESSED);
        lv_obj_add_style(obj, &s_th_btn_dis, LV_STATE_DISABLED);
    } else if (lv_obj_check_type(obj, &lv_table_class)) {
        lv_obj_add_style(obj, &s_th_table, 0);
        lv_obj_add_style(obj, &s_th_table_items, LV_PART_ITEMS);
    } else if (lv_obj_check_type(obj, &lv_buttonmatrix_class)) {
        lv_obj_add_style(obj, &s_th_btnm, 0);
        lv_obj_add_style(obj, &s_th_btnm_items, LV_PART_ITEMS);
        lv_obj_add_style(obj, &s_th_btnm_items_pr, LV_PART_ITEMS | LV_STATE_PRESSED);
    }
}

// Apply a theme (dark mode + accent color). lv_theme_default_init
// re-initializes its single static theme in place and
// lv_obj_report_style_change(NULL) restyles every existing widget live, so no
// screen rebuild is needed (the mini bar is the one exception: its accent bg
// is local, so sleep_timer_cb recreates it after calling this). Secondary
// stays RED and the font becomes bugne_font_14 (same 14 px metrics as the
// per-screen font sets, which stay as belt and suspenders).
static void apply_theme(bool dark, int accent)
{
    if (accent < 0 || accent >= ACCENT_COUNT) accent = 0;
    s_dark_applied = dark ? 1 : 0;  // first: the col_* helpers read these
    s_accent_applied = accent;
    lv_palette_t primary = ACCENTS[accent].primary;
    lv_theme_default_init(s_disp, lv_palette_main(primary),
                          lv_palette_main(LV_PALETTE_RED), dark, &bugne_font_14);

    const lv_color_t accent_c   = col_accent();
    const lv_color_t accent_pr  = lv_palette_darken(primary, dark ? 2 : 1);
    const lv_color_t surface    = col_surface();
    const lv_color_t surface_pr = col_surface_pr();
    // Disabled text: an explicit color, because the base styles set white text
    // and white at 40% opa would vanish on a light SURFACE.
    const lv_color_t dis_text   = dark ? lv_color_white() : lv_color_black();

    for (int i = 0; i < THEME_STYLE_COUNT; i++) lv_style_reset(THEME_STYLES[i]);

    // Screens: pastel wash of the accent in light mode; dark keeps stock bg.
    if (!dark) lv_style_set_bg_color(&s_th_scr, lv_palette_lighten(primary, 5));

    // Plain buttons: rounded accent, white text.
    lv_style_set_bg_color(&s_th_btn, accent_c);
    lv_style_set_text_color(&s_th_btn, lv_color_white());
    lv_style_set_radius(&s_th_btn, RADIUS_BTN);
    lv_style_set_border_width(&s_th_btn, 0);
    lv_style_set_bg_color(&s_th_btn_pr, accent_pr);
    lv_style_set_bg_color(&s_th_btn_dis, surface);
    lv_style_set_text_color(&s_th_btn_dis, dis_text);
    lv_style_set_text_opa(&s_th_btn_dis, LV_OPA_40);

    // Lists: invisible container, rows as rounded SURFACE cards with the
    // default (readable) text color.
    lv_style_set_bg_opa(&s_th_list, LV_OPA_TRANSP);
    lv_style_set_border_width(&s_th_list, 0);
    lv_style_set_radius(&s_th_list, 0);
    lv_style_set_pad_hor(&s_th_list, PAD_SIDE);
    lv_style_set_pad_row(&s_th_list, 6);
    lv_style_set_bg_color(&s_th_row, surface);
    lv_style_set_bg_opa(&s_th_row, LV_OPA_COVER);
    lv_style_set_radius(&s_th_row, RADIUS_BTN);
    lv_style_set_border_width(&s_th_row, 0);
    // pad 14 + the 16 px text line = 44 px rows (the tap-target floor;
    // pad 12 measured only 40 px on a bench screenshot).
    lv_style_set_pad_ver(&s_th_row, 14);
    lv_style_set_pad_hor(&s_th_row, 14);
    lv_style_set_bg_color(&s_th_row_pr, surface_pr);
    // What the default theme gave the deprecated lv_list classes and our
    // layer above does not override (lv_theme_default.c list_bg, list_btn,
    // pressed, list_item_grow, bg_color_grey), so list_create/list_add_row/
    // list_add_text render exactly like lv_list did.
    lv_style_set_pad_ver(&s_th_list, 0);
    lv_style_set_pad_column(&s_th_list, 0);
    lv_style_set_clip_corner(&s_th_list, true);
    lv_style_set_pad_column(&s_th_lrow, lv_dpx(10));
    lv_style_set_recolor(&s_th_lrow_pr, lv_color_black());
    lv_style_set_recolor_opa(&s_th_lrow_pr, 35);
    lv_style_set_transform_width(&s_th_lrow_pr, lv_dpx(16));
    lv_style_set_bg_color(&s_th_ltext, dark ? lv_color_hex(0x2f3237)
                                            : lv_palette_lighten(LV_PALETTE_GREY, 2));
    lv_style_set_bg_opa(&s_th_ltext, LV_OPA_COVER);
    lv_style_set_transform_width(&s_th_ltext, lv_dpx(16));

    // Episodes table: flat with hairline separators (an lv_table cannot do
    // per-row cards; see ep_table_draw_cb for the offline greying).
    lv_style_set_bg_opa(&s_th_table, LV_OPA_TRANSP);
    lv_style_set_border_width(&s_th_table, 0);
    // pad 13 + 17 px line + 1 px hairline = 44 px rows (same tap-target
    // floor as the list rows above; pad 12 measured 42 px on the bench).
    lv_style_set_pad_ver(&s_th_table_items, 13);
    lv_style_set_pad_hor(&s_th_table_items, 14);
    lv_style_set_border_width(&s_th_table_items, 1);
    lv_style_set_border_color(&s_th_table_items, col_hairline());
    lv_style_set_border_side(&s_th_table_items, LV_BORDER_SIDE_BOTTOM);

    // Game keypad: rounded SURFACE keys on a bare container (the default card
    // behind white keys would hide them in light mode); pressed key = accent.
    lv_style_set_bg_opa(&s_th_btnm, LV_OPA_TRANSP);
    lv_style_set_border_width(&s_th_btnm, 0);
    lv_style_set_bg_color(&s_th_btnm_items, surface);
    lv_style_set_radius(&s_th_btnm_items, RADIUS_BTN);
    lv_style_set_bg_color(&s_th_btnm_items_pr, accent_c);
    lv_style_set_text_color(&s_th_btnm_items_pr, lv_color_white());

    // Secondary text token, attached by muted().
    lv_style_set_text_color(&s_th_muted, col_muted());

    // Home tiles and round icon buttons: filled here so a live theme switch
    // restyles them; attached by their builders (see the declaration comment).
    lv_style_set_radius(&s_tile, RADIUS_TILE);
    lv_style_set_bg_color(&s_tile, accent_c);
    lv_style_set_text_color(&s_tile, lv_color_white());
    lv_style_set_border_width(&s_tile, 0);
    lv_style_set_bg_color(&s_tile_pr, accent_pr);
    lv_style_set_bg_color(&s_tile_dis, surface);
    lv_style_set_text_color(&s_tile_dis, dis_text);
    lv_style_set_text_opa(&s_tile_dis, LV_OPA_40);
    lv_style_set_radius(&s_round_accent, LV_RADIUS_CIRCLE);
    lv_style_set_bg_color(&s_round_accent, accent_c);
    lv_style_set_text_color(&s_round_accent, lv_color_white());
    lv_style_set_border_width(&s_round_accent, 0);
    lv_style_set_bg_color(&s_round_accent_pr, accent_pr);
    lv_style_set_radius(&s_round_surface, LV_RADIUS_CIRCLE);
    lv_style_set_bg_color(&s_round_surface, surface);
    // Every lv_button also gets s_th_btn's white text from bugne_theme_apply,
    // which would vanish on this style's light SURFACE bg in light mode:
    // override it with the same readable color used for disabled text.
    lv_style_set_text_color(&s_round_surface, dis_text);
    lv_style_set_border_width(&s_round_surface, 0);
    lv_style_set_bg_color(&s_round_surface_pr, surface_pr);

    // Alarm day-chip checked state: accent bg, white text (see build_settings_alarm).
    lv_style_set_bg_color(&s_chip_ck, accent_c);
    lv_style_set_text_color(&s_chip_ck, lv_color_white());

    lv_obj_report_style_change(NULL);
}

// Secondary text (artist, times, hints): the muted token color, via a theme
// style so a live dark/light switch restyles these labels in place.
static void muted(lv_obj_t *label) { lv_obj_add_style(label, &s_th_muted, 0); }

// ---- Playback worker ----

static bool s_save_failed_pending;

static bool config_saved(esp_err_t err)
{
    if (err == ESP_OK) return true;
    __atomic_store_n(&s_save_failed_pending, true, __ATOMIC_RELEASE);
    return false;
}

static void dljob_persist(void) { config_saved(config_store_set_dljob(&s_dljob)); }
static void resume_persist(void) { config_saved(config_store_set_resume(&s_resume)); }

static bool play_current(uint32_t generation)
{
    taskENTER_CRITICAL(&s_play_mux);
    bool current = generation == s_play_generation && !s_stop_requested;
    taskEXIT_CRITICAL(&s_play_mux);
    return current;
}

static bool play_worker_current(void)
{
    taskENTER_CRITICAL(&s_play_mux);
    bool current = s_worker_generation == s_play_generation && !s_stop_requested;
    taskEXIT_CRITICAL(&s_play_mux);
    return current;
}

static void refresh_cancel(void)
{
    taskENTER_CRITICAL(&s_refresh_mux);
    s_refresh_generation++;
    s_refresh_cancel = true;
    taskEXIT_CRITICAL(&s_refresh_mux);
}

static bool refresh_begin(uint32_t generation)
{
    taskENTER_CRITICAL(&s_refresh_mux);
    bool current = generation == s_refresh_generation;
    if (current) s_refresh_cancel = false;
    taskEXIT_CRITICAL(&s_refresh_mux);
    return current;
}

static void refresh_finished(uint32_t generation, bool ok)
{
    taskENTER_CRITICAL(&s_refresh_mux);
    if (generation == s_refresh_owner_generation) {
        s_refresh_ok = ok && generation == s_refresh_generation && !s_refresh_cancel;
        s_refreshing = false;
        s_refresh_done = true;
    }
    taskEXIT_CRITICAL(&s_refresh_mux);
}

static void play_cancel(void)
{
    taskENTER_CRITICAL(&s_play_mux);
    s_play_generation++;
    s_stop_requested = true;
    s_advance = false;
    s_play_retrying = false;
    taskEXIT_CRITICAL(&s_play_mux);
}

static void play_ended(const play_req_t *req, bool completed, bool failed)
{
    taskENTER_CRITICAL(&s_play_mux);
    if (req->generation == s_play_generation && !s_stop_requested) {
        if (completed && req->play_ctx != PLAY_CTX_NONE) {
            s_advance_generation = req->generation;
            s_advance = true;
        }
        s_play_failed_local = req->is_file;
        s_play_failed = failed;
    }
    taskEXIT_CRITICAL(&s_play_mux);
}

static void play_retrying(uint32_t generation, bool retrying)
{
    taskENTER_CRITICAL(&s_play_mux);
    if (generation == s_play_generation && !s_stop_requested)
        s_play_retrying = retrying;
    taskEXIT_CRITICAL(&s_play_mux);
}

// True if podcast `p` is within the current job's scope.
static bool job_in_scope(const config_podcast_t *p)
{
    return s_dljob.scope_all || p->id == s_dljob.pod_id;
}

// Refresh the in-scope feed(s) before downloading (new mode only). Returns false
// if interrupted by a pause/cancel before finishing (so it re-refreshes next run).
static bool job_refresh(void)
{
    s_dl_phase = UI_DL_REFRESHING;
    const config_t *c = config_store_get();
    for (size_t i = 0; c && i < c->podcast_count; i++) {
        if (s_dl_cancel || uxQueueMessagesWaiting(s_play_q) > 0) return false;
        const config_podcast_t *p = &c->podcasts[i];
        if (!job_in_scope(p) || p->rss_url[0] == '\0') continue;
        podcast_refresh_cancelable(p->id, p->title, p->rss_url, &s_dl_cancel);
    }
    return !s_dl_cancel && uxQueueMessagesWaiting(s_play_q) == 0;
}

// New-episode markers (podcast_new.h): drop those of `pod_id` whose episode is
// no longer in the manifest or no longer on the card. eps[].cached must be
// current. Any task (podcast_new locks internally).
static void podnew_retain_cached(int pod_id, const podcast_episode_t *eps, size_t n)
{
    if (podcast_new_count(pod_id) == 0) return;  // common case: nothing to scan
    uint64_t *keep = n ? heap_caps_malloc(n * sizeof(uint64_t), MALLOC_CAP_SPIRAM) : NULL;
    if (n && !keep) return;  // keep the markers rather than drop them on OOM
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        if (eps[i].cached) keep[k++] = podcast_new_hash(eps[i].episode_url);
    }
    podcast_new_retain(pod_id, keep, k);
    free(keep);
}

// True when the red "new episode" dots are on (ui.podcast_new_badge).
static bool podnew_on(void)
{
    const config_t *c = config_store_get();
    return c && c->ui.podcast_new_badge == 1;
}

// Notification red dot, same look as the memos / update dots.
static lv_obj_t *podnew_dot(lv_obj_t *parent)
{
    lv_obj_t *dot = lv_obj_create(parent);
    lv_obj_set_size(dot, 12, 12);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(dot, lv_color_hex(0xE53935), 0);  // notification red
    lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(dot, lv_color_white(), 0);    // ring: visible on any surface
    lv_obj_set_style_border_width(dot, 2, 0);
    lv_obj_set_style_pad_all(dot, 0, 0);
    lv_obj_set_clickable(dot, false);
    lv_obj_set_scrollable(dot, false);
    return dot;
}

// Publication-date sort keys of a manifest, for the "keep N" window
// (podcast_keep_in_window). PSRAM, caller frees. NULL when there is no limit
// or the allocation fails: NULL keys mean the positional window.
static int *keep_date_keys(const podcast_episode_t *eps, size_t n, int keep)
{
    if (keep <= 0 || n == 0) return NULL;
    int *keys = heap_caps_malloc(n * sizeof(int), MALLOC_CAP_SPIRAM);
    if (!keys) return NULL;
    for (size_t e = 0; e < n; e++) keys[e] = podcast_date_key(eps[e].date);
    return keys;
}

// Run the persisted background download job on the worker. Resumes from the saved
// cursor, refreshes first when in "new" mode, skips cached episodes, and persists
// the cursor as it goes. On a pause/cancel (s_dl_cancel) it saves the cursor and
// returns with the job still active; on completion it clears the job.
// A downloaded episode file that must survive the episode limit: the one
// playing (or last played), a favorite, an alarm track. Paths are compared as
// stored: favorites and alarms keep them relative to the SD root.
static bool keep_protected(const char *abs, const config_t *c)
{
    if (s_now_target[0] && strcmp(abs, s_now_target) == 0) return true;
    const char *rel = (strncmp(abs, "/sdcard/", 8) == 0) ? abs + 8 : abs;
    for (size_t i = 0; i < c->favorite_count; i++) {
        if (c->favorites[i].type == 1 && strcmp(c->favorites[i].path, rel) == 0) return true;
    }
    for (int i = 0; i < CFG_MAX_ALARMS; i++) {
        if (c->alarms[i].sd_path[0] && strcmp(c->alarms[i].sd_path, rel) == 0) return true;
    }
    return false;
}

// Apply keep_episodes to every in-scope podcast: delete the downloaded files
// outside the N latest by date (the first N of the manifest when any date is
// unreadable, see podcast_keep_in_window). The episodes stay listed and
// stream. Worker task only (SD I/O).
static void job_prune(const config_t *c)
{
    for (size_t i = 0; i < c->podcast_count && !s_dl_cancel; i++) {
        const config_podcast_t *p = &c->podcasts[i];
        if (!job_in_scope(p) || p->keep_episodes <= 0) continue;
        podcast_episode_t *eps = NULL;
        size_t cap = 0, n = 0;
        if (podcast_read_manifest(p->id, &eps, &cap, &n) != ESP_OK || n <= (size_t)p->keep_episodes) {
            free(eps);
            continue;
        }
        bool *flags = heap_caps_calloc(3 * n, sizeof(bool), MALLOC_CAP_SPIRAM);
        if (!flags) { free(eps); continue; }
        // No keys here means the allocation failed (keep > 0 and n > keep). Do
        // not prune by position then: the download loop may get its keys and
        // re-fetch what a positional prune deleted. Not pruning is the safe miss.
        int *keys = keep_date_keys(eps, n, p->keep_episodes);
        if (!keys) { free(flags); free(eps); continue; }
        bool *cached = flags, *prot = flags + n, *del = flags + 2 * n;
        for (size_t e = 0; e < n; e++) {
            cached[e] = eps[e].cached;
            prot[e] = cached[e] && keep_protected(eps[e].cache_path, c);
        }
        int removed = 0;
        uint64_t freed = 0;
        if (podcast_keep_select(cached, prot, keys, n, p->keep_episodes, del) > 0) {
            for (size_t e = 0; e < n && !s_dl_cancel; e++) {
                if (!del[e]) continue;
                struct stat st;
                uint64_t sz = (stat(eps[e].cache_path, &st) == 0) ? (uint64_t)st.st_size : 0;
                if (unlink(eps[e].cache_path) == 0) {
                    removed++; freed += sz;
                    podcast_new_clear(eps[e].episode_url);  // off the card: no longer new
                }
            }
        }
        if (removed) {
            ESP_LOGI(TAG, "podcast %d: keep %d, deleted %d older episode(s), %llu MB freed",
                     p->id, p->keep_episodes, removed, (unsigned long long)(freed / (1024 * 1024)));
        }
        free(keys);
        free(flags);
        free(eps);
    }
}

// The daily firmware update check (REQ_UPDATE_CHECK): header-only fetch of
// the latest release, result cached by web_config for the Settings red dot.
// Install stays manual. Not cancellable: bounded by the HTTP timeouts.
static void update_check_run(void)
{
    if (!s_ghota_check_fn) return;
    char latest[32];
    bool update = false;
    if (s_ghota_check_fn(latest, sizeof(latest), &update) == ESP_OK) {
        ESP_LOGI(TAG, "ghota auto-check: current=%s latest=%s update=%s",
                 esp_app_get_description()->version, latest, update ? "true" : "false");
    } else {
        ESP_LOGW(TAG, "ghota auto-check: failed (no release reachable or check error)");
    }
}

static void worker_run_job(void)
{
    const config_t *c = config_store_get();
    if (!c) { s_downloading = false; return; }

    // The job may have sat queued while playback started (s_downloading only
    // turns on here, so the scheduler could not pause it in time): bail out at
    // once and let the scheduler reschedule when idle again.
    if (s_dl_cancel || audio_is_active() || uxQueueMessagesWaiting(s_play_q) > 0) {
        s_downloading = false;
        return;
    }

    // Phase 1+2: refresh feeds (new mode) then download episodes. Skipped on resume
    // once downloads_done, so an interrupted library scan does not redo downloads.
    if (!s_dljob.downloads_done) {
        if (!s_dljob.force && !s_dljob.refresh_done) {
            if (!job_refresh()) { s_downloading = false; return; }  // interrupted: resume later
            s_dljob.refresh_done = true;
            dljob_persist();
        }
        // Episode limit: delete what falls outside each podcast's window before
        // fetching, so the space freed serves the downloads below.
        job_prune(c);
        if (s_dl_cancel) { s_downloading = false; return; }
        s_dl_phase = UI_DL_DOWNLOADING;

        // Resume target captured before we overwrite the cursor below.
        int resume_pod = s_dljob.cur_pod_id, resume_ep = s_dljob.cur_ep_idx;

        // Pass 1: scope total + how many episodes precede the resume point (for the bar).
        int total = 0, done = 0;
        bool before = (resume_pod != 0);
        for (size_t i = 0; i < c->podcast_count; i++) {
            const config_podcast_t *p = &c->podcasts[i];
            if (!job_in_scope(p)) continue;
            int cnt = (int)podcast_keep_window(podcast_manifest_count(p->id), p->keep_episodes);
            total += cnt;
            if (before) {
                if (p->id == resume_pod) { done += (resume_ep < cnt ? resume_ep : cnt); before = false; }
                else done += cnt;
            }
        }
        s_dl_total = total;
        s_dl_done = done;

        // Pass 2: download from the cursor.
        bool started = (resume_pod == 0);
        for (size_t i = 0; i < c->podcast_count; i++) {
            const config_podcast_t *p = &c->podcasts[i];
            if (!job_in_scope(p)) continue;
            if (!started) { if (p->id == resume_pod) started = true; else continue; }
            size_t start_ep = (p->id == resume_pod) ? (size_t)resume_ep : 0;

            podcast_episode_t *eps = NULL;
            size_t eps_cap = 0, got = 0;
            if (podcast_read_manifest(p->id, &eps, &eps_cap, &got) == ESP_ERR_NO_MEM) {
                free(eps);  // the partial list, if any
                s_downloading = false; return;
            }
            int skip_s = p->skip_seconds;
            s_dljob.cur_pod_id = p->id;
            s_dljob.cur_ep_idx = (int)start_ep;
            dljob_persist();

            // Episode limit: only the `keep` latest by date are fetched. The
            // cursor stays a manifest position; entries outside the window are
            // skipped without counting. No keys (failed allocation) means the
            // positional window.
            int *keys = keep_date_keys(eps, got, p->keep_episodes);
            for (size_t e = start_ep; e < got; e++) {
                if (s_dl_cancel) { s_dljob.cur_ep_idx = (int)e; dljob_persist(); free(keys); free(eps); s_downloading = false; return; }
                if (!podcast_keep_in_window(keys, got, p->keep_episodes, e)) continue;
                if (!s_dljob.force && eps[e].cached) {
                    s_dl_done++;
                } else {
                    // Stop cleanly when the card is almost full rather than failing on
                    // every remaining episode. Clear the job so it does not auto-resume
                    // into a full card; the user frees space and downloads again.
                    uint64_t freeb = 0;
                    if (source_sd_usage(NULL, &freeb) && freeb < DL_MIN_FREE_BYTES) {
                        ESP_LOGW(TAG, "SD almost full (%llu MB free), stopping download job",
                                 (unsigned long long)(freeb / (1024 * 1024)));
                        s_dljob.cur_ep_idx = (int)e;
                        s_dljob.active = false;
                        dljob_persist();
                        free(keys);
                        free(eps);
                        s_dl_phase = UI_DL_SDFULL;
                        s_downloading = false;
                        return;
                    }
                    esp_err_t r = podcast_download_episode(&eps[e], skip_s, &s_dl_cancel);
                    if (r != ESP_OK && s_dl_cancel) { s_dljob.cur_ep_idx = (int)e; dljob_persist(); free(keys); free(eps); s_downloading = false; return; }
                    if (r != ESP_OK) ESP_LOGW(TAG, "  episode %u of podcast %d failed (%d)", (unsigned)e, p->id, r);
                    // Only a first download is "new" (not a forced re-download),
                    // and only while the setting is on.
                    if (r == ESP_OK && !eps[e].cached && config_store_get()->ui.podcast_new_badge == 1) {
                        podcast_new_add(p->id, eps[e].episode_url);
                        s_podnew_flag = true;
                    }
                    if (r == ESP_OK) eps[e].cached = true;
                    s_dl_done++;
                }
                s_dljob.cur_ep_idx = (int)e + 1;
                if ((e & 0x7) == 0) dljob_persist();  // throttle flash writes
            }
            podnew_retain_cached(p->id, eps, got);  // forget markers of episodes gone from feed/card
            free(keys);
            free(eps);
        }

        s_dljob.downloads_done = true;  // refresh + downloads finished for this job
        dljob_persist();
    }

    // Phase 3 (auto-maintenance only): rescan the SD music library, same pause rule.
    // If the user starts playing, s_dl_cancel aborts the scan (the on-disk index is
    // left intact) and it re-runs on the next idle window.
    if (s_dljob.maint) {
        s_dl_phase = UI_DL_SCANNING;
        ESP_LOGI(TAG, "auto-maintenance: scanning the SD music library");
        library_scan_cancelable(&s_dl_cancel);
        if (s_dl_cancel) { dljob_persist(); s_downloading = false; return; }  // paused: re-scan on resume
    }

    s_dljob.active = false;  // job fully complete
    dljob_persist();
    s_dl_phase = UI_DL_IDLE;
    s_downloading = false;
    ESP_LOGI(TAG, "download job complete: %d/%d episodes", s_dl_done, s_dl_total);
}

// Alarm beep fallback tone. 1600 ms cycle: 4 bursts of 150 ms tone + 100 ms gap,
// then a 600 ms rest, repeated. Returns true when the tone should sound at t_ms.
static bool beep_pattern_on(uint32_t t_ms)
{
    if (t_ms >= 1000) return false;    // final 600 ms rest of the 1600 ms cycle
    return (t_ms % 250) < 150;         // 150 ms on, 100 ms off, four times
}

#define BEEP_RATE  22050
#define BEEP_FRAME 512   // samples per write: ~23 ms, so stop latency < 50 ms

// Generate and play the beep until s_beep_stop. Runs on the worker task (no flash
// writes, internal stack is fine). audio_write blocks on the I2S DMA, which paces
// the loop like the decoders, so no explicit delay and no watchdog concern.
static void beep_run(void)
{
    // The source this beep takes over may release the arbiter a moment later
    // (a Sendspin session ends only after the round trip to Music Assistant),
    // so retry for a few seconds like tone_run: a single attempt left the
    // timer's "time is up" screen silent.
    bool acquired = false;
    for (int i = 0; i < 80 && !s_beep_stop; i++) {
        if (audio_arbiter_acquire(AUDIO_SOURCE_BEEP) == ESP_OK) { acquired = true; break; }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (!acquired) {
        if (!s_beep_stop) ESP_LOGW(TAG, "beep: arbiter busy, giving up");
        return;
    }
    if (audio_open(BEEP_RATE, 16, 1) != ESP_OK) {
        audio_arbiter_release(AUDIO_SOURCE_BEEP);
        return;
    }
    static int16_t frame[BEEP_FRAME];
    uint32_t phase = 0;
    uint32_t t_ms = 0;
    bool prev_on = false;
    while (!s_beep_stop) {
        bool on = beep_pattern_on(t_ms);
        if (on && !prev_on) phase = 0;  // start each burst at a zero crossing (no click)
        prev_on = on;
        for (int i = 0; i < BEEP_FRAME; i++) {
            int16_t sample = 0;
            if (on) {
                sample = (int16_t)(20000.0f *
                    sinf(2.0f * (float)M_PI * 880.0f * (float)phase / BEEP_RATE));
            }
            frame[i] = sample;
            phase++;
        }
        if (audio_write(frame, sizeof(frame)) != ESP_OK) break;
        t_ms = (t_ms + BEEP_FRAME * 1000 / BEEP_RATE) % 1600;
    }
    audio_close();
    audio_arbiter_release(AUDIO_SOURCE_BEEP);
}

// ---- Metronome / reference tone (musician tools, reached from the tuner) ----
// Generated PCM like the beep (tone.c, pure), served by the worker as REQ_TONE
// under AUDIO_SOURCE_TONE. The LVGL task writes the parameters, the worker
// reads them once per frame, so a change applies live. s_tone_stop is set by
// ui_play, ui_stop and beep_start (any takeover wins, the alarm included) and
// by tick_tone when the tool screen is left.
enum { TONE_METRO, TONE_DRONE };
#define TONE_RATE  22050
#define TONE_FRAME 512   // ~23 ms per write, so a stop lands within ~50 ms
static volatile bool s_tone_stop;
static volatile bool s_tone_running;   // set by tone_start, cleared by the worker at exit
static volatile int  s_tone_mode;
static volatile int  s_metro_bpm = 100;
static volatile int  s_metro_beats = 4;
static volatile int  s_metro_subdiv = 1;  // clicks per beat, 1..TONE_SUBDIV_MAX
static volatile int  s_drone_midi = 69;  // A4
// Reference pitch of A4 in Hz, shared by the reference tone and the tuner.
// RAM-only like the other tool settings. Written by the LVGL task (a4_set),
// read per frame by the tone worker.
#define A4_HZ_MIN 430
#define A4_HZ_MAX 450
static volatile float s_a4_hz = 440.0f;
static volatile uint32_t s_metro_beats_started;  // published per frame, for the beat dots
static volatile int  s_metro_beat;

static void tone_run(void)
{
    // The tuner task releases the arbiter asynchronously once its screen is
    // left, so retry for a few seconds instead of giving up at once.
    bool acquired = false;
    for (int i = 0; i < 80 && !s_tone_stop; i++) {
        if (audio_arbiter_acquire(AUDIO_SOURCE_TONE) == ESP_OK) { acquired = true; break; }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (!acquired || audio_open(TONE_RATE, 16, 1) != ESP_OK) {
        ESP_LOGW(TAG, "tone: %s", acquired ? "audio open failed" : "arbiter busy, giving up");
        if (acquired) audio_arbiter_release(AUDIO_SOURCE_TONE);
        s_tone_running = false;
        return;
    }
    s_tone_running = true;  // a previous run's exit may have cleared it after tone_start set it
    ESP_LOGI(TAG, "tone: %s started", s_tone_mode == TONE_METRO ? "metronome" : "reference tone");
    static int16_t frame[TONE_FRAME];
    static tone_state_t st;
    tone_init(&st, TONE_RATE);
    bool drone = (s_tone_mode == TONE_DRONE);
    while (!s_tone_stop && uxQueueMessagesWaiting(s_play_q) == 0) {
        if (drone) {
            tone_drone_fill(&st, frame, TONE_FRAME, tone_midi_hz(s_drone_midi, s_a4_hz), true);
        } else {
            tone_metro_fill(&st, frame, TONE_FRAME, s_metro_bpm, s_metro_beats, s_metro_subdiv);
            s_metro_beat = st.beat;
            s_metro_beats_started = st.beats_started;
        }
        if (audio_write(frame, sizeof(frame)) != ESP_OK) break;
    }
    if (drone) {  // 10 ms fade-out, no click at the stop
        tone_drone_fill(&st, frame, TONE_FRAME, tone_midi_hz(s_drone_midi, s_a4_hz), false);
        audio_write(frame, sizeof(frame));
    }
    audio_close();
    audio_arbiter_release(AUDIO_SOURCE_TONE);
    ESP_LOGI(TAG, "tone: stopped");
    s_tone_running = false;
}

// Read a cover JPEG off the SD card into PSRAM and hand it to the art module.
// Worker task only (SD I/O + JPEG decode must never run on the LVGL task).
// A missing file is the normal case, not an error: most feeds have no cover
// cached yet, and the screen simply shows no art.
static void load_cover_file(const char *abs_path, uint32_t generation)
{
    FILE *f = fopen(abs_path, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len <= 4 || len > ART_MAX_JPEG) { fclose(f); return; }
    uint8_t *buf = heap_caps_malloc((size_t)len, MALLOC_CAP_SPIRAM);
    if (!buf) { fclose(f); return; }
    size_t got = fread(buf, 1, (size_t)len, f);
    fclose(f);
    if (got == (size_t)len && play_current(generation)) art_set_jpeg(buf, got);
    if (!play_current(generation)) art_clear();
    heap_caps_free(buf);
}

static void play_task(void *arg)
{
    (void)arg;
    play_req_t req;
    for (;;) {
        if (xQueueReceive(s_play_q, &req, portMAX_DELAY) == pdTRUE) {
            if (req.kind == REQ_REFRESH_ALL || req.kind == REQ_REFRESH) {
                if (!refresh_begin(req.refresh_generation) || uxQueueMessagesWaiting(s_play_q) > 0) {
                    refresh_finished(req.refresh_generation, false);
                    continue;
                }
            }
            if (req.kind == REQ_REFRESH_ALL) {
                const config_t *c = config_store_get();
                size_t n = c ? c->podcast_count : 0;
                ESP_LOGI(TAG, "refreshing all %u podcast feed(s)", (unsigned)n);
                bool ok = true;
                for (size_t i = 0; i < n; i++) {
                    if (s_refresh_cancel || uxQueueMessagesWaiting(s_play_q) > 0) {
                        ok = false;
                        break;
                    }
                    esp_err_t r = podcast_refresh_cancelable(c->podcasts[i].id, c->podcasts[i].title,
                                                             c->podcasts[i].rss_url, &s_refresh_cancel);
                    if (r != ESP_OK) ok = false;
                    ESP_LOGI(TAG, "  %u/%u %s: %s", (unsigned)(i + 1), (unsigned)n,
                             c->podcasts[i].title, r == ESP_OK ? "ok" : "failed");
                }
                refresh_finished(req.refresh_generation, ok);
                continue;
            }
            if (req.kind == REQ_REFRESH) {
                ESP_LOGI(TAG, "podcast %d refresh: %s", req.id, req.target);
                const char *name = "";
                const config_t *c = config_store_get();
                for (size_t i = 0; c && i < c->podcast_count; i++)
                    if (c->podcasts[i].id == req.id) { name = c->podcasts[i].title; break; }
                esp_err_t r = podcast_refresh_cancelable(req.id, name, req.target, &s_refresh_cancel);
                ESP_LOGI(TAG, "podcast %d refresh %s", req.id, r == ESP_OK ? "ok" : "failed");
                refresh_finished(req.refresh_generation, r == ESP_OK);
                continue;
            }
            if (req.kind == REQ_DOWNLOAD_JOB) {
                // The worker owns s_downloading: producers only queue.
                s_downloading = true;
                s_dl_queued = false;
                worker_run_job();
                continue;
            }
            if (req.kind == REQ_BEEP) {
                beep_run();
                continue;
            }
            if (req.kind == REQ_TONE) {
                tone_run();
                continue;
            }
            if (req.kind == REQ_UPDATE_CHECK) {
                update_check_run();
                continue;
            }
            if (req.kind == REQ_MEMO_RECORD) {
                memo_record_run();
                continue;
            }
            if (req.kind == REQ_MEMO_PLAY) {
                memo_play_run(req.target);
                continue;
            }
            if (req.kind == REQ_MEMO_PEERS) {
                s_memo_peer_count = net_memo_peers(s_memo_peers, MEMO_PEERS_MAX);
                continue;
            }
            if (req.kind == REQ_MEMO_SEND) {
                memo_send_run(req.id);
                continue;
            }
            if (req.kind == REQ_TALKIE_SEND) {
                talkie_send_run();
                continue;
            }
            if (req.kind == REQ_TALKIE_PLAY) {
                memo_play_run(req.target);
                remove(req.target);  // ephemeral: never kept, even when interrupted
                continue;
            }
            ESP_LOGI(TAG, "play request: %s (%s)", req.target, req.is_file ? "file" : "stream");
            // Podcast cover: a JPEG on the SD card, so it is read here on the
            // worker (internal stack, SD I/O allowed) rather than on the LVGL
            // task. The path was staged by the LVGL task before req_post; it
            // is empty for sources whose art comes from the file's own tags.
            if (!play_current(req.generation)) continue;
            s_play_worker_busy = true;
            taskENTER_CRITICAL(&s_play_mux);
            s_worker_generation = req.generation;
            taskEXIT_CRITICAL(&s_play_mux);
            if (req.cover[0]) load_cover_file(req.cover, req.generation);
            if (!play_current(req.generation)) {
                s_play_worker_busy = false;
                continue;
            }
            esp_err_t perr = ESP_OK;
            bool completed = false;
            decode_set_start_skip_ms((uint32_t)req.skip_ms);  // skip a podcast intro (0 otherwise)
            if (req.is_file) {
                perr = source_sd_play_generation(req.target, req.source_generation);
                completed = perr == ESP_OK && play_current(req.generation) && source_sd_completed();
            } else {
                // Streams auto-reconnect: a Wi-Fi blip otherwise silences a live
                // radio until a manual replay. Up to 6 attempts over ~2 min; any
                // deliberate stop or takeover (s_stop_requested, a queued request)
                // ends the retries instantly. An attempt that played > 60 s before
                // dying opens a fresh retry window.
                static const uint16_t retry_delay_s[] = { 2, 5, 10, 20, 30, 45 };
                int64_t takeover_until = esp_timer_get_time() + 8000000LL;
                bool takeover_timed_out = false;
                while (play_current(req.generation) && uxQueueMessagesWaiting(s_play_q) == 0 &&
                       (source_sendspin_session_active() ||
                        audio_arbiter_active() == AUDIO_SOURCE_SENDSPIN)) {
                    if (esp_timer_get_time() >= takeover_until) {
                        takeover_timed_out = true;
                        break;
                    }
                    vTaskDelay(pdMS_TO_TICKS(50));
                }
                if (takeover_timed_out || !play_current(req.generation) ||
                    uxQueueMessagesWaiting(s_play_q) > 0) {
                    if (takeover_timed_out) {
                        ESP_LOGW(TAG, "Sendspin takeover timed out");
                        play_ended(&req, false, true);
                    }
                    s_play_worker_busy = false;
                    continue;
                }
                int attempt = 0;
                for (;;) {
                    if (!play_current(req.generation) || uxQueueMessagesWaiting(s_play_q) > 0 ||
                        source_sendspin_session_active() ||
                        audio_arbiter_active() == AUDIO_SOURCE_SENDSPIN)
                        break;
                    // Single choke point for every stream play (device UI, web
                    // /api/playback, and the alarm): arm the decoy only for a
                    // configured webradio with skip_preroll set, and always set
                    // it (even false) so a stale armed flag can never leak into
                    // an unrelated stream, e.g. a podcast episode. Re-armed on
                    // every attempt: a reconnect gets a fresh server pre-roll.
                    const config_t *sc = config_store_get();
                    bool decoy = false;
                    for (size_t i = 0; sc && i < sc->webradio_count; i++) {
                        if (strcmp(sc->webradios[i].url, req.target) == 0) {
                            decoy = sc->webradios[i].skip_preroll != 0;
                            break;
                        }
                    }
                    source_stream_set_preroll_decoy(decoy);
                    int64_t t0 = esp_timer_get_time();
                    perr = source_stream_play_generation(req.target, req.source_generation);
                    // A streamed podcast episode that played to its end advances
                    // too; live web radio (PLAY_CTX_NONE) never completes, so it
                    // stays put.
                    completed = perr == ESP_OK && play_current(req.generation) &&
                                req.play_ctx == PLAY_CTX_PODCAST && source_stream_completed();
                    if (completed) break;
                    // Stop, takeover, or a Music Assistant session engaged
                    // meanwhile (a reconnect must not steal the arbiter back
                    // from Sendspin): not a failure, no retry.
                    if (!play_current(req.generation) || uxQueueMessagesWaiting(s_play_q) > 0 ||
                        source_sendspin_session_active())
                        break;
                    // Abnormal end: dead connection, unreachable stream, or a
                    // truncated episode. Retry with backoff.
                    if (esp_timer_get_time() - t0 > 60 * 1000000LL) attempt = 0;
                    if (attempt >= (int)(sizeof(retry_delay_s) / sizeof(retry_delay_s[0])))
                        break;  // retries exhausted: fall through to the failure flag
                    // Resume a streamed episode near the cut (same skip mechanism
                    // as the interrupted-resume path); a radio keeps skip_ms 0.
                    uint32_t pos = 0, dur = 0;
                    decode_progress(&pos, &dur);
                    if (req.play_ctx == PLAY_CTX_PODCAST && pos > 0)
                        req.skip_ms = (int)pos;
                    play_retrying(req.generation, true);
                    ESP_LOGW(TAG, "stream died, reconnect attempt %d in %u s",
                             attempt + 1, (unsigned)retry_delay_s[attempt]);
                    int64_t until = esp_timer_get_time() +
                                    (int64_t)retry_delay_s[attempt] * 1000000LL;
                    while (esp_timer_get_time() < until && play_current(req.generation) &&
                           uxQueueMessagesWaiting(s_play_q) == 0 &&
                           !source_sendspin_session_active()) {
                        vTaskDelay(pdMS_TO_TICKS(200));
                    }
                    if (!play_current(req.generation) || uxQueueMessagesWaiting(s_play_q) > 0 ||
                        source_sendspin_session_active())
                        break;
                    attempt++;
                    decode_set_start_skip_ms((uint32_t)req.skip_ms);
                }
                play_retrying(req.generation, false);
            }
            // Surface abnormal ends on the now-playing screen. A live radio never
            // ends by itself, so it returning without a requested stop is a failure
            // (unreachable stream or a dead connection) even when the decode path
            // reported a clean EOF.
            if (uxQueueMessagesWaiting(s_play_q) == 0 && !source_sendspin_session_active())
                play_ended(&req, completed, !completed);
            if (!play_current(req.generation)) art_clear();
            s_play_worker_busy = false;
            ESP_LOGI(TAG, "play finished");
        }
    }
}

// ---- Instrument tuner state (chromatic, mic capture) ----
// The tuner is the first user of the mic path (audio_record_*). Its capture
// task holds the audio arbiter as AUDIO_SOURCE_TUNER so no source can open
// the output mid-capture; conversely every playback takeover calls
// tuner_stop_sync() first (ui_play, beep_start), so the alarm always sounds.
// The full engine (task, screen) lives after the game section; only what
// ui_play/show need this early is declared here.
#define TUNER_SAMPLE_RATE   16000
#define TUNER_IN_TUNE_CENTS 5.0f
static volatile bool s_tuner_run;        // capture task loops while true
static volatile bool s_tuner_active;     // task alive; cleared by the task itself
static volatile float s_tuner_freq;      // smoothed frequency, Hz (the tick maps it to a note)
static volatile int64_t s_tuner_hit_us;  // esp_timer time of the last detection
static lv_obj_t *s_tuner_note_lbl, *s_tuner_freq_lbl, *s_tuner_bar;
static void build_tuner(lv_obj_t *scr);
static void build_metronome(lv_obj_t *scr);
static void build_drone(lv_obj_t *scr);
static void on_open_metronome(lv_event_t *e);  // tuner screen buttons
static void on_open_drone(lv_event_t *e);
// Metronome / reference tone widgets, NULLed by show() like the tuner's.
static lv_obj_t *s_tone_btn, *s_metro_bpm_lbl, *s_metro_slider, *s_metro_beats_lbl, *s_metro_sub_lbl;
static lv_obj_t *s_metro_dots[TONE_BEATS_MAX];
static lv_obj_t *s_drone_note_lbl, *s_drone_hz_lbl, *s_drone_a4_lbl;

// Stop the tuner and wait for its task to release the arbiter (bounded by one
// blocking mic read, ~128 ms). No-op when the tuner is not running.
static void tuner_stop_sync(void)
{
    if (!s_tuner_active) return;
    s_tuner_run = false;
    for (int i = 0; i < 60 && s_tuner_active; i++) vTaskDelay(pdMS_TO_TICKS(10));
    if (s_tuner_active) ESP_LOGW(TAG, "tuner: stop timed out");
}

// Release the "in progress" state of a request that was dropped from the
// single-slot queue before the worker could serve it. Producers set a flag and
// only the worker's handler clears it, so a dropped request would otherwise
// wedge the UI (a refresh button that stays dead, a memo screen stuck on
// "Sending..."). Called from req_post, on the LVGL task.
static void req_abandoned(const play_req_t *req)
{
    switch (req->kind) {
    case REQ_REFRESH:
    case REQ_REFRESH_ALL:
        refresh_finished(req->refresh_generation, false);
        break;
    case REQ_DOWNLOAD_JOB:
        // The job request was dropped before the worker served it. Only the
        // "queued" marker is cleared here (same task, so no race); the running
        // flag belongs to the worker and must never be touched from this task.
        s_dl_queued = false;
        break;
    case REQ_MEMO_PEERS:
        s_memo_peer_count = 0;  // no longer browsing (-1 means "running")
        if (s_memo_state == MEMO_UI_PICK_PEER) s_memo_state = MEMO_UI_PREVIEW;
        break;
    case REQ_MEMO_SEND:
    case REQ_TALKIE_SEND:
        // The capture is still on the card: back to preview, which is also what
        // the talkie tick uses as its "queue the send again" edge.
        s_memo_state = MEMO_UI_PREVIEW;
        break;
    case REQ_MEMO_RECORD:
        s_memo_state = MEMO_UI_IDLE;  // the capture never started
        break;
    case REQ_TONE:
        s_tone_running = false;       // the play button shows "stopped" again
        break;
    case REQ_UPDATE_CHECK:
        // Never served: it must not count for the 24 h throttle.
        s_ghota_checked_once = false;
        ESP_LOGI(TAG, "ghota auto-check: dropped, will retry");
        break;
    case REQ_TALKIE_PLAY: {
        // The tick cleared s_talkie_rx_pending when it posted this request, so
        // a dropped one would never play: hand the file back to the tick,
        // unless a newer message is already pending or the session ended
        // (keep-latest: the older ephemeral file is deleted instead).
        bool restore;
        taskENTER_CRITICAL(&s_talkie_rx_mux);
        restore = s_talkie_active && !s_talkie_rx_pending;
        if (restore) {
            strlcpy(s_talkie_rx_path, req->target, sizeof(s_talkie_rx_path));
            s_talkie_rx_pending = true;
        }
        taskEXIT_CRITICAL(&s_talkie_rx_mux);
        if (!restore) remove(req->target);
        break;
    }
    case REQ_PLAY:
    case REQ_BEEP:            // the alarm retries on its own (s_alarm_beep_confirmed)
    case REQ_MEMO_PLAY:
        break;                // nothing was latched by the producer
    }
}

// The single writer of the depth-1 request slot. Overwrite semantics are wanted
// (the newest user intent wins, and a play must never queue behind a minutes-long
// download), but the dropped request's flag has to be released. Peek-then-write
// is safe without a lock because every producer runs on the LVGL task: the event
// handlers, and ui_remote/ui_remote_play_path only set a flag that
// sleep_timer_cb turns into a call to ui_remote_apply.
static void req_post(const play_req_t *req)
{
    play_req_t next = *req;
    play_req_t old;
    refresh_cancel();
    // The update check is only queued with no job running or queued, so it
    // has nothing to cancel, and a stale cancel must not greet the next job.
    if (next.kind != REQ_DOWNLOAD_JOB && next.kind != REQ_UPDATE_CHECK) s_dl_cancel = true;
    if (xQueuePeek(s_play_q, &old, 0) == pdTRUE && old.kind != next.kind) {
        req_abandoned(&old);
    }
    if (next.kind == REQ_PLAY) {
        taskENTER_CRITICAL(&s_play_mux);
        next.generation = s_play_generation;
        s_stop_requested = false;
        s_play_failed = false;
        s_play_retrying = false;
        taskEXIT_CRITICAL(&s_play_mux);
        next.source_generation = next.is_file ? source_sd_generation() : source_stream_generation();
        next.play_ctx = s_play_ctx;
        strlcpy(next.cover, s_art_pending_path, sizeof(next.cover));
        s_art_pending_path[0] = '\0';
    }
    if (next.kind == REQ_REFRESH || next.kind == REQ_REFRESH_ALL) {
        taskENTER_CRITICAL(&s_refresh_mux);
        next.refresh_generation = s_refresh_generation;
        s_refresh_owner_generation = next.refresh_generation;
        s_refreshing = true;
        s_refresh_done = false;
        taskEXIT_CRITICAL(&s_refresh_mux);
    }
    xQueueOverwrite(s_play_q, &next);
}

static void ui_play(bool is_file, const char *target, const char *title, int skip_ms)
{
    tuner_stop_sync();        // free the mic and the arbiter before a source starts
    s_beep_stop = true;       // end the alarm beep if it is sounding (source takes over)
    s_memo_stop = true;       // end a memo record/playback the same way
    s_tone_stop = true;       // and a metronome / reference tone
    play_cancel();
    audio_set_paused(false);  // never carry a paused state into a new track
    source_sd_stop();      // stop whatever is currently playing
    source_stream_stop();
    // If Music Assistant is engaged, end its session too. Only one source plays
    // at a time, and an explicit local play takes over; otherwise the Sendspin
    // session lingers (it survives stream-end) and the UI keeps showing the
    // Sendspin screen instead of this track.
    if (source_sendspin_session_active()) {
        source_sendspin_command(SENDSPIN_CMD_STOP);
    }
    strlcpy(s_now_title, title, sizeof(s_now_title));
    tags_utf8_trim_partial(s_now_title);  // a long accented title must not end mid-character
    strlcpy(s_now_target, target, sizeof(s_now_target));  // favorite identity (star button)
    s_now_is_file = is_file;
    // Drop the previous track's tags so they do not show before the new file is
    // parsed; decode_run repopulates them at decoder init.
    decode_clear_metadata();
    s_meta_title[0] = '\0';
    s_meta_artist[0] = '\0';
    // A background download runs on this same worker task, so it must yield before
    // the play request can be served. Ask it to stop (the job stays active and
    // resumes once idle again) and start the 5-min resume debounce now.
    if (s_downloading) s_dl_cancel = true;
    // An explicit new play invalidates a stale "track ended naturally" flag:
    // tick_remote runs BEFORE tick_advance, so without this a web play landing
    // in the same tick as an end could double-fire (skip an episode and mark
    // the wrong one played).
    s_advance = false;
    s_audio_idle_since_us = esp_timer_get_time();
    play_req_t req = { .kind = REQ_PLAY, .is_file = is_file, .skip_ms = skip_ms };
    strlcpy(req.target, target, sizeof(req.target));
    req_post(&req);
}

// Sleep timer (A2): clear the armed state. Called from ui_stop (any stop path),
// alarm_fire (the alarm always wins), and the idle safety net in sleep_timer_cb.
// Declared this early so ui_stop can call it; sleep_arm/sleep_label_refresh/
// on_sleep_toggle live near build_now_playing, where the button is.
// Put back the volume the fade started from. Every way out of a timer goes
// through here, but ui_play does not: an auto-advance inside the fade window
// keeps fading.
static void sleep_fade_restore(void)
{
    if (s_sleep_fade_saved >= 0) audio_set_volume(s_sleep_fade_saved);
    s_sleep_fade_saved = -1;
    s_sleep_fade_off = false;
}

static void sleep_clear(void)
{
    sleep_fade_restore();
    s_sleep_choice = 0;
    s_sleep_stop_at_us = 0;
    s_sleep_end_of_track = false;
}

static void ui_stop(void)
{
    s_beep_stop = true;       // end the alarm beep if it is sounding
    s_memo_stop = true;       // end a memo record/playback the same way
    s_tone_stop = true;       // and a metronome / reference tone
    play_cancel();
    s_user_stopped = true;    // hide the mini bar at once, before the source tears down
    audio_output_off();       // mute now so playback stops instantly, not after buffers drain
    audio_set_paused(false);  // release a paused decode loop so it can unwind
    sleep_clear();            // a stop always disarms the sleep timer

    podcast_resume_save_current_position();

    source_sd_stop();
    source_stream_stop();
    // Deliberate stop: forget the resume point (only an interruption resumes).
    if (s_play_ctx == PLAY_CTX_PODCAST && s_resume.active) {
        s_resume.active = false;
        resume_persist();
    }
}

// ---- Screen navigation ----

typedef void (*screen_builder_t)(lv_obj_t *scr);

static screen_builder_t s_active_builder;  // which builder made the live screen

// The one open top-layer modal (resume or update confirmation), or NULL.
// Top-layer objects outlive screens, so show() closes it: otherwise it would
// sit over the next screen (the alarm-ringing one included) and eat taps.
// Every close goes through modal_close(): the async delete is safe from the
// modal's own button events, and clearing the pointer at once means a handler
// that closes AND triggers a show() cannot delete the backdrop twice.
static lv_obj_t *s_modal;

static void modal_close(void)
{
    if (!s_modal) return;
    lv_obj_delete_async(s_modal);
    s_modal = NULL;
}

static void show(screen_builder_t builder)
{
    modal_close();  // a modal belongs to the screen that opened it
    s_active_builder = builder;
    s_np_vol = NULL;  // the previous screen's slider is about to be freed
    s_tuner_note_lbl = NULL;  // same for the tuner widgets (rebuilt by build_tuner)
    s_tuner_freq_lbl = NULL;
    s_tuner_bar = NULL;
    s_tone_btn = NULL;        // same for the metronome / reference tone widgets
    s_metro_bpm_lbl = NULL;
    s_metro_slider = NULL;
    s_metro_beats_lbl = NULL;
    s_metro_sub_lbl = NULL;
    for (int i = 0; i < TONE_BEATS_MAX; i++) s_metro_dots[i] = NULL;
    s_drone_note_lbl = NULL;
    s_drone_hz_lbl = NULL;
    s_drone_a4_lbl = NULL;
    s_memo_time_lbl = NULL;  // same for the memo record/play widgets
    s_memo_prog_bar = NULL;
    s_memo_play_btn = NULL;
    s_talkie_status_lbl = NULL;  // same for the talkie status line
    s_sleep_lbl = NULL;  // same for the sleep timer label
    s_lyr_view = false;  // same for the lyrics view (set again by its builder)
    s_lyr_btn = false;
    s_lyr_box = NULL;
    s_lyr_title_lbl = NULL;
    for (int i = 0; i < LYR_ROWS; i++) s_lyr_row[i] = NULL;
    s_ep_msg = NULL;  // same for the episodes status line (rebuilt by its builder)
    s_home_clock = NULL;  // same for the home clock label (rebuilt by build_home)
    s_agenda_date = NULL; // same for the agenda date line (rebuilt by build_agenda)
    s_notif_status_lbl = NULL;  // same for the notification screen widgets
    for (int i = 0; i < NOTIF_ACTIONS_MAX; i++) s_notif_btn[i] = NULL;
    s_home_title = NULL;  // same for the two home header forms (rebuilt by build_home)
    s_home_hdr = NULL;
    s_home_hdr_top = NULL;
    s_home_hdr_date = NULL;
    s_home_hdr_row = NULL;
    s_home_hdr_time = NULL;
    s_home_card = NULL;
    s_alarm_time_lbl = NULL;  // same for the alarm-ringing big clock label
    s_alarm_src_lbl = NULL;   // and its muted source line
    s_as_switch = NULL;       // same for the alarm settings widgets
    s_as_hour_roller = NULL;
    s_as_min_roller = NULL;
    for (int i = 0; i < 7; i++) s_as_day_btn[i] = NULL;
    s_as_vol_slider = NULL;
    s_as_status_lbl = NULL;
    s_upd_status_lbl = NULL;  // same for the update screen widgets
    s_upd_check_btn = NULL;
    s_upd_install_btn = NULL;
    s_sw_lbl = NULL;          // same for the stopwatch / timer widgets
    s_sw_btn = NULL;
    s_tmr_lbl = NULL;
    s_tmr_btn = NULL;
    s_tmr_min_lbl = NULL;
    s_tmr_sec_lbl = NULL;
    lv_obj_t *old = lv_screen_active();
    lv_obj_t *scr = lv_obj_create(NULL);
    lv_obj_set_style_text_font(scr, &bugne_font_14, 0);  // accents via DejaVu, symbols via fallback
    builder(scr);
    lv_screen_load(scr);
    if (old) {
        lv_obj_delete_async(old);  // safe to defer when called from an event
    }
}

static void build_home(lv_obj_t *scr);
static void build_settings(lv_obj_t *scr);
static void build_now_playing(lv_obj_t *scr);
static void build_sendspin_playing(lv_obj_t *scr);
static void ss_fill_title(char *buf, size_t size);  // used by the lyrics view, defined with the Sendspin screen
static void build_episodes(lv_obj_t *scr);
static void build_podcasts(lv_obj_t *scr);
static void build_sd(lv_obj_t *scr);
static void build_settings_theme(lv_obj_t *scr);
static void build_settings_alarm(lv_obj_t *scr);  // 3-row alarm list
static void build_alarm_edit(lv_obj_t *scr);       // single-alarm editor, s_alarm_edit_idx
static void build_game(lv_obj_t *scr);
static void build_game_setup(lv_obj_t *scr);  // table picker shown before build_game
static void build_memos(lv_obj_t *scr);        // memo list (tile target)
static void build_memo_record(lv_obj_t *scr);  // record/preview/send state machine
static void build_memo_play(lv_obj_t *scr);    // single-memo player
static void build_talkie(lv_obj_t *scr);       // walkie-talkie session screen
static void on_open_talkie(lv_event_t *e);     // entry button on build_memos
static void on_open_lamp(lv_event_t *e);       // entry button on build_home
static void build_chrono(lv_obj_t *scr);       // stopwatch / timer chooser (tile target)
static void build_stopwatch(lv_obj_t *scr);
static void build_timer(lv_obj_t *scr);        // setting, or the running countdown
static void build_timer_done(lv_obj_t *scr);   // "time is up" ring screen
static void on_open_chrono(lv_event_t *e);     // entry button on build_home
static lv_obj_t *alarm_row(lv_obj_t *parent, lv_flex_align_t main_align);  // card row, defined with build_alarm_edit
static void alarm_fire(int idx);     // alarm engine, defined after exit_sleep
static void alarm_finish(bool snooze);
static void beep_start(void);        // beep fallback (placeholder until A5)
static void toast(const char *text); // top-layer toast, defined after the screen builders

// Parental gate, checked at every user playback entry point (GATE PLACEMENT
// RULE: never inside ui_play or the alarm code, so the alarm stays exempt by
// construction). Quiet hours first, then the daily usage limit. Toasts the
// reason and returns true when the action must be refused.
// A metronome, reference tone or beep is generated, not decoded: pausing it
// parks its worker loop in audio_write, where its own Stop (a flag the loop
// reads) can no longer end it. So these sources are never paused: every
// pause entry point checks this first.
static bool generated_source_active(void)
{
    audio_source_t a = audio_arbiter_active();
    return a == AUDIO_SOURCE_TONE || a == AUDIO_SOURCE_BEEP;
}

static bool play_denied(void)
{
    if (quiet_active()) { toast(T(STR_QUIET_HOURS)); return true; }
    if (limit_hit())    { toast(T(STR_LIMIT_REACHED)); return true; }
    return false;
}

// Forced times-table revision (ui.revision, a parental option): before a new
// listening the child solves REVISION_GOAL questions of the table of the
// week, which opens a session until REVISION_IDLE_S without sound. The pure
// parts are in revision.c. LVGL task only, except ui_revision_table.
static revision_session_t s_rev_session;
static bool     s_rev_remote;    // true while tick_remote applies a web command
static uint32_t s_rev_boot_rnd;  // stands for the week number without a valid clock
static void revision_open(void); // defined with the game screen, which it reuses

static bool revision_enabled(void)
{
    const config_t *c = config_store_get();
    return c && c->ui.revision;
}

// The table is computed, never stored: same value all week and after a reboot.
static int rev_table_now(void)
{
    uint32_t seed = (uint32_t)strtoul(board_device_id(), NULL, 16);
    if (!time_valid()) return revision_table(s_rev_boot_rnd, seed);
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    return revision_table((uint32_t)revision_week(tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday),
                          seed);
}

int ui_revision_table(void)
{
    return revision_enabled() ? rev_table_now() : 0;
}

static void rev_grant(const char *why)
{
    if (!revision_enabled()) return;
    if (revision_required(&s_rev_session)) ESP_LOGI(TAG, "revision: session opened (%s)", why);
    revision_grant(&s_rev_session, esp_timer_get_time() / 1000000);
}

// The revision half of the listening gate. True = refused, and the revision
// screen is now open. A web command is never refused: it opens a session.
static bool revision_denied(void)
{
    if (!revision_enabled()) return false;
    if (s_rev_remote) { rev_grant("remote start"); return false; }
    if (!revision_required(&s_rev_session)) return false;
    revision_open();
    return true;
}

// Gate of the LISTENING entry points (radio, podcast, SD, library, playlist,
// favorite, Jukebox). The game, the tools and the memos keep play_denied():
// they are not a listening. The parental block comes first, so no revision
// is shown during quiet hours or with the daily limit used up.
static bool listen_denied(void)
{
    return play_denied() || revision_denied();
}

static void tick_revision(void)
{
    if (!s_rev_boot_rnd) s_rev_boot_rnd = esp_random() | 1;
    bool was = s_rev_session.unlocked;
    bool sound = (audio_is_active() && !audio_is_paused()) || source_sendspin_active();
    revision_tick(&s_rev_session, sound, esp_timer_get_time() / 1000000);
    if (was && !s_rev_session.unlocked) ESP_LOGI(TAG, "revision: session closed");
}
static lv_obj_t *make_tile(lv_obj_t *scr, const char *icon, str_id_t label_id,
                            int x, int y, int w, int h, bool horizontal, lv_event_cb_t cb);
static void on_prev(lv_event_t *e);  // defined with the local playback context
static void on_next(lv_event_t *e);

static lv_obj_t *add_title(lv_obj_t *scr, const char *text)
{
    lv_obj_t *t = lv_label_create(scr);
    lv_obj_set_style_text_font(t, &bugne_font_20, 0);
    lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
    // Centered, wide enough for most titles, narrow enough to clear one corner
    // icon button on each side (back at left, gear/refresh at right). Screens
    // with two right icons adjust after the call (see build_settings). One
    // line tall: LONG_DOT only truncates once the height is bounded too,
    // otherwise a long title wraps under the widgets below.
    lv_obj_set_size(t, scr_w() - 100, lv_font_get_line_height(&bugne_font_20));
    lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(t, text);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 8);
    return t;
}

// Like add_title, for screens whose only top corner widget is the round back
// button (nothing on the right): add_title's default width assumes a second
// icon on the right, wasting that margin. Widen to a single 52 px clearance
// (back button + pad) and shift right by the reclaimed amount, same trick as
// build_home's left shift for its gear-only title ("Bibliotheque" truncated
// to "Bibliothe..." in portrait before this).
static lv_obj_t *add_title_wide(lv_obj_t *scr, const char *text)
{
    lv_obj_t *t = add_title(scr, text);
    lv_obj_set_width(t, scr_w() - 64);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 24, 8);
    return t;
}

static void on_back(lv_event_t *e)
{
    (void)e;
    show(build_home);
}

// Round icon button used across the redesigned screens (back, transport, gear).
// primary=true fills with the accent color, false with the surface color; both
// get their pressed variant. d is the diameter; a large button (d >= 60) gets
// the bigger montserrat_28 glyph, smaller ones keep the default symbol size.
// The icon label is child 0 (on_pause relies on lv_obj_get_child(btn, 0)).
static lv_obj_t *make_round_btn(lv_obj_t *parent, const char *symbol, int d,
                                bool primary, lv_event_cb_t cb)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_size(b, d, d);
    lv_obj_add_style(b, primary ? &s_round_accent : &s_round_surface, 0);
    lv_obj_add_style(b, primary ? &s_round_accent_pr : &s_round_surface_pr, LV_STATE_PRESSED);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, symbol);
    if (d >= 60) lv_obj_set_style_text_font(l, &lv_font_montserrat_28, 0);
    lv_obj_center(l);
    if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    return b;
}

static void add_back_button(lv_obj_t *scr)
{
    lv_obj_t *b = make_round_btn(scr, LV_SYMBOL_LEFT, 44, false, on_back);
    lv_obj_align(b, LV_ALIGN_TOP_LEFT, 8, 8);
}

// Centered, wrapped message for a screen whose list has nothing to show, or a
// transient status (empty library, no radios/podcasts configured, refreshing).
// Muted (secondary) text: it is informational, not an error.
static void empty_state_label(lv_obj_t *scr, str_id_t id)
{
    lv_obj_t *l = lv_label_create(scr);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, scr_w() - 20);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(l, T(id));
    muted(l);
    lv_obj_center(l);
}

// Now-playing -------------------------------------------------------------

static void on_stop(lv_event_t *e)
{
    (void)e;
    ui_stop();
    show(build_home);
}

static void on_pause(lv_event_t *e)
{
    lv_obj_t *btn = lv_event_get_target(e);
    if (generated_source_active()) return;
    // Resuming after the revision session closed is a new listening. On a
    // refusal the revision screen replaced this one: the button is gone.
    if (audio_is_paused() && revision_denied()) return;
    bool paused = !audio_is_paused();
    audio_set_paused(paused);
    if (paused) {
        podcast_resume_save_current_position();
    }
    lv_obj_t *lbl = lv_obj_get_child(btn, 0);
    if (lbl) {
        lv_label_set_text(lbl, paused ? LV_SYMBOL_PLAY : LV_SYMBOL_PAUSE);
    }
}

static void on_volume(lv_event_t *e)
{
    lv_obj_t *slider = lv_event_get_target(e);
    audio_set_volume((int)lv_slider_get_value(slider));
}

// Seekable = the current playback is a local file in a format whose decode
// loop honors decode_seek(): FLAC (exact), MP3 (byte seek) and .m4a (MP4
// sample table). Ogg and raw ADTS stay read-only. Keyed on the real target
// path, not the display title (tagged tracks and podcast episodes show a
// title with no extension).
static bool now_playing_seekable(void)
{
    if (!s_now_is_file) return false;
    const char *dot = strrchr(s_now_target, '.');
    return dot && (strcasecmp(dot, ".flac") == 0 || strcasecmp(dot, ".mp3") == 0 ||
                   strcasecmp(dot, ".m4a") == 0);
}

// Progress slider drag (SD files): hold updates while dragging, seek on release.
static void on_seek_pressed(lv_event_t *e) { (void)e; s_np_seeking = true; }

static void on_seek_released(lv_event_t *e)
{
    lv_obj_t *s = lv_event_get_target(e);
    uint32_t pos = 0, dur = 0;
    decode_progress(&pos, &dur);
    if (dur > 0) {
        decode_seek((uint32_t)((uint64_t)lv_slider_get_value(s) * dur / 1000));
    }
    s_np_seeking = false;
}

// ---- Sleep timer (A2) ----

// True when the current playback has a real "track ended" hook: the s_advance
// producer in the worker's play loop only runs for list contexts (SD folder,
// podcast episodes, library). Radio, Sendspin and single-path playback do not
// end on their own, so end-of-track has nothing to latch onto there.
static bool sleep_has_track_end(void)
{
    return (s_play_ctx == PLAY_CTX_SD || s_play_ctx == PLAY_CTX_PODCAST ||
            s_play_ctx == PLAY_CTX_LIBRARY) &&
           !source_sendspin_session_active();
}

// Arm the timer for `choice` (0 = off, -1 = end-of-track, else minutes 1..180).
// A context without a track end (radio, Sendspin, single path) arms a
// 60-minute deadline instead, same as picking the 60 min step, per the plan.
static void sleep_arm(int choice)
{
    sleep_fade_restore();
    s_sleep_choice = choice;
    if (choice == 0) {
        s_sleep_stop_at_us = 0;
        s_sleep_end_of_track = false;
    } else if (choice < 0) {
        if (sleep_has_track_end()) {
            s_sleep_end_of_track = true;
            s_sleep_stop_at_us = 0;
        } else {
            s_sleep_end_of_track = false;
            s_sleep_stop_at_us = esp_timer_get_time() + 60LL * 60 * 1000000;
        }
    } else {
        s_sleep_end_of_track = false;
        s_sleep_stop_at_us = esp_timer_get_time() + (int64_t)choice * 60 * 1000000;
    }
}

// Remaining-time label under the sleep button, shared by build_now_playing and
// build_sendspin_playing (like s_np_vol). Hidden when the timer is off. Called
// right after arming (immediate feedback) and once a second while the screen
// showing it is active (sleep_timer_cb never touches it otherwise).
static void sleep_label_refresh(void)
{
    if (!s_sleep_lbl) return;
    if (s_sleep_choice == 0) {
        lv_obj_set_hidden(s_sleep_lbl, true);
        return;
    }
    lv_obj_set_hidden(s_sleep_lbl, false);
    char buf[24];
    if (s_sleep_end_of_track) {
        strlcpy(buf, T(STR_SLEEP_REMAIN_EOT), sizeof(buf));
    } else {
        int64_t remain_us = s_sleep_stop_at_us - esp_timer_get_time();
        int remain_min = remain_us > 0 ? (int)((remain_us + 59999999) / 60000000) : 0;
        snprintf(buf, sizeof(buf), T(STR_SLEEP_REMAIN_FMT), remain_min);
    }
    if (strcmp(lv_label_get_text(s_sleep_lbl), buf) != 0) {
        lv_label_set_text(s_sleep_lbl, buf);
    }
}

// Round button on the now-playing screens: tap cycles Off -> 15 -> 30 -> 45 ->
// 60 min -> end-of-track -> Off, and toasts the new setting.
static void on_sleep_toggle(lv_event_t *e)
{
    (void)e;
    int next;
    switch (s_sleep_choice) {
    case 0:  next = 15; break;
    case 15: next = 30; break;
    case 30: next = 45; break;
    case 45: next = 60; break;
    case 60: next = -1; break;
    default: next = 0;  break;  // end-of-track, or a custom web test value: back to off
    }
    sleep_arm(next);
    sleep_label_refresh();
    char msg[32];
    if (next == 0) {
        strlcpy(msg, T(STR_SLEEP_OFF), sizeof(msg));
    } else if (next < 0) {
        strlcpy(msg, T(STR_SLEEP_SET_EOT), sizeof(msg));
    } else {
        snprintf(msg, sizeof(msg), T(STR_SLEEP_SET_FMT), next);
    }
    toast(msg);
}

// Round sleep-timer button plus its remaining-time label, top-right, mirroring
// add_back_button's top-left placement. Shared by build_now_playing and
// build_sendspin_playing (s_sleep_lbl is reset to NULL by show(), like s_np_vol).
static void add_sleep_button(lv_obj_t *scr)
{
    lv_obj_t *b = make_round_btn(scr, LV_SYMBOL_EYE_CLOSE, 44, false, on_sleep_toggle);
    lv_obj_align(b, LV_ALIGN_TOP_RIGHT, -8, 8);

    // Narrow and centered under the button (same x-span, -8 inset): the title
    // above is only narrowed to clear this corner up to the button's own width
    // (see build_now_playing), so the label must not spill past it either.
    lv_obj_t *l = lv_label_create(scr);
    lv_obj_set_style_text_font(l, &bugne_font_14, 0);
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    lv_obj_set_size(l, 56, lv_font_get_line_height(&bugne_font_14));
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    muted(l);
    lv_obj_align(l, LV_ALIGN_TOP_RIGHT, -8, 56);  // clears the button (bottom 52)
    s_sleep_lbl = l;
    sleep_label_refresh();  // reflect a timer already armed (e.g. set from the web)
}

// ---- Favorites star (B2) ----

// Resolve the currently playing content to a stable favorite identity: a
// stream URL that matches a configured webradio -> type 0 with its stable id;
// a local /sdcard/ file (SD track, library track, cached episode) -> type 1
// with its SD-relative path. Anything else (Sendspin, a stream URL not in the
// radio list, the alarm beep) has no stable identity: return false and
// build_now_playing creates no star button.
static bool fav_current(config_favorite_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!s_now_target[0]) return false;
    if (s_now_is_file) {
        static const char pfx[] = "/sdcard/";
        if (strncmp(s_now_target, pfx, sizeof(pfx) - 1) != 0) return false;
        const char *rel = s_now_target + sizeof(pfx) - 1;
        if (!rel[0] || strlen(rel) >= sizeof(out->path)) return false;
        out->type = 1;
        strlcpy(out->path, rel, sizeof(out->path));
        strlcpy(out->title,
                (s_play_ctx == PLAY_CTX_SD && s_meta_title[0]) ? s_meta_title : s_now_title,
                sizeof(out->title));
        return true;
    }
    const config_t *c = config_store_get();
    for (size_t i = 0; c && i < c->webradio_count; i++) {
        if (strcmp(c->webradios[i].url, s_now_target) == 0) {
            out->type = 0;
            out->radio_id = c->webradios[i].id;
            strlcpy(out->title, c->webradios[i].name, sizeof(out->title));
            return true;
        }
    }
    return false;
}

// Index of this identity in the favorites list, or -1.
static int fav_find(const config_favorite_t *f)
{
    const config_t *c = config_store_get();
    for (size_t i = 0; c && i < c->favorite_count; i++) {
        const config_favorite_t *g = &c->favorites[i];
        if (g->type != f->type) continue;
        if (f->type == 0 ? (g->radio_id == f->radio_id)
                         : (strcmp(g->path, f->path) == 0)) return (int)i;
    }
    return -1;
}

// Star button tap: toggle the playing content in/out of the favorites, then
// rebuild the screen so the button shows the new state (same rebuild-to-move-
// the-mark precedent as build_settings_alarm's source picker).
static void on_fav_toggle(lv_event_t *e)
{
    (void)e;
    config_favorite_t f;
    if (!fav_current(&f)) return;  // identity lost since the build: ignore
    int idx = fav_find(&f);
    if (idx >= 0) {
        if (!config_saved(config_store_favorite_remove(idx))) return;
        toast(T(STR_FAV_REMOVED));
    } else {
        const config_t *c = config_store_get();
        if (c && c->favorite_count >= CFG_MAX_FAVORITES) {
            toast(T(STR_FAV_LIST_FULL));
            return;
        }
        if (!config_saved(config_store_favorite_add(&f))) return;
        toast(T(STR_FAV_ADDED));
    }
    show(build_now_playing);
}

// Lyrics ---------------------------------------------------------------------
// The playing screen has two views: the controls (build_now_playing and
// build_sendspin_playing as they always were) and the lyrics. s_lyrics_on picks
// the view. LIFE RULE: the lyrics view is NOT a screen of its own, it is drawn
// by those two builders (first statement of each). s_active_builder therefore
// never changes, and every place that opens, closes, kicks or rebuilds the
// playing screen applies to the lyrics view with no second rule.
//
// ui.lyrics (web option, default 0) is the parental lock: without it there is
// no button and no lookup. A lookup happens only while the view is on screen.
#define LYR_FIELD_MAX 96   // Sendspin title/artist size, the largest source
#define LYR_BTN_COL   52   // width the button takes from a row beside it (44 + 8)

typedef struct {
    char title[LYR_FIELD_MAX];
    char artist[LYR_FIELD_MAX];
    uint32_t dur_ms;                // 0 when unknown (always for a radio)
    char path[PODCAST_URL_MAX];     // absolute SD path, "" when not an SD file
    bool has_position;              // false for a radio: plain text only
    bool waiting;                   // a radio that has sent no title yet
} lyr_id_t;

static bool lyrics_enabled(void)
{
    const config_t *c = config_store_get();
    return c && c->ui.lyrics == 1;
}

// Is the content of the LOCAL playing screen music? Decided from what was
// asked to play, not from the audio arbiter: the screen is built before the
// worker acquires it, and the arbiter is free between two tracks.
static bool lyrics_local_is_music(void)
{
    if (s_play_ctx == PLAY_CTX_PODCAST) return false;
    // A cached episode or a memo reached through a favorite or the web path
    // plays with PLAY_CTX_NONE: tell them apart by their folder.
    if (s_now_is_file && (strncmp(s_now_target, "/sdcard/podcasts/", 17) == 0 ||
                          strncmp(s_now_target, "/sdcard/memos/", 14) == 0)) {
        return false;
    }
    return true;
}

// Which song is playing. One place decides it for the three sources, because
// the tag title and artist are in s_meta_* only for the SD folder context:
// library, playlist, favorite and web-path tracks need the decoder's own copy.
// An empty title or artist means "nothing to ask for".
static void lyrics_identity(lyr_id_t *id, bool sendspin)
{
    memset(id, 0, sizeof(*id));
    uint32_t pos = 0;
    if (sendspin) {
        source_sendspin_title(id->title, sizeof(id->title));
        source_sendspin_artist(id->artist, sizeof(id->artist));
        source_sendspin_progress(&pos, &id->dur_ms);
        id->has_position = true;
    } else if (s_now_is_file) {
        decode_metadata(id->title, sizeof(id->title), id->artist, sizeof(id->artist));
        decode_progress(&pos, &id->dur_ms);
        if (strncmp(s_now_target, "/sdcard/", 8) == 0) {
            strlcpy(id->path, s_now_target, sizeof(id->path));
        }
        id->has_position = true;
    } else {
        char icy[128];
        source_stream_title(icy, sizeof(icy));
        // The title is only this stream's once the stream holds the audio:
        // until its start clears it, the PREVIOUS radio session's title is
        // still there (it would be looked up, for a song that is not on air).
        // A reconnect gap keeps the title: the same station comes back.
        const bool ours = audio_arbiter_active() == AUDIO_SOURCE_STREAM || s_play_retrying;
        if (!icy[0] || !ours) {
            id->waiting = true;
        } else if (!lyrics_icy_split(icy, id->artist, sizeof(id->artist),
                                     id->title, sizeof(id->title))) {
            id->title[0] = '\0';   // a talk program: nothing to ask
            id->artist[0] = '\0';
        }
    }
}

// Should the playing screen show its lyrics view? A failed playback shows
// the controls: that is where the failure text is.
static bool lyrics_view_wanted(bool sendspin)
{
    if (!s_lyrics_on || !lyrics_enabled()) return false;
    return sendspin || (lyrics_local_is_music() && !s_play_failed);
}

static void on_lyrics_toggle(lv_event_t *e)
{
    (void)e;
    s_lyrics_on = !s_lyrics_on;
    if (!s_lyrics_on) lyrics_cancel();
    show(s_active_builder);  // same playing screen, other view
}

// The lyrics button, at the same place on both views: bottom-right corner in
// portrait (Stop is centered there), right column under the sleep button and
// its label in landscape. Accent-filled while lyrics are on. Returns false
// when there is no button (option off, or the content is not music).
static bool add_lyrics_button(lv_obj_t *scr, bool sendspin)
{
    if (!lyrics_enabled() || !(sendspin || lyrics_local_is_music())) return false;
    lv_obj_t *b = make_round_btn(scr, LV_SYMBOL_LIST, 44, s_lyrics_on, on_lyrics_toggle);
    if (scr_w() > scr_h()) lv_obj_align(b, LV_ALIGN_TOP_RIGHT, -8, 78);
    else lv_obj_align(b, LV_ALIGN_BOTTOM_RIGHT, -8, -16);
    s_lyr_btn = true;
    return true;
}

static void lyr_paint_status(str_id_t id)
{
    if (!s_lyr_box) return;
    lv_obj_clean(s_lyr_box);
    for (int i = 0; i < LYR_ROWS; i++) s_lyr_row[i] = NULL;
    // The synced view leaves a flex column on the box: without this the
    // label below would be placed by flex and ignore its own alignment.
    lv_obj_set_layout(s_lyr_box, LV_LAYOUT_NONE);
    lv_obj_t *l = lv_label_create(s_lyr_box);
    muted(l);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, lv_pct(100));
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(l, T(id));
    lv_obj_center(l);
    lv_obj_set_scroll_dir(s_lyr_box, LV_DIR_NONE);
    lv_obj_scroll_to_y(s_lyr_box, 0, LV_ANIM_OFF);  // a scrolled plain text was here
    s_lyr_mode = LYR_V_STATUS;
    s_lyr_status = id;
}

// Plain text, scrolled by finger. The label copies the text, so the cached
// result can be freed at any time without leaving a pointer behind.
static void lyr_paint_plain(const char *text)
{
    if (!s_lyr_box) return;
    lv_obj_clean(s_lyr_box);
    for (int i = 0; i < LYR_ROWS; i++) s_lyr_row[i] = NULL;
    // The synced view leaves a flex column on the box: without this the
    // label below would be placed by flex and ignore its own alignment.
    lv_obj_set_layout(s_lyr_box, LV_LAYOUT_NONE);
    lv_obj_set_scroll_dir(s_lyr_box, LV_DIR_VER);
    lv_obj_t *l = lv_label_create(s_lyr_box);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, lv_pct(100));
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(l, text);
    lv_obj_align(l, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_scroll_to_y(s_lyr_box, 0, LV_ANIM_OFF);
    s_lyr_mode = LYR_V_PLAIN;
}

// Synced view: LYR_ROWS fixed labels, the middle one is the line being sung.
// Only their text changes afterwards (lyr_set_rows).
static void lyr_paint_synced(void)
{
    if (!s_lyr_box) return;
    lv_obj_clean(s_lyr_box);
    lv_obj_scroll_to_y(s_lyr_box, 0, LV_ANIM_OFF);  // a scrolled plain text was here
    lv_obj_set_scroll_dir(s_lyr_box, LV_DIR_NONE);
    lv_obj_set_flex_flow(s_lyr_box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_lyr_box, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(s_lyr_box, 6, 0);
    for (int i = 0; i < LYR_ROWS; i++) {
        lv_obj_t *l = lv_label_create(s_lyr_box);
        lv_obj_set_width(l, lv_pct(100));
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        if (i == LYR_ROWS / 2) {
            lv_obj_set_style_text_font(l, &bugne_font_20, 0);
            lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
        } else {
            muted(l);
            lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
            lv_obj_set_height(l, lv_font_get_line_height(&bugne_font_14));
        }
        lv_label_set_text(l, "");
        s_lyr_row[i] = l;
    }
    s_lyr_mode = LYR_V_SYNCED;
    s_lyr_idx_shown = INT32_MIN;  // force the first lyr_set_rows
}

// Put the lines around idx in the rows. idx is -1 before the first line.
static void lyr_set_rows(const lyrics_line_t *lines, size_t n, int idx)
{
    if (idx == s_lyr_idx_shown) return;
    s_lyr_idx_shown = idx;
    for (int i = 0; i < LYR_ROWS; i++) {
        if (!s_lyr_row[i]) continue;
        int li = idx + i - LYR_ROWS / 2;
        const char *text = (li >= 0 && (size_t)li < n) ? lines[li].text : "";
        // A pause (or the intro) is shown as a note on the current row.
        if (i == LYR_ROWS / 2 && !text[0]) text = LV_SYMBOL_AUDIO;
        lv_label_set_text(s_lyr_row[i], text);
    }
}

static void lyr_set_title(const char *title)
{
    if (!s_lyr_title_lbl || strcmp(title, s_lyr_title_txt) == 0) return;
    strlcpy(s_lyr_title_txt, title, sizeof(s_lyr_title_txt));
    lv_label_set_text(s_lyr_title_lbl, s_lyr_title_txt);
}

// Back button, one-line title and the content box, shared by the real view
// and the demo screen.
static void lyr_frame(lv_obj_t *scr, const char *title)
{
    const bool ls = scr_w() > scr_h();
    add_back_button(scr);
    s_lyr_title_lbl = add_title_wide(scr, "");
    s_lyr_title_txt[0] = '\0';
    lyr_set_title(title);
    lv_obj_t *box = lv_obj_create(scr);
    lv_obj_remove_style_all(box);
    // Below the top row (bottom 52). Portrait leaves the bottom band to the
    // lyrics button; landscape leaves it the right column.
    if (ls) lv_obj_set_size(box, scr_w() - PAD_SIDE - LYR_BTN_COL - 8, scr_h() - 60 - 8);
    else    lv_obj_set_size(box, scr_w() - 2 * PAD_SIDE, scr_h() - 60 - 68);
    lv_obj_align(box, LV_ALIGN_TOP_LEFT, PAD_SIDE, 60);
    s_lyr_box = box;
}

// Paint the cached result.
static void lyr_paint_doc(void)
{
    if (s_lyr_doc->synced) lyr_paint_synced();
    else lyr_paint_plain(s_lyr_doc->text);
}

// The song title for the view's header: the tag or session title when there
// is one, else what the playing screen itself shows.
static void lyr_header_title(const lyr_id_t *id, bool sendspin, char *out, size_t size)
{
    if (id->title[0]) strlcpy(out, id->title, size);
    else if (sendspin) ss_fill_title(out, size);
    else strlcpy(out, s_now_title, size);
}

// The lyrics view of a playing screen. Called by build_now_playing and
// build_sendspin_playing in place of their own layout.
static void build_lyrics_view(lv_obj_t *scr, bool sendspin)
{
    // The controls view's widgets do not exist here: their ticks test these.
    s_np_icy_lbl = NULL;
    s_np_prog = NULL;
    s_np_prog_time = NULL;
    s_np_name = NULL;
    s_np_artist = NULL;
    s_ss_title_lbl = NULL;
    s_ss_artist_lbl = NULL;
    s_ss_bar = NULL;
    s_ss_time_lbl = NULL;
    s_ss_pause_lbl = NULL;

    lyr_id_t id;
    lyrics_identity(&id, sendspin);
    char title[LYR_FIELD_MAX];
    lyr_header_title(&id, sendspin, title, sizeof(title));
    lyr_frame(scr, title);
    add_lyrics_button(scr, sendspin);
    s_lyr_view = true;

    // A rebuild (rotation, language, theme) of the same song paints the cache
    // at once and asks nothing. Anything else starts as "searching" and
    // tick_lyrics takes it from there.
    uint64_t key = lyrics_key(id.title, id.artist);
    if (s_lyr_doc && id.title[0] && id.artist[0] && s_lyr_doc->key == key) {
        s_lyr_key = key;
        s_lyr_key_valid = true;
        s_lyr_seen_key = key;
        s_lyr_seen_valid = true;
        lyr_paint_doc();
    } else if (id.title[0] && id.artist[0] && lyrics_state(key) != LYRICS_IDLE) {
        // A rebuild while this song's lookup runs or waits to be taken (a
        // cover arriving rebuilds the screen): keep it, do not ask again.
        s_lyr_key = key;
        s_lyr_key_valid = true;
        s_lyr_seen_key = key;
        s_lyr_seen_valid = true;
        lyr_paint_status(STR_LYRICS_SEARCHING);  // tick_lyrics paints the outcome
    } else {
        s_lyr_key_valid = false;
        s_lyr_seen_valid = false;
        lyr_paint_status(STR_LYRICS_SEARCHING);
    }
    s_lyr_next_check_us = 0;
}

// Layout screenshots without network or playback (debug nav "lyrics_demo").
// The lines are invented test text: never put real song lyrics in the source.
static void build_lyrics_demo(lv_obj_t *scr)
{
    static const lyrics_line_t DEMO[] = {
        { 0,     "First invented line" },
        { 4000,  "A second line for the layout" },
        { 8000,  "The current line is long enough to wrap on two rows" },
        { 12000, "Then a shorter one" },
        { 16000, "And the last line of the demo" },
    };
    lyr_frame(scr, "Demo song");
    lv_obj_t *b = make_round_btn(scr, LV_SYMBOL_LIST, 44, true, NULL);
    if (scr_w() > scr_h()) lv_obj_align(b, LV_ALIGN_TOP_RIGHT, -8, 78);
    else lv_obj_align(b, LV_ALIGN_BOTTOM_RIGHT, -8, -16);
    lyr_paint_synced();
    lyr_set_rows(DEMO, sizeof(DEMO) / sizeof(DEMO[0]), 2);
}

// Engine of the lyrics view. Runs every tick; does nothing unless a playing
// screen is on display.
static void tick_lyrics(void)
{
    const bool sendspin = s_active_builder == build_sendspin_playing;
    if (!sendspin && s_active_builder != build_now_playing) {
        // The playing screen was left: nothing more goes on the network.
        if (s_lyr_asked) {
            s_lyr_asked = false;
            lyrics_cancel();
        }
        return;
    }

    // Never change the view under a finger: a rebuild orphans the press, and
    // the plain text is scrolled by drag.
    if (s_touch_indev && lv_indev_get_state(s_touch_indev) == LV_INDEV_STATE_PRESSED) return;

    // The view on display must be the wanted one: option turned off on the
    // web page, a podcast after a song, a failed playback.
    if (lyrics_view_wanted(sendspin) != s_lyr_view) {
        if (!lyrics_enabled() && s_lyrics_on) {
            s_lyrics_on = false;   // the lock was closed: forget the choice
            lyrics_cancel();
        }
        show(s_active_builder);
        return;
    }
    // Same for the button: the option turned on (or off) on the web page
    // while a playing screen is open, or a song after a podcast.
    if ((lyrics_enabled() && (sendspin || lyrics_local_is_music())) != s_lyr_btn) {
        show(s_active_builder);
        return;
    }
    // Nothing is looked up or drawn for a dark panel.
    if (!s_lyr_view || s_asleep) return;

    int64_t now = esp_timer_get_time();
    if (now >= s_lyr_next_check_us) {
        s_lyr_next_check_us = now + 1000000;
        lyr_id_t id;
        lyrics_identity(&id, sendspin);
        char title[LYR_FIELD_MAX];
        lyr_header_title(&id, sendspin, title, sizeof(title));
        lyr_set_title(title);
        const bool askable = id.title[0] && id.artist[0];
        uint64_t key = askable ? lyrics_key(id.title, id.artist) : 0;

        if (!s_lyr_seen_valid || key != s_lyr_seen_key) {
            // The identity moved (tags and ICY parts arrive one after the
            // other): wait for two equal readings. The previous song's text
            // goes at once.
            s_lyr_seen_key = key;
            s_lyr_seen_valid = true;
            if (!s_lyr_key_valid || key != s_lyr_key) {
                s_lyr_key_valid = false;
                if (s_lyr_mode != LYR_V_STATUS || s_lyr_status != STR_LYRICS_SEARCHING) {
                    lyr_paint_status(STR_LYRICS_SEARCHING);
                }
            }
        } else if (!s_lyr_key_valid || key != s_lyr_key) {
            // Stable, and not the song on display.
            if (id.waiting) {
                // A radio that has sent no title yet: keep "searching".
            } else {
                s_lyr_key = key;
                s_lyr_key_valid = true;
                if (!askable) {
                    lyr_paint_status(STR_LYRICS_NONE);
                } else if (s_lyr_doc && s_lyr_doc->key == key) {
                    lyr_paint_doc();   // cache: no request
                } else {
                    // Ask only when the fetch module knows nothing about this
                    // song. A radio's title can blink (cleared when the stream
                    // restarts, then set again): the lookup already running or
                    // finished for it is kept, the block below paints its outcome.
                    if (lyrics_state(key) == LYRICS_IDLE) {
                        lyrics_request(id.title, id.artist, id.dur_ms, id.path[0] ? id.path : NULL);
                        s_lyr_asked = true;
                    }
                    lyr_paint_status(STR_LYRICS_SEARCHING);
                }
            }
        } else if (s_lyr_mode == LYR_V_STATUS && s_lyr_status == STR_LYRICS_OFFLINE &&
                   askable && net_state() == NET_STATE_CONNECTED) {
            // Wi-Fi came back for a song that was waiting for it.
            lyrics_request(id.title, id.artist, id.dur_ms, id.path[0] ? id.path : NULL);
            s_lyr_asked = true;
            lyr_paint_status(STR_LYRICS_SEARCHING);
        }
    }

    // Result of a running lookup.
    if (s_lyr_key_valid && s_lyr_mode == LYR_V_STATUS && s_lyr_status == STR_LYRICS_SEARCHING) {
        switch (lyrics_state(s_lyr_key)) {
            case LYRICS_READY: {
                lyrics_doc_t *doc = lyrics_take(s_lyr_key);
                if (doc) {
                    // The labels copy their text, so the old result can go now.
                    lyrics_doc_free(s_lyr_doc);
                    s_lyr_doc = doc;
                    lyr_paint_doc();
                }
                break;
            }
            case LYRICS_NOT_FOUND:    lyr_paint_status(STR_LYRICS_NONE); break;
            case LYRICS_INSTRUMENTAL: lyr_paint_status(STR_LYRICS_INSTRUMENTAL); break;
            case LYRICS_OFFLINE:      lyr_paint_status(STR_LYRICS_OFFLINE); break;
            case LYRICS_ERROR:        lyr_paint_status(STR_LYRICS_ERROR); break;
            case LYRICS_IDLE:
            case LYRICS_LOADING:      break;
        }
        // Anything but "still searching" ends the lookup.
        if (s_lyr_mode != LYR_V_STATUS || s_lyr_status != STR_LYRICS_SEARCHING) s_lyr_asked = false;
    }

    // Follow the playback position. A seek shows on the next tick.
    if (s_lyr_mode == LYR_V_SYNCED && s_lyr_doc && s_lyr_doc->synced) {
        uint32_t pos = 0, dur = 0;
        if (sendspin) source_sendspin_progress(&pos, &dur);
        else decode_progress(&pos, &dur);
        lyr_set_rows(s_lyr_doc->lines, s_lyr_doc->line_count,
                     lyrics_line_at(s_lyr_doc->lines, s_lyr_doc->line_count, pos));
    }
}

// The lyrics view is read without touching: no screen sleep while it shows
// and sound plays.
static bool lyrics_keeps_awake(void)
{
    if (!s_lyr_view) return false;
    if (s_active_builder == build_sendspin_playing) return source_sendspin_active();
    return audio_is_active() && !audio_is_paused();
}

// Round favorite toggle in the top-left column, under the back button (the
// top-right corner belongs to the sleep timer, A2). Created only when the
// playing content has a stable identity. A star from bugne_icons_20: on an
// accent-filled button when the content is a favorite (tap removes), on a
// plain surface button otherwise (tap adds). The SD-tag artist line is
// narrowed to the title's scr_w()-112 span so this button never underlaps it
// (see build_now_playing).
static void add_fav_button(lv_obj_t *scr)
{
    config_favorite_t f;
    if (!fav_current(&f)) return;
    bool isfav = fav_find(&f) >= 0;
    lv_obj_t *b = make_round_btn(scr, BUGNE_SYM_STAR, 44, isfav, on_fav_toggle);
    lv_obj_set_style_text_font(lv_obj_get_child(b, 0), &bugne_icons_20, 0);
    lv_obj_align(b, LV_ALIGN_TOP_LEFT, 8, 60);  // below back (bottom edge 52)
}

static void build_now_playing(lv_obj_t *scr)
{
    // Landscape compresses the vertical stack and puts the whole transport on
    // one bottom row (240 px of height cannot fit the portrait two-row layout).
    // The mini bar is hidden here (mini_bar_update), so the bottom margin is ours.
    const bool ls = scr_w() > scr_h();
    if (lyrics_view_wanted(false)) {  // LIFE RULE: the lyrics view is this screen
        build_lyrics_view(scr, false);
        return;
    }
    add_back_button(scr);  // return to the menu while playback continues
    add_sleep_button(scr); // sleep timer, top-right (mirrors the back button)
    add_fav_button(scr);   // favorites star, top-left column under back (B2)
    // In landscape the lyrics button sits in the right column (y 78..122): the
    // rows beside it that reach the right edge give up its width (rn).
    const int rn = (add_lyrics_button(scr, false) && ls) ? LYR_BTN_COL : 0;
    s_np_icy_lbl = NULL;
    s_np_prog = NULL;
    s_np_prog_time = NULL;
    s_np_seeking = false;
    s_np_name = NULL;
    s_np_artist = NULL;

    // Sources with a progress row get a shorter title block, so the rows
    // below (artist, progress, time) keep fixed non-overlapping positions.
    // Any local file gets the row, including single tracks played with
    // PLAY_CTX_NONE (web remote, favorites, alarm SD track).
    const bool has_prog = (s_play_ctx != PLAY_CTX_NONE) || s_now_is_file;

    // Cover art: LANDSCAPE ONLY. Portrait is already full (two transport rows)
    // and stays byte-for-byte as it was. The art slot is a fixed ART_BOX square
    // on the left, so the text column below has the same geometry whatever the
    // cover's own size; art_dx shifts every centered row into that column, and
    // art_narrow is how much width they give up.
    const bool has_art = ls && s_art_px != NULL;
    const int art_col_x = 2 * PAD_SIDE + ART_BOX;                    // column left edge
    const int art_col_w = scr_w() - art_col_x - PAD_SIDE;            // its width
    const int art_dx = has_art ? art_col_x + art_col_w / 2 - scr_w() / 2 : 0;
    if (has_art) {
        lv_obj_t *img = lv_image_create(scr);
        lv_image_set_src(img, &s_art_dsc);
        lv_obj_set_style_radius(img, RADIUS_BTN, 0);
        lv_obj_set_style_clip_corner(img, true, 0);
        // Centered in the free band (52 under the back button, 170 above the
        // 60 px pause button): (52 + 170) / 2 = 111, i.e. 9 px above the
        // screen's own middle. Keeps both clear without moving anything else.
        lv_obj_align(img, LV_ALIGN_LEFT_MID, PAD_SIDE, -9);
    }

    // Overline: small muted header, the big label below is the track name.
    lv_obj_t *over = lv_label_create(scr);
    muted(over);
    lv_label_set_text(over, T(STR_NOW_PLAYING));
    lv_obj_align(over, LV_ALIGN_TOP_MID, 0, ls ? 10 : 16);

    lv_obj_t *name = lv_label_create(scr);
    lv_obj_set_style_text_font(name, &bugne_font_20, 0);  // big bold title
    // Bounded height: LONG_DOT wraps inside the box and ellipsizes past the
    // last line (same trick as add_title), so a long title never runs into
    // the rows below. Radios have no progress row, so they get an extra line
    // (2 lines in portrait clipped common names like "OUI FM Classic Rock").
    const int tlines = ls ? (has_prog ? 1 : 2) : (has_prog ? 2 : 3);
    lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
    // Width narrowed to clear both corner buttons (back at left, sleep timer at
    // right, same "underlap" fix as build_settings' title): each button's inset
    // is 8 px with a 44 px diameter, so scr_w() - 112 stays centered in the free
    // gap without needing a horizontal shift (both buttons are symmetric here).
    lv_obj_set_size(name, has_art ? art_col_w : scr_w() - 112,
                    tlines * lv_font_get_line_height(&bugne_font_20));
    lv_obj_set_style_text_align(name, LV_TEXT_ALIGN_CENTER, 0);
    // SD files show the tag title when known (falls back to the file name); other
    // sources keep their own title (podcast episode, radio station).
    lv_label_set_text(name, (s_play_ctx == PLAY_CTX_SD && s_meta_title[0]) ? s_meta_title : s_now_title);
    lv_obj_align(name, LV_ALIGN_TOP_MID, art_dx, ls ? 54 : 40);  // clears back button (bottom 52)
    s_np_name = name;

    if (s_play_ctx == PLAY_CTX_SD) {
        // Artist line under the title, filled from the tag once parsed.
        lv_obj_t *ar = lv_label_create(scr);
        lv_obj_set_style_text_font(ar, &bugne_font_14, 0);
        lv_label_set_long_mode(ar, LV_LABEL_LONG_DOT);
        // One line: LONG_DOT truncates only once the height is bounded too.
        // Same width as the title: the favorites button sits at the left edge
        // down to y 104, and this row (y 84/94) must clear it (B2).
        lv_obj_set_size(ar, has_art ? art_col_w - rn : scr_w() - 112, lv_font_get_line_height(&bugne_font_14));
        lv_obj_set_style_text_align(ar, LV_TEXT_ALIGN_CENTER, 0);
        muted(ar);
        lv_label_set_text(ar, s_meta_artist);
        lv_obj_align(ar, LV_ALIGN_TOP_MID, art_dx - (has_art ? rn / 2 : 0), ls ? 84 : 94);  // under the bounded title block
        s_np_artist = ar;
    }

    if (has_prog) {
        // Local files (SD, library, cached episodes): a progress slider plus a
        // time label. Draggable to seek when the format supports it; streamed
        // episodes keep a read-only bar.
        lv_obj_t *prog = lv_slider_create(scr);
        lv_obj_set_width(prog, (has_art ? art_col_w : scr_w() - 32) - rn);
        lv_slider_set_range(prog, 0, 1000);
        lv_slider_set_value(prog, 0, LV_ANIM_OFF);
        lv_obj_align(prog, LV_ALIGN_TOP_MID, art_dx - rn / 2, ls ? 106 : 116);
        if (now_playing_seekable()) {
            lv_obj_add_event_cb(prog, on_seek_pressed, LV_EVENT_PRESSED, NULL);
            lv_obj_add_event_cb(prog, on_seek_released, LV_EVENT_RELEASED, NULL);
        } else {
            lv_obj_set_clickable(prog, false);  // read-only bar
            // Visual cue that this one cannot seek: hide the drag knob.
            lv_obj_set_style_bg_opa(prog, LV_OPA_TRANSP, LV_PART_KNOB);
        }
        s_np_prog = prog;

        lv_obj_t *t = lv_label_create(scr);
        muted(t);
        lv_label_set_text(t, "0:00 / 0:00");
        lv_obj_align(t, LV_ALIGN_TOP_MID, art_dx, ls ? 124 : 134);
        s_np_prog_time = t;
    } else {
        // Web radio "now playing" (ICY StreamTitle), updated live; empty otherwise.
        char icy[128];
        source_stream_title(icy, sizeof(icy));
        lv_obj_t *icyl = lv_label_create(scr);
        lv_obj_set_style_text_font(icyl, &bugne_font_14, 0);
        // One line that scrolls instead of clipping "ARTIST - TITLE". The
        // scroll is dropped to LONG_DOT while the screen sleeps (tick_now_playing):
        // no animation should keep rendering into a powered-off panel.
        lv_label_set_long_mode(icyl, s_asleep ? LV_LABEL_LONG_DOT : LV_LABEL_LONG_SCROLL_CIRCULAR);
        lv_obj_set_size(icyl, (has_art ? art_col_w : scr_w() - 2 * PAD_SIDE) - rn, lv_font_get_line_height(&bugne_font_14));
        lv_obj_set_style_text_align(icyl, LV_TEXT_ALIGN_CENTER, 0);
        muted(icyl);
        lv_label_set_text(icyl, icy);
        lv_obj_align(icyl, LV_ALIGN_TOP_MID, art_dx - rn / 2, ls ? 108 : 118);  // under the taller radio title, clear of the star (bottom 104)
        s_np_icy_lbl = icyl;
    }

    // Volume: icon plus slider, above the transport cluster.
    const int vy = ls ? 144 : 154;
    lv_obj_t *vol = lv_slider_create(scr);
    lv_obj_set_width(vol, has_art ? art_col_w - 28 : scr_w() - 60);
    lv_slider_set_range(vol, 0, audio_get_volume_limit());  // ceiling from config
    lv_slider_set_value(vol, audio_get_volume(), LV_ANIM_OFF);
    lv_obj_align(vol, LV_ALIGN_TOP_MID, has_art ? art_dx + 14 : 12, vy);
    lv_obj_add_event_cb(vol, on_volume, LV_EVENT_VALUE_CHANGED, NULL);
    s_np_vol = vol;  // so a web volume change can move this slider too
    lv_obj_t *vicon = lv_label_create(scr);
    lv_label_set_text(vicon, LV_SYMBOL_VOLUME_MAX);
    lv_obj_align(vicon, LV_ALIGN_TOP_LEFT, has_art ? art_col_x : PAD_SIDE, vy - 2);

    // Transport: round buttons. Next/previous move through the current list (SD
    // folder or podcast episodes); they are disabled for a single web radio
    // stream. Playback starts running, so show the pause icon.
    bool has_list = (s_play_ctx != PLAY_CTX_NONE);

    const char *pause_sym = audio_is_paused() ? LV_SYMBOL_PLAY : LV_SYMBOL_PAUSE;
    lv_obj_t *prev, *pause, *next, *stop;
    if (ls) {
        // Landscape: one centered bottom row (prev, play, next, stop).
        prev  = make_round_btn(scr, LV_SYMBOL_PREV, 48, false, on_prev);
        pause = make_round_btn(scr, pause_sym,      60, true,  on_pause);
        next  = make_round_btn(scr, LV_SYMBOL_NEXT, 48, false, on_next);
        stop  = make_round_btn(scr, LV_SYMBOL_STOP, 48, false, on_stop);
        lv_obj_align(prev,  LV_ALIGN_BOTTOM_MID, -102, -16);
        lv_obj_align(pause, LV_ALIGN_BOTTOM_MID,  -32, -10);
        lv_obj_align(next,  LV_ALIGN_BOTTOM_MID,   38, -16);
        lv_obj_align(stop,  LV_ALIGN_BOTTOM_MID,  102, -16);
    } else {
        // Portrait: prev/play/next in a row, stop centered below.
        prev  = make_round_btn(scr, LV_SYMBOL_PREV, 52, false, on_prev);
        pause = make_round_btn(scr, pause_sym,      68, true,  on_pause);
        next  = make_round_btn(scr, LV_SYMBOL_NEXT, 52, false, on_next);
        stop  = make_round_btn(scr, LV_SYMBOL_STOP, 44, false, on_stop);
        lv_obj_align(prev,  LV_ALIGN_BOTTOM_MID, -76, -90);
        lv_obj_align(pause, LV_ALIGN_BOTTOM_MID,   0, -82);
        lv_obj_align(next,  LV_ALIGN_BOTTOM_MID,  76, -90);
        lv_obj_align(stop,  LV_ALIGN_BOTTOM_MID,   0, -16);
    }
    if (!has_list) {
        lv_obj_add_state(prev, LV_STATE_DISABLED);
        lv_obj_add_state(next, LV_STATE_DISABLED);
    }
}

// Now-playing for Sendspin (Music Assistant) ------------------------------
// Controls send transport commands to MA; the screen opens/closes automatically
// from the playback state (see sleep_timer_cb), not from local navigation.

static void ss_fill_title(char *buf, size_t size)
{
    if (source_sendspin_title(buf, size) == 0) {
        strlcpy(buf, "Music Assistant", size);
    }
}

// Format milliseconds as m:ss into buf.
static void ss_fmt_time(char *buf, size_t size, uint32_t ms)
{
    uint32_t s = ms / 1000;
    snprintf(buf, size, "%u:%02u", (unsigned)(s / 60), (unsigned)(s % 60));
}

static void on_ss_pause(lv_event_t *e)
{
    (void)e;
    // Derive the intent from the actual stream state, so it stays correct even if
    // playback was paused/resumed from Music Assistant itself.
    if (!source_sendspin_active() && revision_denied()) return;  // resume = new listening
    source_sendspin_command(source_sendspin_active() ? SENDSPIN_CMD_PAUSE : SENDSPIN_CMD_PLAY);
}

static void on_ss_next(lv_event_t *e) { (void)e; source_sendspin_command(SENDSPIN_CMD_NEXT); }
static void on_ss_prev(lv_event_t *e) { (void)e; source_sendspin_command(SENDSPIN_CMD_PREVIOUS); }

static void on_ss_stop(lv_event_t *e)
{
    (void)e;
    s_user_stopped = true;  // hide the mini bar at once (session teardown lags)
    source_sendspin_command(SENDSPIN_CMD_STOP);  // ends the session; the screen then closes
}

// Progress slider drag (Sendspin): hold updates while dragging, send a SEEK to
// Music Assistant on release. Only wired when the server offers seek (the
// controller state announces it per track; radios and live streams do not).
static void on_ss_seek_pressed(lv_event_t *e) { (void)e; s_ss_seeking = true; }

static void on_ss_seek_released(lv_event_t *e)
{
    lv_obj_t *s = lv_event_get_target(e);
    uint32_t pos = 0, dur = 0;
    source_sendspin_progress(&pos, &dur);
    if (dur > 0 && source_sendspin_seek_max() > 0) {
        // The slider maps 0..1000 over the displayed duration; the seek bound
        // is clamped inside source_sendspin_seek.
        source_sendspin_seek((uint32_t)((uint64_t)lv_slider_get_value(s) * dur / 1000));
    }
    s_ss_seeking = false;
}

// Show or hide the Sendspin progress knob to match the server's seek offer.
// Same visual convention as the SD slider: knob hidden = read-only.
static void ss_apply_seekable(lv_obj_t *slider, bool seekable)
{
    if (seekable) {
        lv_obj_set_clickable(slider, true);
        lv_obj_set_style_bg_opa(slider, LV_OPA_COVER, LV_PART_KNOB);
    } else {
        lv_obj_set_clickable(slider, false);
        lv_obj_set_style_bg_opa(slider, LV_OPA_TRANSP, LV_PART_KNOB);
    }
}

static void build_sendspin_playing(lv_obj_t *scr)
{
    // Mirrors build_now_playing's has_prog layout (SD/podcast/library): same
    // overline + bounded title + muted artist + progress row + volume +
    // transport cluster. The progress widget is a slider that is draggable
    // (seeks the Music Assistant session) only while the server offers seek.
    const bool ls = scr_w() > scr_h();
    if (lyrics_view_wanted(true)) {  // LIFE RULE: the lyrics view is this screen
        build_lyrics_view(scr, true);
        return;
    }
    add_back_button(scr);  // browse other screens while MA keeps streaming
    add_sleep_button(scr); // sleep timer, top-right (mirrors the back button)
    // Same landscape rule as build_now_playing for the lyrics button column.
    const int rn = (add_lyrics_button(scr, true) && ls) ? LYR_BTN_COL : 0;

    // Cover art, landscape only (portrait has no room): same slot and same
    // right-hand column as build_now_playing. Every widget below that would
    // sit under the image moves into that column.
    const bool has_art = ls && s_ss_art_px != NULL;
    const int art_col_x = 2 * PAD_SIDE + ART_BOX;          // column left edge
    const int art_col_w = scr_w() - art_col_x - PAD_SIDE;  // its width
    const int art_dx = has_art ? art_col_x + art_col_w / 2 - scr_w() / 2 : 0;
    if (has_art) {
        lv_obj_t *img = lv_image_create(scr);
        lv_image_set_src(img, &s_ss_art_dsc);
        lv_obj_set_style_radius(img, RADIUS_BTN, 0);
        lv_obj_set_style_clip_corner(img, true, 0);
        lv_obj_align(img, LV_ALIGN_LEFT_MID, PAD_SIDE, -9);  // see build_now_playing
    }

    // Overline: same text this screen always showed, now styled as a small
    // muted header instead of the big title (the track title takes that spot).
    lv_obj_t *over = lv_label_create(scr);
    muted(over);
    lv_label_set_text(over, LV_SYMBOL_AUDIO " Music Assistant");
    lv_obj_align(over, LV_ALIGN_TOP_MID, 0, ls ? 10 : 16);

    char t[96];
    ss_fill_title(t, sizeof(t));
    lv_obj_t *name = lv_label_create(scr);
    lv_obj_set_style_text_font(name, &bugne_font_20, 0);  // big bold title
    const int tlines = ls ? 1 : 2;
    lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
    // Narrowed to clear both corner buttons, same reasoning as build_now_playing.
    lv_obj_set_size(name, has_art ? art_col_w : scr_w() - 112,
                    tlines * lv_font_get_line_height(&bugne_font_20));
    lv_obj_set_style_text_align(name, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(name, t);
    lv_obj_align(name, LV_ALIGN_TOP_MID, art_dx, ls ? 54 : 40);  // clears back button
    s_ss_title_lbl = name;

    char a[96];
    source_sendspin_artist(a, sizeof(a));
    lv_obj_t *artist = lv_label_create(scr);
    lv_obj_set_style_text_font(artist, &bugne_font_14, 0);
    lv_label_set_long_mode(artist, LV_LABEL_LONG_DOT);
    lv_obj_set_size(artist, (has_art ? art_col_w : scr_w() - 2 * PAD_SIDE) - rn,
                    lv_font_get_line_height(&bugne_font_14));
    lv_obj_set_style_text_align(artist, LV_TEXT_ALIGN_CENTER, 0);
    muted(artist);
    lv_label_set_text(artist, a);
    lv_obj_align(artist, LV_ALIGN_TOP_MID, art_dx - rn / 2, ls ? 84 : 94);  // under the bounded title block
    s_ss_artist_lbl = artist;

    // Progress slider plus an elapsed/total time label, same slots as
    // build_now_playing's. Seekability is per track and can change while the
    // screen is open (MA announces it in the controller state), so the drag
    // events are always attached and ss_refresh toggles knob + clickability.
    s_ss_seeking = false;
    lv_obj_t *bar = lv_slider_create(scr);
    lv_obj_set_width(bar, (has_art ? art_col_w : scr_w() - 32) - rn);
    lv_slider_set_range(bar, 0, 1000);
    lv_slider_set_value(bar, 0, LV_ANIM_OFF);
    lv_obj_align(bar, LV_ALIGN_TOP_MID, art_dx - rn / 2, ls ? 106 : 116);
    lv_obj_add_event_cb(bar, on_ss_seek_pressed, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(bar, on_ss_seek_released, LV_EVENT_RELEASED, NULL);
    ss_apply_seekable(bar, source_sendspin_seek_max() > 0);
    s_ss_bar = bar;

    lv_obj_t *tm = lv_label_create(scr);
    muted(tm);
    lv_label_set_text(tm, "0:00 / 0:00");
    lv_obj_align(tm, LV_ALIGN_TOP_MID, art_dx, ls ? 124 : 134);
    s_ss_time_lbl = tm;

    // Volume: icon plus slider, above the transport cluster (same slot as
    // build_now_playing).
    const int vy = ls ? 144 : 154;
    lv_obj_t *vol = lv_slider_create(scr);
    lv_obj_set_width(vol, has_art ? art_col_w - 28 : scr_w() - 60);
    lv_slider_set_range(vol, 0, audio_get_volume_limit());  // ceiling from config
    lv_slider_set_value(vol, audio_get_volume(), LV_ANIM_OFF);
    lv_obj_align(vol, LV_ALIGN_TOP_MID, has_art ? art_dx + 14 : 12, vy);
    lv_obj_add_event_cb(vol, on_volume, LV_EVENT_VALUE_CHANGED, NULL);
    s_np_vol = vol;  // so a web volume change can move this slider too
    lv_obj_t *vicon = lv_label_create(scr);
    lv_label_set_text(vicon, LV_SYMBOL_VOLUME_MAX);
    lv_obj_align(vicon, LV_ALIGN_TOP_LEFT, has_art ? art_col_x : PAD_SIDE, vy - 2);

    // Transport: round buttons, same layout and offsets as build_now_playing.
    // Next/previous skip the Music Assistant queue; always enabled (a session
    // always implies a queue).
    const char *pause_sym = source_sendspin_active() ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY;
    lv_obj_t *prev, *pause, *next, *stop;
    if (ls) {
        prev  = make_round_btn(scr, LV_SYMBOL_PREV, 48, false, on_ss_prev);
        pause = make_round_btn(scr, pause_sym,      60, true,  on_ss_pause);
        next  = make_round_btn(scr, LV_SYMBOL_NEXT, 48, false, on_ss_next);
        stop  = make_round_btn(scr, LV_SYMBOL_STOP, 48, false, on_ss_stop);
        lv_obj_align(prev,  LV_ALIGN_BOTTOM_MID, -102, -16);
        lv_obj_align(pause, LV_ALIGN_BOTTOM_MID,  -32, -10);
        lv_obj_align(next,  LV_ALIGN_BOTTOM_MID,   38, -16);
        lv_obj_align(stop,  LV_ALIGN_BOTTOM_MID,  102, -16);
    } else {
        prev  = make_round_btn(scr, LV_SYMBOL_PREV, 52, false, on_ss_prev);
        pause = make_round_btn(scr, pause_sym,      68, true,  on_ss_pause);
        next  = make_round_btn(scr, LV_SYMBOL_NEXT, 52, false, on_ss_next);
        stop  = make_round_btn(scr, LV_SYMBOL_STOP, 44, false, on_ss_stop);
        lv_obj_align(prev,  LV_ALIGN_BOTTOM_MID, -76, -90);
        lv_obj_align(pause, LV_ALIGN_BOTTOM_MID,   0, -82);
        lv_obj_align(next,  LV_ALIGN_BOTTOM_MID,  76, -90);
        lv_obj_align(stop,  LV_ALIGN_BOTTOM_MID,   0, -16);
    }
    // The icon label is child 0 of the button (make_round_btn), same
    // convention on_pause relies on for the local now-playing screen; ss_refresh
    // updates it by the stored label pointer.
    s_ss_pause_lbl = lv_obj_get_child(pause, 0);
}

// Refresh the live Sendspin widgets (called from the timer while the screen shows).
static void ss_refresh(void)
{
    char t[96];
    ss_fill_title(t, sizeof(t));
    if (s_ss_title_lbl && strcmp(lv_label_get_text(s_ss_title_lbl), t) != 0) {
        lv_label_set_text(s_ss_title_lbl, t);
    }
    char a[96];
    source_sendspin_artist(a, sizeof(a));
    if (s_ss_artist_lbl && strcmp(lv_label_get_text(s_ss_artist_lbl), a) != 0) {
        lv_label_set_text(s_ss_artist_lbl, a);
    }
    uint32_t pos = 0, dur = 0;
    source_sendspin_progress(&pos, &dur);
    if (s_ss_bar) {
        // Follow the server's per-track seek offer (edge-triggered on the
        // clickable flag so the styles are not rewritten every tick).
        bool seekable = source_sendspin_seek_max() > 0;
        if (seekable != lv_obj_is_clickable(s_ss_bar)) {
            ss_apply_seekable(s_ss_bar, seekable);
        }
        if (!s_ss_seeking) {
            lv_slider_set_value(s_ss_bar, dur ? (int)((uint64_t)pos * 1000 / dur) : 0,
                                LV_ANIM_OFF);
        }
    }
    if (s_ss_time_lbl) {
        char tm[32], cur[12], tot[12];
        ss_fmt_time(cur, sizeof(cur), pos);
        if (dur) {
            ss_fmt_time(tot, sizeof(tot), dur);
            snprintf(tm, sizeof(tm), "%s / %s", cur, tot);
        } else {
            strlcpy(tm, cur, sizeof(tm));
        }
        if (strcmp(lv_label_get_text(s_ss_time_lbl), tm) != 0) {
            lv_label_set_text(s_ss_time_lbl, tm);
        }
    }
    if (s_ss_pause_lbl) {
        const char *want = source_sendspin_active() ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY;
        if (strcmp(lv_label_get_text(s_ss_pause_lbl), want) != 0) {
            lv_label_set_text(s_ss_pause_lbl, want);
        }
    }
    // Music Assistant can change the device volume (on_volume_changed ->
    // audio_set_volume); keep this screen's slider in sync unless the user is
    // holding it. The web remote already moves it via ui_remote_apply.
    if (s_np_vol && !lv_obj_has_state(s_np_vol, LV_STATE_PRESSED)) {
        int v = audio_get_volume();
        if (lv_slider_get_value(s_np_vol) != v) {
            lv_slider_set_value(s_np_vol, v, LV_ANIM_OFF);
        }
    }
}

// Web radios --------------------------------------------------------------

static void on_webradio(lv_event_t *e)
{
    if (listen_denied()) return;
    lv_obj_t *btn = lv_event_get_target(e);
    int i = (int)(intptr_t)lv_obj_get_user_data(btn);
    const config_t *c = config_store_get();
    if (c && i >= 0 && (size_t)i < c->webradio_count) {
        s_play_ctx = PLAY_CTX_NONE;  // a single stream, no next/previous
        ui_play(false, c->webradios[i].url, c->webradios[i].name, 0);
        show(build_now_playing);
    }
}

// Lists. LVGL 9.6 deprecates lv_list; these three rebuild it one to one (same
// structure, same default-theme styles via s_th_lrow/_pr/_ltext) so the screens
// render exactly as before. A plain container gets the same default-theme card
// and scrollbar styles lv_list_class got.
static lv_obj_t *list_create(lv_obj_t *parent)
{
    lv_obj_t *list = lv_obj_create(parent);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_add_style(list, &s_th_list, 0);
    return list;
}

// icon: an LV_SYMBOL_* string or NULL. The label is the last child (see
// list_titles_static).
static lv_obj_t *list_add_row(lv_obj_t *list, const char *icon, const char *txt)
{
    lv_obj_t *row = lv_button_create(list);
    lv_obj_remove_style_all(row);  // drop the plain-button accent look
    lv_obj_add_style(row, &s_th_lrow, 0);
    lv_obj_add_style(row, &s_th_row, 0);
    lv_obj_add_style(row, &s_th_lrow_pr, LV_STATE_PRESSED);
    lv_obj_add_style(row, &s_th_row_pr, LV_STATE_PRESSED);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    if (icon) {
        lv_obj_t *img = lv_image_create(row);
        lv_image_set_src(img, icon);
    }
    lv_obj_t *label = lv_label_create(row);
    lv_label_set_text(label, txt);
    lv_label_set_long_mode(label, LV_LABEL_LONG_SCROLL_CIRCULAR);  // as lv_list did
    lv_obj_set_flex_grow(label, 1);
    return row;
}

static lv_obj_t *list_add_text(lv_obj_t *list, const char *txt)
{
    lv_obj_t *label = lv_label_create(list);
    lv_obj_add_style(label, &s_th_ltext, 0);
    lv_obj_set_width(label, LV_PCT(100));
    lv_label_set_text(label, txt);
    return label;
}

// Row titles in lists are statically truncated with an ellipsis. By default
// list_add_row (like lv_list before it) gives labels a continuous circular
// scroll animation; with many long rows that keeps the render task busy and
// looks visually busy, which is what made long lists feel sluggish. We turn it off so every row shows a
// fixed, truncated title: consistent whether the list is idle or scrolling.
static void list_titles_static(lv_obj_t *list)
{
    uint32_t n = lv_obj_get_child_count(list);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t *lbl = lv_obj_get_child(lv_obj_get_child(list, i), -1);  // label is last child
        if (lbl) lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
    }
}

static void build_webradios(lv_obj_t *scr)
{
    add_back_button(scr);
    add_title_wide(scr, T(STR_WEBRADIOS));
    const config_t *c = config_store_get();
    if (!c || c->webradio_count == 0) {
        empty_state_label(scr, STR_NO_WEBRADIOS);
        return;
    }
    lv_obj_t *list = list_create(scr);
    lv_obj_set_size(list, scr_w(), scr_h() - 56);  // below the 44 px round back button (8+44)
    lv_obj_set_style_pad_bottom(list, MINI_CLEAR, 0);  // last row scrolls clear of the floating mini bar
    lv_obj_align(list, LV_ALIGN_BOTTOM_MID, 0, 0);
    for (size_t i = 0; c && i < c->webradio_count; i++) {
        lv_obj_t *btn = list_add_row(list, LV_SYMBOL_AUDIO, c->webradios[i].name);
        lv_obj_set_user_data(btn, (void *)(intptr_t)i);
        lv_obj_add_event_cb(btn, on_webradio, LV_EVENT_CLICKED, NULL);
    }
    list_titles_static(list);
}

// SD files ----------------------------------------------------------------

// Play item `i` of the active local context (SD list or episode list). When
// show_np is true also open the now-playing screen; auto-advance passes false
// to leave the user on whatever screen they browsed to. Out-of-range indices
// are ignored (list edges).
static void play_ctx_at_ex_skip(int i, bool show_np, int skip_override_ms)
{
    if (listen_denied()) return;
    if (s_play_ctx == PLAY_CTX_SD) {
        // Navigate the playing folder's own snapshot, not the live browse list.
        if (!s_play_sd_names || i < 0 || (size_t)i >= s_play_sd_count) return;
        char path[16 + SD_DIR_MAX + SOURCE_SD_NAME_MAX];
        if (s_play_sd_dir[0]) {
            snprintf(path, sizeof(path), "/sdcard/%s/%s", s_play_sd_dir, s_play_sd_names[i]);
        } else {
            snprintf(path, sizeof(path), "/sdcard/%s", s_play_sd_names[i]);
        }
        int skip_ms = (skip_override_ms >= 0) ? skip_override_ms : 0;
        ui_play(true, path, s_play_sd_names[i], skip_ms);
        s_np_dur_override_ms = 0;  // SD: use the decoder's duration
    } else if (s_play_ctx == PLAY_CTX_PODCAST) {
        // Navigate the playing podcast's own snapshot, not the browse buffer.
        if (!s_play_eps || i < 0 || (size_t)i >= s_play_ep_count) return;
        const podcast_episode_t *ep = &s_play_eps[i];
        podcast_new_clear(ep->episode_url);  // launched: no longer new (red dot off)
        // Only a cached MP3 was physically trimmed at download, so it plays from
        // the start. Everything else (streamed, or cached FLAC/AAC which are not
        // trimmed) skips the intro at playback.
        size_t cpl = strlen(ep->cache_path);
        bool cached_mp3 = ep->cached && cpl >= 4 && strcasecmp(ep->cache_path + cpl - 4, ".mp3") == 0;
        int skip_ms;
        if (skip_override_ms >= 0) {
            skip_ms = skip_override_ms;
        } else {
            skip_ms = cached_mp3 ? 0 : s_play_podcast_skip_s * 1000;
            // Resume: if this is the episode interrupted (by a power loss) last
            // session, start from the saved position instead of the intro skip.
            // pos_ms is on the intro-inclusive timeline; a trimmed cached MP3's own
            // timeline already starts skip_seconds in, so subtract that back out.
            if (s_resume.active && s_resume.podcast_id == s_play_podcast_id &&
                strcmp(s_resume.episode_url, ep->episode_url) == 0) {
                int32_t resume_skip = (int32_t)s_resume.pos_ms -
                    (cached_mp3 ? s_play_podcast_skip_s * 1000 : 0);
                skip_ms = resume_skip > 0 ? resume_skip : 0;
            }
        }
        // Cover: one JPEG per feed, cached next to its episodes. Staged for
        // the worker to load (see load_cover_file); it must be set BEFORE
        // ui_play, which is what posts the request.
        const config_t *pc = config_store_get();
        const char *ptitle = NULL;
        for (size_t k = 0; pc && k < pc->podcast_count; k++) {
            if (pc->podcasts[k].id == s_play_podcast_id) { ptitle = pc->podcasts[k].title; break; }
        }
        podcast_cover_path(s_play_podcast_id, ptitle,
                           s_art_pending_path, sizeof(s_art_pending_path));
        if (ep->cached) ui_play(true, ep->cache_path, ep->title, skip_ms);
        else            ui_play(false, ep->episode_url, ep->title, skip_ms);
        // Use the exact duration from the RSS feed (the byte-rate estimate drifts
        // on VBR/tagged podcast MP3s). 0 falls back to the estimate.
        s_np_dur_override_ms = (uint32_t)ep->duration_seconds * 1000;
        // Record this as the resume point right away (before the first periodic
        // save), so a power loss just after selecting an episode still resumes
        // here rather than leaving a stale record from whatever played before.
        s_resume.active = true;
        s_resume.podcast_id = s_play_podcast_id;
        strlcpy(s_resume.episode_url, ep->episode_url, sizeof(s_resume.episode_url));
        s_resume.cached_trimmed_mp3 = cached_mp3;
        s_resume.pos_ms = cached_mp3 ? (uint32_t)skip_ms + (uint32_t)s_play_podcast_skip_s * 1000
                                      : (uint32_t)skip_ms;
        resume_persist();
        s_resume_last_pos_ms = s_resume.pos_ms;
        s_resume_last_write_us = esp_timer_get_time();
    } else if (s_play_ctx == PLAY_CTX_LIBRARY) {
        if (!s_play_lib_paths || i < 0 || (size_t)i >= s_play_lib_count) return;
        char path[16 + LIB_PATH_MAX];
        snprintf(path, sizeof(path), "/sdcard/%s", s_play_lib_paths[i]);
        int skip_ms = (skip_override_ms >= 0) ? skip_override_ms : 0;
        ui_play(true, path, s_play_lib_titles[i], skip_ms);
        s_np_dur_override_ms = 0;
    } else {
        return;
    }
    s_play_index = i;
    if (show_np) show(build_now_playing);
}

static void play_ctx_at_ex(int i, bool show_np)
{
    play_ctx_at_ex_skip(i, show_np, -1);
}

static void play_ctx_at(int i) { play_ctx_at_ex(i, true); }

static void on_next(lv_event_t *e) { (void)e; play_ctx_at(s_play_index + 1); }
static void on_prev(lv_event_t *e) { (void)e; play_ctx_at(s_play_index - 1); }

// ---- Remote control from the web server ----
// ui_remote() just records the command; this runs it on the UI task (called from
// sleep_timer_cb) so it reuses the same playback paths as the on-screen buttons.
static bool playlist_start(const char *name, int file_index);  // playlists section

static void ui_remote_apply(ui_remote_t cmd, int arg)
{
    bool ss = source_sendspin_session_active();
    switch (cmd) {
    case UI_REMOTE_TOGGLE:
        // Pausing must always work; refuse only the resume direction while
        // parentally blocked (quiet hours or exhausted daily limit).
        if (ss) {
            if (source_sendspin_active()) source_sendspin_command(SENDSPIN_CMD_PAUSE);
            else if (listen_denied()) break;
            else source_sendspin_command(SENDSPIN_CMD_PLAY);
        } else if (audio_arbiter_active() == AUDIO_SOURCE_TONE) {
            s_tone_stop = true;  // a tone cannot pause: the toggle stops it
        } else if (audio_arbiter_active() == AUDIO_SOURCE_BEEP) {
            // the alarm / timer beep is ended from its own screen
        } else {
            if (audio_is_paused()) {
                if (listen_denied()) break;
                audio_set_paused(false);
            } else {
                audio_set_paused(true);
                podcast_resume_save_current_position();
            }
        }
        break;
    case UI_REMOTE_STOP:
        s_user_stopped = true;  // hide the mini bar at once on a web Stop too
        if (ss) source_sendspin_command(SENDSPIN_CMD_STOP);
        else    ui_stop();
        if (s_active_builder == build_now_playing || s_active_builder == build_sendspin_playing) {
            show(build_home);
        }
        break;
    case UI_REMOTE_NEXT:
        if (listen_denied()) break;
        if (ss) source_sendspin_command(SENDSPIN_CMD_NEXT);
        else    play_ctx_at(s_play_index + 1);
        break;
    case UI_REMOTE_PREV:
        if (listen_denied()) break;
        if (ss) source_sendspin_command(SENDSPIN_CMD_PREVIOUS);
        else    play_ctx_at(s_play_index - 1);
        break;
    case UI_REMOTE_VOLUME:
        if (arg < 0) arg = 0;
        if (arg > 100) arg = 100;
        audio_set_volume(arg);
        if (s_np_vol) lv_slider_set_value(s_np_vol, arg, LV_ANIM_OFF);  // reflect on screen
        break;
    case UI_REMOTE_PLAY_RADIO: {
        if (listen_denied()) break;
        const config_t *c = config_store_get();
        if (c && arg >= 0 && (size_t)arg < c->webradio_count) {
            s_play_ctx = PLAY_CTX_NONE;  // a single stream, no next/previous
            ui_play(false, c->webradios[arg].url, c->webradios[arg].name, 0);
            show(build_now_playing);
        }
        break;
    }
    case UI_REMOTE_REFRESH_PODCASTS:
        // Same constraint as the on-device refresh: it runs on the shared worker,
        // so only start it when nothing is playing (the web endpoint already tells
        // the user to stop playback first).
        if (!audio_is_active() && !s_refreshing && !s_downloading) {
            play_req_t req = { .kind = REQ_REFRESH_ALL };
            req_post(&req);
        }
        break;
    case UI_REMOTE_DOWNLOAD_PODCAST:    // arg = podcast id, fetch missing episodes
    case UI_REMOTE_REDOWNLOAD_PODCAST:  // arg = podcast id, re-fetch every episode
    case UI_REMOTE_DOWNLOAD_ALL:        // every podcast, fetch missing (refresh first)
    case UI_REMOTE_REDOWNLOAD_ALL: {    // every podcast, re-fetch every episode
        // Define a new persisted background job (overwrites any current one). The
        // scheduler in sleep_timer_cb starts it once the device is idle 5 min with
        // Wi-Fi up, and pauses it as soon as audio plays. If a worker is running,
        // ask it to stop so the new job takes over.
        bool all = (cmd == UI_REMOTE_DOWNLOAD_ALL || cmd == UI_REMOTE_REDOWNLOAD_ALL);
        bool force = (cmd == UI_REMOTE_REDOWNLOAD_PODCAST || cmd == UI_REMOTE_REDOWNLOAD_ALL);
        if (s_downloading || s_dl_queued) s_dl_cancel = true;
        memset(&s_dljob, 0, sizeof(s_dljob));
        s_dljob.active = true;
        s_dljob.scope_all = all;
        s_dljob.force = force;
        s_dljob.pod_id = all ? 0 : arg;
        dljob_persist();
        s_dl_done = 0;
        s_dl_total = 0;
        s_dl_phase = UI_DL_SCHEDULED;
        break;
    }
    case UI_REMOTE_CANCEL_DOWNLOAD:
        s_dljob.active = false;  // user cancel: do not auto-resume
        dljob_persist();
        s_dl_cancel = true;
        s_dl_phase = UI_DL_IDLE;
        break;
    case UI_REMOTE_PLAY_PATH: {
        if (listen_denied()) break;
        if (!s_remote_path[0]) break;
        char path[16 + LIB_PATH_MAX];
        snprintf(path, sizeof(path), "/sdcard/%s", s_remote_path);
        const char *slash = strrchr(s_remote_path, '/');
        const char *title = s_remote_title[0] ? s_remote_title
                          : (slash ? slash + 1 : s_remote_path);
        s_play_ctx = PLAY_CTX_NONE;  // a single track, no next/previous
        s_np_dur_override_ms = 0;
        ui_play(true, path, title, 0);
        show(build_now_playing);
        break;
    }
    case UI_REMOTE_PLAY_PLAYLIST:
        // The gate comes first: playlist_start rewrites the playing snapshot.
        if (listen_denied()) break;
        if (s_remote_path[0]) {
            // A copy: the httpd task may stage the next command into
            // s_remote_path while this one reads the card.
            char name[PLAYLIST_NAME_MAX];
            strlcpy(name, s_remote_path, sizeof(name));
            playlist_start(name, arg);
        }
        break;
    case UI_REMOTE_SLEEP: {
        // Accept arbitrary 1..180 minute values (the web select only offers the
        // fixed steps, but this lets a short bench test use e.g. 1 minute).
        int choice = arg;
        if (choice > 180) choice = 180;
        if (choice < 0) choice = -1;
        sleep_arm(choice);
        sleep_label_refresh();  // reflect on an open now-playing screen at once
        break;
    }
    case UI_REMOTE_SEEK:
        // Ungated like VOLUME (it does not start playback). Clamp against the
        // decoder's duration, not the RSS override: a client working from an
        // overridden dur_ms must not seek past the file (same choice as the
        // on-device on_seek_released). An open now-playing screen follows via
        // its periodic decode_progress refresh; nothing to update here.
        if (now_playing_seekable()) {
            uint32_t pos = 0, dur = 0;
            decode_progress(&pos, &dur);
            if (dur > 0) {
                uint32_t t = arg < 0 ? 0 : (uint32_t)arg;
                decode_seek(t > dur ? dur : t);
            }
        }
        break;
    }
}

void ui_remote(ui_remote_t cmd, int arg)
{
    s_remote_arg = arg;
    s_remote_cmd = (int)cmd;  // picked up by sleep_timer_cb on the UI task
}

void ui_remote_play_path(const char *rel_path, const char *title)
{
    strlcpy(s_remote_path, rel_path, sizeof(s_remote_path));
    strlcpy(s_remote_title, title ? title : "", sizeof(s_remote_title));
    s_remote_arg = 0;
    s_remote_cmd = (int)UI_REMOTE_PLAY_PATH;
}

void ui_remote_play_playlist(const char *name, int index)
{
    strlcpy(s_remote_path, name, sizeof(s_remote_path));
    s_remote_arg = index;
    s_remote_cmd = (int)UI_REMOTE_PLAY_PLAYLIST;
}

bool ui_podcast_refreshing(void)
{
    return s_refreshing;
}

// Request a listening-stats reset from the web task. Deferred to sleep_timer_cb
// so the clear runs on the LVGL task, the single owner of the stats RAM+file.
void ui_stats_reset(void)
{
    s_stats_reset_req = true;
}

// Request a reset of today's usage counter (daily limit) from the web task.
// Deferred to sleep_timer_cb: the LVGL task is the only writer of the counter.
void ui_usage_reset(void)
{
    s_usage_reset_req = true;
}

// Hand agenda data over from the web task. tick_agenda takes it on the LVGL
// task; a second push before that tick simply replaces the first.
void ui_agenda_set(const agenda_t *agenda)
{
    if (!agenda) return;
    portENTER_CRITICAL(&s_agenda_mux);
    s_agenda_pending = *agenda;
    s_agenda_pending_set = true;
    portEXIT_CRITICAL(&s_agenda_mux);
}

bool ui_agenda_fresh(void)
{
    return s_agenda_fresh;
}

// Hand a notification over from the web task. tick_notif takes it on the
// LVGL task; a second push before that tick replaces the first. NULL clears
// (an empty message is the "clear" marker in the pending slot).
void ui_notif_set(const notif_t *notif)
{
    portENTER_CRITICAL(&s_notif_mux);
    if (notif) s_notif_pending = *notif;
    else       s_notif_pending.message[0] = '\0';
    s_notif_pending_set = true;
    portEXIT_CRITICAL(&s_notif_mux);
}

bool ui_notif_held(void)
{
    return s_notif_have;
}

void ui_set_ghota_check_fn(ui_ghota_check_fn_t fn)
{
    s_ghota_check_fn = fn;
}

static ui_ghota_install_fn_t s_ghota_install_fn;
static ui_ghota_status_fn_t  s_ghota_status_fn;

void ui_set_ghota_install_fn(ui_ghota_install_fn_t fn)
{
    s_ghota_install_fn = fn;
}

void ui_set_ghota_status_fn(ui_ghota_status_fn_t fn)
{
    s_ghota_status_fn = fn;
}

void ui_download_status(ui_dl_status_t *out)
{
    if (!out) return;
    out->pending = s_dljob.active;
    out->active  = s_downloading;
    out->done    = s_dl_done;
    out->total   = s_dl_total;
    if (s_downloading) {
        out->phase = s_dl_phase;  // REFRESHING or DOWNLOADING
    } else if (s_dljob.active) {
        out->phase = audio_is_active() ? UI_DL_PAUSED : UI_DL_SCHEDULED;
    } else {
        // Keep reporting SDFULL after the job stopped on a full card, until a new job.
        out->phase = (s_dl_phase == UI_DL_SDFULL) ? UI_DL_SDFULL : UI_DL_IDLE;
    }
}

void ui_status(ui_status_t *out)
{
    memset(out, 0, sizeof(*out));
    out->volume = audio_get_volume();
    // Sleep timer (A2): 0 = off, -1 = end-of-track, else minutes left. Computed
    // once here so every return path below (sendspin, idle, or a local source)
    // reports it the same way.
    if (s_sleep_choice == 0) {
        out->sleep_min = 0;
    } else if (s_sleep_end_of_track) {
        out->sleep_min = -1;
    } else {
        int64_t remain_us = s_sleep_stop_at_us - esp_timer_get_time();
        out->sleep_min = remain_us > 0 ? (int)((remain_us + 59999999) / 60000000) : 0;
    }
    if (source_sendspin_session_active()) {
        out->active = true;
        out->paused = !source_sendspin_active();
        strlcpy(out->source, "sendspin", sizeof(out->source));
        source_sendspin_title(out->title, sizeof(out->title));
        source_sendspin_artist(out->artist, sizeof(out->artist));
        source_sendspin_progress(&out->pos_ms, &out->dur_ms);
        // seekable stays false: the web seek action drives decode_seek (local
        // files only); Sendspin seek is on-device only for now.
        return;
    }
    if (!audio_is_active()) {
        strlcpy(out->source, "none", sizeof(out->source));
        return;
    }
    out->active = true;
    out->paused = audio_is_paused();
    if (s_play_ctx == PLAY_CTX_SD) {
        strlcpy(out->source, "sd", sizeof(out->source));
        strlcpy(out->title, s_meta_title[0] ? s_meta_title : s_now_title, sizeof(out->title));
        strlcpy(out->artist, s_meta_artist, sizeof(out->artist));
    } else if (s_play_ctx == PLAY_CTX_PODCAST) {
        strlcpy(out->source, "podcast", sizeof(out->source));
        strlcpy(out->title, s_now_title, sizeof(out->title));
    } else {
        strlcpy(out->source, "radio", sizeof(out->source));
        strlcpy(out->title, s_now_title, sizeof(out->title));
        source_stream_title(out->artist, sizeof(out->artist));  // ICY "now playing"
    }
    uint32_t pos = 0, dur = 0;
    decode_progress(&pos, &dur);
    if (s_np_dur_override_ms > 0) dur = s_np_dur_override_ms;
    out->pos_ms = pos;
    out->dur_ms = dur;
    out->seekable = now_playing_seekable();  // sendspin/idle returned above: false there
}

// Classify the currently playing source for listening stats (C3), and its
// display title. Returns false when nothing countable is playing (idle, paused,
// or the alarm beep). It mirrors ui_status() with one deliberate deviation: a
// web-remote path play (POST /api/playback path) and a favorite SD track run
// with PLAY_CTX_NONE, so we ask the audio arbiter to tell an SD file apart from
// a radio stream. Without it those tracks would count as radio (see the C3
// report). PLAY_CTX_PODCAST is checked before the arbiter because a cached
// podcast plays from SD (arbiter == AUDIO_SOURCE_SD) yet is still a podcast.
static bool stats_classify(stats_source_t *src, const char **title)
{
    if (audio_arbiter_active() == AUDIO_SOURCE_BEEP) return false;  // alarm beep: not listening
    // A voice memo is a seconds-long message, not listening; counting it would
    // also misclassify (s_play_ctx still holds the previous session's context).
    if (audio_arbiter_active() == AUDIO_SOURCE_MEMO) return false;
    if (audio_arbiter_active() == AUDIO_SOURCE_TONE) return false;  // practice tool, not listening
    if (source_sendspin_session_active()) {
        if (!source_sendspin_active()) return false;  // paused
        static char t[64];
        source_sendspin_title(t, sizeof(t));
        *src = STATS_SRC_SENDSPIN;
        *title = t;
        return true;
    }
    if (!audio_is_active() || audio_is_paused()) return false;
    if (s_play_ctx == PLAY_CTX_PODCAST) {
        *src = STATS_SRC_PODCAST;
        *title = s_now_title;
    } else if (s_play_ctx == PLAY_CTX_SD || s_play_ctx == PLAY_CTX_LIBRARY) {
        *src = STATS_SRC_SD;
        *title = s_meta_title[0] ? s_meta_title : s_now_title;
    } else {  // PLAY_CTX_NONE: web-path / favorite SD track, or a radio stream
        if (audio_arbiter_active() == AUDIO_SOURCE_SD) {
            *src = STATS_SRC_SD;
            *title = s_meta_title[0] ? s_meta_title : s_now_title;
        } else {
            *src = STATS_SRC_RADIO;
            *title = s_now_title;
        }
    }
    return true;
}

// Keep in sync with format_from_path() in source_sd.c (the actual decode gate).
static bool sd_playable(const char *name)
{
    const char *dot = strrchr(name, '.');
    return dot && (!strcasecmp(dot, ".mp3") || !strcasecmp(dot, ".flac") ||
                   !strcasecmp(dot, ".m4a") || !strcasecmp(dot, ".aac") ||
                   !strcasecmp(dot, ".mp4"));
}

static void sd_dir_push(const char *name)
{
    char tmp[SD_DIR_MAX + SOURCE_SD_NAME_MAX + 2];
    if (s_sd_dir[0]) snprintf(tmp, sizeof(tmp), "%s/%s", s_sd_dir, name);
    else            snprintf(tmp, sizeof(tmp), "%s", name);
    strlcpy(s_sd_dir, tmp, sizeof(s_sd_dir));  // capped at SD_DIR_MAX (deep paths truncate)
}

static void sd_dir_pop(void)
{
    char *slash = strrchr(s_sd_dir, '/');
    if (slash) *slash = '\0';
    else       s_sd_dir[0] = '\0';
}

static void on_resume_dlg_reprendre(lv_event_t *e)
{
    (void)e;
    modal_close();
    s_play_ctx = s_resume_dlg.play_ctx;
    play_ctx_at_ex_skip(s_resume_dlg.index, true, (int)s_resume_dlg.pos_ms);
}

static void on_resume_dlg_debut(lv_event_t *e)
{
    (void)e;
    modal_close();
    podcast_resume_clear(s_resume_dlg.path_or_url);
    s_play_ctx = s_resume_dlg.play_ctx;
    play_ctx_at_ex_skip(s_resume_dlg.index, true, 0);
}

static void on_resume_dlg_close(lv_event_t *e)
{
    (void)e;
    modal_close();
}

static void on_backdrop_clicked(lv_event_t *e)
{
    if (lv_event_get_target(e) == lv_event_get_current_target(e)) {
        modal_close();
    }
}

static void show_resume_modal(void)
{
    modal_close();
    lv_obj_t *backdrop = lv_obj_create(lv_layer_top());
    s_modal = backdrop;
    lv_obj_set_size(backdrop, scr_w(), scr_h());
    lv_obj_set_style_bg_color(backdrop, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(backdrop, LV_OPA_50, 0);
    lv_obj_set_style_border_width(backdrop, 0, 0);
    lv_obj_set_style_radius(backdrop, 0, 0);
    lv_obj_align(backdrop, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_clickable(backdrop, true);
    lv_obj_add_event_cb(backdrop, on_backdrop_clicked, LV_EVENT_CLICKED, NULL);

    lv_obj_t *modal = lv_obj_create(backdrop);
    lv_obj_set_width(modal, scr_w() - 40);
    lv_obj_set_height(modal, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(modal, col_surface(), 0);
    lv_obj_set_style_border_width(modal, 0, 0);
    lv_obj_set_style_radius(modal, RADIUS_BTN, 0);
    lv_obj_set_style_pad_all(modal, 16, 0);
    lv_obj_align(modal, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_scrollable(modal, false);

    lv_obj_set_flex_flow(modal, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(modal, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(modal, 12, 0);
    lv_obj_set_style_text_font(modal, &bugne_font_14, 0);

    // Title
    lv_obj_t *title = lv_label_create(modal);
    lv_label_set_text(title, T(STR_RESUME_PROMPT));
    lv_obj_set_style_text_font(title, &bugne_font_20, 0);
    lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(title, LV_PCT(100));

    // Time Label
    char time_buf[64];
    int min = (int)((s_resume_dlg.pos_ms / 1000) / 60);
    int sec = (int)((s_resume_dlg.pos_ms / 1000) % 60);
    snprintf(time_buf, sizeof(time_buf), T(STR_RESUME_AT_FMT), min, sec);

    lv_obj_t *time_lbl = lv_label_create(modal);
    lv_label_set_text(time_lbl, time_buf);
    lv_obj_set_style_text_font(time_lbl, &bugne_font_14, 0);
    muted(time_lbl);
    lv_obj_set_style_text_align(time_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(time_lbl, LV_PCT(100));

    // Reprendre Button
    lv_obj_t *btn_resume = lv_button_create(modal);
    lv_obj_set_width(btn_resume, LV_PCT(100));
    lv_obj_set_height(btn_resume, 40);
    lv_obj_set_user_data(btn_resume, backdrop);
    lv_obj_add_event_cb(btn_resume, on_resume_dlg_reprendre, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl_resume = lv_label_create(btn_resume);
    lv_label_set_text(lbl_resume, T(STR_RESUME_ACTION));
    lv_obj_set_style_text_font(lbl_resume, &bugne_font_14, 0);
    lv_obj_center(lbl_resume);

    // Depuis le début Button
    lv_obj_t *btn_start = lv_button_create(modal);
    lv_obj_set_width(btn_start, LV_PCT(100));
    lv_obj_set_height(btn_start, 40);
    lv_obj_set_user_data(btn_start, backdrop);
    lv_obj_add_event_cb(btn_start, on_resume_dlg_debut, LV_EVENT_CLICKED, NULL);

    lv_obj_set_style_bg_color(btn_start, col_surface(), 0);
    lv_obj_set_style_bg_color(btn_start, col_surface_pr(), LV_STATE_PRESSED);
    lv_obj_set_style_border_width(btn_start, 1, 0);
    lv_obj_set_style_border_color(btn_start, col_hairline(), 0);

    lv_obj_t *lbl_start = lv_label_create(btn_start);
    lv_label_set_text(lbl_start, T(STR_RESUME_FROM_START));
    lv_obj_set_style_text_font(lbl_start, &bugne_font_14, 0);
    lv_obj_set_style_text_color(lbl_start, th_dark() ? lv_color_white() : lv_color_black(), 0);
    lv_obj_center(lbl_start);

    // Close button (X) in top right
    lv_obj_t *close_btn = lv_button_create(modal);
    lv_obj_set_floating(close_btn, true);
    lv_obj_align(close_btn, LV_ALIGN_TOP_RIGHT, -4, 4);
    lv_obj_set_size(close_btn, 24, 24);
    lv_obj_set_style_bg_opa(close_btn, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_opa(close_btn, LV_OPA_TRANSP, LV_STATE_PRESSED);
    lv_obj_set_style_border_width(close_btn, 0, 0);
    lv_obj_set_style_shadow_width(close_btn, 0, 0);
    lv_obj_set_user_data(close_btn, backdrop);
    lv_obj_add_event_cb(close_btn, on_resume_dlg_close, LV_EVENT_CLICKED, NULL);

    lv_obj_t *close_lbl = lv_label_create(close_btn);
    lv_label_set_text(close_lbl, LV_SYMBOL_CLOSE);
    lv_obj_set_style_text_color(close_lbl, col_muted(), 0);
    lv_obj_center(close_lbl);
}

static void on_sd_file(lv_event_t *e)
{
    lv_obj_t *btn = lv_event_get_target(e);
    int i = (int)(intptr_t)lv_obj_get_user_data(btn);
    
    char path[16 + SD_DIR_MAX + SOURCE_SD_NAME_MAX];
    if (s_sd_dir[0]) {
        snprintf(path, sizeof(path), "/sdcard/%s/%s", s_sd_dir, s_sd_names[i]);
    } else {
        snprintf(path, sizeof(path), "/sdcard/%s", s_sd_names[i]);
    }

    uint32_t dur = 0;
    uint32_t pos_ms = podcast_resume_get(path, &dur);

    if (pos_ms >= 5000 && (dur == 0 || pos_ms < dur - 5000)) {
        s_play_ctx = PLAY_CTX_SD;
        if (!s_play_sd_names) {
            s_play_sd_names = heap_caps_malloc(sizeof(*s_play_sd_names) * SD_LIST_MAX, MALLOC_CAP_SPIRAM);
        }
        if (s_play_sd_names) {
            memcpy(s_play_sd_names, s_sd_names, sizeof(*s_play_sd_names) * s_sd_count);
            s_play_sd_count = s_sd_count;
            strlcpy(s_play_sd_dir, s_sd_dir, sizeof(s_play_sd_dir));
        }

        s_resume_dlg.play_ctx = PLAY_CTX_SD;
        s_resume_dlg.index = i;
        strlcpy(s_resume_dlg.path_or_url, path, sizeof(s_resume_dlg.path_or_url));
        s_resume_dlg.pos_ms = pos_ms;

        show_resume_modal();
    } else {
        s_play_ctx = PLAY_CTX_SD;
        if (!s_play_sd_names) {
            s_play_sd_names = heap_caps_malloc(sizeof(*s_play_sd_names) * SD_LIST_MAX, MALLOC_CAP_SPIRAM);
        }
        if (s_play_sd_names) {
            memcpy(s_play_sd_names, s_sd_names, sizeof(*s_play_sd_names) * s_sd_count);
            s_play_sd_count = s_sd_count;
            strlcpy(s_play_sd_dir, s_sd_dir, sizeof(s_play_sd_dir));
        }
        play_ctx_at(i);
    }
}

static void on_sd_dir(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    if (s_sd_entries && idx >= 0 && (size_t)idx < s_sd_entry_count) {
        sd_dir_push(s_sd_entries[idx].name);
        show(build_sd);
    }
}

static void on_sd_up(lv_event_t *e) { (void)e; sd_dir_pop(); show(build_sd); }
static void on_open_playlists(lv_event_t *e);  // playlists section, below the library

static void build_sd(lv_obj_t *scr)
{
    add_back_button(scr);
    add_title_wide(scr, s_sd_dir[0] ? s_sd_dir : T(STR_SDCARD));
    if (!source_sd_present()) {
        lv_obj_t *l = lv_label_create(scr);
        lv_label_set_text(l, T(STR_NO_SD));
        lv_obj_center(l);
        return;
    }
    if (!s_sd_entries) {
        s_sd_entries = heap_caps_malloc(sizeof(*s_sd_entries) * SD_BROWSE_MAX, MALLOC_CAP_SPIRAM);
    }
    s_sd_entry_count = 0;
    if (s_sd_entries) {
        // No sizes: this runs on the LVGL task, and the per-file stat() would
        // freeze rendering and touch for the whole walk of a large folder.
        source_sd_browse(s_sd_dir, s_sd_entries, SD_BROWSE_MAX, &s_sd_entry_count, false);
    }

    lv_obj_t *list = list_create(scr);
    lv_obj_set_size(list, scr_w(), scr_h() - 56);  // below the 44 px round back button (8+44)
    lv_obj_set_style_pad_bottom(list, MINI_CLEAR, 0);  // last row scrolls clear of the floating mini bar
    lv_obj_align(list, LV_ALIGN_BOTTOM_MID, 0, 0);

    if (s_sd_dir[0]) {  // a way back to the parent folder
        lv_obj_t *up = list_add_row(list, LV_SYMBOL_LEFT, "..");
        lv_obj_add_event_cb(up, on_sd_up, LV_EVENT_CLICKED, NULL);
    } else {            // the root is the entry to the playlists
        lv_obj_t *pl = list_add_row(list, LV_SYMBOL_LIST, T(STR_PLAYLISTS));
        lv_obj_add_event_cb(pl, on_open_playlists, LV_EVENT_CLICKED, NULL);
    }
    // Folders first (tap to enter).
    for (size_t i = 0; i < s_sd_entry_count; i++) {
        if (!s_sd_entries[i].is_dir) continue;
        // The playlists folder holds no playable file: the row above is its entry.
        if (!s_sd_dir[0] && strcasecmp(s_sd_entries[i].name, PLAYLIST_DIR) == 0) continue;
        lv_obj_t *btn = list_add_row(list, LV_SYMBOL_DIRECTORY, s_sd_entries[i].name);
        lv_obj_set_user_data(btn, (void *)(intptr_t)i);
        lv_obj_add_event_cb(btn, on_sd_dir, LV_EVENT_CLICKED, NULL);
    }
    // Then playable files, collected into s_sd_names for playback/auto-advance.
    s_sd_count = 0;
    size_t shown = 0;
    for (size_t i = 0; i < s_sd_entry_count && s_sd_count < SD_LIST_MAX; i++) {
        if (s_sd_entries[i].is_dir) { shown++; continue; }
        if (!sd_playable(s_sd_entries[i].name)) continue;
        strlcpy(s_sd_names[s_sd_count], s_sd_entries[i].name, SOURCE_SD_NAME_MAX);
        lv_obj_t *btn = list_add_row(list, LV_SYMBOL_FILE, s_sd_names[s_sd_count]);
        lv_obj_set_user_data(btn, (void *)(intptr_t)s_sd_count);
        lv_obj_add_event_cb(btn, on_sd_file, LV_EVENT_CLICKED, NULL);
        s_sd_count++;
        shown++;
    }
    if (shown == 0) {
        // Nothing visible (no subfolders, no playable files): say so instead of
        // leaving a blank frame.
        list_add_text(list, T(STR_EMPTY_FOLDER));
    }
    list_titles_static(list);
}

// Library (browse by artist/album) ----------------------------------------

static void build_library(lv_obj_t *scr);          // chooser: By artist / By album
static void build_library_artists(lv_obj_t *scr);
static void build_library_albums(lv_obj_t *scr);     // albums of s_lib_artist
static void build_library_albums_all(lv_obj_t *scr); // every album
static void build_library_tracks(lv_obj_t *scr);

static char (*s_lib_albumartists)[LIB_NAME_MAX];  // artist of each album in the "By album" list (PSRAM, ui_start)
static bool s_lib_from_album;  // tracks screen reached via "By album" (back goes there, not to an artist)

// A back button wired to a specific screen (drill-down levels go up, not home).
// Same round style and position as add_back_button, just a different target.
static void add_back_cb(lv_obj_t *scr, lv_event_cb_t cb)
{
    lv_obj_t *b = make_round_btn(scr, LV_SYMBOL_LEFT, 44, false, cb);
    lv_obj_align(b, LV_ALIGN_TOP_LEFT, 8, 8);
}

static bool lib_alloc(void)
{
    if (!s_lib_titles)      s_lib_titles      = heap_caps_malloc(LIB_DISP_MAX * LIB_NAME_MAX, MALLOC_CAP_SPIRAM);
    if (!s_lib_paths)       s_lib_paths       = heap_caps_malloc(LIB_DISP_MAX * LIB_PATH_MAX, MALLOC_CAP_SPIRAM);
    if (!s_play_lib_titles) s_play_lib_titles = heap_caps_malloc(LIB_DISP_MAX * LIB_NAME_MAX, MALLOC_CAP_SPIRAM);
    if (!s_play_lib_paths)  s_play_lib_paths  = heap_caps_malloc(LIB_DISP_MAX * LIB_PATH_MAX, MALLOC_CAP_SPIRAM);
    return s_lib_titles && s_lib_paths && s_play_lib_titles && s_play_lib_paths;
}

static void on_lib_back_chooser(lv_event_t *e) { (void)e; show(build_library); }
static void on_lib_back_artists(lv_event_t *e) { (void)e; show(build_library_artists); }
// Tracks back: return to whichever album list we came from.
static void on_lib_back_albums(lv_event_t *e)
{
    (void)e;
    show(s_lib_from_album ? build_library_albums_all : build_library_albums);
}

static void on_lib_by_artist(lv_event_t *e) { (void)e; show(build_library_artists); }
static void on_lib_by_album(lv_event_t *e)  { (void)e; show(build_library_albums_all); }

static void on_lib_artist(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    if (i >= 0 && (size_t)i < s_lib_name_count) {
        strlcpy(s_lib_artist, s_lib_names[i], sizeof(s_lib_artist));
        show(build_library_albums);
    }
}

// From an artist's album list.
static void on_lib_album(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    if (i >= 0 && (size_t)i < s_lib_name_count) {
        strlcpy(s_lib_album, s_lib_names[i], sizeof(s_lib_album));
        s_lib_from_album = false;
        show(build_library_tracks);
    }
}

// From the all-albums list (carries the album's own artist).
static void on_lib_album_all(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    if (i >= 0 && (size_t)i < s_lib_name_count) {
        strlcpy(s_lib_album, s_lib_names[i], sizeof(s_lib_album));
        strlcpy(s_lib_artist, s_lib_albumartists[i], sizeof(s_lib_artist));
        s_lib_from_album = true;
        show(build_library_tracks);
    }
}

static void on_lib_track(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    if (!lib_alloc() || i < 0 || (size_t)i >= s_lib_track_count) return;
    // Snapshot the displayed album as the playing list (isolated from browsing).
    memcpy(s_play_lib_titles, s_lib_titles, (size_t)LIB_NAME_MAX * s_lib_track_count);
    memcpy(s_play_lib_paths,  s_lib_paths,  (size_t)LIB_PATH_MAX * s_lib_track_count);
    s_play_lib_count = s_lib_track_count;
    s_play_ctx = PLAY_CTX_LIBRARY;
    play_ctx_at(i);
}

// Render a list of s_lib_names (artists or albums) as tappable buttons.
static void lib_list_names(lv_obj_t *scr, lv_event_cb_t cb)
{
    lv_obj_t *list = list_create(scr);
    lv_obj_set_size(list, scr_w(), scr_h() - 56);  // below the 44 px round back button (8+44)
    lv_obj_set_style_pad_bottom(list, MINI_CLEAR, 0);
    lv_obj_align(list, LV_ALIGN_BOTTOM_MID, 0, 0);
    for (size_t i = 0; i < s_lib_name_count; i++) {
        lv_obj_t *btn = list_add_row(list, LV_SYMBOL_AUDIO, s_lib_names[i]);
        lv_obj_set_user_data(btn, (void *)(intptr_t)i);
        lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    }
    list_titles_static(list);
}

// Top of the Library: choose how to browse.
static void build_library(lv_obj_t *scr)
{
    add_back_button(scr);  // back to home
    add_title_wide(scr, T(STR_LIBRARY));
    if (!source_sd_present()) {
        lv_obj_t *l = lv_label_create(scr);
        lv_label_set_text(l, T(STR_NO_SD));
        lv_obj_center(l);
        return;
    }
    if (library_track_count() == 0) library_load();  // lazy-load the index
    if (library_track_count() == 0) {
        empty_state_label(scr, STR_EMPTY_LIBRARY);
        return;
    }
    // Two choices as tiles, matching the home screen's look. Reuses the home
    // grid's own margin/gutter/top-offset constants (see build_home). Landscape:
    // two full-width horizontal chips stacked, filling the content band.
    // Portrait: a single row of two vertical tiles, same height as a home 2x2
    // grid row; centered in the band (top-aligned left a large empty strip below).
    const bool ls = scr_w() > scr_h();
    const int M = PAD_SIDE, G = 10, Y0 = 54;
    const int limit = scr_h() - MINI_CLEAR;
    if (ls) {
        const int w = scr_w() - 2 * M;
        const int h = (limit - Y0 - G) / 2;
        make_tile(scr, LV_SYMBOL_AUDIO, STR_BY_ARTIST, M, Y0, w, h, true, on_lib_by_artist);
        make_tile(scr, LV_SYMBOL_LIST, STR_BY_ALBUM, M, Y0 + h + G, w, h, true, on_lib_by_album);
    } else {
        const int w2 = (scr_w() - 2 * M - G) / 2;
        const int h2 = (limit - Y0 - G) / 2;
        const int y = Y0 + (limit - Y0 - h2) / 2;
        make_tile(scr, LV_SYMBOL_AUDIO, STR_BY_ARTIST, M, y, w2, h2, false, on_lib_by_artist);
        make_tile(scr, LV_SYMBOL_LIST, STR_BY_ALBUM, M + w2 + G, y, w2, h2, false, on_lib_by_album);
    }
}

static void build_library_artists(lv_obj_t *scr)
{
    add_back_cb(scr, on_lib_back_chooser);
    add_title_wide(scr, T(STR_ARTISTS));
    s_lib_name_count = library_artists(s_lib_names, LIB_DISP_MAX);
    lib_list_names(scr, on_lib_artist);
}

static void build_library_albums(lv_obj_t *scr)
{
    add_back_cb(scr, on_lib_back_artists);
    add_title_wide(scr, s_lib_artist);
    s_lib_name_count = library_albums(s_lib_artist, s_lib_names, LIB_DISP_MAX);
    lib_list_names(scr, on_lib_album);
}

static void build_library_albums_all(lv_obj_t *scr)
{
    add_back_cb(scr, on_lib_back_chooser);
    add_title_wide(scr, T(STR_ALBUMS));
    s_lib_name_count = library_all_albums(s_lib_names, s_lib_albumartists, LIB_DISP_MAX);
    lib_list_names(scr, on_lib_album_all);
}

static void build_library_tracks(lv_obj_t *scr)
{
    add_back_cb(scr, on_lib_back_albums);
    add_title_wide(scr, s_lib_album);
    if (!lib_alloc()) return;
    s_lib_track_count = library_album_tracks(s_lib_artist, s_lib_album,
                                             s_lib_titles, s_lib_paths, LIB_DISP_MAX);
    lv_obj_t *list = list_create(scr);
    lv_obj_set_size(list, scr_w(), scr_h() - 56);  // below the 44 px round back button (8+44)
    lv_obj_set_style_pad_bottom(list, MINI_CLEAR, 0);
    lv_obj_align(list, LV_ALIGN_BOTTOM_MID, 0, 0);
    for (size_t i = 0; i < s_lib_track_count; i++) {
        lv_obj_t *btn = list_add_row(list, LV_SYMBOL_FILE, s_lib_titles[i]);
        lv_obj_set_user_data(btn, (void *)(intptr_t)i);
        lv_obj_add_event_cb(btn, on_lib_track, LV_EVENT_CLICKED, NULL);
    }
    list_titles_static(list);
}

// Playlists ---------------------------------------------------------------
// One .m3u file per playlist on the SD card (components/playlist). Lot 1: the
// device only plays them, the web page creates and edits them. Playback
// reuses the library context: a playlist is a list of titles and paths, which
// is exactly what s_play_lib_* and PLAY_CTX_LIBRARY already handle (next,
// previous, auto-advance, end of list, statistics, /api/playback).

#define PLAYLIST_UI_WAIT_MS 250  // LVGL task: never wait long behind a web write

static char   s_pl_names[PLAYLIST_MAX_LISTS][PLAYLIST_NAME_MAX];  // playlists screen rows
static size_t s_pl_count;
static char   s_pl_name[PLAYLIST_NAME_MAX];        // playlist shown by the tracks screen
static size_t s_pl_track_count;                    // rows of the tracks screen
static uint8_t s_pl_avail[(LIB_DISP_MAX + 7) / 8]; // bit i: the file of row i exists

static void build_playlists(lv_obj_t *scr);
static void build_playlist_tracks(lv_obj_t *scr);

static bool playlist_file_present(const char *rel)
{
    char path[16 + LIB_PATH_MAX];
    struct stat st;
    snprintf(path, sizeof(path), "/sdcard/%s", rel);
    return stat(path, &st) == 0;
}

// The playing snapshot (s_play_lib_*) now holds `count` playlist tracks: make
// it the playing list and start at `start`. The one place where a playlist
// becomes the play context, for the row tap and for the web action.
static void playlist_play(size_t count, int start)
{
    s_play_lib_count = count;
    s_play_ctx = PLAY_CTX_LIBRARY;
    play_ctx_at(start);
}

// Web play action: make the playlist the playing list and start it at
// file_index (a position in the FILE). Missing files are left out of the
// snapshot, so next, previous and auto-advance never land on one. LVGL task
// only. Returns false when nothing was started (unknown playlist, or the
// track at file_index is missing).
//
// The playlist is read straight into the playing snapshot: there is no third
// table, and the library screen's display tables must not be clobbered by a
// web action. Cost: when nothing can be started while a library album is
// playing, that album's snapshot is already gone, so it is emptied (its
// current track goes on, next and previous become no-ops).
static bool playlist_start(const char *name, int file_index)
{
    if (!lib_alloc()) return false;
    size_t n = 0;
    if (playlist_read(name, s_play_lib_titles, s_play_lib_paths, LIB_DISP_MAX, &n, NULL,
                      PLAYLIST_UI_WAIT_MS) != ESP_OK) {
        n = 0;
    }
    int start = -1;
    size_t kept = 0;
    for (size_t i = 0; i < n; i++) {
        if (!playlist_file_present(s_play_lib_paths[i])) continue;
        if ((int)i == file_index) start = (int)kept;
        if (kept != i) {
            memcpy(s_play_lib_titles[kept], s_play_lib_titles[i], LIB_NAME_MAX);
            memcpy(s_play_lib_paths[kept], s_play_lib_paths[i], LIB_PATH_MAX);
        }
        kept++;
    }
    if (start < 0) {
        // Only when rows were really overwritten (n > 0): a failed read left
        // the album's snapshot intact.
        if (n > 0 && s_play_ctx == PLAY_CTX_LIBRARY) s_play_lib_count = 0;
        ESP_LOGW(TAG, "playlist: nothing to start at index %d (%u of %u files present)",
                 file_index, (unsigned)kept, (unsigned)n);
        return false;
    }
    playlist_play(kept, start);
    return true;
}

static bool playlist_row_present(size_t i)
{
    return (s_pl_avail[i / 8] & (1u << (i % 8))) != 0;
}

// Row tap: parental gate first, at the user entry point (GATE PLACEMENT RULE).
// The snapshot is built from what the screen shows (its tables and its
// availability map): the tapped row is the track that plays even if the web
// page changed the file since, and the tap does no SD access.
static void on_playlist_track(lv_event_t *e)
{
    if (listen_denied()) return;
    int i = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    if (i < 0 || (size_t)i >= s_pl_track_count || !lib_alloc()) return;
    if (!playlist_row_present((size_t)i)) {
        toast(T(STR_FAV_MISSING));
        return;
    }
    int start = 0;
    size_t kept = 0;
    for (size_t r = 0; r < s_pl_track_count; r++) {
        if (!playlist_row_present(r)) continue;
        if ((int)r == i) start = (int)kept;
        memcpy(s_play_lib_titles[kept], s_lib_titles[r], LIB_NAME_MAX);
        memcpy(s_play_lib_paths[kept], s_lib_paths[r], LIB_PATH_MAX);
        kept++;
    }
    playlist_play(kept, start);
}

static void on_playlist(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    if (i < 0 || (size_t)i >= s_pl_count) return;
    strlcpy(s_pl_name, s_pl_names[i], sizeof(s_pl_name));
    show(build_playlist_tracks);
}

static void on_open_playlists(lv_event_t *e) { (void)e; show(build_playlists); }
static void on_pl_back_sd(lv_event_t *e)     { (void)e; show(build_sd); }
static void on_pl_back_lists(lv_event_t *e)  { (void)e; show(build_playlists); }

static void build_playlists(lv_obj_t *scr)
{
    add_back_cb(scr, on_pl_back_sd);
    add_title_wide(scr, T(STR_PLAYLISTS));
    if (!source_sd_present()) {
        lv_obj_t *l = lv_label_create(scr);
        lv_label_set_text(l, T(STR_NO_SD));
        lv_obj_center(l);
        return;
    }
    s_pl_count = 0;
    esp_err_t err = playlist_list(s_pl_names, PLAYLIST_MAX_LISTS, &s_pl_count, PLAYLIST_UI_WAIT_MS);
    if (err != ESP_OK) ESP_LOGW(TAG, "playlist: list failed (%s)", esp_err_to_name(err));
    if (s_pl_count == 0) {
        empty_state_label(scr, STR_NO_PLAYLISTS);
        return;
    }
    lv_obj_t *list = list_create(scr);
    lv_obj_set_size(list, scr_w(), scr_h() - 56);  // below the 44 px round back button (8+44)
    lv_obj_set_style_pad_bottom(list, MINI_CLEAR, 0);
    lv_obj_align(list, LV_ALIGN_BOTTOM_MID, 0, 0);
    for (size_t i = 0; i < s_pl_count; i++) {
        lv_obj_t *btn = list_add_row(list, LV_SYMBOL_LIST, s_pl_names[i]);
        lv_obj_set_user_data(btn, (void *)(intptr_t)i);
        lv_obj_add_event_cb(btn, on_playlist, LV_EVENT_CLICKED, NULL);
    }
    list_titles_static(list);
}

// The rows are read into the library screen's display tables: the library
// screens refill them on every build, so sharing costs nothing.
static void build_playlist_tracks(lv_obj_t *scr)
{
    add_back_cb(scr, on_pl_back_lists);
    add_title_wide(scr, s_pl_name);
    s_pl_track_count = 0;
    if (!source_sd_present()) {
        lv_obj_t *l = lv_label_create(scr);
        lv_label_set_text(l, T(STR_NO_SD));
        lv_obj_center(l);
        return;
    }
    if (!lib_alloc()) return;
    int64_t t0 = esp_timer_get_time();
    esp_err_t err = playlist_read(s_pl_name, s_lib_titles, s_lib_paths, LIB_DISP_MAX,
                                  &s_pl_track_count, NULL, PLAYLIST_UI_WAIT_MS);
    if (err != ESP_OK) ESP_LOGW(TAG, "playlist: read failed (%s)", esp_err_to_name(err));
    int64_t t_read = esp_timer_get_time() - t0, t_stat = 0;
    if (s_pl_track_count == 0) {
        empty_state_label(scr, STR_EMPTY_FOLDER);
        return;
    }
    lv_obj_t *list = list_create(scr);
    lv_obj_set_size(list, scr_w(), scr_h() - 56);  // below the 44 px round back button (8+44)
    lv_obj_set_style_pad_bottom(list, MINI_CLEAR, 0);
    lv_obj_align(list, LV_ALIGN_BOTTOM_MID, 0, 0);
    memset(s_pl_avail, 0, sizeof(s_pl_avail));
    unsigned missing = 0;
    for (size_t i = 0; i < s_pl_track_count; i++) {
        lv_obj_t *btn = list_add_row(list, LV_SYMBOL_FILE, s_lib_titles[i]);
        lv_obj_set_user_data(btn, (void *)(intptr_t)i);
        lv_obj_add_event_cb(btn, on_playlist_track, LV_EVENT_CLICKED, NULL);
        // One stat() per row, on the LVGL task: accepted because the list is
        // capped at LIB_DISP_MAX, and measured by the log line below. A missing
        // row stays tappable so the tap can say why (toast).
        int64_t ts = esp_timer_get_time();
        bool present = playlist_file_present(s_lib_paths[i]);
        t_stat += esp_timer_get_time() - ts;
        if (present) {
            s_pl_avail[i / 8] |= (uint8_t)(1u << (i % 8));
        } else {
            missing++;
            lv_obj_t *lbl = lv_obj_get_child(btn, -1);  // label is last child
            if (lbl) muted(lbl);
        }
    }
    list_titles_static(list);
    // The split tells what the time is spent on: the file read, the stat()
    // calls, or (the rest) building the rows.
    ESP_LOGI(TAG, "playlist: %u tracks, %u missing, %d ms (read %d, stat %d)",
             (unsigned)s_pl_track_count, missing, (int)((esp_timer_get_time() - t0) / 1000),
             (int)(t_read / 1000), (int)(t_stat / 1000));
}

static void on_open_library(lv_event_t *e) { (void)e; show(build_library); }

// Music Assistant browse screens ------------------------------------------
//
// The device browses the library of ONE Music Assistant account (address in
// config, token in NVS) and plays on its own Music Assistant player. The
// account is the allowlist: nothing is filtered here. ma_client does the
// network on its own task; these screens only poll it (tick_ma).
//
// One list builder for every level, driven by a small stack. The items of
// the level on screen are owned here (s_ma_items), so a rebuild (rotation,
// language) redraws without asking the server again.

#define MA_NAV_DEPTH 4   // library list, then at most artist > album > tracks

typedef struct {
    ma_list_t kind;
    int       offset;                 // first item of the page (library lists)
    char      parent[MA_ID_MAX];      // id of the artist / album / playlist
    char      parent_uri[MA_URI_MAX]; // what "play all" plays
    char      title[MA_NAME_MAX];
} ma_level_t;

static ma_level_t s_ma_stack[MA_NAV_DEPTH];
static int        s_ma_depth;        // 0 = the root menu
static ma_item_t *s_ma_items;        // PSRAM, from ma_take
static int        s_ma_count;
static bool       s_ma_more;
static ma_state_t s_ma_view = MA_IDLE;  // what the list screen shows: BUSY, DONE or an error
static bool       s_ma_play_wait;    // a play was sent, its result is not read yet

static void build_ma(lv_obj_t *scr);
static void build_ma_list(lv_obj_t *scr);

static str_id_t ma_err_str(ma_state_t st)
{
    switch (st) {
    case MA_ERR_AUTH:   return STR_MA_ERR_AUTH;
    case MA_ERR_DENIED: return STR_MA_ERR_DENIED;
    case MA_ERR_NET:    return STR_MA_ERR_NET;
    case MA_ERR_PLAYER: return STR_MA_ERR_PLAYER;
    default:            return STR_MA_ERR_OTHER;
    }
}

static void ma_drop_items(void)
{
    free(s_ma_items);
    s_ma_items = NULL;
    s_ma_count = 0;
    s_ma_more = false;
}

// Ask the server for the level on top of the stack and show the list screen
// in its loading state. tick_ma swaps the result in.
static void ma_load(void)
{
    if (s_ma_depth <= 0) return;
    const ma_level_t *lv = &s_ma_stack[s_ma_depth - 1];
    ma_drop_items();
    s_ma_view = MA_BUSY;
    ma_request_list(lv->kind, lv->parent[0] ? lv->parent : NULL, lv->offset);
    show(build_ma_list);
}

static void ma_push(ma_list_t kind, const char *parent, const char *parent_uri, const char *title)
{
    if (s_ma_depth >= MA_NAV_DEPTH) return;
    ma_level_t *lv = &s_ma_stack[s_ma_depth++];
    memset(lv, 0, sizeof(*lv));
    lv->kind = kind;
    strlcpy(lv->parent, parent ? parent : "", sizeof(lv->parent));
    strlcpy(lv->parent_uri, parent_uri ? parent_uri : "", sizeof(lv->parent_uri));
    strlcpy(lv->title, title ? title : "", sizeof(lv->title));
    ma_load();
}

static void ma_open_root(void)
{
    ma_cancel();
    ma_drop_items();
    s_ma_depth = 0;
    s_ma_view = MA_IDLE;
    show(build_ma);
}

static void ma_open_library(ma_list_t kind)
{
    str_id_t title = kind == MA_LIST_ARTISTS ? STR_ARTISTS : kind == MA_LIST_ALBUMS ? STR_ALBUMS
                   : kind == MA_LIST_TRACKS ? STR_MA_TRACKS
                   : kind == MA_LIST_GENRES ? STR_MA_GENRES : STR_PLAYLISTS;
    s_ma_depth = 0;
    ma_push(kind, NULL, NULL, T(title));
}

// Start `uri` on this device. The gate is the first statement: quiet hours
// and the daily limit apply like to any other play.
static void ma_start_play(const char *uri, const char *start_uri, bool shuffle)
{
    if (listen_denied()) return;
    if (net_state() != NET_STATE_CONNECTED) { toast(T(STR_WAITING_WIFI)); return; }
    // Music Assistant holds its stream while the device reports a local
    // source, so a local playback is stopped first. A running Music
    // Assistant session is left alone: the new queue replaces it.
    if (audio_is_active() && !source_sendspin_session_active()) ui_stop();
    ma_play(uri, start_uri, shuffle);
    s_ma_play_wait = true;
    toast(T(STR_MA_STARTING));
}

static void ma_row_tap(int i)
{
    if (s_ma_depth <= 0 || i < 0 || i >= s_ma_count || !s_ma_items) return;
    const ma_level_t *lv = &s_ma_stack[s_ma_depth - 1];
    // Copy first: ma_push drops s_ma_items.
    ma_item_t it = s_ma_items[i];
    switch (lv->kind) {
    case MA_LIST_ARTISTS:
        ma_push(MA_LIST_ARTIST_ALBUMS, it.id, it.uri, it.name);
        break;
    case MA_LIST_ALBUMS:
    case MA_LIST_ARTIST_ALBUMS:
        ma_push(MA_LIST_ALBUM_TRACKS, it.id, it.uri, it.name);
        break;
    case MA_LIST_PLAYLISTS:
        ma_push(MA_LIST_PLAYLIST_TRACKS, it.id, it.uri, it.name);
        break;
    case MA_LIST_GENRES:
        ma_push(MA_LIST_GENRE_TRACKS, it.id, it.uri, it.name);
        break;
    case MA_LIST_TRACKS:
    case MA_LIST_GENRE_TRACKS:
        ma_start_play(it.uri, NULL, false);    // a track of these lists plays alone
        break;
    case MA_LIST_ALBUM_TRACKS:
    case MA_LIST_PLAYLIST_TRACKS: {
        // The album or the playlist, from this track on.
        char parent_uri[MA_URI_MAX];
        strlcpy(parent_uri, lv->parent_uri, sizeof(parent_uri));
        ma_start_play(parent_uri, it.uri, false);
        break;
    }
    }
}

static void ma_more(void)
{
    if (s_ma_depth <= 0) return;
    s_ma_stack[s_ma_depth - 1].offset += MA_PAGE;
    ma_load();
}

static void ma_back(void)
{
    if (s_ma_depth <= 0) { show(build_home); return; }
    ma_level_t *lv = &s_ma_stack[s_ma_depth - 1];
    if (ma_list_paged(lv->kind) && lv->offset >= MA_PAGE) {   // previous page first
        lv->offset -= MA_PAGE;
        ma_load();
        return;
    }
    if (--s_ma_depth == 0) ma_open_root();
    else ma_load();
}

static void ma_play_all(void)
{
    if (s_ma_depth <= 0) return;
    char uri[MA_URI_MAX];
    strlcpy(uri, s_ma_stack[s_ma_depth - 1].parent_uri, sizeof(uri));
    // A genre is played shuffled (the server builds the queue: it also adds
    // the tracks of the albums mapped to the genre). Albums and playlists
    // keep their order.
    const bool shuffle = (s_ma_stack[s_ma_depth - 1].kind == MA_LIST_GENRE_TRACKS);
    if (uri[0]) ma_start_play(uri, NULL, shuffle);
}

static void on_ma_row(lv_event_t *e)
{
    ma_row_tap((int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e)));
}
static void on_ma_more(lv_event_t *e)     { (void)e; ma_more(); }
static void on_ma_back(lv_event_t *e)     { (void)e; ma_back(); }
static void on_ma_play_all(lv_event_t *e) { (void)e; ma_play_all(); }
static void on_ma_artists(lv_event_t *e)   { (void)e; ma_open_library(MA_LIST_ARTISTS); }
static void on_ma_albums(lv_event_t *e)    { (void)e; ma_open_library(MA_LIST_ALBUMS); }
static void on_ma_tracks(lv_event_t *e)    { (void)e; ma_open_library(MA_LIST_TRACKS); }
static void on_ma_playlists(lv_event_t *e) { (void)e; ma_open_library(MA_LIST_PLAYLISTS); }
static void on_ma_genres(lv_event_t *e)    { (void)e; ma_open_library(MA_LIST_GENRES); }
static void on_open_ma(lv_event_t *e)      { (void)e; ma_open_root(); }

static lv_obj_t *ma_list_box(lv_obj_t *scr)
{
    lv_obj_t *list = list_create(scr);
    lv_obj_set_size(list, scr_w(), scr_h() - 56);  // below the 44 px round back button (8+44)
    lv_obj_set_style_pad_bottom(list, MINI_CLEAR, 0);
    lv_obj_align(list, LV_ALIGN_BOTTOM_MID, 0, 0);
    return list;
}

static void build_ma(lv_obj_t *scr)
{
    add_back_button(scr);
    add_title_wide(scr, T(STR_MA_TITLE));
    lv_obj_t *list = ma_list_box(scr);
    lv_obj_add_event_cb(list_add_row(list, LV_SYMBOL_DIRECTORY, T(STR_ARTISTS)), on_ma_artists, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(list_add_row(list, LV_SYMBOL_DIRECTORY, T(STR_ALBUMS)), on_ma_albums, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(list_add_row(list, LV_SYMBOL_AUDIO, T(STR_MA_TRACKS)), on_ma_tracks, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(list_add_row(list, LV_SYMBOL_LIST, T(STR_PLAYLISTS)), on_ma_playlists, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(list_add_row(list, LV_SYMBOL_DIRECTORY, T(STR_MA_GENRES)), on_ma_genres, LV_EVENT_CLICKED, NULL);
    list_titles_static(list);
}

static void build_ma_list(lv_obj_t *scr)
{
    add_back_cb(scr, on_ma_back);
    if (s_ma_depth <= 0) {   // reached without a level (debug nav): nothing to show
        add_title_wide(scr, T(STR_MA_TITLE));
        return;
    }
    const ma_level_t *lv = &s_ma_stack[s_ma_depth - 1];
    const bool genre = (lv->kind == MA_LIST_GENRE_TRACKS);
    const bool tracks_of = (lv->kind == MA_LIST_ALBUM_TRACKS || lv->kind == MA_LIST_PLAYLIST_TRACKS || genre);
    const bool play_all = tracks_of && s_ma_view == MA_DONE && s_ma_count > 0;
    char title[MA_NAME_MAX];
    strlcpy(title, lv->title, sizeof(title));
    tags_utf8_compose(title);
    if (play_all) {
        // A button on both corners: add_title, never add_title_wide.
        add_title(scr, title);
        lv_obj_t *b = make_round_btn(scr, genre ? LV_SYMBOL_SHUFFLE : LV_SYMBOL_PLAY, 44, true, on_ma_play_all);
        lv_obj_align(b, LV_ALIGN_TOP_RIGHT, -8, 8);
    } else {
        add_title_wide(scr, title);
    }
    if (s_ma_view != MA_DONE) {
        empty_state_label(scr, s_ma_view == MA_BUSY || s_ma_view == MA_IDLE ? STR_MA_LOADING
                                                                             : ma_err_str(s_ma_view));
        return;
    }
    if (s_ma_count == 0 || !s_ma_items) {
        empty_state_label(scr, STR_MA_EMPTY);
        return;
    }
    // The artist is shown where the list mixes artists; inside one album or
    // one artist it would repeat the title.
    const bool with_sub = (lv->kind == MA_LIST_ALBUMS || lv->kind == MA_LIST_TRACKS ||
                           lv->kind == MA_LIST_PLAYLIST_TRACKS || genre);
    const char *icon = (lv->kind == MA_LIST_PLAYLISTS) ? LV_SYMBOL_LIST
                     : (lv->kind == MA_LIST_ARTISTS || lv->kind == MA_LIST_ALBUMS ||
                        lv->kind == MA_LIST_ARTIST_ALBUMS || lv->kind == MA_LIST_GENRES)
                         ? LV_SYMBOL_DIRECTORY : LV_SYMBOL_AUDIO;
    lv_obj_t *list = ma_list_box(scr);
    for (int i = 0; i < s_ma_count; i++) {
        char txt[MA_NAME_MAX + MA_SUB_MAX + 8];
        if (with_sub && s_ma_items[i].sub[0]) {
            snprintf(txt, sizeof(txt), "%s \xC2\xB7 %s", s_ma_items[i].name, s_ma_items[i].sub);
        } else {
            strlcpy(txt, s_ma_items[i].name, sizeof(txt));
        }
        tags_utf8_compose(txt);   // display only: ids and URIs stay as received
        lv_obj_t *btn = list_add_row(list, icon, txt);
        lv_obj_set_user_data(btn, (void *)(intptr_t)i);
        lv_obj_add_event_cb(btn, on_ma_row, LV_EVENT_CLICKED, NULL);
    }
    if (s_ma_more) {
        if (ma_list_paged(lv->kind)) {
            lv_obj_add_event_cb(list_add_row(list, LV_SYMBOL_DOWN, T(STR_MA_MORE)), on_ma_more,
                                LV_EVENT_CLICKED, NULL);
        } else {
            list_add_text(list, T(STR_MA_CUT));   // sub-lists have no paging on the server
        }
    }
    list_titles_static(list);
}

// Polls the Music Assistant task: the result of a play (toast on failure)
// and the list the screen is waiting for.
static void tick_ma(void)
{
    if (s_ma_play_wait) {
        ma_state_t st = ma_play_state();
        if (st != MA_BUSY) {
            s_ma_play_wait = false;
            if (st != MA_DONE && st != MA_IDLE) toast(T(ma_err_str(st)));
        }
    }
    // Away from the list: its items (up to 33 KB of PSRAM) are not needed,
    // every way back in loads again.
    if (s_ma_items && s_active_builder != build_ma_list) ma_drop_items();
    if (s_ma_view != MA_BUSY) return;
    if (s_active_builder != build_ma_list) {
        // The screen was left while loading: drop the request.
        ma_cancel();
        s_ma_view = MA_IDLE;
        return;
    }
    ma_state_t st = ma_list_state();
    if (st == MA_BUSY) return;
    // Never rebuild under a finger (the back button may be held).
    if (s_touch_indev && lv_indev_get_state(s_touch_indev) == LV_INDEV_STATE_PRESSED) return;
    if (st == MA_DONE) {
        ma_drop_items();
        s_ma_items = ma_take(&s_ma_count, &s_ma_more);
        s_ma_view = MA_DONE;
    } else {
        s_ma_view = (st == MA_IDLE) ? MA_ERR_OTHER : st;
    }
    show(build_ma_list);
}

// Debug nav (no touch injection, "game_play" precedent). Returns true when
// the name was one of ours.
static bool ma_nav(const char *name)
{
    if (strcmp(name, "ma") == 0)                { ma_open_root(); return true; }
    if (strcmp(name, "ma_artists") == 0)        { ma_open_library(MA_LIST_ARTISTS); return true; }
    if (strcmp(name, "ma_albums") == 0)         { ma_open_library(MA_LIST_ALBUMS); return true; }
    if (strcmp(name, "ma_tracks") == 0)         { ma_open_library(MA_LIST_TRACKS); return true; }
    if (strcmp(name, "ma_playlists") == 0)      { ma_open_library(MA_LIST_PLAYLISTS); return true; }
    if (strcmp(name, "ma_genres") == 0)         { ma_open_library(MA_LIST_GENRES); return true; }
    if (strncmp(name, "ma_tap", 6) == 0 && name[6] >= '1' && name[6] <= '3' && !name[7]) {
        if (s_active_builder == build_ma_list && s_ma_view == MA_DONE) ma_row_tap(name[6] - '1');
        return true;
    }
    if (strcmp(name, "ma_more") == 0) {
        if (s_active_builder == build_ma_list && s_ma_view == MA_DONE && s_ma_more) ma_more();
        return true;
    }
    if (strcmp(name, "ma_back") == 0) {
        if (s_active_builder == build_ma_list) ma_back();
        return true;
    }
    if (strcmp(name, "ma_play") == 0) {
        if (s_active_builder == build_ma_list && s_ma_view == MA_DONE) ma_play_all();
        return true;
    }
    return false;
}

// Podcast episodes --------------------------------------------------------

static void on_episode(lv_event_t *e)
{
    // The episode list is an lv_table (virtualized, so it stays smooth with
    // hundreds of episodes). The tapped row is the selected cell.
    lv_obj_t *tbl = lv_event_get_target(e);
    uint32_t row = LV_TABLE_CELL_NONE, col = 0;
    lv_table_get_selected_cell(tbl, &row, &col);
    if (row == LV_TABLE_CELL_NONE || (size_t)row >= s_ep_count) return;
    int i = (int)row;
    // A non-downloaded episode can only stream: refuse it while offline (the
    // row is drawn greyed out, see ep_table_draw_cb) and say why.
    if (!s_episodes[i].cached && net_state() != NET_STATE_CONNECTED) {
        if (s_ep_msg) lv_label_set_text(s_ep_msg, T(STR_WAITING_WIFI));
        return;
    }

    const char *path_or_url = s_episodes[i].cached ? s_episodes[i].cache_path : s_episodes[i].episode_url;
    uint32_t dur = 0;
    uint32_t pos_ms = podcast_resume_get(path_or_url, &dur);

    if (pos_ms >= 5000 && (dur == 0 || pos_ms < dur - 5000)) {
        s_play_ctx = PLAY_CTX_PODCAST;
        if (ensure_eps(&s_play_eps, &s_play_eps_cap, s_ep_count)) {
            memcpy(s_play_eps, s_episodes, sizeof(*s_play_eps) * s_ep_count);
            s_play_ep_count = s_ep_count;
        }
        s_play_podcast_skip_s = 0;
        const config_t *c = config_store_get();
        for (size_t k = 0; c && k < c->podcast_count; k++) {
            if (c->podcasts[k].id == s_nav_podcast_id) { s_play_podcast_skip_s = c->podcasts[k].skip_seconds; break; }
        }
        s_play_podcast_id = s_nav_podcast_id;

        s_resume_dlg.play_ctx = PLAY_CTX_PODCAST;
        s_resume_dlg.index = i;
        strlcpy(s_resume_dlg.path_or_url, path_or_url, sizeof(s_resume_dlg.path_or_url));
        s_resume_dlg.pos_ms = pos_ms;

        show_resume_modal();
    } else {
        s_play_ctx = PLAY_CTX_PODCAST;
        // Snapshot the episode list shown here (the podcast being opened) so later
        // navigation stays on this podcast even if the user browses elsewhere.
        if (ensure_eps(&s_play_eps, &s_play_eps_cap, s_ep_count)) {
            memcpy(s_play_eps, s_episodes, sizeof(*s_play_eps) * s_ep_count);
            s_play_ep_count = s_ep_count;
        }
        // Remember this podcast's intro skip so streamed episodes skip it at playback.
        s_play_podcast_skip_s = 0;
        const config_t *c = config_store_get();
        for (size_t k = 0; c && k < c->podcast_count; k++) {
            if (c->podcasts[k].id == s_nav_podcast_id) { s_play_podcast_skip_s = c->podcasts[k].skip_seconds; break; }
        }
        s_play_podcast_id = s_nav_podcast_id;  // for the resume record and its lookup
        play_ctx_at(i);
    }
}

// Fetch + parse the RSS feed on the worker task. The episodes screen reloads
// itself when the worker finishes (see sleep_timer_cb).
static void on_refresh(lv_event_t *e)
{
    (void)e;
    // The refresh runs on the same worker as playback, which blocks for the whole
    // track (a live web radio never ends), so a refresh requested mid-playback
    // would queue behind it and hang on T(STR_REFRESHING). Refuse it while audio
    // plays and say why, instead of an inert button (feeds also refresh
    // automatically when idle and from the web page).
    if (audio_is_active()) {
        if (s_ep_msg) lv_label_set_text(s_ep_msg, T(STR_STOP_PLAYBACK_FIRST));
        return;
    }
    if (net_state() != NET_STATE_CONNECTED) {  // an RSS fetch needs the network
        if (s_ep_msg) lv_label_set_text(s_ep_msg, T(STR_WAITING_WIFI));
        return;
    }
    if (s_refreshing || s_downloading || s_nav_podcast_rss[0] == '\0') {
        // s_downloading: the worker is busy for the whole download, so a queued
        // REQ_REFRESH would sit behind it and could be clobbered by a later
        // REQ_PLAY, leaving s_refreshing stuck true forever (matches the web path).
        return;
    }
    play_req_t req = { .kind = REQ_REFRESH, .id = s_nav_podcast_id };
    strlcpy(req.target, s_nav_podcast_rss, sizeof(req.target));
    req_post(&req);
    show(build_episodes);  // re-render to show the T(STR_REFRESHING) state
}

static void on_episodes_back(lv_event_t *e) { (void)e; show(build_podcasts); }

// Per-row styling: grey out episodes that cannot play right now (not
// downloaded and no Wi-Fi), muted text for already-played episodes (A3).
// Offline grey wins over played styling for a non-cached row (it still
// cannot play). Per-row table styling goes through the draw-task event: id1
// is the row index (set by lv_table's draw code).
static void ep_table_draw_cb(lv_event_t *e)
{
    lv_draw_task_t *t = lv_event_get_draw_task(e);
    lv_draw_dsc_base_t *base = lv_draw_task_get_draw_dsc(t);
    if (!base || base->part != LV_PART_ITEMS) return;
    uint32_t row = base->id1;
    if (row >= s_ep_count) return;
    if (row < s_ep_new_n && s_ep_new[row] && lv_draw_task_get_type(t) == LV_DRAW_TASK_TYPE_LABEL) {
        // New episode: the row text starts with blanks instead of an icon;
        // a red dot is drawn there, centred on the first text line.
        lv_draw_label_dsc_t *ld = lv_draw_task_get_label_dsc(t);
        lv_area_t a;
        lv_draw_task_get_area(t, &a);
        int32_t lh = ld && ld->font ? lv_font_get_line_height(ld->font) : 16;
        lv_draw_rect_dsc_t rd;
        lv_draw_rect_dsc_init(&rd);
        rd.radius = LV_RADIUS_CIRCLE;
        rd.bg_color = lv_color_hex(0xE53935);
        rd.bg_opa = LV_OPA_COVER;
        lv_area_t d = { a.x1 + 1, a.y1 + lh / 2 - 6, a.x1 + 12, a.y1 + lh / 2 + 5 };
        lv_draw_rect(base->layer, &rd, &d);
    }
    bool offline_grey = net_state() != NET_STATE_CONNECTED && !s_episodes[row].cached;
    bool played = !offline_grey && played_contains(s_episodes[row].episode_url);
    if (!offline_grey && !played) return;
    lv_draw_label_dsc_t *label = lv_draw_task_get_label_dsc(t);
    if (!label) return;
    label->color = offline_grey ? lv_palette_main(LV_PALETTE_GREY) : col_muted();
}

static void build_episodes(lv_obj_t *scr)
{
    add_back_cb(scr, on_episodes_back);  // back to the podcast list, not home
    add_title(scr, T(STR_EPISODES));

    // Refresh icon, top-right, same round style/size as the back button.
    lv_obj_t *rb = make_round_btn(scr, LV_SYMBOL_REFRESH, 44, false, on_refresh);
    lv_obj_align(rb, LV_ALIGN_TOP_RIGHT, -8, 8);

    // Status line for refresh outcomes ("stop playback first", "refresh failed"),
    // over the bottom of the list, empty until something needs saying.
    lv_obj_t *msg = lv_label_create(scr);
    lv_label_set_long_mode(msg, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(msg, scr_w() - 12);
    lv_obj_set_style_text_align(msg, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(msg, lv_palette_main(LV_PALETTE_RED), 0);
    lv_label_set_text(msg, "");
    lv_obj_align(msg, LV_ALIGN_BOTTOM_MID, 0, -MINI_CLEAR);  // clears the mini bar
    s_ep_msg = msg;
    if (s_refreshing) {
        lv_obj_add_state(rb, LV_STATE_DISABLED);
        empty_state_label(scr, STR_REFRESHING_FEED);
        return;
    }

    s_ep_count = 0;
    // Single pass: the grow API sizes the array itself, so no count pass over
    // the manifest file runs on this (LVGL) task.
    if (ensure_eps(&s_episodes, &s_episodes_cap, 16)) {
        podcast_read_manifest(s_nav_podcast_id, &s_episodes, &s_episodes_cap, &s_ep_count);
    }
    // Some feeds send "letter + combining accent"; the fonts hold only the
    // precomposed letters. Display copy only: cache_path and the manifest keep
    // what the feed sent (file names must never move).
    for (size_t i = 0; i < s_ep_count; i++) tags_utf8_compose(s_episodes[i].title);
    if (s_ep_count == 0) {
        empty_state_label(scr, STR_NO_EPISODES);
        return;
    }
    // An lv_table, not an lv_list: a list creates one object per row, which makes
    // opening slow and scrolling laggy once a feed has 100+ episodes. A table only
    // draws the visible rows, so it stays fast at any episode count.
    lv_obj_t *list = lv_table_create(scr);
    lv_obj_set_size(list, scr_w(), scr_h() - 56);  // below the 44 px round back button (8+44)
    lv_obj_set_style_pad_bottom(list, MINI_CLEAR, 0);  // last row scrolls clear of the floating mini bar
    lv_obj_align(list, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_table_set_column_count(list, 1);
    lv_table_set_column_width(list, 0, scr_w());
    lv_table_set_row_count(list, s_ep_count);
    // Second line per row: date and duration ("1 sept. · 12 min"), the year
    // only when it is not the current one (unknown before the first SNTP sync).
    int cur_year = 0;
    if (time_valid()) {
        time_t now = time(NULL);
        struct tm lt;
        localtime_r(&now, &lt);
        cur_year = lt.tm_year + 1900;
    }
    // New-episode dots: per-row flags read by ep_table_draw_cb, which draws
    // the dot over blanks that stand in for the icon.
    s_ep_new_n = 0;
    char blanks[8] = "";
    if (podnew_on()) {
        // Only with the card mounted: without it every episode reads as not
        // downloaded and the retain would drop (and persist the loss of)
        // every marker. The UI is up before the boot-time SD mount.
        if (source_sd_present()) podnew_retain_cached(s_nav_podcast_id, s_episodes, s_ep_count);
        if (podcast_new_count(s_nav_podcast_id) > 0) {
            free(s_ep_new);
            s_ep_new = heap_caps_calloc(s_ep_count, sizeof(bool), MALLOC_CAP_SPIRAM);
            if (s_ep_new) s_ep_new_n = s_ep_count;
            const lv_font_t *f = lv_obj_get_style_text_font(scr, LV_PART_MAIN);
            int sw = f ? lv_font_get_glyph_width(f, ' ', ' ') : 4;
            int nb = sw > 0 ? (14 + sw - 1) / sw : 4;  // blanks covering the 12 px dot
            if (nb > (int)sizeof(blanks) - 1) nb = sizeof(blanks) - 1;
            memset(blanks, ' ', nb);
            blanks[nb] = 0;
        }
    }
    for (size_t i = 0; i < s_ep_count; i++) {
        bool is_new = i < s_ep_new_n && podcast_new_contains(s_episodes[i].episode_url);
        if (is_new) s_ep_new[i] = true;
        // A3: an already-played episode shows OK instead of its cached/download icon.
        const char *icon = is_new ? blanks
                          : played_contains(s_episodes[i].episode_url) ? LV_SYMBOL_OK
                          : s_episodes[i].cached ? LV_SYMBOL_SD_CARD : LV_SYMBOL_DOWNLOAD;
        char meta[40];
        ep_meta_fmt(meta, sizeof(meta), s_episodes[i].date, s_episodes[i].duration_seconds, lang_code(), cur_year);
        char line[PODCAST_TITLE_MAX + 8 + sizeof(meta)];
        snprintf(line, sizeof(line), "%s %s%s%s", icon, s_episodes[i].title, meta[0] ? "\n" : "", meta);
        lv_table_set_cell_value(list, i, 0, line);
        // No TEXT_CROP: long titles wrap onto multiple lines. The table caches each
        // row's height once, so the wrap does not bring back the scroll lag.
    }
    // VALUE_CHANGED (not CLICKED): lv_table sends it on a tap-release that was not a
    // scroll, while the selected cell is still set (CLICKED fires after the table has
    // already cleared the selection, so the row would read as NONE).
    lv_obj_add_event_cb(list, on_episode, LV_EVENT_VALUE_CHANGED, NULL);
    // Offline greying of non-downloaded rows (no-op while connected).
    lv_obj_add_event_cb(list, ep_table_draw_cb, LV_EVENT_DRAW_TASK_ADDED, NULL);
    lv_obj_set_send_draw_task_events(list, true);
    lv_obj_move_foreground(msg);  // the status line draws over the table
}

// Podcasts ----------------------------------------------------------------

static void on_podcast(lv_event_t *e)
{
    lv_obj_t *btn = lv_event_get_target(e);
    int i = (int)(intptr_t)lv_obj_get_user_data(btn);
    const config_t *c = config_store_get();
    if (c && i >= 0 && (size_t)i < c->podcast_count) {
        s_nav_podcast_id = c->podcasts[i].id;
        strlcpy(s_nav_podcast_rss, c->podcasts[i].rss_url, sizeof(s_nav_podcast_rss));
        show(build_episodes);
    }
}

static void build_podcasts(lv_obj_t *scr)
{
    add_back_button(scr);
    add_title_wide(scr, T(STR_PODCASTS));
    const config_t *c = config_store_get();
    if (!c || c->podcast_count == 0) {
        empty_state_label(scr, STR_NO_PODCASTS);
        return;
    }
    lv_obj_t *list = list_create(scr);
    lv_obj_set_size(list, scr_w(), scr_h() - 56);  // below the 44 px round back button (8+44)
    lv_obj_set_style_pad_bottom(list, MINI_CLEAR, 0);  // last row scrolls clear of the floating mini bar
    lv_obj_align(list, LV_ALIGN_BOTTOM_MID, 0, 0);
    for (size_t i = 0; c && i < c->podcast_count; i++) {
        lv_obj_t *btn = list_add_row(list, LV_SYMBOL_LIST, c->podcasts[i].title);
        lv_obj_set_user_data(btn, (void *)(intptr_t)i);
        lv_obj_add_event_cb(btn, on_podcast, LV_EVENT_CLICKED, NULL);
    }
    list_titles_static(list);  // before the dots below: it expects the label last
    // Red dot on each podcast with new (downloaded, not yet launched) episodes.
    if (podnew_on()) {
        for (size_t i = 0; i < c->podcast_count; i++) {
            if (podcast_new_count(c->podcasts[i].id) == 0) continue;
            lv_obj_t *dot = podnew_dot(lv_obj_get_child(list, (int32_t)i));
            lv_obj_set_ignore_layout(dot, true);  // list rows are flex rows
            lv_obj_align(dot, LV_ALIGN_RIGHT_MID, -4, 0);
        }
    }
}

// Home --------------------------------------------------------------------

// Web radios and podcasts need the network; ignore taps until connected.
static void on_open_webradios(lv_event_t *e) { (void)e; if (net_state() == NET_STATE_CONNECTED) show(build_webradios); }
// Multiplication tables game ----------------------------------------------
// build_game_setup lets the child pick which tables (1..10) this session
// drills (s_game_tables, a bitmask, RAM only: resets to "none" every time the
// tile is opened, never persisted; the child checks tables individually or
// taps "All"). One operand is drawn from that set, the
// other stays 1..10, and the child types the product on a keypad. +10 points
// on the first try, +5 on the second, otherwise the answer is shown and the
// game moves on after a pause. Endless; the back button saves the score to
// NVS when it beats the stored high score.

static int      s_game_a, s_game_b;   // current operands, 0 = no question yet
static int      s_game_attempt;       // 0 = first try, 1 = second try
static bool     s_game_reveal;        // feedback shown, keypad input ignored
static int      s_game_error_count;   // how many times the tool gave the answer
static int      s_game_streak;        // consecutive correct answers on first attempt
static int      s_game_max_streak;    // highest streak ever achieved
static uint32_t s_game_score;
static uint32_t s_game_best;          // loaded on entry, follows a beaten score
static char     s_game_input[4];      // typed digits
static lv_obj_t *s_game_q_lbl, *s_game_fb_lbl, *s_game_score_lbl;
static lv_timer_t *s_game_timer;      // one-shot advance to the next question
static uint16_t s_game_tables;        // bit i set = table (i+1) enabled; RAM only, not persisted
static lv_obj_t *s_game_tbl_btn[10];  // table-picker chips, build_game_setup only
#define GAME_TABLES_ALL 0x03FF        // all 10 tables enabled

static bool     s_game_mode_leitner;
// Forced revision (see revision_denied): the game screen asks REVISION_GOAL
// questions of one table, with no score, no Leitner and no high score.
static bool     s_game_mode_revision;
static int      s_rev_table;          // table asked, latched when the screen opens
static int      s_rev_done;           // questions solved so far
static screen_builder_t s_rev_return; // screen to go back to
static int      s_game_limit;         // 0 = endless, >0 = question limit per session
static int      s_game_count;         // completed questions in session
static uint8_t  s_game_leitner_boxes[100];
static bool     s_game_leitner_dirty;
static lv_obj_t *s_game_leitner_btn;

static void game_save_leitner_if_dirty(void)
{
    if (s_game_leitner_dirty) {
        if (config_saved(config_store_set_leitner(s_game_leitner_boxes)))
            s_game_leitner_dirty = false;
    }
}

static void game_refresh(void)
{
    if (!s_game_q_lbl || !s_game_score_lbl) return;
    char q[40];
    snprintf(q, sizeof(q), "%d × %d = %s", s_game_a, s_game_b,
             s_game_input[0] ? s_game_input : "?");
    lv_label_set_text(s_game_q_lbl, q);

    char line[160];
    if (s_game_mode_revision) {
        int current = s_rev_done + 1;
        if (current > REVISION_GOAL) current = REVISION_GOAL;
        char tbl[48];
        snprintf(tbl, sizeof(tbl), T(STR_REV_TABLE_FMT), s_rev_table);
        snprintf(line, sizeof(line), scr_w() > scr_h() ? "%s\n%d/%d" : "%s \xC2\xB7 %d/%d",
                 tbl, current, REVISION_GOAL);
    } else if (s_game_mode_leitner) {
        int mastered = 0;
        for (int i = 0; i < 100; i++) {
            if (s_game_leitner_boxes[i] == 5) mastered++;
        }
        char master_str[32];
        snprintf(master_str, sizeof(master_str), T(STR_GAME_MASTERED_FMT), mastered);
        if (s_game_limit > 0) {
            int current = s_game_count + 1;
            if (current > s_game_limit) current = s_game_limit;
            if (scr_w() > scr_h()) {
                snprintf(line, sizeof(line), "%s (%d/%d)\n%s", T(STR_GAME_REVISIONS),
                         current, s_game_limit, master_str);
            } else {
                snprintf(line, sizeof(line), "%s (%d/%d)   %s", T(STR_GAME_REVISIONS),
                         current, s_game_limit, master_str);
            }
        } else {
            if (scr_w() > scr_h()) {
                snprintf(line, sizeof(line), "%s\n%s", T(STR_GAME_REVISIONS), master_str);
            } else {
                snprintf(line, sizeof(line), "%s   %s", T(STR_GAME_REVISIONS), master_str);
            }
        }
    } else {
        char sc[32], best[32], streak[32], max_streak[32];
        snprintf(sc, sizeof(sc), T(STR_SCORE_FMT), (unsigned)s_game_score);
        snprintf(best, sizeof(best), T(STR_BEST_FMT), (unsigned)s_game_best);
        snprintf(streak, sizeof(streak), T(STR_STREAK_FMT), s_game_streak);
        snprintf(max_streak, sizeof(max_streak), T(STR_MAX_STREAK_FMT), s_game_max_streak);
        if (scr_w() > scr_h()) {
            // Landscape stacks the header on multiple lines in the narrow left column.
            snprintf(line, sizeof(line), "%s\n%s\n%s\n%s", sc, best, streak, max_streak);
        } else {
            // Portrait fits two elements per line.
            snprintf(line, sizeof(line), "%s   %s\n%s   %s", sc, best, streak, max_streak);
        }
    }
    lv_label_set_text(s_game_score_lbl, line);
}

static void game_new_question(void)
{
    int a = 0, b = 0;
    if (s_game_mode_revision) {
        a = s_rev_table;
        b = revision_operand(s_game_b, esp_random());  // never the same twice in a row
    } else if (s_game_mode_leitner) {
        static const int weights[6] = {10, 10, 5, 3, 2, 1};
        int total_weight = 0;
        for (int i = 0; i < 100; i++) {
            uint8_t lvl = s_game_leitner_boxes[i];
            if (lvl > 5) lvl = 5;
            total_weight += weights[lvl];
        }
        if (total_weight <= 0) total_weight = 1;

        int selected_idx = 0;
        for (int attempts = 0; attempts < 10; attempts++) {
            uint32_t r = esp_random() % total_weight;
            int acc = 0;
            int picked = 0;
            for (int i = 0; i < 100; i++) {
                uint8_t lvl = s_game_leitner_boxes[i];
                if (lvl > 5) lvl = 5;
                acc += weights[lvl];
                if (r < (uint32_t)acc) {
                    picked = i;
                    break;
                }
            }
            int cand_a = (picked / 10) + 1;
            int cand_b = (picked % 10) + 1;
            selected_idx = picked;
            if (cand_a != s_game_a || cand_b != s_game_b) {
                break;
            }
        }
        a = (selected_idx / 10) + 1;
        b = (selected_idx % 10) + 1;
    } else {
        // The "table" operand comes from the chosen set (bit i = table i+1); the
        // other operand stays 1..10, as in a classic times-table drill.
        int tbl[10], n = 0;
        for (int i = 0; i < 10; i++) if (s_game_tables & (1 << i)) tbl[n++] = i + 1;
        if (n == 0) { for (int i = 0; i < 10; i++) tbl[n++] = i + 1; }  // guard: nothing chosen
        a = tbl[esp_random() % n];
        b = 1 + (int)(esp_random() % 10);
        if (a == s_game_a && b == s_game_b) a = tbl[esp_random() % n];  // reroll once
    }
    s_game_a = a;
    s_game_b = b;
    s_game_attempt = 0;
    s_game_reveal = false;
    s_game_input[0] = '\0';
    if (s_game_fb_lbl) lv_label_set_text(s_game_fb_lbl, "");
    game_refresh();
}

static void game_advance_cb(lv_timer_t *t)
{
    (void)t;
    s_game_timer = NULL;  // one-shot: LVGL deletes it after this run
    if (s_active_builder == build_game) {
        if (s_game_mode_revision && s_rev_done >= REVISION_GOAL) {
            // Solved: the session opens and the child goes back to the screen
            // of the refused tap, to tap again.
            s_game_mode_revision = false;
            rev_grant("solved");
            show(s_rev_return ? s_rev_return : build_home);
            toast(T(STR_REV_DONE));
            return;
        }
        if (s_game_mode_leitner && s_game_limit > 0) {
            s_game_count++;
            if (s_game_count >= s_game_limit) {
                game_save_leitner_if_dirty();
                toast(T(STR_GAME_SESSION_DONE));
                show(build_game_setup);
                return;
            }
        }
        game_new_question();
    }
}

static void game_arm_advance(uint32_t ms)
{
    if (s_game_timer) lv_timer_delete(s_game_timer);
    s_game_timer = lv_timer_create(game_advance_cb, ms, NULL);
    lv_timer_set_repeat_count(s_game_timer, 1);
}

static void on_game_key(lv_event_t *e)
{
    if (s_game_reveal) return;  // between questions: ignore input
    lv_obj_t *km = lv_event_get_target(e);
    uint32_t id = lv_buttonmatrix_get_selected_button(km);
    if (id == LV_BUTTONMATRIX_BUTTON_NONE) return;
    const char *txt = lv_buttonmatrix_get_button_text(km, id);
    if (!txt) return;

    if (strcmp(txt, LV_SYMBOL_BACKSPACE) == 0) {
        size_t n = strlen(s_game_input);
        if (n) s_game_input[n - 1] = '\0';
        game_refresh();
        return;
    }
    if (strcmp(txt, LV_SYMBOL_OK) == 0) {
        if (!s_game_input[0]) return;
        char fb[80];
        int idx = (s_game_a >= 1 && s_game_a <= 10 && s_game_b >= 1 && s_game_b <= 10)
                  ? (s_game_a - 1) * 10 + (s_game_b - 1) : -1;
        if (atoi(s_game_input) == s_game_a * s_game_b) {
            int pts = (s_game_attempt == 0) ? 10 : 5;
            s_game_score += pts;
            if (s_game_mode_revision) s_rev_done++;  // first or second try both count
            if (s_game_attempt == 0) {
                s_game_streak++;
                if (s_game_streak > s_game_max_streak) {
                    s_game_max_streak = s_game_streak;
                }
                if (s_game_mode_leitner && idx >= 0) {
                    if (s_game_leitner_boxes[idx] < 5) {
                        s_game_leitner_boxes[idx]++;
                    }
                    s_game_leitner_dirty = true;
                }
            } else {
                s_game_streak = 0;
                if (s_game_mode_leitner && idx >= 0) {
                    s_game_leitner_boxes[idx] = 1;
                    s_game_leitner_dirty = true;
                }
            }
            if (s_game_mode_revision) snprintf(fb, sizeof(fb), "%s", LV_SYMBOL_OK);  // no points
            else snprintf(fb, sizeof(fb), T(STR_CORRECT_FMT), pts);
            if (!s_game_mode_leitner && !s_game_mode_revision && s_game_score > s_game_best) {
                s_game_best = s_game_score;  // header follows live; NVS on back
                snprintf(fb + strlen(fb), sizeof(fb) - strlen(fb), "  %s", T(STR_NEW_BEST));
            }
            lv_obj_set_style_text_color(s_game_fb_lbl, lv_palette_main(LV_PALETTE_GREEN), 0);
            lv_label_set_text(s_game_fb_lbl, fb);
            s_game_reveal = true;
            game_refresh();
            game_arm_advance(900);
        } else if (s_game_attempt == 0) {
            s_game_attempt = 1;
            s_game_streak = 0;
            s_game_input[0] = '\0';
            if (s_game_mode_leitner && idx >= 0) {
                s_game_leitner_boxes[idx] = 1;
                s_game_leitner_dirty = true;
            }
            lv_obj_set_style_text_color(s_game_fb_lbl, lv_palette_main(LV_PALETTE_ORANGE), 0);
            lv_label_set_text(s_game_fb_lbl, T(STR_TRY_AGAIN));
            game_refresh();
        } else {
            s_game_reveal = true;
            s_game_streak = 0;
            if (s_game_mode_leitner && idx >= 0) {
                s_game_leitner_boxes[idx] = 1;
                s_game_leitner_dirty = true;
            }
            snprintf(fb, sizeof(fb), "%d × %d = %d", s_game_a, s_game_b, s_game_a * s_game_b);
            lv_obj_set_style_text_color(s_game_fb_lbl, lv_palette_main(LV_PALETTE_RED), 0);
            lv_label_set_text(s_game_fb_lbl, fb);
            
            s_game_error_count++;
            if (!s_game_mode_leitner && !s_game_mode_revision && s_game_error_count > 3) {
                if (s_game_best > config_store_get_highscore()) {
                    config_saved(config_store_set_highscore(s_game_best));
                }
                if (s_game_max_streak > config_store_get_maxstreak()) {
                    config_saved(config_store_set_maxstreak(s_game_max_streak));
                }
                s_game_score = 0;
                s_game_error_count = 0;
                snprintf(fb + strlen(fb), sizeof(fb) - strlen(fb), "  %s", T(STR_RESET_MSG));
                lv_label_set_text(s_game_fb_lbl, fb);
                game_refresh();
            }
            game_arm_advance(3000);
        }
        return;
    }
    if (strlen(s_game_input) < 3 && txt[0] >= '0' && txt[0] <= '9') {
        size_t n = strlen(s_game_input);
        s_game_input[n] = txt[0];
        s_game_input[n + 1] = '\0';
        game_refresh();
    }
}

static void on_game_back(lv_event_t *e)
{
    (void)e;
    if (s_game_timer) { lv_timer_delete(s_game_timer); s_game_timer = NULL; }
    if (s_game_mode_revision) {  // given up: nothing granted, nothing saved
        s_game_mode_revision = false;
        show(s_rev_return ? s_rev_return : build_home);
        return;
    }
    if (!s_game_mode_leitner) {
        if (s_game_best > config_store_get_highscore()) {
            config_saved(config_store_set_highscore(s_game_best));
        }
        if (s_game_max_streak > config_store_get_maxstreak()) {
            config_saved(config_store_set_maxstreak(s_game_max_streak));
        }
    }
    game_save_leitner_if_dirty();
    show(build_home);
}

// Reset the session here, NOT in build_game: rebuilds of the open screen
// (orientation or language change) must keep the running game intact.
static void on_open_game(lv_event_t *e)
{
    (void)e;
    if (play_denied()) return;
    if (s_game_timer) { lv_timer_delete(s_game_timer); s_game_timer = NULL; }
    game_save_leitner_if_dirty();
    s_game_score = 0;
    s_game_error_count = 0;
    s_game_streak = 0;
    s_game_best = config_store_get_highscore();
    s_game_max_streak = config_store_get_maxstreak();
    s_game_tables = 0;  // every session starts with nothing checked; the child picks
    s_game_mode_leitner = false;
    s_game_mode_revision = false;  // a revision left by a kick or a nav request
    s_game_limit = 0;
    s_game_count = 0;
    config_store_get_leitner(s_game_leitner_boxes);
    s_game_leitner_dirty = false;
    s_game_a = 0;  // force a fresh question in build_game
    show(build_game_setup);
}

// Table-picker chip: reused for the "toggle one" tap handler and for the
// "All"/"None" bulk handlers, which just re-derive every chip's checked state.
static void game_set_chip(int i, bool checked)
{
    if (!s_game_tbl_btn[i]) return;
    if (checked) lv_obj_add_state(s_game_tbl_btn[i], LV_STATE_CHECKED);
    else lv_obj_remove_state(s_game_tbl_btn[i], LV_STATE_CHECKED);
}

static void on_game_table(lv_event_t *e)
{
    lv_obj_t *chip = lv_event_get_target(e);
    int i = 0;
    for (; i < 10; i++) if (s_game_tbl_btn[i] == chip) break;
    if (i == 10) return;
    if (lv_obj_has_state(chip, LV_STATE_CHECKED)) s_game_tables |= (1 << i);
    else s_game_tables &= ~(1 << i);

    s_game_mode_leitner = false;
    if (s_game_leitner_btn) lv_obj_remove_state(s_game_leitner_btn, LV_STATE_CHECKED);
}

static void on_game_all(lv_event_t *e)
{
    (void)e;
    s_game_tables = GAME_TABLES_ALL;
    for (int i = 0; i < 10; i++) game_set_chip(i, true);
    s_game_mode_leitner = false;
    if (s_game_leitner_btn) lv_obj_remove_state(s_game_leitner_btn, LV_STATE_CHECKED);
}

static void on_game_none(lv_event_t *e)
{
    (void)e;
    s_game_tables = 0;
    for (int i = 0; i < 10; i++) game_set_chip(i, false);
    s_game_mode_leitner = false;
    if (s_game_leitner_btn) lv_obj_remove_state(s_game_leitner_btn, LV_STATE_CHECKED);
}

static void on_game_leitner_toggle(lv_event_t *e)
{
    (void)e;
    s_game_mode_leitner = !s_game_mode_leitner;
    if (s_game_mode_leitner) {
        s_game_tables = 0;
        for (int i = 0; i < 10; i++) game_set_chip(i, false);
        if (s_game_leitner_btn) lv_obj_add_state(s_game_leitner_btn, LV_STATE_CHECKED);
    } else {
        if (s_game_leitner_btn) lv_obj_remove_state(s_game_leitner_btn, LV_STATE_CHECKED);
    }
}

static void on_game_express(lv_event_t *e)
{
    (void)e;
    if (play_denied()) return;
    s_game_mode_leitner = true;
    s_game_limit = 20;
    s_game_count = 0;
    s_game_a = 0;  // force fresh question
    show(build_game);
}

// Put the game screen in revision mode. `ret` is where the child goes back.
static void revision_prepare(screen_builder_t ret)
{
    if (s_game_timer) { lv_timer_delete(s_game_timer); s_game_timer = NULL; }
    game_save_leitner_if_dirty();
    s_rev_return = ret;
    s_rev_table = rev_table_now();
    s_rev_done = 0;
    s_game_mode_revision = true;
    s_game_mode_leitner = false;
    s_game_limit = 0;
    s_game_count = 0;
    s_game_score = 0;
    s_game_error_count = 0;
    s_game_streak = 0;
    s_game_a = 0;  // force a fresh question in build_game
    s_game_b = 0;
}

// A listening was refused (revision_denied): open the questions.
static void revision_open(void)
{
    // Already asking (a resume from the mini bar or an external button while
    // the questions show): keep the progress and the return screen.
    if (s_active_builder == build_game && s_game_mode_revision) {
        toast(T(STR_REV_NEEDED));
        return;
    }
    revision_prepare(s_active_builder);
    ESP_LOGI(TAG, "revision: asked, table %d", s_rev_table);
    show(build_game);
    toast(T(STR_REV_NEEDED));
}

static void on_game_start(lv_event_t *e)
{
    (void)e;
    // Same gate as on_open_game: the picker may have been opened before a quiet
    // window opened or the daily quota ran out.
    if (play_denied()) return;
    if (!s_game_mode_leitner && s_game_tables == 0) { toast(T(STR_GAME_PICK_ONE)); return; }
    if (s_game_mode_leitner) {
        s_game_limit = 0;  // endless mode
        s_game_count = 0;
    }
    s_game_a = 0;  // force a fresh question in build_game
    show(build_game);
}

// Shown before build_game so the child can pick which tables (1..10) this
// session drills. Selection lives only in s_game_tables (RAM), reset to all
// 10 on every entry from on_open_game: see the file header comment.
static void build_game_setup(lv_obj_t *scr)
{
    add_back_cb(scr, on_game_back);
    add_title(scr, T(STR_GAME_PICK_TABLES));  // narrower than add_title_wide: a corner button sits on both sides
    // Start: round accent button, top-right (mirrors the back button), same
    // checkmark the keypad uses for "confirm". A bottom CTA row was tried
    // first but did not fit under the chips in landscape (188 px available)
    // without scrolling; the corner spot costs no vertical space at all.
    lv_obj_t *start_b = make_round_btn(scr, LV_SYMBOL_OK, 44, true, on_game_start);
    lv_obj_align(start_b, LV_ALIGN_TOP_RIGHT, -8, 8);

    lv_obj_t *content = lv_obj_create(scr);
    lv_obj_set_pos(content, 0, 52);
    lv_obj_set_size(content, scr_w(), scr_h() - 52);
    lv_obj_set_style_bg_opa(content, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(content, 0, 0);
    lv_obj_set_style_pad_hor(content, PAD_SIDE, 0);
    lv_obj_set_style_pad_top(content, 4, 0);
    lv_obj_set_style_pad_bottom(content, MINI_CLEAR, 0);
    lv_obj_set_style_pad_row(content, 10, 0);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);

    // 10 checkable chips, 1..10, wrapping to fit either orientation.
    lv_obj_t *row_tbl = lv_obj_create(content);
    lv_obj_set_width(row_tbl, LV_PCT(100));
    lv_obj_set_height(row_tbl, LV_SIZE_CONTENT);
    lv_obj_set_scrollable(row_tbl, false);
    lv_obj_set_style_bg_opa(row_tbl, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row_tbl, 0, 0);
    lv_obj_set_flex_flow(row_tbl, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(row_tbl, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row_tbl, 6, 0);
    lv_obj_set_style_pad_row(row_tbl, 6, 0);
    for (int i = 0; i < 10; i++) {
        lv_obj_t *chip = lv_button_create(row_tbl);
        lv_obj_set_size(chip, 40, 40);
        lv_obj_set_checkable(chip, true);
        lv_obj_add_style(chip, &s_round_surface, 0);
        lv_obj_add_style(chip, &s_round_surface_pr, LV_STATE_PRESSED);
        lv_obj_add_style(chip, &s_chip_ck, LV_STATE_CHECKED);
        if (s_game_tables & (1 << i)) lv_obj_add_state(chip, LV_STATE_CHECKED);
        lv_obj_t *cl = lv_label_create(chip);
        char n[3];
        snprintf(n, sizeof(n), "%d", i + 1);
        lv_label_set_text(cl, n);
        lv_obj_center(cl);
        lv_obj_add_event_cb(chip, on_game_table, LV_EVENT_CLICKED, NULL);
        s_game_tbl_btn[i] = chip;
    }

    // Leitner review chip
    lv_obj_t *rev_chip = lv_button_create(row_tbl);
    lv_obj_set_height(rev_chip, 40);
    lv_obj_set_width(rev_chip, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_hor(rev_chip, 10, 0);
    lv_obj_set_checkable(rev_chip, true);
    lv_obj_add_style(rev_chip, &s_round_surface, 0);
    lv_obj_add_style(rev_chip, &s_round_surface_pr, LV_STATE_PRESSED);
    lv_obj_add_style(rev_chip, &s_chip_ck, LV_STATE_CHECKED);
    if (s_game_mode_leitner) lv_obj_add_state(rev_chip, LV_STATE_CHECKED);
    lv_obj_t *rl = lv_label_create(rev_chip);
    char buf[40];
    snprintf(buf, sizeof(buf), "%s %s", LV_SYMBOL_LOOP, T(STR_GAME_REVISIONS));
    lv_label_set_text(rl, buf);
    lv_obj_center(rl);
    lv_obj_add_event_cb(rev_chip, on_game_leitner_toggle, LV_EVENT_CLICKED, NULL);
    s_game_leitner_btn = rev_chip;

    // Express 20 chip
    lv_obj_t *exp_chip = lv_button_create(row_tbl);
    lv_obj_set_height(exp_chip, 40);
    lv_obj_set_width(exp_chip, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_hor(exp_chip, 10, 0);
    lv_obj_add_style(exp_chip, &s_round_surface, 0);
    lv_obj_add_style(exp_chip, &s_round_surface_pr, LV_STATE_PRESSED);
    lv_obj_t *el = lv_label_create(exp_chip);
    char exp_buf[40];
    snprintf(exp_buf, sizeof(exp_buf), "%s %s", LV_SYMBOL_CHARGE, T(STR_GAME_EXPRESS));
    lv_label_set_text(el, exp_buf);
    lv_obj_center(el);
    lv_obj_add_event_cb(exp_chip, on_game_express, LV_EVENT_CLICKED, NULL);

    // All / None.
    lv_obj_t *row_bulk = alarm_row(content, LV_FLEX_ALIGN_SPACE_EVENLY);
    lv_obj_t *all_b = lv_button_create(row_bulk);
    lv_obj_t *all_l = lv_label_create(all_b);
    lv_label_set_text(all_l, T(STR_GAME_ALL));
    lv_obj_center(all_l);
    lv_obj_add_event_cb(all_b, on_game_all, LV_EVENT_CLICKED, NULL);
    lv_obj_t *none_b = lv_button_create(row_bulk);
    lv_obj_t *none_l = lv_label_create(none_b);
    lv_label_set_text(none_l, T(STR_GAME_NONE));
    lv_obj_center(none_l);
    lv_obj_add_event_cb(none_b, on_game_none, LV_EVENT_CLICKED, NULL);
}

static void build_game(lv_obj_t *scr)
{
    add_back_cb(scr, on_game_back);
    const bool ls = scr_w() > scr_h();

    // Score header: centered on top in portrait; in landscape it lives in the
    // left column (two lines, below the back button) so the keypad never
    // covers it.
    s_game_score_lbl = lv_label_create(scr);
    muted(s_game_score_lbl);  // secondary: the question is the focus, not the tally
    lv_obj_set_style_text_align(s_game_score_lbl, LV_TEXT_ALIGN_CENTER, 0);
    if (ls) {
        lv_obj_set_width(s_game_score_lbl, 110);
        lv_obj_align(s_game_score_lbl, LV_ALIGN_TOP_LEFT, 8, 52);
    } else {
        lv_obj_align(s_game_score_lbl, LV_ALIGN_TOP_MID, 0, 10);
    }

    lv_obj_t *q = lv_label_create(scr);
    lv_obj_set_style_text_font(q, &bugne_font_20, 0);  // the question is the focal point
    lv_label_set_long_mode(q, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(q, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_t *fb = lv_label_create(scr);
    lv_label_set_long_mode(fb, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(fb, LV_TEXT_ALIGN_CENTER, 0);

    static const char *KEYS[] = {"1", "2", "3", "\n", "4", "5", "6", "\n",
                                 "7", "8", "9", "\n",
                                 LV_SYMBOL_BACKSPACE, "0", LV_SYMBOL_OK, ""};
    lv_obj_t *km = lv_buttonmatrix_create(scr);
    lv_buttonmatrix_set_map(km, KEYS);
    if (ls) {
        // Left column: score above, then question, then feedback; keypad on
        // the right, sized so its bottom edge clears the floating mini bar.
        // The question is bugne_font_20 now, wide enough that a two-digit
        // pair ("10 x 10 = ?") wraps to 2 lines in this 118 px column, so
        // it gets more headroom than the single-line 14 px feedback below it.
        lv_obj_set_width(q, 116);
        lv_obj_align(q, LV_ALIGN_TOP_LEFT, 8, 130);
        lv_obj_set_width(fb, 116);
        lv_obj_align(fb, LV_ALIGN_TOP_LEFT, 8, 172);
        lv_obj_set_size(km, 190, 160);
        lv_obj_align(km, LV_ALIGN_RIGHT_MID, -4, -20);  // spans y 20..180, bar starts at 184
    } else {
        lv_obj_set_width(q, scr_w() - 20);
        lv_obj_align(q, LV_ALIGN_TOP_MID, 0, 48);
        lv_obj_set_width(fb, scr_w() - 20);
        lv_obj_align(fb, LV_ALIGN_TOP_MID, 0, 72);
        lv_obj_set_size(km, 220, 160);
        lv_obj_align(km, LV_ALIGN_BOTTOM_MID, 0, -MINI_CLEAR);  // above the mini bar
    }
    lv_obj_add_event_cb(km, on_game_key, LV_EVENT_VALUE_CHANGED, NULL);
    s_game_q_lbl = q;
    s_game_fb_lbl = fb;
    if (s_game_a == 0) game_new_question();  // fresh session (see on_open_game)
    else game_refresh();                     // rebuild: keep the running game
}

// Podcasts open without Wi-Fi: manifests live in flash and downloaded episodes
// play from SD. Only non-downloaded episodes are greyed out while offline.
static void on_open_podcasts(lv_event_t *e)  { (void)e; show(build_podcasts); }
// ---- Instrument tuner (engine + screen; state declared before ui_play) ----

// Note names. English letters are shown in English; French prepends the
// Latin (solfege) name: "Mi (E2)"; German uses H for B: "H3". Octave is the
// MIDI convention (C4=60).
static const char *TUNER_NOTE_EN[12] =
    {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
static const char *TUNER_NOTE_FR[12] =
    {"Do", "Do#", "Ré", "Ré#", "Mi", "Fa", "Fa#", "Sol", "Sol#", "La", "La#", "Si"};
static const char *TUNER_NOTE_DE[12] =
    {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "H"};

// "Mi (E2)" in French, "H3" in German, "E2" in English. Shared by the tuner
// and the drone.
static void note_text(int midi, char *txt, size_t n)
{
    int pc = midi % 12, oct = midi / 12 - 1;
    if (strcmp(lang_code(), "fr") == 0) {
        snprintf(txt, n, "%s (%s%d)", TUNER_NOTE_FR[pc], TUNER_NOTE_EN[pc], oct);
    } else if (strcmp(lang_code(), "de") == 0) {
        snprintf(txt, n, "%s%d", TUNER_NOTE_DE[pc], oct);
    } else {
        snprintf(txt, n, "%s%d", TUNER_NOTE_EN[pc], oct);
    }
}

// The bare name of a pitch class in the UI language ("La", "A"), for the
// reference label only. Note and string names go through note_text.
static const char *note_name_bare(int pc)
{
    if (strcmp(lang_code(), "fr") == 0) return TUNER_NOTE_FR[pc];
    if (strcmp(lang_code(), "de") == 0) return TUNER_NOTE_DE[pc];
    return TUNER_NOTE_EN[pc];
}

// "La = 440 Hz" / "A = 440 Hz": the reference pitch, named in the UI language.
static void a4_text(char *txt, size_t n)
{
    snprintf(txt, n, "%s = %d Hz", note_name_bare(69 % 12), (int)lroundf(s_a4_hz));
}

// Tuner modes. The presets are the open strings as MIDI numbers, low to
// high (pitch_nearest_string relies on the order); they are named on screen
// by note_text, so they follow the UI language. RAM-only, LVGL task only.
enum { TUNER_MODE_CHROMATIC, TUNER_MODE_GUITAR, TUNER_MODE_BASS, TUNER_MODE_N };
static int s_tuner_mode = TUNER_MODE_CHROMATIC;
static const uint8_t TUNER_GUITAR[6] = { 40, 45, 50, 55, 59, 64 };
static const uint8_t TUNER_BASS[4] = { 28, 33, 38, 43 };  // bass guitar and double bass

static const char *tuner_mode_name(void)
{
    return T(s_tuner_mode == TUNER_MODE_GUITAR ? STR_TUNER_MODE_GUITAR :
             s_tuner_mode == TUNER_MODE_BASS ? STR_TUNER_MODE_BASS : STR_TUNER_MODE_CHROMATIC);
}

// Next mode. No rebuild: tick_tuner repaints the mode line and the note.
static void on_tuner_mode(lv_event_t *e)
{
    (void)e;
    s_tuner_mode = (s_tuner_mode + 1) % TUNER_MODE_N;
}

// Capture task: blocking 128 ms mic reads, YIN pitch detection (pitch.c),
// median-of-3 smoothing, results published in the s_tuner_* statics read by
// the 50 ms UI tick. PSRAM stack is safe: no flash API is called here.
static void tuner_task(void *arg)
{
    (void)arg;
    // The sources release the arbiter asynchronously after the takeover in
    // tuner_begin(), and an engaged Music Assistant session needs a server
    // round-trip to end, so retry for a few seconds instead of giving up.
    bool acquired = false;
    for (int i = 0; i < 80 && s_tuner_run; i++) {
        if (audio_arbiter_acquire(AUDIO_SOURCE_TUNER) == ESP_OK) { acquired = true; break; }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (acquired && s_tuner_run && audio_record_open(TUNER_SAMPLE_RATE) == ESP_OK) {
        int16_t *buf = heap_caps_malloc(PITCH_BUF_SAMPLES * sizeof(int16_t),
                                        MALLOC_CAP_SPIRAM);
        float hist[3];
        int nhit = 0;
        int64_t last_log = 0;
        // Sliding window: after the first full 128 ms fill, each turn keeps
        // the newest half and reads only a 64 ms hop, so the readout updates
        // twice as fast and settles in ~200 ms with the median below.
        const int hop = PITCH_BUF_SAMPLES / 2;
        int have = 0;
        int warm = 2;  // windows discarded after mic open (~190 ms)
        while (buf && s_tuner_run) {
            if (audio_record_read(buf + have,
                                  (PITCH_BUF_SAMPLES - have) * sizeof(int16_t)) != ESP_OK) {
                ESP_LOGW(TAG, "tuner: mic read failed");
                break;
            }
            float f = 0.0f, rms = 0.0f;
            bool hit = pitch_detect(buf, (float)TUNER_SAMPLE_RATE, &f, &rms);
            memmove(buf, buf + hop, (PITCH_BUF_SAMPLES - hop) * sizeof(int16_t));
            have = PITCH_BUF_SAMPLES - hop;
            if (warm > 0) {  // capture-start transient (bench: rms ~25000 pop
                warm--;      // on the first window): never show it as a note
                hit = false;
            }
            if (hit) {
                hist[nhit % 3] = f;
                nhit++;
                float m = f;  // median of the last 3 once available
                if (nhit >= 3) {
                    float a = hist[0], b = hist[1], c = hist[2];
                    m = (a > b) ? ((b > c) ? b : (a > c ? c : a))
                                : ((a > c) ? a : (b > c ? c : b));
                }
                s_tuner_freq = m;
                s_tuner_hit_us = esp_timer_get_time();
            } else {
                nhit = 0;  // a gap breaks the median window
            }
            // Bench evidence line (mic gain tuning): every ~2 s while capturing.
            int64_t now = esp_timer_get_time();
            if (now - last_log >= 2000000) {
                last_log = now;
                ESP_LOGI(TAG, "tuner: rms=%.0f %s freq=%.1f Hz",
                         rms, hit ? "pitch" : "no-pitch", hit ? f : 0.0f);
            }
        }
        free(buf);
        audio_record_close();
    } else if (acquired) {
        ESP_LOGW(TAG, "tuner: mic open failed");
    } else {
        ESP_LOGW(TAG, "tuner: arbiter busy, giving up");
    }
    if (acquired) audio_arbiter_release(AUDIO_SOURCE_TUNER);
    ESP_LOGI(TAG, "tuner: task exit");
    s_tuner_active = false;
    vTaskDeleteWithCaps(NULL);
}

// Take over playback (same sequence as ui_play) and start the capture task.
// Shared by the tile handler and the debug-nav applier. Safe to call while
// already running (screen rebuilds on orientation/language change).
static void tuner_begin(void)
{
    if (s_tuner_active) return;
    ui_stop();
    if (source_sendspin_session_active()) {
        source_sendspin_command(SENDSPIN_CMD_STOP);
    }
    s_tuner_hit_us = 0;
    s_tuner_run = true;
    s_tuner_active = true;
    if (xTaskCreateWithCaps(tuner_task, "tuner", 6144, NULL, 4, NULL,
                            MALLOC_CAP_SPIRAM) != pdPASS) {
        s_tuner_active = false;
        s_tuner_run = false;
        ESP_LOGE(TAG, "tuner: task create failed");
    }
}

static void on_tuner_back(lv_event_t *e)
{
    (void)e;
    tuner_stop_sync();
    show(build_home);
}

// Deliberately NOT gated on quiet hours: the tuner makes no sound (the amp
// stays muted on the record path) and is an adult tool.
static void on_open_tuner(lv_event_t *e)
{
    (void)e;
    tuner_begin();
    show(build_tuner);
}

static void build_tuner(lv_obj_t *scr)
{
    add_back_cb(scr, on_tuner_back);
    add_title(scr, T(STR_TUNER));  // a button on both corners: not _wide
    lv_obj_t *mode = make_round_btn(scr, LV_SYMBOL_LOOP, 44, false, NULL);
    lv_obj_align(mode, LV_ALIGN_TOP_RIGHT, -8, 8);  // mirrors the back button
    lv_obj_add_event_cb(mode, on_tuner_mode, LV_EVENT_CLICKED, NULL);

    // Big note name, refreshed by the 50 ms tick in sleep_timer_cb.
    s_tuner_note_lbl = lv_label_create(scr);
    lv_obj_set_style_text_font(s_tuner_note_lbl, &bugne_font_20, 0);
    lv_label_set_text(s_tuner_note_lbl, T(STR_TUNER_PLAY_NOTE));
    lv_obj_align(s_tuner_note_lbl, LV_ALIGN_CENTER, 0, -44);

    // Mode line: "<mode> · 82.4 Hz" on a note, "<mode> · La = 440 Hz" waiting.
    // Filled by the tick.
    s_tuner_freq_lbl = lv_label_create(scr);
    muted(s_tuner_freq_lbl);
    lv_label_set_text(s_tuner_freq_lbl, "");
    lv_obj_align(s_tuner_freq_lbl, LV_ALIGN_CENTER, 0, -14);

    // Cents gauge, -50..+50, drawn from the center (symmetrical bar). The
    // indicator takes the accent color from the theme like every bar.
    s_tuner_bar = lv_bar_create(scr);
    lv_bar_set_range(s_tuner_bar, -50, 50);
    lv_bar_set_mode(s_tuner_bar, LV_BAR_MODE_SYMMETRICAL);
    lv_bar_set_value(s_tuner_bar, 0, LV_ANIM_OFF);
    lv_obj_set_size(s_tuner_bar, scr_w() - 2 * PAD_SIDE - 32, 14);
    lv_obj_align(s_tuner_bar, LV_ALIGN_CENTER, 0, 28);

    // Center (in tune) marker over the gauge.
    lv_obj_t *tick = lv_obj_create(scr);
    lv_obj_set_size(tick, 2, 24);
    lv_obj_set_style_bg_color(tick, col_muted(), 0);
    lv_obj_set_style_bg_opa(tick, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(tick, 0, 0);
    lv_obj_set_style_radius(tick, 0, 0);
    lv_obj_align(tick, LV_ALIGN_CENTER, 0, 28);

    // The two sound tools, reached only from here (the tuner tile is the
    // musician opt-in, no extra home tile).
    lv_obj_t *row = lv_obj_create(scr);
    lv_obj_set_size(row, scr_w(), LV_SIZE_CONTENT);
    lv_obj_set_scrollable(row, false);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_align(row, LV_ALIGN_BOTTOM_MID, 0, -8);
    lv_obj_t *mb = lv_button_create(row);
    lv_obj_t *ml = lv_label_create(mb);
    lv_label_set_text(ml, T(STR_METRONOME));
    lv_obj_center(ml);
    lv_obj_add_event_cb(mb, on_open_metronome, LV_EVENT_CLICKED, NULL);
    lv_obj_t *db = lv_button_create(row);
    lv_obj_t *dl = lv_label_create(db);
    lv_label_set_text(dl, T(STR_DRONE));
    lv_obj_center(dl);
    lv_obj_add_event_cb(db, on_open_drone, LV_EVENT_CLICKED, NULL);
}

// ---- Metronome and reference tone screens ----

// Stop any playback and start the tone. The play buttons are the gate (the
// screens themselves are silent, like the tuner).
static void tone_start(int mode)
{
    if (play_denied()) return;
    tuner_stop_sync();
    ui_stop();  // takes over any playback (this also sets s_tone_stop)
    if (source_sendspin_session_active()) source_sendspin_command(SENDSPIN_CMD_STOP);
    s_tone_mode = mode;
    s_tone_stop = false;
    s_tone_running = true;  // immediate button feedback; the worker confirms
    play_req_t req = { .kind = REQ_TONE };
    req_post(&req);
}

static void on_tone_toggle(lv_event_t *e)
{
    if (s_tone_running) { s_tone_stop = true; return; }
    tone_start((int)(intptr_t)lv_event_get_user_data(e));
}

// Back goes to the tuner (the tools' hub), which restarts the capture.
static void on_tone_back(lv_event_t *e)
{
    (void)e;
    s_tone_stop = true;
    tuner_begin();
    show(build_tuner);
}

static void on_open_metronome(lv_event_t *e) { (void)e; tuner_stop_sync(); show(build_metronome); }
static void on_open_drone(lv_event_t *e)     { (void)e; tuner_stop_sync(); show(build_drone); }

// Transparent flex row for the tool screens' controls.
static lv_obj_t *tone_row(lv_obj_t *parent)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_scrollable(row, false);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_set_style_pad_column(row, 12, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    return row;
}

// Content column under the header, shared by both tool screens.
static lv_obj_t *tone_content(lv_obj_t *scr)
{
    lv_obj_t *c = lv_obj_create(scr);
    lv_obj_set_pos(c, 0, 52);
    lv_obj_set_size(c, scr_w(), scr_h() - 52);
    lv_obj_set_scrollable(c, false);
    lv_obj_set_style_bg_opa(c, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(c, 0, 0);
    // Narrower side margin than PAD_SIDE: a 44-label-44 row must fit the
    // 240 px portrait width with a label wide enough for "Sol# (G#4)".
    lv_obj_set_style_pad_hor(c, 6, 0);
    lv_obj_set_style_pad_ver(c, 4, 0);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(c, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    return c;
}

static lv_obj_t *tone_play_btn(lv_obj_t *parent, int mode)
{
    s_tone_btn = make_round_btn(parent, s_tone_running ? LV_SYMBOL_STOP : LV_SYMBOL_PLAY,
                                60, true, NULL);
    lv_obj_add_event_cb(s_tone_btn, on_tone_toggle, LV_EVENT_CLICKED, (void *)(intptr_t)mode);
    return s_tone_btn;
}

static void metro_show_bpm(void)
{
    char t[8];
    snprintf(t, sizeof(t), "%d", s_metro_bpm);
    if (s_metro_bpm_lbl) lv_label_set_text(s_metro_bpm_lbl, t);
    if (s_metro_slider) lv_slider_set_value(s_metro_slider, s_metro_bpm, LV_ANIM_OFF);
}

static void metro_set_bpm(int bpm)
{
    if (bpm < TONE_BPM_MIN) bpm = TONE_BPM_MIN;
    if (bpm > TONE_BPM_MAX) bpm = TONE_BPM_MAX;
    s_metro_bpm = bpm;
    metro_show_bpm();
}

static void on_metro_step(lv_event_t *e)
{
    metro_set_bpm(s_metro_bpm + (int)(intptr_t)lv_event_get_user_data(e));
}

static void on_metro_slider(lv_event_t *e)
{
    metro_set_bpm(lv_slider_get_value(lv_event_get_target(e)));
}

static void metro_show_beats(void)
{
    char t[24];
    snprintf(t, sizeof(t), T(STR_METRO_BEATS_FMT), s_metro_beats);
    if (s_metro_beats_lbl) lv_label_set_text(s_metro_beats_lbl, t);
    for (int i = 0; i < TONE_BEATS_MAX; i++) {
        if (s_metro_dots[i]) lv_obj_set_hidden(s_metro_dots[i], i >= s_metro_beats);
    }
}

static void on_metro_beats(lv_event_t *e)
{
    (void)e;
    s_metro_beats = s_metro_beats % TONE_BEATS_MAX + 1;  // 1..7, then back to 1
    metro_show_beats();
}

// Subdivision chip: the multiplication sign and the clicks per beat.
static void metro_show_subdiv(void)
{
    if (!s_metro_sub_lbl) return;
    char t[8];
    snprintf(t, sizeof(t), "\xC3\x97" "%d", s_metro_subdiv);  // U+00D7; keep the literal split
    lv_label_set_text(s_metro_sub_lbl, t);
}

static void on_metro_subdiv(lv_event_t *e)
{
    (void)e;
    s_metro_subdiv = s_metro_subdiv % TONE_SUBDIV_MAX + 1;  // 1..4, then back to 1
    metro_show_subdiv();
}

// The subdivision button: a plain (accent) button with a 44 px tap target.
static void metro_subdiv_btn(lv_obj_t *parent)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_size(b, 48, 44);
    s_metro_sub_lbl = lv_label_create(b);
    lv_obj_center(s_metro_sub_lbl);
    lv_obj_add_event_cb(b, on_metro_subdiv, LV_EVENT_CLICKED, NULL);
}

// Tap tempo: the mean of the last taps (up to 4 intervals); a 2 s pause
// starts a new measurement.
static int64_t s_tap_us[5];
static int s_tap_n;

static void on_metro_tap(lv_event_t *e)
{
    (void)e;
    int64_t now = esp_timer_get_time();
    if (s_tap_n > 0 && now - s_tap_us[s_tap_n - 1] > 2000000) s_tap_n = 0;
    if (s_tap_n == 5) {
        memmove(s_tap_us, s_tap_us + 1, 4 * sizeof(s_tap_us[0]));
        s_tap_n = 4;
    }
    s_tap_us[s_tap_n++] = now;
    if (s_tap_n >= 2) {
        int64_t span = s_tap_us[s_tap_n - 1] - s_tap_us[0];
        if (span > 0) metro_set_bpm((int)((60000000LL * (s_tap_n - 1) + span / 2) / span));
    }
}

static void build_metronome(lv_obj_t *scr)
{
    add_back_cb(scr, on_tone_back);
    add_title_wide(scr, T(STR_METRONOME));
    s_tap_n = 0;
    lv_obj_t *c = tone_content(scr);

    lv_obj_t *r1 = tone_row(c);
    lv_obj_t *minus = make_round_btn(r1, LV_SYMBOL_MINUS, 44, false, NULL);
    lv_obj_add_event_cb(minus, on_metro_step, LV_EVENT_CLICKED, (void *)(intptr_t)-1);
    lv_obj_add_event_cb(minus, on_metro_step, LV_EVENT_LONG_PRESSED_REPEAT, (void *)(intptr_t)-1);
    s_metro_bpm_lbl = lv_label_create(r1);
    lv_obj_set_style_text_font(s_metro_bpm_lbl, &bugne_font_48, 0);
    lv_obj_set_flex_grow(s_metro_bpm_lbl, 1);  // "250" is ~100 px at 48 px
    lv_label_set_long_mode(s_metro_bpm_lbl, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_align(s_metro_bpm_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_t *plus = make_round_btn(r1, LV_SYMBOL_PLUS, 44, false, NULL);
    lv_obj_add_event_cb(plus, on_metro_step, LV_EVENT_CLICKED, (void *)(intptr_t)1);
    lv_obj_add_event_cb(plus, on_metro_step, LV_EVENT_LONG_PRESSED_REPEAT, (void *)(intptr_t)1);

    s_metro_slider = lv_slider_create(c);
    lv_slider_set_range(s_metro_slider, TONE_BPM_MIN, TONE_BPM_MAX);
    lv_obj_set_width(s_metro_slider, LV_PCT(86));
    lv_obj_add_event_cb(s_metro_slider, on_metro_slider, LV_EVENT_VALUE_CHANGED, NULL);

    // One dot per beat, the current one in the accent color (tick_tone).
    // Portrait: the subdivision button ends this row (the bottom row is
    // full), so the dots sit in a fixed-width box: hidden dots leave the
    // flex layout and the button would otherwise slide with the beat count.
    const bool ls = scr_w() > scr_h();
    lv_obj_t *dot_row = ls ? NULL : tone_row(c);
    lv_obj_t *dots = tone_row(ls ? c : dot_row);
    lv_obj_set_style_pad_column(dots, 10, 0);
    // The dots stay centered inside the box, as they were in the full row.
    if (!ls) lv_obj_set_width(dots, TONE_BEATS_MAX * 14 + (TONE_BEATS_MAX - 1) * 10);
    for (int i = 0; i < TONE_BEATS_MAX; i++) {
        lv_obj_t *d = lv_obj_create(dots);
        lv_obj_set_size(d, 14, 14);
        lv_obj_set_scrollable(d, false);
        lv_obj_set_style_radius(d, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(d, 0, 0);
        lv_obj_set_style_bg_opa(d, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(d, col_muted(), 0);
        s_metro_dots[i] = d;
    }
    if (!ls) metro_subdiv_btn(dot_row);

    lv_obj_t *r3 = tone_row(c);
    lv_obj_t *bb = lv_button_create(r3);
    s_metro_beats_lbl = lv_label_create(bb);
    lv_obj_center(s_metro_beats_lbl);
    lv_obj_add_event_cb(bb, on_metro_beats, LV_EVENT_CLICKED, NULL);
    tone_play_btn(r3, TONE_METRO);
    lv_obj_t *tb = lv_button_create(r3);
    lv_obj_t *tl = lv_label_create(tb);
    lv_label_set_text(tl, T(STR_METRO_TAP));
    lv_obj_center(tl);
    lv_obj_add_event_cb(tb, on_metro_tap, LV_EVENT_PRESSED, NULL);  // on press: tighter timing
    if (ls) metro_subdiv_btn(r3);

    metro_show_bpm();
    metro_show_beats();
    metro_show_subdiv();
}

#define DRONE_MIDI_MIN 28  // E1, a double bass low string
#define DRONE_MIDI_MAX 96  // C7

static void drone_show(void)
{
    char t[40];
    note_text(s_drone_midi, t, sizeof(t));
    if (s_drone_note_lbl) lv_label_set_text(s_drone_note_lbl, t);
    snprintf(t, sizeof(t), "%.1f Hz", (double)tone_midi_hz(s_drone_midi, s_a4_hz));
    if (s_drone_hz_lbl) lv_label_set_text(s_drone_hz_lbl, t);
    a4_text(t, sizeof(t));
    if (s_drone_a4_lbl) lv_label_set_text(s_drone_a4_lbl, t);
}

// The one writer of the reference pitch: clamped, and the screen follows.
static void a4_set(int hz)
{
    if (hz < A4_HZ_MIN) hz = A4_HZ_MIN;
    if (hz > A4_HZ_MAX) hz = A4_HZ_MAX;
    s_a4_hz = (float)hz;
    drone_show();
}

static void on_a4_step(lv_event_t *e)
{
    a4_set((int)lroundf(s_a4_hz) + (int)(intptr_t)lv_event_get_user_data(e));
}

static void on_drone_step(lv_event_t *e)
{
    int m = s_drone_midi + (int)(intptr_t)lv_event_get_user_data(e);
    if (m < DRONE_MIDI_MIN || m > DRONE_MIDI_MAX) return;
    s_drone_midi = m;
    drone_show();
}

static lv_obj_t *drone_step_btn(lv_obj_t *parent, const char *sym, int delta)
{
    lv_obj_t *b = make_round_btn(parent, sym, 44, false, NULL);
    lv_obj_add_event_cb(b, on_drone_step, LV_EVENT_CLICKED, (void *)(intptr_t)delta);
    return b;
}

static void build_drone(lv_obj_t *scr)
{
    add_back_cb(scr, on_tone_back);
    add_title_wide(scr, T(STR_DRONE));
    lv_obj_t *c = tone_content(scr);

    lv_obj_t *r1 = tone_row(c);
    drone_step_btn(r1, LV_SYMBOL_LEFT, -1);
    s_drone_note_lbl = lv_label_create(r1);
    lv_obj_set_style_text_font(s_drone_note_lbl, &bugne_font_20, 0);
    lv_obj_set_flex_grow(s_drone_note_lbl, 1);
    lv_label_set_long_mode(s_drone_note_lbl, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_align(s_drone_note_lbl, LV_TEXT_ALIGN_CENTER, 0);
    drone_step_btn(r1, LV_SYMBOL_RIGHT, 1);

    // The note's frequency. Portrait only: in landscape the four rows fill
    // the column and this line is the one that goes.
    if (scr_h() > scr_w()) {
        s_drone_hz_lbl = lv_label_create(c);
        muted(s_drone_hz_lbl);
    }

    // Reference pitch: "[-] La = 440 Hz [+]". 14 px label: about 116 px
    // remain between the buttons in portrait.
    lv_obj_t *r2 = tone_row(c);
    lv_obj_t *am = make_round_btn(r2, LV_SYMBOL_MINUS, 44, false, NULL);
    lv_obj_add_event_cb(am, on_a4_step, LV_EVENT_CLICKED, (void *)(intptr_t)-1);
    s_drone_a4_lbl = lv_label_create(r2);
    lv_obj_set_flex_grow(s_drone_a4_lbl, 1);
    lv_label_set_long_mode(s_drone_a4_lbl, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_align(s_drone_a4_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_t *ap = make_round_btn(r2, LV_SYMBOL_PLUS, 44, false, NULL);
    lv_obj_add_event_cb(ap, on_a4_step, LV_EVENT_CLICKED, (void *)(intptr_t)1);

    lv_obj_t *r3 = tone_row(c);
    drone_step_btn(r3, LV_SYMBOL_DOWN, -12);
    tone_play_btn(r3, TONE_DRONE);
    drone_step_btn(r3, LV_SYMBOL_UP, 12);

    drone_show();
}

// ---- Voice memos (record, keep, send to another Bugne, play received) ----
// Files live in /sdcard/memos (see components/memo). Capture and playback run
// on the ui_play worker (internal stack: they write/read the SD); the arbiter
// source is AUDIO_SOURCE_MEMO. State machine: s_memo_state, advanced by the
// worker and rendered by build_memo_record via the 50 ms tick edge detector.

#define MEMO_REC_CHUNK 4096  // bytes per mic read/SD write: 128 ms at 16 kHz mono

static memo_entry_t *s_memo_entries;         // list rows (SPIRAM, lazy)
static int  s_memo_entry_count;
static char s_memo_sel_name[MEMO_NAME_MAX];  // memo behind build_memo_play
static char s_memo_sel_title[56];
static int  s_memo_state_shown = MEMO_UI_IDLE;  // what build_memo_record last rendered
static int  s_memo_peers_shown;

// Record the mic to memos/.rec.part, finalize the WAV header, rename to
// .rec.wav (kept hidden until Keep/Send). Ends on Stop, the 60 s cap, a
// takeover (s_memo_stop or a queued request), or an SD/mic error.
static void memo_record_run(void)
{
    s_memo_rec_ms = 0;
    bool ok = false;
    uint64_t free_b = 0;
    bool room = source_sd_present() && source_sd_usage(NULL, &free_b) && free_b >= (4u << 20);
    bool acquired = false;
    for (int i = 0; room && i < 80 && !s_memo_stop; i++) {  // tuner-style retry: sources
        if (audio_arbiter_acquire(AUDIO_SOURCE_MEMO) == ESP_OK) { acquired = true; break; }
        vTaskDelay(pdMS_TO_TICKS(50));                       // release asynchronously
    }
    if (acquired && !s_memo_stop && audio_record_open(MEMO_RATE_HZ) == ESP_OK) {
        source_sd_mkdir(MEMO_DIR);
        FILE *f = source_sd_create(MEMO_DIR "/.rec.part");
        uint8_t *buf = heap_caps_malloc(MEMO_REC_CHUNK, MALLOC_CAP_SPIRAM);
        if (f && buf) {
            uint8_t hdr[MEMO_WAV_HEADER_BYTES] = {0};
            uint32_t data_bytes = 0;
            ok = fwrite(hdr, 1, sizeof(hdr), f) == sizeof(hdr);  // placeholder header
            // Discard the capture-start transient (same warm-up as the tuner:
            // the first windows carry a loud pop). Without this the pop is the
            // file's peak and caps the normalization gain on the actual voice.
            for (int w = 0; ok && w < 2 && !s_memo_stop; w++) {
                if (audio_record_read(buf, MEMO_REC_CHUNK) != ESP_OK) ok = false;
            }
            while (ok && !s_memo_stop && s_memo_rec_ms < MEMO_MAX_MS &&
                   uxQueueMessagesWaiting(s_play_q) == 0) {
                if (audio_record_read(buf, MEMO_REC_CHUNK) != ESP_OK ||
                    fwrite(buf, 1, MEMO_REC_CHUNK, f) != MEMO_REC_CHUNK) {
                    ok = false;
                    break;
                }
                data_bytes += MEMO_REC_CHUNK;
                s_memo_rec_ms = (int)((uint64_t)data_bytes * 1000 / (MEMO_RATE_HZ * 2));
            }
            if (ok && data_bytes == 0) ok = false;  // stopped before the first chunk
            if (ok) {  // rewrite the header with the real size
                memo_wav_header(hdr, data_bytes);
                ok = fseek(f, 0, SEEK_SET) == 0 &&
                     fwrite(hdr, 1, sizeof(hdr), f) == sizeof(hdr);
            }
        }
        if (f) fclose(f);
        audio_record_close();
        if (ok && buf) {
            // Voice through the onboard mic records quietly even at the 42 dB
            // PGA max (bench-confirmed): normalize the finished file so the
            // peak lands near full scale (digital gain capped, see NORM_GAIN_MAX).
            FILE *nf = fopen(MEMO_ABS_DIR "/.rec.part", "r+b");
            if (nf) {
                if (!memo_wav_normalize(nf, buf, MEMO_REC_CHUNK)) {
                    ESP_LOGW(TAG, "memo: normalize failed, keeping raw level");
                }
                fclose(nf);
            }
        }
        free(buf);
    }
    if (acquired) audio_arbiter_release(AUDIO_SOURCE_MEMO);
    remove(MEMO_ABS_DIR "/" MEMO_REC_NAME);  // FatFs: rename does not replace an existing target
    if (ok && rename(MEMO_ABS_DIR "/.rec.part", MEMO_ABS_DIR "/" MEMO_REC_NAME) != 0) ok = false;
    if (!ok) {
        remove(MEMO_ABS_DIR "/.rec.part");
        s_memo_result = -2;
        s_memo_state = MEMO_UI_IDLE;
        ESP_LOGW(TAG, "memo: recording failed or empty");
        return;
    }
    ESP_LOGI(TAG, "memo: recorded %d ms", s_memo_rec_ms);
    s_memo_state = MEMO_UI_PREVIEW;
}

// Play a memo WAV straight to the PCM output (beep_run shape: audio_write
// blocks on the I2S DMA and paces the loop; no decoder involved).
static void memo_play_run(const char *path)
{
    bool acquired = false;
    for (int i = 0; i < 80 && !s_memo_stop; i++) {
        if (audio_arbiter_acquire(AUDIO_SOURCE_MEMO) == ESP_OK) { acquired = true; break; }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (!acquired) return;
    FILE *f = fopen(path, "rb");
    uint8_t head[512];
    uint32_t off = 0, len = 0;
    bool ok = false;
    if (f) {
        size_t n = fread(head, 1, sizeof(head), f);
        ok = memo_wav_parse(head, n, &off, &len) && fseek(f, (long)off, SEEK_SET) == 0;
    }
    if (ok && audio_open(MEMO_RATE_HZ, 16, 1) == ESP_OK) {
        uint8_t *buf = heap_caps_malloc(MEMO_REC_CHUNK, MALLOC_CAP_SPIRAM);
        uint32_t left = len;
        s_memo_playing = true;
        while (buf && left > 0 && !s_memo_stop && uxQueueMessagesWaiting(s_play_q) == 0) {
            size_t want = left < MEMO_REC_CHUNK ? left : MEMO_REC_CHUNK;
            size_t n = fread(buf, 1, want, f);
            if (n == 0 || audio_write(buf, n) != ESP_OK) break;
            left -= (uint32_t)n;
        }
        free(buf);
        audio_close();
    } else if (f) {
        ESP_LOGW(TAG, "memo: cannot play %s", path);
    }
    if (f) fclose(f);
    s_memo_playing = false;  // after fclose: memo_stop_sync callers rename/delete the file
    audio_arbiter_release(AUDIO_SOURCE_MEMO);
}

// This device's sanitized sender name (device name, else "Bugne <id>").
static void memo_from_name(char *from, size_t size)
{
    char raw[48];
    const config_t *c = config_store_get();
    if (c && c->device_name[0]) strlcpy(raw, c->device_name, sizeof(raw));
    else snprintf(raw, sizeof(raw), "Bugne %s", board_device_id());
    memo_sanitize_sender(from, size, raw);
}

// POST the finalized capture to the picked peer (or all peers if -1), as this device's name.
static void memo_send_run(int peer)
{
    esp_err_t r = ESP_FAIL;
    char from[MEMO_SENDER_MAX];
    memo_from_name(from, sizeof(from));

    if (peer == -1) {
        ESP_LOGI(TAG, "memo: sending to all %d peers", s_memo_peer_count);
        bool any_ok = false;
        for (int i = 0; i < s_memo_peer_count; i++) {
            ESP_LOGI(TAG, "memo: sending to %s (%s:%u)", s_memo_peers[i].name,
                     s_memo_peers[i].ip, (unsigned)s_memo_peers[i].port);
            esp_err_t err = memo_send(s_memo_peers[i].ip, s_memo_peers[i].port, from,
                                      MEMO_ABS_DIR "/" MEMO_REC_NAME, false, NULL, NULL);
            if (err == ESP_OK) any_ok = true;
        }
        if (any_ok) r = ESP_OK;
    } else if (peer >= 0 && peer < s_memo_peer_count) {
        ESP_LOGI(TAG, "memo: sending to %s (%s:%u)", s_memo_peers[peer].name,
                 s_memo_peers[peer].ip, (unsigned)s_memo_peers[peer].port);
        r = memo_send(s_memo_peers[peer].ip, s_memo_peers[peer].port, from,
                      MEMO_ABS_DIR "/" MEMO_REC_NAME, false, NULL, NULL);
    }
    if (r == ESP_OK) {
        // Delivered: keep a local copy as an own memo (my-NNN.wav) so the
        // sender can replay it. Box full or keep failure: the send still
        // counts, the capture is dropped and the toast says it was not kept.
        if (memo_count() < MEMO_MAX_COUNT && memo_keep_rec() >= 0) {
            s_memo_result = 1;
        } else {
            remove(MEMO_ABS_DIR "/" MEMO_REC_NAME);
            s_memo_result = 3;
        }
        s_memo_state = MEMO_UI_IDLE;
    } else {
        s_memo_state = MEMO_UI_PREVIEW;  // keep the capture so the child can retry
        s_memo_result = -1;
    }
}

// POST the finalized capture to the session correspondent as a talkie message.
// Ephemeral semantics: the capture is never kept for a retry (you just talk
// again). s_memo_result: 1 = auto-played live (200), 2 = peer not in talkie
// mode, stored as a normal memo there (202), -1 = failed.
static void talkie_send_run(void)
{
    esp_err_t r = ESP_FAIL;
    int status = 0;
    if (s_talkie_have_peer) {
        char from[MEMO_SENDER_MAX];
        memo_from_name(from, sizeof(from));
        ESP_LOGI(TAG, "talkie: sending to %s (%s:%u)", s_talkie_peer.name,
                 s_talkie_peer.ip, (unsigned)s_talkie_peer.port);
        r = memo_send(s_talkie_peer.ip, s_talkie_peer.port, from,
                      MEMO_ABS_DIR "/" MEMO_REC_NAME, true, &status, NULL);
    }
    remove(MEMO_ABS_DIR "/" MEMO_REC_NAME);
    s_memo_state = MEMO_UI_IDLE;
    s_memo_result = (r != ESP_OK) ? -1 : (status == 202 ? 2 : 1);
}

// Stop a memo playback and wait for the worker to close the file (bounded;
// needed before deleting or renaming the file under it).
static void memo_stop_sync(void)
{
    s_memo_stop = true;
    audio_set_paused(false);  // a paused memo blocks in audio_write: release it
    for (int i = 0; i < 50 && s_memo_playing; i++) vTaskDelay(pdMS_TO_TICKS(10));
}

// Take over playback (same sequence as tuner_begin) and queue a memo request.
static void memo_request(req_kind_t kind, const char *path)
{
    ui_stop();
    if (source_sendspin_session_active()) {
        source_sendspin_command(SENDSPIN_CMD_STOP);
    }
    tuner_stop_sync();
    s_memo_stop = false;  // ui_stop just set it; this is a fresh memo operation
    // Same worker-yield as ui_play: a memo record/send shares the one worker
    // task, so a running download must yield or the screen sticks in RECORDING.
    if (s_downloading) s_dl_cancel = true;
    play_req_t req = { .kind = kind };
    if (path) strlcpy(req.target, path, sizeof(req.target));
    req_post(&req);
}

// Show the record screen for the current state and remember what was shown, so
// the tick's edge detector does not rebuild it again on its next run.
static void memo_show_record(void)
{
    s_memo_state_shown = s_memo_state;
    s_memo_peers_shown = s_memo_peer_count;
    show(build_memo_record);
}

// Human title of a memo entry. The sender inside the filename is sanitized
// ("Bugne-Alpha"); show the dashes as spaces.
static void memo_row_title(const memo_entry_t *en, char *dst, size_t size)
{
    if (en->is_mine) {
        snprintf(dst, size, T(STR_MEMO_MINE_FMT), en->seq);
    } else {
        char nice[MEMO_SENDER_MAX];
        strlcpy(nice, en->sender, sizeof(nice));
        for (char *p = nice; *p; p++) {
            if (*p == '-') *p = ' ';
        }
        snprintf(dst, size, T(STR_MEMO_FROM_FMT), nice);
    }
}

static void on_open_memos(lv_event_t *e)
{
    (void)e;
    if (play_denied()) return;
    if (!source_sd_present()) return;  // the tile is greyed; belt and braces
    show(build_memos);
}

static void on_memo_new(lv_event_t *e)
{
    (void)e;
    s_memo_state = MEMO_UI_IDLE;
    s_memo_rec_ms = 0;
    memo_show_record();
}

static void on_memo_rec_start(lv_event_t *e)
{
    (void)e;
    uint64_t free_b = 0;
    if (!source_sd_present() || !source_sd_usage(NULL, &free_b) || free_b < (4u << 20)) {
        toast(T(STR_MEMO_REC_FAILED));  // no card or almost full
        return;
    }
    s_memo_rec_ms = 0;
    s_memo_state = MEMO_UI_RECORDING;
    memo_request(REQ_MEMO_RECORD, NULL);
    memo_show_record();
}

static void on_memo_rec_stop(lv_event_t *e)
{
    (void)e;
    s_memo_stop = true;  // the worker finalizes and advances to PREVIEW
}

static void on_memo_prev_play(lv_event_t *e)
{
    (void)e;
    memo_request(REQ_MEMO_PLAY, MEMO_ABS_DIR "/" MEMO_REC_NAME);
}

static void on_memo_keep(lv_event_t *e)
{
    (void)e;
    memo_stop_sync();
    if (memo_count() >= MEMO_MAX_COUNT) {
        toast(T(STR_MEMO_FULL));
        return;
    }
    if (memo_keep_rec() < 0) {
        toast(T(STR_MEMO_REC_FAILED));
        return;
    }
    s_memo_state = MEMO_UI_IDLE;
    show(build_memos);
}

static void on_memo_send_open(lv_event_t *e)
{
    (void)e;
    memo_stop_sync();
    s_memo_peer_count = -1;  // browse running
    s_memo_state = MEMO_UI_PICK_PEER;
    play_req_t req = { .kind = REQ_MEMO_PEERS };
    req_post(&req);
    memo_show_record();
}

static void on_memo_discard(lv_event_t *e)
{
    (void)e;
    memo_stop_sync();
    remove(MEMO_ABS_DIR "/" MEMO_REC_NAME);
    s_memo_state = MEMO_UI_IDLE;
    memo_show_record();  // fresh record screen, ready to retry
}

static void on_memo_peer(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    if (idx < -1 || idx >= s_memo_peer_count) return;
    s_memo_state = MEMO_UI_SENDING;
    play_req_t req = { .kind = REQ_MEMO_SEND, .id = idx };
    req_post(&req);
    memo_show_record();
}

static void on_memo_record_back(lv_event_t *e)
{
    (void)e;
    int st = s_memo_state;
    if (st == MEMO_UI_RECORDING) {
        s_memo_stop = true;  // finalize to PREVIEW, stay: never silently lose a capture
        return;
    }
    if (st == MEMO_UI_PICK_PEER) {
        s_memo_state = MEMO_UI_PREVIEW;
        memo_show_record();
        return;
    }
    if (st == MEMO_UI_SENDING) return;  // let the send finish (a toast follows)
    if (st == MEMO_UI_PREVIEW) {        // back out of the preview = discard
        memo_stop_sync();
        remove(MEMO_ABS_DIR "/" MEMO_REC_NAME);
        s_memo_state = MEMO_UI_IDLE;
    }
    show(build_memos);
}

// Small labeled action button (icon + text) for the preview row.
static lv_obj_t *memo_btn(lv_obj_t *scr, const char *icon, str_id_t id,
                          int x, int y, int w, int h, lv_event_cb_t cb)
{
    lv_obj_t *b = lv_button_create(scr);
    lv_obj_set_size(b, w, h);
    lv_obj_align(b, LV_ALIGN_TOP_LEFT, x, y);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text_fmt(l, "%s %s", icon, T(id));
    lv_obj_center(l);
    return b;
}

static void build_memo_record(lv_obj_t *scr)
{
    add_back_cb(scr, on_memo_record_back);
    add_title_wide(scr, T(STR_MEMO_RECORD));  // only corner widget is the back button
    switch ((memo_ui_state_t)s_memo_state) {
    case MEMO_UI_RECORDING: {
        s_memo_time_lbl = lv_label_create(scr);
        lv_obj_set_style_text_font(s_memo_time_lbl, &bugne_font_20, 0);
        lv_label_set_text(s_memo_time_lbl, "0:00");
        lv_obj_align(s_memo_time_lbl, LV_ALIGN_CENTER, 0, -52);
        s_memo_prog_bar = lv_bar_create(scr);
        lv_bar_set_range(s_memo_prog_bar, 0, MEMO_MAX_MS);
        lv_obj_set_size(s_memo_prog_bar, scr_w() - 2 * PAD_SIDE - 32, 14);
        lv_obj_align(s_memo_prog_bar, LV_ALIGN_CENTER, 0, -16);
        lv_obj_t *stop = make_round_btn(scr, LV_SYMBOL_STOP, 72, true, on_memo_rec_stop);
        lv_obj_align(stop, LV_ALIGN_CENTER, 0, 56);
        break;
    }
    case MEMO_UI_PREVIEW: {
        lv_obj_t *play = make_round_btn(scr, LV_SYMBOL_PLAY, 56, false, on_memo_prev_play);
        lv_obj_align(play, LV_ALIGN_TOP_MID, 0, 46);
        lv_obj_t *len = lv_label_create(scr);
        int sdur = s_memo_rec_ms / 1000;
        lv_label_set_text_fmt(len, "%d:%02d", sdur / 60, sdur % 60);
        muted(len);
        lv_obj_align(len, LV_ALIGN_TOP_MID, 0, 106);
        const int bw = (scr_w() - 2 * PAD_SIDE - 10) / 2;
        memo_btn(scr, LV_SYMBOL_OK, STR_MEMO_KEEP, PAD_SIDE, 128, bw, 42, on_memo_keep);
        memo_btn(scr, LV_SYMBOL_UPLOAD, STR_MEMO_SEND, PAD_SIDE + bw + 10, 128, bw, 42,
                 on_memo_send_open);
        memo_btn(scr, LV_SYMBOL_TRASH, STR_MEMO_DISCARD, PAD_SIDE, 180, 2 * bw + 10, 42,
                 on_memo_discard);
        break;
    }
    case MEMO_UI_PICK_PEER:
        if (s_memo_peer_count < 0) {
            empty_state_label(scr, STR_MEMO_SEARCHING);
        } else if (s_memo_peer_count == 0) {
            empty_state_label(scr, STR_MEMO_NO_PEERS);
        } else {
            lv_obj_t *list = list_create(scr);
            lv_obj_set_size(list, scr_w(), scr_h() - 56);
            lv_obj_align(list, LV_ALIGN_BOTTOM_MID, 0, 0);
            if (s_memo_peer_count > 1) {
                lv_obj_t *btn = list_add_row(list, LV_SYMBOL_UPLOAD, T(STR_MEMO_SEND_ALL));
                lv_obj_set_user_data(btn, (void *)(intptr_t)-1);
                lv_obj_add_event_cb(btn, on_memo_peer, LV_EVENT_CLICKED, NULL);
            }
            for (int i = 0; i < s_memo_peer_count; i++) {
                lv_obj_t *btn = list_add_row(list, LV_SYMBOL_UPLOAD, s_memo_peers[i].name);
                lv_obj_set_user_data(btn, (void *)(intptr_t)i);
                lv_obj_add_event_cb(btn, on_memo_peer, LV_EVENT_CLICKED, NULL);
            }
            list_titles_static(list);
        }
        break;
    case MEMO_UI_SENDING:
        empty_state_label(scr, STR_MEMO_SENDING);
        break;
    default: {  // MEMO_UI_IDLE
        lv_obj_t *hint = lv_label_create(scr);
        lv_label_set_text(hint, T(STR_MEMO_TAP_RECORD));
        muted(hint);
        lv_obj_align(hint, LV_ALIGN_CENTER, 0, -64);
        // A filled red circle is the universal record affordance; deliberately
        // not the theme accent (which can be red-adjacent, but the tile look
        // keeps this readable in every theme).
        lv_obj_t *rec = make_round_btn(scr, "", 80, true, on_memo_rec_start);
        lv_obj_set_style_bg_color(rec, lv_color_hex(0xE53935), 0);
        lv_obj_set_style_bg_color(rec, lv_color_hex(0xB71C1C), LV_STATE_PRESSED);
        lv_obj_align(rec, LV_ALIGN_CENTER, 0, 4);
        break;
    }
    }
}

static void on_memo_play_back(lv_event_t *e)
{
    (void)e;
    memo_stop_sync();
    show(build_memos);
}

static void on_memo_del(lv_event_t *e)
{
    (void)e;
    memo_stop_sync();  // never delete the file under the worker's fread
    char rel[MEMO_NAME_MAX + 8];
    snprintf(rel, sizeof(rel), MEMO_DIR "/%s", s_memo_sel_name);
    source_sd_delete(rel);
    show(build_memos);
}

// Icon of the memo play button: pause while playing, play when paused or idle.
static const char *memo_play_symbol(void)
{
    return (s_memo_playing && !audio_is_paused()) ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY;
}

// Play / pause / resume. Pausing reuses the shared audio pause (audio_write
// feeds silence and holds the memo loop), like the now-playing screen. Pausing
// is always allowed; resuming obeys quiet hours and the daily limit.
static void on_memo_play_toggle(lv_event_t *e)
{
    (void)e;
    if (s_memo_playing) {
        if (audio_is_paused()) {
            if (play_denied()) return;
            audio_set_paused(false);
        } else {
            audio_set_paused(true);
        }
    } else {
        if (play_denied()) return;
        char path[MEMO_NAME_MAX + 20];
        memo_abs_path(path, sizeof(path), s_memo_sel_name);
        memo_request(REQ_MEMO_PLAY, path);
    }
}

static void on_memo_play_stop(lv_event_t *e)
{
    (void)e;
    memo_stop_sync();  // next play restarts from the beginning
}

static void build_memo_play(lv_obj_t *scr)
{
    add_back_cb(scr, on_memo_play_back);
    add_title(scr, s_memo_sel_title);  // two corner widgets: never add_title_wide
    lv_obj_t *del = make_round_btn(scr, LV_SYMBOL_TRASH, 44, false, on_memo_del);
    lv_obj_align(del, LV_ALIGN_TOP_RIGHT, -8, 8);
    s_memo_play_btn = make_round_btn(scr, memo_play_symbol(), 72, true, on_memo_play_toggle);
    lv_obj_align(s_memo_play_btn, LV_ALIGN_CENTER, 0, -8);
    lv_obj_t *stop = make_round_btn(scr, LV_SYMBOL_STOP, 44, false, on_memo_play_stop);
    lv_obj_align_to(stop, s_memo_play_btn, LV_ALIGN_OUT_RIGHT_MID, 16, 0);
    // Volume, now-playing pattern: s_np_vol so a web volume change moves it.
    lv_obj_t *vol = lv_slider_create(scr);
    lv_obj_set_width(vol, scr_w() - 60);
    lv_slider_set_range(vol, 0, audio_get_volume_limit());
    lv_slider_set_value(vol, audio_get_volume(), LV_ANIM_OFF);
    lv_obj_align(vol, LV_ALIGN_BOTTOM_MID, 12, -16);
    lv_obj_add_event_cb(vol, on_volume, LV_EVENT_VALUE_CHANGED, NULL);
    s_np_vol = vol;
    lv_obj_t *vicon = lv_label_create(scr);
    lv_label_set_text(vicon, LV_SYMBOL_VOLUME_MAX);
    lv_obj_align(vicon, LV_ALIGN_BOTTOM_LEFT, PAD_SIDE, -18);
}

static void memo_open_row(int idx)
{
    if (!s_memo_entries || idx < 0 || idx >= s_memo_entry_count) return;
    if (play_denied()) return;
    memo_entry_t *en = &s_memo_entries[idx];
    // Opening a received memo marks it read at once (the rename drops ".new"):
    // the home badge means "something you have not listened to yet".
    if (en->unread) {
        char oldp[MEMO_NAME_MAX + 20], newn[MEMO_NAME_MAX], newp[MEMO_NAME_MAX + 20];
        memo_abs_path(oldp, sizeof(oldp), en->name);
        snprintf(newn, sizeof(newn), "rx-%s-%03d.wav", en->sender, en->seq);
        memo_abs_path(newp, sizeof(newp), newn);
        remove(newp);  // FatFs: rename does not replace an existing target
        if (rename(oldp, newp) == 0) {
            strlcpy(en->name, newn, sizeof(en->name));
            en->unread = false;
        }
    }
    strlcpy(s_memo_sel_name, en->name, sizeof(s_memo_sel_name));
    memo_row_title(en, s_memo_sel_title, sizeof(s_memo_sel_title));
    show(build_memo_play);
    char path[MEMO_NAME_MAX + 20];
    memo_abs_path(path, sizeof(path), s_memo_sel_name);
    memo_request(REQ_MEMO_PLAY, path);  // tapping a memo plays it right away
}

static void on_memo_row(lv_event_t *e)
{
    memo_open_row((int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e)));
}

static void build_memos(lv_obj_t *scr)
{
    add_back_button(scr);
    // Two round 44 px icon buttons top-right (record at -8, talkie at -60):
    // center the title in the free gap, same trick as build_settings.
    lv_obj_t *title = add_title(scr, T(STR_MEMOS));
    if (scr_w() > scr_h()) {
        lv_obj_set_width(title, 138);
        lv_obj_align(title, LV_ALIGN_TOP_MID, -30, 8);
    } else {
        lv_obj_set_style_text_font(title, &bugne_font_14, 0);
        lv_obj_set_width(title, 76);
        lv_obj_align(title, LV_ALIGN_TOP_MID, -26, 12);
    }
    lv_obj_t *rec = make_round_btn(scr, LV_SYMBOL_PLUS, 44, true, on_memo_new);
    lv_obj_align(rec, LV_ALIGN_TOP_RIGHT, -8, 8);
    lv_obj_t *tk = make_round_btn(scr, LV_SYMBOL_CALL, 44, false, on_open_talkie);
    lv_obj_align(tk, LV_ALIGN_TOP_RIGHT, -60, 8);

    if (!s_memo_entries) {
        s_memo_entries = heap_caps_malloc(sizeof(*s_memo_entries) * MEMO_MAX_COUNT,
                                          MALLOC_CAP_SPIRAM);
    }
    s_memo_entry_count = s_memo_entries ? memo_list(s_memo_entries, MEMO_MAX_COUNT) : 0;
    if (s_memo_entry_count == 0) {
        empty_state_label(scr, STR_MEMO_EMPTY);
        return;
    }
    lv_obj_t *list = list_create(scr);
    lv_obj_set_size(list, scr_w(), scr_h() - 56);  // below the round corner buttons
    lv_obj_set_style_pad_bottom(list, MINI_CLEAR, 0);
    lv_obj_align(list, LV_ALIGN_BOTTOM_MID, 0, 0);
    for (int i = 0; i < s_memo_entry_count; i++) {
        const memo_entry_t *en = &s_memo_entries[i];
        char title[56], line[80];
        memo_row_title(en, title, sizeof(title));
        snprintf(line, sizeof(line), "%s (%d:%02d)", title,
                 en->duration_s / 60, en->duration_s % 60);
        const char *icon = en->unread ? LV_SYMBOL_BELL
                         : en->is_mine ? LV_SYMBOL_AUDIO : LV_SYMBOL_ENVELOPE;
        lv_obj_t *btn = list_add_row(list, icon, line);
        lv_obj_set_user_data(btn, (void *)(intptr_t)i);
        lv_obj_add_event_cb(btn, on_memo_row, LV_EVENT_CLICKED, NULL);
    }
    list_titles_static(list);
}

// Receive-side bridge: the httpd task calls this after storing a memo; the
// 50 ms tick consumes the flag (toast + badge/list rebuild). No LVGL here.
void ui_memo_received(const char *from)
{
    strlcpy(s_memo_rx_from, from ? from : "", sizeof(s_memo_rx_from));
    s_memo_rx_flag = true;
}

// ---- Walkie-talkie (push-to-talk over the memo pipeline) ----
// The session screen: pick a correspondent (same mDNS browse as the memo
// send), then hold the big button to talk; release auto-sends. Incoming
// talkie messages auto-play while this screen is up and are deleted after
// playback (ephemeral tk- files, invisible to the memo list and the 20-cap).

bool ui_talkie_active(void) { return s_talkie_active; }

// httpd-task bridge (mirror of ui_memo_received: flag only, no LVGL).
// Keep-latest: a newer message replaces (and deletes) a still-pending one;
// walkie-talkie semantics want the latest utterance, not a queue.
void ui_talkie_received(const char *from, const char *abs_path)
{
    if (s_talkie_rx_pending && strcmp(s_talkie_rx_path, abs_path) != 0) {
        remove(s_talkie_rx_path);
    }
    // The two strings are read by the tick on the LVGL task. The spinlock (no
    // blocking call inside, just two bounded copies) keeps a message arriving
    // mid-read from handing the tick a half-updated path, which would fail to
    // open and lose the message.
    taskENTER_CRITICAL(&s_talkie_rx_mux);
    strlcpy(s_talkie_rx_from, from ? from : "", sizeof(s_talkie_rx_from));
    strlcpy(s_talkie_rx_path, abs_path, sizeof(s_talkie_rx_path));
    taskEXIT_CRITICAL(&s_talkie_rx_mux);
    s_talkie_rx_pending = true;
}

// Session teardown, run by the tick's exit edge so every way off the screen
// (back button, quiet-hours kick, remote nav, alarm) shares one code path.
static void talkie_session_end(void)
{
    s_talkie_active = false;
    s_talkie_have_peer = false;
    s_talkie_rx_pending = false;
    memo_stop_sync();       // end an auto-play before deleting its file
    s_memo_state = MEMO_UI_IDLE;  // drop an unsent finalized capture (ephemeral)
    memo_clean_talkie();    // tk- files only, never .rec.wav (a send may hold it)
}

static void on_open_talkie(lv_event_t *e)
{
    (void)e;
    if (play_denied()) return;
    if (!source_sd_present()) return;
    s_memo_state = MEMO_UI_IDLE;
    s_talkie_have_peer = false;
    s_talkie_rx_pending = false;
    s_talkie_active = true;
    s_memo_peer_count = -1;  // browse running
    play_req_t req = { .kind = REQ_MEMO_PEERS };
    req_post(&req);
    show(build_talkie);
}

static void on_talkie_back(lv_event_t *e)
{
    (void)e;
    show(build_memos);  // teardown runs on the tick's exit edge
}

static void on_talkie_peer(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    if (idx < 0 || idx >= s_memo_peer_count) return;
    s_talkie_peer = s_memo_peers[idx];
    s_talkie_have_peer = true;
    show(build_talkie);
}

// Hold-to-talk. Press starts the capture (inert unless idle, so a re-press
// cannot stomp a queued auto-send: the play queue is depth-1 overwrite);
// pressing during an incoming auto-play interrupts it, like a real
// walkie-talkie. Release (or slide-off) finalizes; the tick auto-sends.
static void on_talkie_press(lv_event_t *e)
{
    (void)e;
    if (s_memo_state != MEMO_UI_IDLE) return;
    uint64_t free_b = 0;
    if (!source_sd_present() || !source_sd_usage(NULL, &free_b) || free_b < (4u << 20)) {
        toast(T(STR_MEMO_REC_FAILED));  // no card or almost full
        return;
    }
    s_memo_rec_ms = 0;
    s_memo_state = MEMO_UI_RECORDING;
    memo_request(REQ_MEMO_RECORD, NULL);
}

static void on_talkie_release(lv_event_t *e)
{
    (void)e;  // idempotent: PRESS_LOST then RELEASED is harmless
    if (s_memo_state == MEMO_UI_RECORDING) s_memo_stop = true;
}

static void build_talkie(lv_obj_t *scr)
{
    add_back_cb(scr, on_talkie_back);
    s_talkie_peers_shown = s_memo_peer_count;
    if (!s_talkie_have_peer) {  // session start: pick the correspondent
        add_title_wide(scr, T(STR_TALKIE));
        if (s_memo_peer_count < 0) {
            empty_state_label(scr, STR_MEMO_SEARCHING);
        } else if (s_memo_peer_count == 0) {
            empty_state_label(scr, STR_MEMO_NO_PEERS);
        } else {
            lv_obj_t *list = list_create(scr);
            lv_obj_set_size(list, scr_w(), scr_h() - 56);
            lv_obj_align(list, LV_ALIGN_BOTTOM_MID, 0, 0);
            for (int i = 0; i < s_memo_peer_count; i++) {
                lv_obj_t *btn = list_add_row(list, LV_SYMBOL_CALL, s_memo_peers[i].name);
                lv_obj_set_user_data(btn, (void *)(intptr_t)i);
                lv_obj_add_event_cb(btn, on_talkie_peer, LV_EVENT_CLICKED, NULL);
            }
            list_titles_static(list);
        }
        return;
    }
    // Session layout. The tick updates the status label IN PLACE: this layout
    // must never be rebuilt while recording (the held button would be
    // destroyed under the finger and its release event lost).
    add_title_wide(scr, s_talkie_peer.name);
    s_talkie_status_lbl = lv_label_create(scr);
    lv_label_set_text(s_talkie_status_lbl, T(STR_TALKIE_HOLD));
    muted(s_talkie_status_lbl);
    lv_obj_align(s_talkie_status_lbl, LV_ALIGN_CENTER, 0, -58);
    // Filled red circle, same record affordance as build_memo_record.
    lv_obj_t *ptt = make_round_btn(scr, "", 96, true, NULL);
    lv_obj_set_style_bg_color(ptt, lv_color_hex(0xE53935), 0);
    lv_obj_set_style_bg_color(ptt, lv_color_hex(0xB71C1C), LV_STATE_PRESSED);
    lv_obj_align(ptt, LV_ALIGN_CENTER, 0, 4);
    lv_obj_add_event_cb(ptt, on_talkie_press, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(ptt, on_talkie_release, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(ptt, on_talkie_release, LV_EVENT_PRESS_LOST, NULL);
    // Volume, now-playing pattern: s_np_vol so a web volume change moves it.
    lv_obj_t *vol = lv_slider_create(scr);
    lv_obj_set_width(vol, scr_w() - 60);
    lv_slider_set_range(vol, 0, audio_get_volume_limit());
    lv_slider_set_value(vol, audio_get_volume(), LV_ANIM_OFF);
    lv_obj_align(vol, LV_ALIGN_BOTTOM_MID, 12, -16);
    lv_obj_add_event_cb(vol, on_volume, LV_EVENT_VALUE_CHANGED, NULL);
    s_np_vol = vol;
    lv_obj_t *vicon = lv_label_create(scr);
    lv_label_set_text(vicon, LV_SYMBOL_VOLUME_MAX);
    lv_obj_align(vicon, LV_ALIGN_BOTTOM_LEFT, PAD_SIDE, -18);
}

static void on_open_sd(lv_event_t *e)        { (void)e; show(build_sd); }

// Favorites (B2) ------------------------------------------------------------

// The webradio with this stable id, or NULL if it was deleted from the list.
static const config_webradio_t *fav_radio_by_id(int id)
{
    const config_t *c = config_store_get();
    for (size_t i = 0; c && i < c->webradio_count; i++) {
        if (c->webradios[i].id == id) return &c->webradios[i];
    }
    return NULL;
}

// True when this favorite can play right now (radio still configured and
// Wi-Fi up, or SD file present). Used to grey the row; the tap handler
// re-checks and explains with a toast.
static bool fav_available(const config_favorite_t *f)
{
    if (f->type == 0) {
        return fav_radio_by_id(f->radio_id) != NULL && net_state() == NET_STATE_CONNECTED;
    }
    char path[16 + CFG_FAV_PATH_MAX];
    snprintf(path, sizeof(path), "/sdcard/%s", f->path);
    struct stat st;
    return source_sd_present() && stat(path, &st) == 0;
}

// Row tap: play the favorite. Parental gate here, at the user entry point,
// never inside ui_play (GATE PLACEMENT RULE). Missing content (radio id gone,
// SD file gone) refuses with a toast instead of a silent failure.
static void on_favorite_row(lv_event_t *e)
{
    if (listen_denied()) return;
    int i = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    const config_t *c = config_store_get();
    if (!c || i < 0 || (size_t)i >= c->favorite_count) return;
    const config_favorite_t *f = &c->favorites[i];
    if (f->type == 0) {
        const config_webradio_t *r = fav_radio_by_id(f->radio_id);
        if (!r) { toast(T(STR_FAV_MISSING)); return; }  // deleted from the radio list
        if (net_state() != NET_STATE_CONNECTED) { toast(T(STR_FAV_OFFLINE)); return; }
        s_play_ctx = PLAY_CTX_NONE;  // a single stream, no next/previous
        ui_play(false, r->url, r->name, 0);
        show(build_now_playing);
    } else {
        char path[16 + CFG_FAV_PATH_MAX];
        snprintf(path, sizeof(path), "/sdcard/%s", f->path);
        struct stat st;
        if (!source_sd_present() || stat(path, &st) != 0) { toast(T(STR_FAV_MISSING)); return; }
        const char *slash = strrchr(f->path, '/');
        s_play_ctx = PLAY_CTX_NONE;  // a single track, like the web remote's path play
        s_np_dur_override_ms = 0;
        ui_play(true, path, f->title[0] ? f->title : (slash ? slash + 1 : f->path), 0);
        show(build_now_playing);
    }
}

static void build_favorites(lv_obj_t *scr)
{
    add_back_button(scr);
    add_title_wide(scr, T(STR_FAVORITES));
    const config_t *c = config_store_get();
    if (!c || c->favorite_count == 0) {
        empty_state_label(scr, STR_NO_FAVORITES);
        return;
    }
    lv_obj_t *list = list_create(scr);
    lv_obj_set_size(list, scr_w(), scr_h() - 56);  // below the 44 px round back button (8+44)
    lv_obj_set_style_pad_bottom(list, MINI_CLEAR, 0);  // last row scrolls clear of the mini bar
    lv_obj_align(list, LV_ALIGN_BOTTOM_MID, 0, 0);
    for (size_t i = 0; i < c->favorite_count; i++) {
        const config_favorite_t *f = &c->favorites[i];
        const config_webradio_t *r = (f->type == 0) ? fav_radio_by_id(f->radio_id) : NULL;
        const char *slash = (f->type == 1) ? strrchr(f->path, '/') : NULL;
        const char *title = f->title[0] ? f->title
                          : (f->type == 0) ? (r ? r->name : "?")
                          : (slash ? slash + 1 : f->path);
        lv_obj_t *btn = list_add_row(list, (f->type == 0) ? LV_SYMBOL_AUDIO : LV_SYMBOL_SD_CARD, title);
        lv_obj_set_user_data(btn, (void *)(intptr_t)i);
        lv_obj_add_event_cb(btn, on_favorite_row, LV_EVENT_CLICKED, NULL);
        // Grey unavailable rows (deleted radio, offline radio, missing SD
        // file); they stay tappable so the tap can explain why (toast above).
        if (!fav_available(f)) {
            lv_obj_t *lbl = lv_obj_get_child(btn, -1);  // label is last child
            if (lbl) muted(lbl);
        }
    }
    list_titles_static(list);
}

static void on_open_favorites(lv_event_t *e) { (void)e; show(build_favorites); }
static void on_open_settings(lv_event_t *e)  { (void)e; show(build_settings); }

// A centered caption that wraps within the given width, so longer translations
// (e.g. French) do not run off the edge. Portrait uses the full screen width;
// landscape uses the column right of the QR. Always secondary text (muted),
// since it only explains the QR next to it. Returns the label for further
// styling if a caller needs it.
static lv_obj_t *qr_caption(lv_obj_t *scr, const char *text, lv_align_t align, int x, int y, int w)
{
    lv_obj_t *l = lv_label_create(scr);
    lv_obj_set_width(l, w);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(l, text);
    lv_obj_align(l, align, x, y);
    muted(l);
    return l;
}

// A home-screen tile: an lv_button with the "playful tiles" look (s_tile /
// s_tile_pr / s_tile_dis), absolutely positioned within scr. Vertical layout
// centers an icon (montserrat_28) above a label (bugne_font_14, wrapped);
// horizontal layout puts the icon at the left and a single LONG_DOT line to
// its right, both vertically centered. A short vertical tile (the landscape
// 3x2 mini-grid) cannot stack a 28 px icon plus two text lines, so it drops
// to a montserrat_20 icon pinned at the top and one LONG_DOT line at the
// bottom. The button padding is zeroed so these child alignments are exact
// (the default theme's button padding pushed the label into the icon).
static lv_obj_t *make_tile(lv_obj_t *scr, const char *icon, str_id_t label_id,
                            int x, int y, int w, int h, bool horizontal, lv_event_cb_t cb)
{
    lv_obj_t *b = lv_button_create(scr);
    lv_obj_set_size(b, w, h);
    lv_obj_align(b, LV_ALIGN_TOP_LEFT, x, y);
    lv_obj_set_style_pad_all(b, 0, 0);
    lv_obj_add_style(b, &s_tile, 0);
    lv_obj_add_style(b, &s_tile_pr, LV_STATE_PRESSED);
    lv_obj_add_style(b, &s_tile_dis, LV_STATE_DISABLED);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *icon_l = lv_label_create(b);
    lv_label_set_text(icon_l, icon);

    lv_obj_t *text_l = lv_label_create(b);
    lv_obj_set_style_text_font(text_l, &bugne_font_14, 0);
    lv_label_set_text(text_l, T(label_id));
    const int line_h = lv_font_get_line_height(&bugne_font_14);

    if (horizontal) {
        lv_obj_set_style_text_font(icon_l, &bugne_icons_28, 0);
        lv_obj_align(icon_l, LV_ALIGN_LEFT_MID, 12, 0);
        const int text_x = 46;  // 12 pad + ~30 icon glyph + 4 gap
        // w - text_x - 2: a portrait banner (~103 px) needs every pixel for
        // "Chrono" (~52 px at 14 px); the text is left-aligned, so the
        // smaller right margin changes nothing for shorter labels.
        lv_obj_set_size(text_l, w - text_x - 2, line_h);
        lv_obj_set_style_text_align(text_l, LV_TEXT_ALIGN_LEFT, 0);
        lv_label_set_long_mode(text_l, LV_LABEL_LONG_DOT);
        lv_obj_align(text_l, LV_ALIGN_LEFT_MID, text_x, 0);
    } else if (h / 2 < 2 * line_h && w >= 90) {
        // Short but wide (portrait big tiles with all five extras): icon
        // beside the text, a stacked layout would overlap them.
        lv_obj_set_style_text_font(icon_l, &bugne_icons_20, 0);
        lv_obj_align(icon_l, LV_ALIGN_LEFT_MID, 8, 0);
        const int text_x = 37;  // 8 pad + 25 px (the widest glyph, the tower) + 4 gap
        lv_obj_set_size(text_l, w - text_x - 2, line_h);
        lv_obj_set_style_text_align(text_l, LV_TEXT_ALIGN_LEFT, 0);
        lv_label_set_long_mode(text_l, LV_LABEL_LONG_DOT);
        lv_obj_align(text_l, LV_ALIGN_LEFT_MID, text_x, 0);
    } else if (h / 2 < 2 * line_h) {
        // Cramped: smaller icon pinned top, one LONG_DOT line pinned bottom.
        // w - 4: a 4-column landscape tile needs every pixel for "Podcasts".
        lv_obj_set_style_text_font(icon_l, &bugne_icons_20, 0);
        lv_obj_align(icon_l, LV_ALIGN_TOP_MID, 0, 5);
        lv_obj_set_size(text_l, w - 4, line_h);
        lv_obj_set_style_text_align(text_l, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_long_mode(text_l, LV_LABEL_LONG_DOT);
        lv_obj_align(text_l, LV_ALIGN_BOTTOM_MID, 0, -5);
    } else {
        lv_obj_set_style_text_font(icon_l, &bugne_icons_28, 0);
        lv_obj_align(icon_l, LV_ALIGN_TOP_MID, 0,
                     (h / 2 - lv_font_get_line_height(&bugne_icons_28)) / 2);
        lv_obj_set_width(text_l, w - 8);
        lv_obj_set_style_text_align(text_l, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_long_mode(text_l, LV_LABEL_LONG_WRAP);
        lv_obj_align(text_l, LV_ALIGN_BOTTOM_MID, 0, -4);
    }
    return b;
}

// Pick the home header form. The ONE place that decides, so the parts
// always switch together. Time not known: the big name. Time known: the
// block, with name + big date when idle, date + time and weather while
// something plays. Every text is set before its label shows, so nothing
// appears empty. Called at the end of build_home (a rebuild shows the right
// form at once) and at 1 Hz by tick_clock_labels: the playback edge, the
// first time sync and midnight need no rebuild.
static void home_header_sync(void)
{
    if (!s_home_title || !s_home_hdr || !s_home_hdr_top || !s_home_hdr_date ||
        !s_home_hdr_row || !s_home_hdr_time) return;
    const bool valid = time_valid();
    const bool playing = np_current() != NP_NONE;
    if (valid) {
        time_t nowt = time(NULL);
        struct tm tmv;
        localtime_r(&nowt, &tmv);
        char date[32];
        agenda_date_fmt_short(date, sizeof(date), tmv.tm_wday, tmv.tm_mday, tmv.tm_mon, lang_code());
        if (playing) {
            char buf[8];
            snprintf(buf, sizeof(buf), "%02d:%02d", tmv.tm_hour, tmv.tm_min);
            if (strcmp(lv_label_get_text(s_home_hdr_time), buf) != 0) {
                lv_label_set_text(s_home_hdr_time, buf);
            }
            if (strcmp(lv_label_get_text(s_home_hdr_top), date) != 0) {
                lv_label_set_text(s_home_hdr_top, date);
            }
            s_home_top_is_name = false;
        } else {
            // A flag, not a strcmp: LONG_DOT rewrites a long name in place,
            // so the label text would never compare equal again.
            if (!s_home_top_is_name) {
                lv_label_set_text(s_home_hdr_top, s_home_name);
                s_home_top_is_name = true;
            }
            if (strcmp(lv_label_get_text(s_home_hdr_date), date) != 0) {
                lv_label_set_text(s_home_hdr_date, date);
            }
        }
        lv_obj_set_hidden(s_home_hdr_date, playing);
        lv_obj_set_hidden(s_home_hdr_row, !playing);
    }
    lv_obj_set_hidden(s_home_title, valid);
    lv_obj_set_hidden(s_home_hdr, !valid);
}

static void build_home(lv_obj_t *scr)
{
    // Use the configured device name; fall back to the unique "Bugne <id>".
    char t[40];
    const config_t *hc = config_store_get();
    if (hc && hc->device_name[0]) {
        strlcpy(t, hc->device_name, sizeof(t));
    } else {
        snprintf(t, sizeof(t), "Bugne %s", board_device_id());
    }
    // add_title's default width (scr_w()-100) reserves equal room on both
    // sides for screens with a back button AND a gear/refresh icon. Home has
    // only the right-side gear, so reclaim the dead left margin: widen and
    // shift left to fill up to just before the gear (44 px wide, 8 px pad).
    // While a notification is held, a bell sits left of the gear and takes
    // 52 px (44 px button, 8 px gap) from the title and from the header.
    const int bell_w = s_notif_have ? 52 : 0;
    lv_obj_t *title = add_title(scr, t);
    lv_obj_set_width(title, scr_w() - 64 - bell_w);
    lv_obj_align(title, LV_ALIGN_TOP_MID, -24 - bell_w / 2, 8);
    s_home_title = title;
    strlcpy(s_home_name, t, sizeof(s_home_name));

    // Two-line header, shown instead of the title once the time is known.
    // Line 1 is small: the name, or the date while something plays. Line 2
    // is big: the date, or time | icon temperature while something plays
    // (the mini bar then covers the bottom clock card). home_header_sync
    // fills and picks the parts. With fresh agenda data the whole block is
    // the tap target to the agenda screen.
    // A stripped button: no accent layer, transparent until pressed. It ends
    // 12 px before the gear. It does not depend on the bottom clock, which
    // is only built when the network is up (SD playback works offline).
    lv_obj_t *hdr = lv_button_create(scr);
    lv_obj_remove_style_all(hdr);
    lv_obj_set_pos(hdr, 4, 8);
    lv_obj_set_size(hdr, scr_w() - 68 - bell_w, 44);
    lv_obj_set_style_pad_hor(hdr, 4, 0);
    lv_obj_set_style_radius(hdr, RADIUS_BTN, 0);
    lv_obj_set_flex_flow(hdr, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(hdr, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_scrollable(hdr, false);
    if (s_agenda_fresh) {
        lv_obj_add_style(hdr, &s_round_surface_pr, LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(hdr, LV_OPA_COVER, LV_STATE_PRESSED);
        lv_obj_add_event_cb(hdr, on_open_agenda, LV_EVENT_CLICKED, NULL);
    } else {
        lv_obj_set_clickable(hdr, false);
    }
    s_home_hdr_top = lv_label_create(hdr);
    lv_label_set_long_mode(s_home_hdr_top, LV_LABEL_LONG_DOT);
    lv_obj_set_size(s_home_hdr_top, LV_PCT(100), lv_font_get_line_height(&bugne_font_14));
    lv_label_set_text(s_home_hdr_top, "");
    muted(s_home_hdr_top);
    s_home_top_is_name = false;
    // The widest short date is 158 px at this size ("Mo., 30. Sept."), the
    // block has 164 px in portrait; LONG_DOT is only a belt.
    // Next to the bell the block is too narrow for that (112 px in
    // portrait): the date then uses the 14 px font. Decided from the width,
    // not by measuring the text: the date changes at midnight without a
    // rebuild.
    const bool date_small = scr_w() - 68 - bell_w - 8 < 158;
    s_home_hdr_date = lv_label_create(hdr);
    lv_obj_set_style_text_font(s_home_hdr_date, date_small ? &bugne_font_14 : &bugne_font_20, 0);
    lv_label_set_long_mode(s_home_hdr_date, LV_LABEL_LONG_DOT);
    lv_obj_set_size(s_home_hdr_date, LV_PCT(100), lv_font_get_line_height(&bugne_font_20));
    lv_label_set_text(s_home_hdr_date, "");
    lv_obj_t *hrow = lv_obj_create(hdr);
    s_home_hdr_row = hrow;
    lv_obj_remove_style_all(hrow);
    lv_obj_set_size(hrow, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(hrow, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(hrow, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(hrow, 6, 0);
    lv_obj_set_clickable(hrow, false);  // the tap goes to the block
    lv_obj_set_scrollable(hrow, false);
    s_home_hdr_time = lv_label_create(hrow);
    lv_obj_set_style_text_font(s_home_hdr_time, &bugne_font_20, 0);
    lv_label_set_text(s_home_hdr_time, "");
    if (s_agenda_fresh) {
        const char *glyph = agenda_cond_icon(s_agenda.cond);
        lv_obj_t *ic = NULL;
        lv_obj_t *sep = NULL;
        lv_obj_t *tl = NULL;
        if (glyph || s_agenda.temp[0]) {
            sep = lv_obj_create(hrow);
            lv_obj_remove_style_all(sep);
            lv_obj_set_size(sep, 2, 18);
            lv_obj_set_style_bg_color(sep, col_muted(), 0);
            lv_obj_set_style_bg_opa(sep, LV_OPA_50, 0);
            lv_obj_set_style_radius(sep, 1, 0);
            lv_obj_set_clickable(sep, false);
        }
        if (glyph) {
            ic = lv_label_create(hrow);
            lv_obj_set_style_text_font(ic, &bugne_icons_20, 0);
            lv_label_set_text(ic, glyph);
        }
        if (s_agenda.temp[0]) {
            tl = lv_label_create(hrow);
            lv_obj_set_style_text_font(tl, &bugne_font_20, 0);
            lv_label_set_text(tl, s_agenda.temp);
        }
        // Width rule: a long temperature ("-12,5 °C") does not fit next to
        // the icon in portrait. Measure with the widest time, drop the icon.
        // The row must still be visible here: flex skips hidden children.
        // home_header_sync, at the end of the build, does all the hiding.
        // Next to the notification bell even the temperature may not fit:
        // the weather then goes, the time stays.
        if (sep) {
            lv_label_set_text(s_home_hdr_time, "00:00");
            lv_obj_update_layout(hdr);
            if (ic && tl && lv_obj_get_width(hrow) > lv_obj_get_content_width(hdr)) {
                lv_obj_delete(ic);
                ic = NULL;
                lv_obj_update_layout(hdr);
            }
            if (lv_obj_get_width(hrow) > lv_obj_get_content_width(hdr)) {
                if (ic) lv_obj_delete(ic);
                if (tl) lv_obj_delete(tl);
                lv_obj_delete(sep);
            }
            lv_label_set_text(s_home_hdr_time, "");
        }
    }
    lv_obj_set_hidden(hdr, true);
    s_home_hdr = hdr;

    // Settings button (gear), top-right: round, matches the round transport
    // buttons look (s_round_surface).
    lv_obj_t *gear = make_round_btn(scr, LV_SYMBOL_SETTINGS, 44, false, on_open_settings);
    lv_obj_align(gear, LV_ALIGN_TOP_RIGHT, -8, 8);

    // Notification bell, only while one is held. tick_notif rebuilds home on
    // that edge.
    if (s_notif_have) {
        lv_obj_t *bell = make_round_btn(scr, LV_SYMBOL_BELL, 44, true, on_open_notif);
        lv_obj_align(bell, LV_ALIGN_TOP_RIGHT, -60, 8);
        lv_obj_align(podnew_dot(bell), LV_ALIGN_TOP_RIGHT, 2, -2);
    }

    // Tile grid: margins PAD_SIDE, gutter 10. The grid starts below the round
    // gear button (y 8, height 44, so its bottom edge is at 54) so no tile
    // ever underlaps it, and ends at scr_h()-MINI_CLEAR so the mini bar never
    // covers a tile. Tile sizes are picked per orientation/count to exactly
    // fill that band (tuned against on-device screenshots).
    const bool game_on = (hc && hc->ui.game == 1);
    const bool fav_on = (hc && hc->favorite_count > 0);  // Favorites tile only when some exist
    const bool tuner_on = (hc && hc->ui.tuner == 1);
    const bool chrono_on = (hc && hc->ui.timer == 1);
    const bool ls = scr_w() > scr_h();
    const int M = PAD_SIDE, G = 10, Y0 = 54;
    const int limit = scr_h() - MINI_CLEAR;
    lv_obj_t *wr, *pod, *lib, *sd, *game = NULL, *fav = NULL, *mem = NULL, *mus = NULL;

    // Extras beyond the 4 base tiles, in display order. Memos is always shown
    // (it greys out without SD like the other SD features), so nb is 1..7.
    const char *ex_icon[7];
    str_id_t ex_id[7];
    lv_event_cb_t ex_cb[7];
    lv_obj_t **ex_out[7];
    int nb = 0;
    if (ma_configured()) {  // Music Assistant: address and account token set
        ex_icon[nb] = LV_SYMBOL_PLAY; ex_id[nb] = STR_TILE_MA;
        ex_cb[nb] = on_open_ma; ex_out[nb] = &mus; nb++;
    }
    if (game_on) {
        ex_icon[nb] = BUGNE_SYM_CALC; ex_id[nb] = STR_TILE_GAME;
        ex_cb[nb] = on_open_game; ex_out[nb] = &game; nb++;
    }
    if (fav_on) {
        ex_icon[nb] = BUGNE_SYM_STAR; ex_id[nb] = STR_TILE_FAVORITES;
        ex_cb[nb] = on_open_favorites; ex_out[nb] = &fav; nb++;
    }
    if (tuner_on) {
        ex_icon[nb] = LV_SYMBOL_VOLUME_MID; ex_id[nb] = STR_TILE_TUNER;
        ex_cb[nb] = on_open_tuner; ex_out[nb] = NULL; nb++;
    }
    if (hc && hc->ha.url[0] && hc->ha.entity_id[0]) {
        ex_icon[nb] = LV_SYMBOL_POWER; ex_id[nb] = STR_TILE_LAMP;
        ex_cb[nb] = on_open_lamp; ex_out[nb] = NULL; nb++;
    }
    if (chrono_on) {  // never greyed: makes no sound until its timer rings
        ex_icon[nb] = BUGNE_SYM_CHRONO; ex_id[nb] = STR_TILE_CHRONO;
        ex_cb[nb] = on_open_chrono; ex_out[nb] = NULL; nb++;
    }
    ex_icon[nb] = LV_SYMBOL_ENVELOPE; ex_id[nb] = STR_TILE_MEMOS;
    ex_cb[nb] = on_open_memos; ex_out[nb] = &mem; nb++;

    if (!ls) {
        // Portrait: a 2x2 grid of vertical tiles plus banner rows below for
        // the extras, packed two per row in display order; a lone last extra
        // spans the full width. One banner row keeps the original 38 px
        // game-banner geometry; two shrink to 34 px each, three shrink further.
        const int rows = (nb + 1) / 2;  // nb is 1..7: one to four rows
        // Four rows (every extra enabled) squeeze further so the four base
        // tiles keep about the height they have with three.
        const int Gp = (rows >= 4) ? 4 : (rows >= 3) ? 6 : G;
        const int banner_h = (rows >= 4) ? 24 : (rows >= 3) ? 30 : (rows == 2) ? 34 : 38;
        const int w2 = (scr_w() - 2 * M - Gp) / 2;
        const int h2 = (limit - Y0 - (1 + rows) * Gp - rows * banner_h) / 2;
        wr = make_tile(scr, BUGNE_SYM_TOWER, STR_TILE_RADIOS, M, Y0, w2, h2, false, on_open_webradios);
        pod = make_tile(scr, LV_SYMBOL_LIST, STR_TILE_PODCASTS, M + w2 + Gp, Y0, w2, h2, false, on_open_podcasts);
        lib = make_tile(scr, LV_SYMBOL_AUDIO, STR_TILE_LIBRARY, M, Y0 + h2 + Gp, w2, h2, false, on_open_library);
        sd = make_tile(scr, LV_SYMBOL_SD_CARD, STR_TILE_SD, M + w2 + Gp, Y0 + h2 + Gp, w2, h2, false, on_open_sd);
        const int by = Y0 + 2 * (h2 + Gp);
        for (int i = 0; i < nb; i++) {
            const bool lone = (i == nb - 1) && (nb % 2 == 1);  // odd count: last row is full width
            const int bx = M + (i % 2) * (w2 + Gp);
            const int y = by + (i / 2) * (banner_h + Gp);
            lv_obj_t *b = make_tile(scr, ex_icon[i], ex_id[i], bx, y,
                                    lone ? 2 * w2 + Gp : w2, banner_h, true, ex_cb[i]);
            if (ex_out[i]) *ex_out[i] = b;
        }
    } else {
        // Landscape: a 3-column top row of vertical mini-tiles; row 2 holds
        // the SD card plus the extras. With 1 extra the pair is centered;
        // 2 extras fill the 3 columns; 3 switch row 2 to 4 narrower cells;
        // with 4 or 5 the memos tile is promoted to the top row and the grid
        // becomes 4x2 or 4 top / 5 bottom; with 6 the last two extras are
        // promoted and both rows hold 5 cells.
        const bool e4 = (nb >= 4);
        const bool e5 = (nb >= 5);
        const bool e6 = (nb >= 6);
        const int w3 = (scr_w() - 2 * M - 2 * G) / 3;
        const int G4 = 6;  // 4-column rows: a tighter gutter buys the labels ~3 px each
        const int w4 = (scr_w() - 2 * M - 3 * G4) / 4;
        const int w5 = (scr_w() - 2 * M - 4 * 6) / 5; // Use 6px gutter for 5 cells
        const int wt = e6 ? w5 : e4 ? w4 : w3;     // top-row cell width
        // Every extra at once (7): row 2 holds 6 cells, labels clip (accepted).
        const int w6 = (scr_w() - 2 * M - 5 * 4) / 6;
        const int w2b = (nb >= 7) ? w6 : e5 ? w5 : (nb >= 3) ? w4 : w3; // row-2 cell width
        const int GT = e6 ? 6 : e4 ? G4 : G;       // top-row gutter
        const int G2 = (nb >= 7) ? 4 : e5 ? 6 : (nb >= 3) ? G4 : G; // row-2 gutter
        const int h3 = (limit - Y0 - G) / 2;
        const int row2_off = (nb == 1) ? (w3 + G) / 2 : 0;  // centers a 2-tile row
        wr = make_tile(scr, BUGNE_SYM_TOWER, STR_TILE_RADIOS, M, Y0, wt, h3, false, on_open_webradios);
        pod = make_tile(scr, LV_SYMBOL_LIST, STR_TILE_PODCASTS, M + wt + GT, Y0, wt, h3, false, on_open_podcasts);
        lib = make_tile(scr, LV_SYMBOL_AUDIO, STR_TILE_LIBRARY, M + 2 * (wt + GT), Y0, wt, h3, false, on_open_library);
        const int n_top = e6 ? 2 : e4 ? 1 : 0;  // last extras promoted to the top row
        const int n_row2 = nb - n_top;
        for (int k = 0; k < n_top; k++) {  // memos (always the last extra) is among them
            const int i = n_row2 + k;
            lv_obj_t *b = make_tile(scr, ex_icon[i], ex_id[i],
                                    M + (3 + k) * (wt + GT), Y0, wt, h3, false, ex_cb[i]);
            if (ex_out[i]) *ex_out[i] = b;
        }
        sd = make_tile(scr, LV_SYMBOL_SD_CARD, STR_TILE_SD, M + row2_off, Y0 + h3 + G, w2b, h3, false, on_open_sd);
        int x5 = M + row2_off + w2b + G2;
        for (int i = 0; i < n_row2; i++) {
            lv_obj_t *b = make_tile(scr, ex_icon[i], ex_id[i], x5, Y0 + h3 + G, w2b, h3,
                                    false, ex_cb[i]);
            if (ex_out[i]) *ex_out[i] = b;
            x5 += w2b + G2;
        }
    }

    // Grey out web radios until Wi-Fi is connected (they only stream). Podcasts
    // stay enabled: downloaded episodes play offline, the episodes screen greys
    // the rest. The home screen is rebuilt when the connection state changes
    // (see sleep_timer_cb).
    bool q = parental_blocked();  // quiet hours or exhausted daily limit
    if (net_state() != NET_STATE_CONNECTED || q) lv_obj_add_state(wr, LV_STATE_DISABLED);
    if (q) {
        lv_obj_add_state(pod, LV_STATE_DISABLED);
        lv_obj_add_state(lib, LV_STATE_DISABLED);
        lv_obj_add_state(sd, LV_STATE_DISABLED);
        if (game) lv_obj_add_state(game, LV_STATE_DISABLED);
        if (fav) lv_obj_add_state(fav, LV_STATE_DISABLED);
        // The tuner tile stays enabled on purpose: it makes no sound.
    }
    if (mem && (q || !source_sd_present())) lv_obj_add_state(mem, LV_STATE_DISABLED);
    // Music Assistant only streams: greyed without Wi-Fi, like the web radios.
    if (mus && (q || net_state() != NET_STATE_CONNECTED)) lv_obj_add_state(mus, LV_STATE_DISABLED);
    // Discreet unread-memos alert: a small red dot on the memos tile. Computed
    // at build time only; the receive flag, the SD-presence edge and the memo
    // list actions all rebuild home (no per-tick directory scan).
    // Same dot on the Podcasts tile when an episode is new (podcast_new.h).
    if (pod && podnew_on() && hc) {
        bool any = false;
        for (size_t i = 0; !any && i < hc->podcast_count; i++) any = podcast_new_count(hc->podcasts[i].id) > 0;
        if (any) lv_obj_align(podnew_dot(pod), LV_ALIGN_TOP_RIGHT, -4, 4);
    }
    if (mem && source_sd_present() && memo_unread_count() > 0) {
        lv_obj_t *dot = lv_obj_create(mem);
        lv_obj_set_size(dot, 12, 12);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(dot, lv_color_hex(0xE53935), 0);  // notification red
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(dot, lv_color_white(), 0);    // ring: visible on any accent
        lv_obj_set_style_border_width(dot, 2, 0);
        lv_obj_set_style_pad_all(dot, 0, 0);
        lv_obj_align(dot, LV_ALIGN_TOP_RIGHT, -4, 4);
        lv_obj_set_clickable(dot, false);
        lv_obj_set_scrollable(dot, false);
    }
    if (net_state() != NET_STATE_CONNECTED) {
        lv_obj_t *hint = lv_label_create(scr);
        char h[48];
        snprintf(h, sizeof(h), LV_SYMBOL_WIFI " %s", T(STR_CONNECTING));
        lv_label_set_text(hint, h);
        muted(hint);
        lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -10);
    } else {
        // Wall clock, in the same free band as the offline hint above (the two
        // are mutually exclusive: this is only built once connected). Created
        // hidden; the 1 Hz tick in sleep_timer_cb sets its text and shows it
        // once a wall time is available and nothing is playing.
        // With fresh agenda data the clock sits in a clickable card with the
        // current weather (icon, time, temperature); a tap opens the agenda
        // screen. The card is 36 px high so it clears the snooze reminder
        // above it; the extended click area makes the tap target 44 px.
        if (s_agenda_fresh) {
            lv_obj_t *card = lv_button_create(scr);
            lv_obj_add_style(card, &s_round_surface, 0);
            lv_obj_add_style(card, &s_round_surface_pr, LV_STATE_PRESSED);
            lv_obj_set_size(card, LV_SIZE_CONTENT, 36);
            lv_obj_set_style_pad_hor(card, 14, 0);
            lv_obj_set_style_pad_ver(card, 0, 0);
            lv_obj_set_style_pad_column(card, 8, 0);
            lv_obj_set_flex_flow(card, LV_FLEX_FLOW_ROW);
            lv_obj_set_flex_align(card, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                                  LV_FLEX_ALIGN_CENTER);
            lv_obj_set_ext_click_area(card, 4);
            lv_obj_align(card, LV_ALIGN_BOTTOM_MID, 0, -MINI_BAR_GAP);
            lv_obj_add_event_cb(card, on_open_agenda, LV_EVENT_CLICKED, NULL);
            // Time on the left, weather (icon + temperature) grouped on the
            // right, a hairline between the two: with the temperature right
            // after the time the two numbers read as one.
            s_home_clock = lv_label_create(card);
            lv_obj_set_style_text_font(s_home_clock, &bugne_font_20, 0);
            lv_label_set_text(s_home_clock, "");
            const char *glyph = agenda_cond_icon(s_agenda.cond);
            if (glyph || s_agenda.temp[0]) {
                lv_obj_t *sep = lv_obj_create(card);
                lv_obj_remove_style_all(sep);
                lv_obj_set_size(sep, 2, 18);
                lv_obj_set_style_bg_color(sep, col_muted(), 0);
                lv_obj_set_style_bg_opa(sep, LV_OPA_50, 0);
                lv_obj_set_style_radius(sep, 1, 0);
                lv_obj_set_style_margin_hor(sep, 4, 0);
            }
            if (glyph) {
                lv_obj_t *ic = lv_label_create(card);
                lv_obj_set_style_text_font(ic, &bugne_icons_20, 0);
                lv_label_set_text(ic, glyph);
            }
            if (s_agenda.temp[0]) {
                lv_obj_t *tl = lv_label_create(card);
                lv_obj_set_style_text_font(tl, &bugne_font_20, 0);
                lv_label_set_text(tl, s_agenda.temp);
            }
            lv_obj_set_hidden(card, true);
            s_home_card = card;
        } else {
            s_home_clock = lv_label_create(scr);
            lv_obj_set_style_text_font(s_home_clock, &bugne_font_20, 0);
            lv_obj_align(s_home_clock, LV_ALIGN_BOTTOM_MID, 0, -(MINI_BAR_GAP + 12));
            lv_obj_set_hidden(s_home_clock, true);
        }
    }

    // When the alarm is snoozed, a muted reminder sits just above the clock.
    // Built only when nothing is playing (like the clock): the mini bar would
    // otherwise cover it. An edge-triggered rebuild (sleep_timer_cb) refreshes
    // this when the alarm state changes while home is shown.
    if (s_alarm_state == ALARM_SNOOZED && !audio_is_active()) {
        struct tm tmv;
        localtime_r(&s_alarm_snooze_until, &tmv);
        char sbuf[48];
        snprintf(sbuf, sizeof(sbuf), T(STR_SNOOZE_UNTIL_FMT), tmv.tm_hour, tmv.tm_min);
        lv_obj_t *sn = lv_label_create(scr);
        lv_label_set_text(sn, sbuf);
        muted(sn);
        lv_obj_align(sn, LV_ALIGN_BOTTOM_MID, 0, -(MINI_BAR_GAP + 12 + 26));
    }
    home_header_sync();
}

// Setup (provisioning) ----------------------------------------------------

// A QR code needs a white quiet zone to scan: on the stock dark UI (or a
// pastel light theme) a QR straight on the background does not scan. So this
// draws a fixed-white rounded card of `size` and renders the QR smaller
// inside it, centered, with a comfortable margin. White in both themes: the
// card ignores dark/accent on purpose. `size` is the same footprint callers
// already align, so no caller/layout changes were needed for this.
static lv_obj_t *make_qr(lv_obj_t *parent, const char *data, int size)
{
    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_set_size(card, size, size);
    lv_obj_set_style_bg_color(card, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(card, 0, 0);
    lv_obj_set_style_radius(card, 14, 0);
    lv_obj_set_style_pad_all(card, 0, 0);
    lv_obj_set_scrollable(card, false);

    const int margin = 10;  // quiet zone around the QR modules
    lv_obj_t *qr = lv_qrcode_create(card);
    lv_qrcode_set_size(qr, size - 2 * margin);
    lv_qrcode_set_dark_color(qr, lv_color_black());
    lv_qrcode_set_light_color(qr, lv_color_white());
    lv_qrcode_update(qr, data, strlen(data));
    lv_obj_center(qr);
    return card;
}

static void build_setup(lv_obj_t *scr)
{
    char head[48];
    snprintf(head, sizeof(head), T(STR_SETUP_HEADER_FMT), board_device_id());
    // Setup has no back button and no other icon at all (it is the very first
    // screen, before there is anywhere to go back to), so the title can use
    // the full width, centered.
    lv_obj_t *title = add_title(scr, head);
    lv_obj_set_width(title, scr_w() - 16);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 8);

    // Only the Wi-Fi QR is shown here: the config page lives at 192.168.4.1, which
    // is unreachable until the phone has joined the setup hotspot, and once joined
    // the captive portal opens the config page on its own. A second QR would just
    // confuse, so it is offered separately under Settings > Config page (QR).
    char wifi[160];
    snprintf(wifi, sizeof(wifi), "WIFI:S:Bugne-Setup-%s;T:WPA;P:%s;;",
             board_device_id(), board_ap_password());
    // Landscape: QR on the left, captions in a right-hand column (the portrait
    // vertical stack does not fit 240 px of height). The QR stays 150 px so it
    // remains easy to scan.
    const bool ls = scr_w() > scr_h();
    const int cw = ls ? 148 : scr_w() - 16;  // caption column width
    qr_caption(scr, T(STR_SCAN_JOIN_WIFI),
               ls ? LV_ALIGN_TOP_RIGHT : LV_ALIGN_TOP_MID, ls ? -8 : 0, 50, cw);
    lv_obj_t *qr1 = make_qr(scr, wifi, 150);
    if (ls) lv_obj_align(qr1, LV_ALIGN_LEFT_MID, 10, 0);
    else    lv_obj_align(qr1, LV_ALIGN_CENTER, 0, 18);  // nudged down to clear a 2-line caption
    qr_caption(scr, T(STR_CONFIG_AFTER_JOIN),
               ls ? LV_ALIGN_BOTTOM_RIGHT : LV_ALIGN_BOTTOM_MID,
               ls ? -8 : 0, ls ? -8 : -22, cw);
}

// Settings is a small menu of sub-screens.
static void on_settings_back(lv_event_t *e) { (void)e; show(build_settings); }

// Sub-screen: QR + URL to the config web page (mDNS host when connected, else the
// setup AP gateway).
static void build_settings_web(lv_obj_t *scr)
{
    add_back_cb(scr, on_settings_back);
    add_title_wide(scr, T(STR_CONFIG_PAGE));
    char url[40];
    if (net_state() == NET_STATE_CONNECTED) {
        char id[8];
        strlcpy(id, board_device_id(), sizeof(id));
        for (char *p = id; *p; p++) *p = (char)tolower((unsigned char)*p);
        snprintf(url, sizeof(url), "http://bugne-%s.local", id);
    } else {
        snprintf(url, sizeof(url), "http://192.168.4.1");
    }
    // The QR encodes the raw IP when known: phones open it without depending
    // on mDNS (.local names fail on some Android). The friendlier .local URL
    // stays as the displayed text below.
    char qurl[40];
    char qip[20];
    if (net_state() == NET_STATE_CONNECTED && net_ip(qip, sizeof(qip))) {
        snprintf(qurl, sizeof(qurl), "http://%s", qip);
    } else {
        strlcpy(qurl, url, sizeof(qurl));
    }
    // Landscape: QR left, caption/URL/IP in a right-hand column (see build_setup).
    const bool ls = scr_w() > scr_h();
    const int cw = ls ? 148 : scr_w() - 16;
    qr_caption(scr, T(STR_SCAN_CONFIG_PAGE),
               ls ? LV_ALIGN_TOP_RIGHT : LV_ALIGN_TOP_MID, ls ? -8 : 0, 50, cw);
    lv_obj_t *qr = make_qr(scr, qurl, 150);
    if (ls) lv_obj_align(qr, LV_ALIGN_LEFT_MID, 10, 0);
    else    lv_obj_align(qr, LV_ALIGN_CENTER, 0, 18);  // nudged down to clear a 2-line caption
    // The URL wraps in the narrow landscape column, so use a wrapping caption.
    qr_caption(scr, url, ls ? LV_ALIGN_TOP_RIGHT : LV_ALIGN_BOTTOM_MID,
               ls ? -8 : 0, ls ? 120 : -22, cw);

    // Also show the raw IP, in case mDNS (the .local name) is not resolvable.
    char ip[20];
    if (net_ip(ip, sizeof(ip))) {
        lv_obj_t *ipl = lv_label_create(scr);
        muted(ipl);
        char line[40];
        snprintf(line, sizeof(line), "IP: %s", ip);
        lv_label_set_text(ipl, line);
        if (ls) lv_obj_align(ipl, LV_ALIGN_BOTTOM_RIGHT, -8, -8);
        else    lv_obj_align(ipl, LV_ALIGN_BOTTOM_MID, 0, -4);
    }
}

// Sub-screen: QR to join the setup hotspot (only beaconing while in AP mode).
static void build_settings_ap(lv_obj_t *scr)
{
    add_back_cb(scr, on_settings_back);
    add_title_wide(scr, T(STR_SETUP_WIFI));
    char wifi[160];
    snprintf(wifi, sizeof(wifi), "WIFI:S:Bugne-Setup-%s;T:WPA;P:%s;;",
             board_device_id(), board_ap_password());
    // Landscape: QR left, captions in a right-hand column (see build_setup).
    const bool ls = scr_w() > scr_h();
    const int cw = ls ? 148 : scr_w() - 16;
    qr_caption(scr, T(STR_SCAN_HOTSPOT),
               ls ? LV_ALIGN_TOP_RIGHT : LV_ALIGN_TOP_MID, ls ? -8 : 0, 50, cw);
    lv_obj_t *qr = make_qr(scr, wifi, 150);
    if (ls) lv_obj_align(qr, LV_ALIGN_LEFT_MID, 10, 0);
    else    lv_obj_align(qr, LV_ALIGN_CENTER, 0, 18);  // nudged down to clear a 2-line caption
    if (net_state() != NET_STATE_PROVISIONING) {
        qr_caption(scr, T(STR_ACTIVE_DURING_SETUP),
                   ls ? LV_ALIGN_BOTTOM_RIGHT : LV_ALIGN_BOTTOM_MID,
                   ls ? -8 : 0, ls ? -8 : -20, cw);
    }
}

static void on_set_web(lv_event_t *e) { (void)e; show(build_settings_web); }
static void on_set_ap(lv_event_t *e)  { (void)e; show(build_settings_ap); }

// Flip portrait/landscape and persist. Only the config is written here: the
// sleep_timer_cb poll applies it within one tick (same path as a web-side
// change), rotating the display and rebuilding this screen. Safe to write
// flash from this callback: the LVGL task stack is internal RAM.
static void on_toggle_orientation(lv_event_t *e)
{
    (void)e;
    config_saved(config_store_set_orientation(s_landscape ? 0 : 1));
}

static void on_open_theme(lv_event_t *e) { (void)e; show(build_settings_theme); }

// Theme picker taps. Only the config is written here (same one-code-path rule
// as on_toggle_orientation): the sleep_timer_cb poll applies it within one
// tick, which is the instant live preview. Flash write is safe from the LVGL
// task. Each tap changes one of the two choices and keeps the other.
static void on_theme_mode(lv_event_t *e)
{
    config_saved(config_store_set_theme((int)(intptr_t)lv_event_get_user_data(e), s_accent_applied));
}

static void on_theme_accent(lv_event_t *e)
{
    config_saved(config_store_set_theme(s_dark_applied, (int)(intptr_t)lv_event_get_user_data(e)));
}

// Label helper: prefix with a checkmark when this choice is the active one.
static void theme_check_label(lv_obj_t *btn, str_id_t id, bool checked)
{
    lv_obj_t *l = lv_label_create(btn);
    char t[40];
    if (checked) snprintf(t, sizeof(t), LV_SYMBOL_OK " %s", T(id));
    else strlcpy(t, T(id), sizeof(t));
    lv_label_set_text(l, t);
    lv_obj_center(l);
}

// Sub-screen: dark/light mode row plus 5 accent color swatches, instant apply.
static void build_settings_theme(lv_obj_t *scr)
{
    add_back_cb(scr, on_settings_back);
    add_title_wide(scr, T(STR_THEME));
    const bool ls = scr_w() > scr_h();

    // Mode row: Light and Dark, styled as previews of themselves.
    static const str_id_t MODES[2] = { STR_THEME_LIGHT, STR_THEME_DARK };
    for (int m = 0; m < 2; m++) {
        lv_obj_t *b = lv_button_create(scr);
        lv_obj_set_size(b, 100, 50);
        lv_obj_align(b, LV_ALIGN_TOP_MID, m ? 55 : -55, 52);
        lv_obj_set_style_bg_color(b, m ? lv_color_hex(0x282b30) : lv_color_white(), 0);
        lv_obj_set_style_text_color(b, m ? lv_color_white() : lv_color_black(), 0);
        lv_obj_set_style_border_color(b, lv_palette_main(LV_PALETTE_GREY), 0);
        lv_obj_set_style_border_width(b, 1, 0);
        theme_check_label(b, MODES[m], s_dark_applied == m);
        lv_obj_add_event_cb(b, on_theme_mode, LV_EVENT_CLICKED, (void *)(intptr_t)m);
    }

    // Accent swatches: portrait 3+2 grid, landscape one row of 5.
    for (int i = 0; i < ACCENT_COUNT; i++) {
        int x, y;
        if (ls) { x = (i - 2) * 63; y = 130; }
        else    { x = (i < 3) ? (i - 1) * 72 : (i == 3) ? -36 : 36; y = 130 + (i / 3) * 64; }
        lv_obj_t *b = lv_button_create(scr);
        lv_obj_set_size(b, ls ? 60 : 68, 56);
        lv_obj_align(b, LV_ALIGN_TOP_MID, x, y);
        lv_obj_set_style_radius(b, 14, 0);  // rounder than the RADIUS_BTN default, a swatch not a button
        // Local styles beat the theme layer, so the swatch keeps its own color.
        // The active accent is marked with a thick white border (a checkmark
        // prefix would not fit the narrow swatch).
        lv_obj_set_style_bg_color(b, lv_palette_main(ACCENTS[i].primary), 0);
        lv_obj_set_style_text_color(b, lv_color_white(), 0);
        if (i == s_accent_applied) {
            lv_obj_set_style_border_color(b, lv_color_white(), 0);
            lv_obj_set_style_border_width(b, 3, 0);
        }
        lv_obj_t *l = lv_label_create(b);
        lv_label_set_text(l, T(ACCENTS[i].name));
        lv_obj_center(l);
        lv_obj_add_event_cb(b, on_theme_accent, LV_EVENT_CLICKED, (void *)(intptr_t)i);
    }
}

// ---- Listening-time screen (today's usage vs the parental daily limit) ----

// Format seconds as "1 h 24 min" / "45 min" (mirrors the web page's statsHM).
static void fmt_hm(char *buf, size_t size, int seconds)
{
    int m = (seconds + 30) / 60, h = m / 60;
    m %= 60;
    if (h > 0) snprintf(buf, size, "%d h %d min", h, m);
    else snprintf(buf, size, "%d min", m);
}

// Sub-screen: today's counted usage, plus a quota bar when the daily limit is
// enabled. Read-only (the limit itself is web-configured) and ungated: a child
// may check their remaining time. Without valid time usage_today(0) is 0,
// which is also what the counter accumulates then; no special case.
static void build_settings_usage(lv_obj_t *scr)
{
    add_back_cb(scr, on_settings_back);
    add_title_wide(scr, T(STR_LISTEN_TIME));
    const bool ls = scr_w() > scr_h();
    const config_t *c = config_store_get();
    const bool limited = c && c->daily_limit.enabled;
    int used = usage_today(date_today());
    char buf[64], hm[24];

    lv_obj_t *over = lv_label_create(scr);
    muted(over);
    lv_label_set_text(over, T(STR_TODAY));
    lv_obj_align(over, LV_ALIGN_TOP_MID, 0, ls ? 52 : 64);

    lv_obj_t *fig = lv_label_create(scr);
    lv_obj_set_style_text_font(fig, &bugne_font_20, 0);
    fmt_hm(hm, sizeof(hm), used);
    lv_label_set_text(fig, hm);
    lv_obj_align(fig, LV_ALIGN_TOP_MID, 0, ls ? 76 : 92);
    s_usage_fig = fig;

    if (limited) {
        const int limit_s = c->daily_limit.minutes * 60;
        lv_obj_t *bar = lv_bar_create(scr);
        lv_bar_set_range(bar, 0, limit_s);
        lv_bar_set_value(bar, used > limit_s ? limit_s : used, LV_ANIM_OFF);
        lv_obj_set_size(bar, scr_w() - 2 * PAD_SIDE - 32, 14);
        lv_obj_align(bar, LV_ALIGN_TOP_MID, 0, ls ? 122 : 150);
        s_usage_bar = bar;

        lv_obj_t *sub = lv_label_create(scr);
        char lim[24];
        fmt_hm(lim, sizeof(lim), limit_s);
        snprintf(buf, sizeof(buf), "%s / %s", hm, lim);
        lv_label_set_text(sub, buf);
        lv_obj_align(sub, LV_ALIGN_TOP_MID, 0, ls ? 146 : 176);
        s_usage_sub = sub;

        lv_obj_t *rem = lv_label_create(scr);
        muted(rem);
        int left = limit_s - used;
        fmt_hm(hm, sizeof(hm), left > 0 ? left : 0);
        snprintf(buf, sizeof(buf), T(STR_REMAINING_FMT), hm);
        lv_label_set_text(rem, buf);
        lv_obj_align(rem, LV_ALIGN_TOP_MID, 0, ls ? 172 : 204);
        s_usage_rem = rem;
    } else {
        s_usage_bar = NULL;
        s_usage_sub = NULL;
        s_usage_rem = NULL;
        lv_obj_t *off = lv_label_create(scr);
        muted(off);
        lv_label_set_text(off, T(STR_NO_LIMIT));
        lv_obj_align(off, LV_ALIGN_TOP_MID, 0, ls ? 130 : 160);
    }
}

static void on_open_usage(lv_event_t *e)
{
    (void)e;
    show(build_settings_usage);
}

// Agenda + weather (data pushed by Home Assistant, see agenda.h) ------------

// A bare layout box: no background, border or padding of its own.
static lv_obj_t *agenda_box(lv_obj_t *parent, lv_flex_flow_t flow)
{
    lv_obj_t *b = lv_obj_create(parent);
    lv_obj_remove_style_all(b);
    lv_obj_set_flex_flow(b, flow);
    lv_obj_set_flex_align(b, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_size(b, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    return b;
}

// Today's date in the UI language, from the device clock (not from Home
// Assistant: it must be right at midnight, between two pushes).
static void agenda_date_now(char *buf, size_t n)
{
    time_t nowt = time(NULL);
    struct tm tmv;
    localtime_r(&nowt, &tmv);
    agenda_date_fmt(buf, n, tmv.tm_wday, tmv.tm_mday, tmv.tm_mon, lang_code());
}

// Read-only and silent, so it is not gated by quiet hours or the daily limit
// (like the listening-time screen). Every string comes ready to display from
// Home Assistant; only the weather pictogram and the date line are made
// here. tick_agenda rebuilds the screen on a new push and leaves it when the
// data goes stale; tick_clock_labels keeps the date line current.
static void build_agenda(lv_obj_t *scr)
{
    add_back_button(scr);
    add_title_wide(scr, T(STR_AGENDA));
    const bool ls = scr_w() > scr_h();
    const agenda_t *a = &s_agenda;
    const bool show_data = s_agenda_fresh;
    int top = 60;
    if (time_valid()) {
        char date[48];
        agenda_date_now(date, sizeof(date));
        s_agenda_date = lv_label_create(scr);
        lv_obj_set_style_text_align(s_agenda_date, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_long_mode(s_agenda_date, LV_LABEL_LONG_DOT);
        lv_obj_set_size(s_agenda_date, scr_w() - 2 * PAD_SIDE, 18);
        lv_obj_set_pos(s_agenda_date, PAD_SIDE, 52);
        lv_label_set_text(s_agenda_date, date);
        top = 76;  // the content starts under the date line
    }
    int ev_x = PAD_SIDE, ev_y = top;

    if (show_data && (a->temp[0] || a->cond[0])) {
        lv_obj_t *wx = agenda_box(scr, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(wx, 4, 0);
        lv_obj_set_scrollable(wx, false);

        lv_obj_t *now = agenda_box(wx, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(now, 8, 0);
        const char *glyph = agenda_cond_icon(a->cond);
        if (glyph) {
            lv_obj_t *ic = lv_label_create(now);
            lv_obj_set_style_text_font(ic, &bugne_icons_28, 0);
            lv_label_set_text(ic, glyph);
        }
        if (a->temp[0]) {
            lv_obj_t *tl = lv_label_create(now);
            lv_obj_set_style_text_font(tl, &bugne_font_20, 0);
            lv_label_set_text(tl, a->temp);
        }

        // Minimum and maximum of the day: one line in portrait, two in the
        // narrow landscape column.
        char buf[2 * AGENDA_TEMP_MAX + 16];
        if (ls) {
            if (a->tmax[0]) {
                snprintf(buf, sizeof(buf), LV_SYMBOL_UP " %.15s", a->tmax);
                lv_obj_t *l = lv_label_create(wx);
                lv_label_set_text(l, buf);
                muted(l);
            }
            if (a->tmin[0]) {
                snprintf(buf, sizeof(buf), LV_SYMBOL_DOWN " %.15s", a->tmin);
                lv_obj_t *l = lv_label_create(wx);
                lv_label_set_text(l, buf);
                muted(l);
            }
        } else if (a->tmin[0] || a->tmax[0]) {
            int n = 0;
            buf[0] = '\0';
            if (a->tmin[0]) n = snprintf(buf, sizeof(buf), LV_SYMBOL_DOWN " %.15s", a->tmin);
            if (a->tmax[0]) {
                snprintf(buf + n, sizeof(buf) - n, "%s" LV_SYMBOL_UP " %.15s", n ? "   " : "", a->tmax);
            }
            lv_obj_t *l = lv_label_create(wx);
            lv_label_set_text(l, buf);
            muted(l);
        }

        if (ls) {
            const int col = 116;  // weather column on the left, events on the right
            lv_obj_set_width(wx, col);
            lv_obj_align(wx, LV_ALIGN_TOP_LEFT, PAD_SIDE, top + 8);
            ev_x = PAD_SIDE + col + 8;
        } else {
            lv_obj_set_width(wx, scr_w() - 2 * PAD_SIDE);
            lv_obj_align(wx, LV_ALIGN_TOP_MID, 0, top);
            ev_y = top + 66;
        }
    }

    // Events: "when" in muted text, "what" under it. The box scrolls if three
    // long titles do not fit. It stays above the mini bar when something plays.
    const int bottom = (np_current() == NP_NONE) ? 8 : MINI_CLEAR;
    lv_obj_t *ev = lv_obj_create(scr);
    lv_obj_remove_style_all(ev);
    lv_obj_set_flex_flow(ev, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_pos(ev, ev_x, ev_y);
    lv_obj_set_size(ev, scr_w() - ev_x - PAD_SIDE, scr_h() - ev_y - bottom);
    const int count = show_data ? a->count : 0;
    // "Nothing planned" only when a calendar was sent: a weather-only setup
    // has no event list at all.
    if (count == 0 && (!show_data || a->has_events)) {
        lv_obj_t *l = lv_label_create(ev);
        lv_obj_set_width(l, LV_PCT(100));
        lv_label_set_text(l, T(STR_AGENDA_EMPTY));
        muted(l);
        if (!ls) lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    }
    for (int i = 0; i < count && i < AGENDA_EVENTS_MAX; i++) {
        lv_obj_t *wl = lv_label_create(ev);
        lv_obj_set_width(wl, LV_PCT(100));
        lv_label_set_text(wl, a->ev[i].when);
        muted(wl);
        lv_obj_t *tl = lv_label_create(ev);
        lv_obj_set_width(tl, LV_PCT(100));
        lv_label_set_text(tl, a->ev[i].what);
        lv_obj_set_style_margin_bottom(tl, 10, 0);
    }
}

static void on_open_agenda(lv_event_t *e)
{
    (void)e;
    show(build_agenda);
}

// Notification from Home Assistant (see notif.h) -----------------------------

// True while the answer to the notification HELD is on its way. An answer
// still being sent for a notification that was replaced does not count: the
// new one must not show "sending" for something it never sent.
static bool notif_sending_now(void)
{
    return s_notif_sending && s_notif_send_gen == s_notif_gen;
}

// Buttons are dead and the "sending" line shows while an answer is on its
// way. In place, never a rebuild: this runs from a button's own event.
static void notif_sync_sending(void)
{
    const bool sending = notif_sending_now();
    for (int i = 0; i < NOTIF_ACTIONS_MAX; i++) {
        if (!s_notif_btn[i]) continue;
        if (sending) lv_obj_add_state(s_notif_btn[i], LV_STATE_DISABLED);
        else         lv_obj_remove_state(s_notif_btn[i], LV_STATE_DISABLED);
    }
    if (s_notif_status_lbl) lv_obj_set_hidden(s_notif_status_lbl, !sending);
}

// Drop the notification held. The generation bump makes the result of an
// answer still on its way a no-op.
static void notif_drop(void)
{
    s_notif_have = false;
    s_notif_gen++;
}

// Answer with action `i`, or just close a notification that has no action.
// The answer leaves on the ha_reply task; tick_notif reads the result. The
// notification stays until Home Assistant got the answer, so a failed send
// can be tried again.
static void notif_answer(int i)
{
    if (!s_notif_have || notif_sending_now()) return;
    if (s_notif.count == 0) {
        notif_drop();
        show(build_home);
        return;
    }
    if (i < 0 || i >= s_notif.count) return;
    // ha_reply_send refuses while the answer to a replaced notification is
    // still on its way: the toast says so and the buttons stay for a retry.
    char body[NOTIF_REPLY_MAX];
    if (notif_reply_json(body, sizeof(body), s_notif.id, s_notif.act[i].id) < 0 ||
        !ha_reply_send(s_notif.reply_url, body)) {
        toast(T(STR_NOTIF_FAIL));
        return;
    }
    ESP_LOGI(TAG, "notification: answer \"%s\" sent", s_notif.act[i].id);
    s_notif_sending = true;
    s_notif_send_gen = s_notif_gen;
    notif_sync_sending();
}

static void on_notif_action(lv_event_t *e)
{
    notif_answer((int)(intptr_t)lv_event_get_user_data(e));
}

// Read-only and silent, so not gated by quiet hours or the daily limit, like
// the agenda. Back keeps the notification (the bell stays on home).
// tick_notif re-shows this screen when the notification is replaced and
// leaves it when it is cleared.
static void build_notif(lv_obj_t *scr)
{
    add_back_button(scr);
    add_title_wide(scr, s_notif_have && s_notif.title[0] ? s_notif.title : T(STR_NOTIF));
    if (!s_notif_have) return;

    const bool ls = scr_w() > scr_h();
    const int top = 60;
    const int bottom = (np_current() == NP_NONE) ? 8 : MINI_CLEAR;
    lv_obj_t *col = lv_obj_create(scr);
    lv_obj_remove_style_all(col);
    lv_obj_set_pos(col, PAD_SIDE, top);
    lv_obj_set_size(col, scr_w() - 2 * PAD_SIDE, scr_h() - top - bottom);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(col, 8, 0);
    lv_obj_set_scrollable(col, false);

    // The message takes what the buttons leave and scrolls when it is long.
    lv_obj_t *box = lv_obj_create(col);
    lv_obj_remove_style_all(box);
    lv_obj_set_width(box, LV_PCT(100));
    lv_obj_set_flex_grow(box, 1);
    lv_obj_t *msg = lv_label_create(box);
    lv_label_set_long_mode(msg, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(msg, LV_PCT(100));
    lv_label_set_text(msg, s_notif.message);

    s_notif_status_lbl = lv_label_create(col);
    lv_obj_set_width(s_notif_status_lbl, LV_PCT(100));
    lv_obj_set_style_text_align(s_notif_status_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(s_notif_status_lbl, T(STR_NOTIF_SENDING));
    muted(s_notif_status_lbl);

    // Portrait: one button per line. Landscape: side by side, the height is
    // short there.
    lv_obj_t *row = lv_obj_create(col);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, ls ? LV_FLEX_FLOW_ROW : LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(row, 8, 0);
    lv_obj_set_style_pad_column(row, 8, 0);
    const int n = s_notif.count > 0 ? s_notif.count : 1;
    for (int i = 0; i < n && i < NOTIF_ACTIONS_MAX; i++) {
        lv_obj_t *b = lv_button_create(row);
        lv_obj_set_height(b, 44);
        if (ls) lv_obj_set_flex_grow(b, 1);
        else    lv_obj_set_width(b, LV_PCT(100));
        if (i > 0) {  // the second answer is the quiet one, like Cancel in a modal
            lv_obj_set_style_bg_color(b, col_surface(), 0);
            lv_obj_set_style_bg_color(b, col_surface_pr(), LV_STATE_PRESSED);
        }
        lv_obj_add_event_cb(b, on_notif_action, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_t *l = lv_label_create(b);
        lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
        lv_obj_set_width(l, LV_PCT(100));
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(l, s_notif.count > 0 ? s_notif.act[i].label : T(STR_NOTIF_OK));
        lv_obj_center(l);
        s_notif_btn[i] = b;
    }
    notif_sync_sending();
}

static void on_open_notif(lv_event_t *e)
{
    (void)e;
    show(build_notif);
}

// 1 Hz refresh of an open listening-time screen. A live web toggle of
// daily_limit.enabled changes the screen structure, so that edge re-shows the
// screen instead of patching widgets (same trick as tick_apply_config).
static void usage_screen_refresh(void)
{
    if (s_active_builder != build_settings_usage) {
        return;
    }
    const config_t *c = config_store_get();
    const bool limited = c && c->daily_limit.enabled;
    if (limited != (s_usage_bar != NULL)) {
        show(build_settings_usage);
        return;
    }
    int used = usage_today(date_today());
    char buf[64], hm[24];
    fmt_hm(hm, sizeof(hm), used);
    if (s_usage_fig && strcmp(lv_label_get_text(s_usage_fig), hm) != 0) {
        lv_label_set_text(s_usage_fig, hm);
    }
    if (!limited) {
        return;
    }
    const int limit_s = c->daily_limit.minutes * 60;
    if (s_usage_bar) {
        lv_bar_set_range(s_usage_bar, 0, limit_s);  // follows a live minutes change
        lv_bar_set_value(s_usage_bar, used > limit_s ? limit_s : used, LV_ANIM_OFF);
    }
    if (s_usage_sub) {
        char lim[24];
        fmt_hm(lim, sizeof(lim), limit_s);
        snprintf(buf, sizeof(buf), "%s / %s", hm, lim);
        if (strcmp(lv_label_get_text(s_usage_sub), buf) != 0) {
            lv_label_set_text(s_usage_sub, buf);
        }
    }
    if (s_usage_rem) {
        int left = limit_s - used;
        fmt_hm(hm, sizeof(hm), left > 0 ? left : 0);
        snprintf(buf, sizeof(buf), T(STR_REMAINING_FMT), hm);
        if (strcmp(lv_label_get_text(s_usage_rem), buf) != 0) {
            lv_label_set_text(s_usage_rem, buf);
        }
    }
}

// ---- Alarm ringing screen (stub Stop/Snooze; the engine chunk replaces them) ----

// Stop the alarm: end playback/beep and restore the user's volume. Guard for a
// nav-opened ringing screen while idle (state != RINGING): just go home.
static void on_alarm_stop(lv_event_t *e)
{
    (void)e;
    if (s_alarm_state == ALARM_RINGING) alarm_finish(false);
    else show(build_home);
}

// Snooze: schedule a +10 min re-fire before leaving (same idle guard).
static void on_alarm_snooze(lv_event_t *e)
{
    (void)e;
    if (s_alarm_state == ALARM_RINGING) alarm_finish(true);
    else show(build_home);
}

// What the active alarm (s_alarm_active_idx) is set to play, for the muted
// line under the clock: the configured radio's name (looked up by the stable
// id, not the array index), the chosen SD track's title, or the beep
// fallback name when unresolved.
static void alarm_source_text(char *buf, size_t sz)
{
    const config_t *c = config_store_get();
    if (!c) { strlcpy(buf, T(STR_ALARM_BEEP), sz); return; }
    const config_alarm_t *ca = &c->alarms[s_alarm_active_idx];
    if (ca->source == 0) {
        for (size_t i = 0; i < c->webradio_count; i++) {
            if (c->webradios[i].id == ca->radio_id) {
                strlcpy(buf, c->webradios[i].name, sz);
                return;
            }
        }
        strlcpy(buf, T(STR_ALARM_BEEP), sz);
    } else {
        strlcpy(buf, ca->sd_title[0] ? ca->sd_title : T(STR_ALARM_SD_UNSET), sz);
    }
}

// No back button: only Stop and Snooze may leave this screen, so a child
// mashing the glass cannot dismiss the alarm any other way. Portrait stacks
// bell/clock/source/Stop/Snooze; landscape splits clock+source on the left
// from Stop+Snooze on the right (screen too short to stack all five rows).
static void build_alarm_ringing(lv_obj_t *scr)
{
    const bool ls = scr_w() > scr_h();

    lv_obj_t *title = lv_label_create(scr);
    char tbuf[40];
    snprintf(tbuf, sizeof(tbuf), LV_SYMBOL_BELL " %s", T(STR_ALARM));
    lv_label_set_text(title, tbuf);
    lv_obj_set_width(title, scr_w() - 20);
    lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
    muted(title);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 14);

    lv_obj_t *clock = lv_label_create(scr);
    lv_obj_set_style_text_font(clock, &bugne_font_48, 0);
    time_t nowt = time(NULL);
    struct tm tmv;
    localtime_r(&nowt, &tmv);
    char cbuf[8];
    snprintf(cbuf, sizeof(cbuf), "%02d:%02d", tmv.tm_hour, tmv.tm_min);
    lv_label_set_text(clock, cbuf);
    s_alarm_time_lbl = clock;  // refreshed once a second by sleep_timer_cb

    char srcbuf[64];
    alarm_source_text(srcbuf, sizeof(srcbuf));
    lv_obj_t *src = lv_label_create(scr);
    // Wrap to a second line instead of truncating: French names run longer
    // (e.g. "Sonnerie integree") than the narrow landscape left column allows
    // on one line.
    lv_label_set_long_mode(src, LV_LABEL_LONG_WRAP);
    lv_obj_set_size(src, (ls ? scr_w() / 2 : scr_w()) - 2 * PAD_SIDE,
                    2 * lv_font_get_line_height(&bugne_font_14));
    lv_obj_set_style_text_align(src, LV_TEXT_ALIGN_CENTER, 0);
    muted(src);
    lv_label_set_text(src, srcbuf);
    s_alarm_src_lbl = src;  // engine switches it to STR_ALARM_BEEP on beep takeover

    lv_obj_t *stop = make_round_btn(scr, LV_SYMBOL_STOP, 76, true, on_alarm_stop);

    lv_obj_t *snooze = lv_button_create(scr);
    lv_obj_set_size(snooze, 130, 44);
    lv_obj_t *sl = lv_label_create(snooze);
    lv_label_set_text(sl, T(STR_ALARM_SNOOZE_BTN));
    lv_obj_center(sl);
    lv_obj_add_event_cb(snooze, on_alarm_snooze, LV_EVENT_CLICKED, NULL);

    if (ls) {
        // Two columns that must never intersect: "23:58" at 48 px is ~150 px
        // wide, so the clock (left, from x 12) ends by ~162 while the right
        // column (STOP and the pill, both centered on x = 3/4 of the width,
        // 240 on a 320 px panel) starts at 175 (the 130 px pill's left edge).
        lv_obj_align(clock,  LV_ALIGN_LEFT_MID, 12, -30);
        lv_obj_align(src,    LV_ALIGN_LEFT_MID, 12, 30);
        lv_obj_align(stop,   LV_ALIGN_CENTER, scr_w() / 4, -32);
        lv_obj_align(snooze, LV_ALIGN_CENTER, scr_w() / 4, 46);
    } else {
        // Vertical stack with explicit clearances: clock glyphs end by ~104,
        // the two source lines by ~136; the 76 px STOP (center y 190) spans
        // 152..228, so >= 16 px to the source above and 28 px to the pill
        // below (top edge 256).
        lv_obj_align(clock,  LV_ALIGN_TOP_MID, 0, 52);
        lv_obj_align(src,    LV_ALIGN_TOP_MID, 0, 108);
        lv_obj_align(stop,   LV_ALIGN_CENTER, 0, 30);
        lv_obj_align(snooze, LV_ALIGN_BOTTOM_MID, 0, -20);
    }
}

// Minimal sunrise-light screen (C1): big HH:MM on a pure black background.
// Local styles only (screen-lifetime), so there is nothing to refill in
// apply_theme. No buttons on purpose: any touch rides the normal wake path
// (exit_sleep) and the sunrise block in sleep_timer_cb cancels the ramp.
// Reuses s_alarm_time_lbl, so the 1 Hz tick keeps the clock current.
static void build_sunrise(lv_obj_t *scr)
{
    lv_obj_set_style_bg_color(scr, lv_color_black(), 0);
    lv_obj_t *clock = lv_label_create(scr);
    lv_obj_set_style_text_font(clock, &bugne_font_48, 0);
    lv_obj_set_style_text_color(clock, lv_color_white(), 0);
    time_t nowt = time(NULL);
    struct tm tmv;
    localtime_r(&nowt, &tmv);
    char cbuf[8];
    snprintf(cbuf, sizeof(cbuf), "%02d:%02d", tmv.tm_hour, tmv.tm_min);
    lv_label_set_text(clock, cbuf);
    lv_obj_center(clock);
    s_alarm_time_lbl = clock;  // refreshed once a second by sleep_timer_cb
}

// ---- Alarm settings screen ----

// A "card" row: a rounded SURFACE container (s_th_row, same look as a list
// row) laid out as a horizontal flex box. Not scrollable itself: the screen's
// content container is the one scrollable area.
static lv_obj_t *alarm_row(lv_obj_t *parent, lv_flex_align_t main_align)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_height(row, LV_SIZE_CONTENT);
    lv_obj_set_scrollable(row, false);
    lv_obj_add_style(row, &s_th_row, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, main_align, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 10, 0);
    return row;
}

// Recompute the muted summary line from the live widget states (not yet-saved
// config), so it reflects taps immediately: the time warning when the alarm is
// on but the clock never synced, else "HH:MM" plus the checked day letters.
static void alarm_status_refresh(void)
{
    if (!s_as_status_lbl) return;
    bool enabled = s_as_switch && lv_obj_has_state(s_as_switch, LV_STATE_CHECKED);
    char buf[64];
    if (enabled && !time_valid()) {
        strlcpy(buf, T(STR_TIME_NOT_SET), sizeof(buf));
    } else {
        int hour = s_as_hour_roller ? (int)lv_roller_get_selected(s_as_hour_roller) : 0;
        int min  = s_as_min_roller  ? (int)lv_roller_get_selected(s_as_min_roller)  : 0;
        const char *letters = T(STR_DAY_LETTERS);
        char days[8];
        int di = 0;
        for (int i = 0; i < 7 && di < 7; i++) {
            if (s_as_day_btn[i] && lv_obj_has_state(s_as_day_btn[i], LV_STATE_CHECKED)) {
                days[di++] = letters[i];
            }
        }
        days[di] = '\0';
        snprintf(buf, sizeof(buf), "%02d:%02d  %s", hour, min, days);
    }
    lv_label_set_text(s_as_status_lbl, buf);
}

// Shared save path for every control on this screen: read the live widget
// states into a config_alarm_t and persist it (config_store_set_alarm is the
// one write path, same as the web page). The pending sd_path/sd_title start as
// a copy of the stored alarm and are overwritten when a favorite pointing at
// an SD file is picked, so picking an SD favorite on the device re-aims the
// alarm; arbitrary SD browsing stays web-only.
static void alarm_settings_save(void)
{
    if (s_alarm_rebuild_pending) return;
    config_alarm_t a = config_store_get()->alarms[s_alarm_edit_idx];
    a.enabled = (s_as_switch && lv_obj_has_state(s_as_switch, LV_STATE_CHECKED)) ? 1 : 0;
    if (s_as_hour_roller) a.hour = (int)lv_roller_get_selected(s_as_hour_roller);
    if (s_as_min_roller)  a.minute = (int)lv_roller_get_selected(s_as_min_roller);
    int days = 0;
    for (int i = 0; i < 7; i++) {
        if (s_as_day_btn[i] && lv_obj_has_state(s_as_day_btn[i], LV_STATE_CHECKED)) days |= (1 << i);
    }
    a.days = days;
    a.source = s_as_src_mode;
    if (s_as_src_mode == 0) {
        a.radio_id = s_as_src_radio_id;
    } else {
        strlcpy(a.sd_path, s_as_src_path, sizeof(a.sd_path));
        strlcpy(a.sd_title, s_as_src_title, sizeof(a.sd_title));
    }
    if (s_as_vol_slider) a.volume = (int)lv_slider_get_value(s_as_vol_slider);
    if (!config_saved(config_store_set_alarm(s_alarm_edit_idx, &a))) {
        s_alarm_rebuild_pending = true;
        return;
    }
    alarm_status_refresh();
}

static void on_alarm_switch(lv_event_t *e) { (void)e; alarm_settings_save(); }
static void on_alarm_roller(lv_event_t *e) { (void)e; alarm_settings_save(); }
static void on_alarm_day(lv_event_t *e)    { (void)e; alarm_settings_save(); }
static void on_alarm_volume(lv_event_t *e) { (void)e; alarm_settings_save(); }

// Append one option line to the source dropdown store and record what picking
// it means. kind: AS_DD_*; ref: favorites[] or webradios[] index (unused for
// AS_DD_SD). Names are untrusted UTF-8 from the web: byte-truncate, then
// repair a sequence cut in half (UTF-8 truncation rule).
static void as_dd_add(int kind, int ref, const char *icon, const char *name)
{
    if (s_as_dd_n >= AS_DD_MAX) return;
    char label[AS_DD_NAME_MAX + 1];
    snprintf(label, sizeof(label), "%.*s", AS_DD_NAME_MAX, name);
    tags_utf8_trim_partial(label);
    size_t len = strlen(s_as_dd_opts);
    snprintf(s_as_dd_opts + len, AS_DD_OPTS_SIZE - len, "%s%s %s",
             s_as_dd_n ? "\n" : "", icon, label);
    s_as_dd_kind[s_as_dd_n] = (uint8_t)kind;
    s_as_dd_ref[s_as_dd_n] = ref;
    s_as_dd_n++;
}

static void on_alarm_src_dd(lv_event_t *e)
{
    lv_obj_t *dd = lv_event_get_target(e);
    int idx = (int)lv_dropdown_get_selected(dd);
    if (idx < 0 || idx >= s_as_dd_n) return;
    const config_t *c = config_store_get();
    if (!c) return;
    switch (s_as_dd_kind[idx]) {
    case AS_DD_FAV_RADIO:
        s_as_src_mode = 0;
        s_as_src_radio_id = c->favorites[s_as_dd_ref[idx]].radio_id;
        break;
    case AS_DD_FAV_SD: {
        const config_favorite_t *f = &c->favorites[s_as_dd_ref[idx]];
        s_as_src_mode = 1;
        strlcpy(s_as_src_path, f->path, sizeof(s_as_src_path));
        strlcpy(s_as_src_title, f->title, sizeof(s_as_src_title));
        break;
    }
    case AS_DD_SD:
        s_as_src_mode = 1;  // path/title stay as loaded at build time
        break;
    default:            // AS_DD_RADIO
        s_as_src_mode = 0;
        s_as_src_radio_id = c->webradios[s_as_dd_ref[idx]].id;
        break;
    }
    alarm_settings_save();
}

// Back from the single-alarm editor: return to the 3-alarm list, not straight
// to Settings (on_settings_back), so the list keeps reflecting the edit.
static void on_alarm_edit_back(lv_event_t *e) { (void)e; show(build_settings_alarm); }

// Scrollable single-alarm editor (s_alarm_edit_idx, set by the list row that
// opened it): enable switch, hour/minute rollers, 7 day chips, a source
// dropdown (favorites, then the chosen SD track, then the radios) and a
// volume slider, each writing config_store_set_alarm() on change (device UI
// and the web page share that one path; the alarm engine just reads it back).
static void build_alarm_edit(lv_obj_t *scr)
{
    s_alarm_rebuild_pending = false;
    add_back_cb(scr, on_alarm_edit_back);
    char title[24];
    snprintf(title, sizeof(title), T(STR_ALARM_N_FMT), s_alarm_edit_idx + 1);
    add_title_wide(scr, title);

    const config_t *c = config_store_get();
    const config_alarm_t *ca = &c->alarms[s_alarm_edit_idx];
    s_as_src_mode = ca->source;
    s_as_src_radio_id = ca->radio_id;
    strlcpy(s_as_src_path, ca->sd_path, sizeof(s_as_src_path));
    strlcpy(s_as_src_title, ca->sd_title, sizeof(s_as_src_title));

    lv_obj_t *content = lv_obj_create(scr);
    lv_obj_set_pos(content, 0, 52);
    lv_obj_set_size(content, scr_w(), scr_h() - 52);
    lv_obj_set_style_bg_opa(content, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(content, 0, 0);
    lv_obj_set_style_pad_hor(content, PAD_SIDE, 0);
    lv_obj_set_style_pad_top(content, 4, 0);
    lv_obj_set_style_pad_bottom(content, MINI_CLEAR, 0);
    lv_obj_set_style_pad_row(content, 10, 0);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);

    // Enable.
    lv_obj_t *row_en = alarm_row(content, LV_FLEX_ALIGN_SPACE_BETWEEN);
    lv_obj_t *en_lbl = lv_label_create(row_en);
    // Truncate rather than overlap the switch: the French label runs longer.
    lv_label_set_long_mode(en_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_height(en_lbl, lv_font_get_line_height(&bugne_font_14));
    lv_obj_set_flex_grow(en_lbl, 1);
    lv_label_set_text(en_lbl, T(STR_ALARM_ENABLED));
    lv_obj_t *sw = lv_switch_create(row_en);
    if (ca->enabled) lv_obj_add_state(sw, LV_STATE_CHECKED);
    lv_obj_add_event_cb(sw, on_alarm_switch, LV_EVENT_VALUE_CHANGED, NULL);
    s_as_switch = sw;

    // Time: hour/minute rollers with a colon between them.
    lv_obj_t *row_time = alarm_row(content, LV_FLEX_ALIGN_CENTER);
    char hbuf[100];
    int hp = 0;
    for (int h = 0; h < 24; h++) hp += snprintf(hbuf + hp, sizeof(hbuf) - hp, h ? "\n%02d" : "%02d", h);
    char mbuf[240];
    int mp = 0;
    for (int m = 0; m < 60; m++) mp += snprintf(mbuf + mp, sizeof(mbuf) - mp, m ? "\n%02d" : "%02d", m);

    lv_obj_t *hr = lv_roller_create(row_time);
    lv_obj_set_width(hr, 64);
    lv_roller_set_options(hr, hbuf, LV_ROLLER_MODE_NORMAL);
    lv_roller_set_visible_row_count(hr, 3);
    lv_roller_set_selected(hr, (uint32_t)ca->hour, LV_ANIM_OFF);
    lv_obj_add_event_cb(hr, on_alarm_roller, LV_EVENT_VALUE_CHANGED, NULL);
    s_as_hour_roller = hr;

    lv_obj_t *colon = lv_label_create(row_time);
    lv_label_set_text(colon, ":");

    lv_obj_t *mr = lv_roller_create(row_time);
    lv_obj_set_width(mr, 64);
    lv_roller_set_options(mr, mbuf, LV_ROLLER_MODE_NORMAL);
    lv_roller_set_visible_row_count(mr, 3);
    lv_roller_set_selected(mr, (uint32_t)ca->minute, LV_ANIM_OFF);
    lv_obj_add_event_cb(mr, on_alarm_roller, LV_EVENT_VALUE_CHANGED, NULL);
    s_as_min_roller = mr;

    // Days: 7 round checkable chips, Monday first.
    lv_obj_t *row_days = alarm_row(content, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row_days, 3, 0);
    const char *letters = T(STR_DAY_LETTERS);
    for (int i = 0; i < 7; i++) {
        lv_obj_t *chip = lv_button_create(row_days);
        lv_obj_set_size(chip, 28, 28);
        lv_obj_set_checkable(chip, true);
        lv_obj_add_style(chip, &s_round_surface, 0);
        lv_obj_add_style(chip, &s_round_surface_pr, LV_STATE_PRESSED);
        lv_obj_add_style(chip, &s_chip_ck, LV_STATE_CHECKED);
        if (ca->days & (1 << i)) lv_obj_add_state(chip, LV_STATE_CHECKED);
        lv_obj_t *cl = lv_label_create(chip);
        char ch[2] = { letters[i], '\0' };
        lv_label_set_text(cl, ch);
        lv_obj_center(cl);
        lv_obj_add_event_cb(chip, on_alarm_day, LV_EVENT_CLICKED, NULL);
        s_as_day_btn[i] = chip;
    }

    // Source: one dropdown listing the favorites first (starred from the
    // now-playing screens), then the alarm's chosen SD track, then every
    // configured radio. Picking an entry snapshots its content into the
    // alarm's existing fields (radio id or SD path/title): the alarm keeps
    // playing it even if the favorite is later edited or removed, and the web
    // page reads back exactly the same fields. No rebuild on pick (the old
    // OK-marked list needed one; a dropdown displays its own selection).
    lv_obj_t *src_lbl = lv_label_create(content);
    lv_label_set_text(src_lbl, T(STR_ALARM_SOURCE));
    muted(src_lbl);

    s_as_dd_n = 0;
    s_as_dd_opts[0] = '\0';
    int as_sel = -1;
    for (size_t i = 0; i < c->favorite_count; i++) {
        const config_favorite_t *f = &c->favorites[i];
        bool radio = (f->type == 0);
        const char *name = f->title[0] ? f->title : (radio ? "" : f->path);
        bool match = radio ? (ca->source == 0 && ca->radio_id == f->radio_id)
                           : (ca->source == 1 && strcmp(ca->sd_path, f->path) == 0);
        int at = s_as_dd_n;
        as_dd_add(radio ? AS_DD_FAV_RADIO : AS_DD_FAV_SD, (int)i,
                  radio ? LV_SYMBOL_AUDIO : LV_SYMBOL_SD_CARD, name);
        if (match && as_sel < 0) as_sel = at;
    }
    if (ca->sd_path[0]) {
        const char *name = ca->sd_title[0] ? ca->sd_title : T(STR_ALARM_SD_UNSET);
        int at = s_as_dd_n;
        as_dd_add(AS_DD_SD, 0, LV_SYMBOL_SD_CARD, name);
        if (ca->source == 1 && as_sel < 0) as_sel = at;
    }
    for (size_t i = 0; i < c->webradio_count; i++) {
        int at = s_as_dd_n;
        as_dd_add(AS_DD_RADIO, (int)i, LV_SYMBOL_AUDIO, c->webradios[i].name);
        if (ca->source == 0 && ca->radio_id == c->webradios[i].id && as_sel < 0) as_sel = at;
    }

    lv_obj_t *dd = lv_dropdown_create(content);
    lv_obj_set_width(dd, LV_PCT(100));
    if (s_as_dd_n == 0) {
        lv_dropdown_set_options(dd, T(STR_ALARM_NONE));
        lv_obj_add_state(dd, LV_STATE_DISABLED);
    } else {
        // Static options: s_as_dd_opts is a file-scope buffer that outlives any
        // screen; a rebuild overwrites it only after show() has swapped screens.
        lv_dropdown_set_options_static(dd, s_as_dd_opts);
        lv_dropdown_set_selected(dd, as_sel < 0 ? 0 : (uint32_t)as_sel);
        lv_obj_add_event_cb(dd, on_alarm_src_dd, LV_EVENT_VALUE_CHANGED, NULL);
    }

    // Volume.
    lv_obj_t *row_vol = alarm_row(content, LV_FLEX_ALIGN_SPACE_BETWEEN);
    lv_obj_t *vol_lbl = lv_label_create(row_vol);
    // Truncate rather than overlap the slider: the French label runs longer.
    lv_label_set_long_mode(vol_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_height(vol_lbl, lv_font_get_line_height(&bugne_font_14));
    lv_obj_set_flex_grow(vol_lbl, 1);
    lv_label_set_text(vol_lbl, T(STR_ALARM_VOLUME));
    lv_obj_t *vol = lv_slider_create(row_vol);
    lv_obj_set_width(vol, 90);
    lv_slider_set_range(vol, 5, audio_get_volume_limit());
    lv_slider_set_value(vol, ca->volume, LV_ANIM_OFF);
    lv_obj_add_event_cb(vol, on_alarm_volume, LV_EVENT_VALUE_CHANGED, NULL);
    s_as_vol_slider = vol;

    // Muted summary / warning, last.
    lv_obj_t *status = lv_label_create(content);
    lv_obj_set_width(status, LV_PCT(100));
    lv_obj_set_style_text_align(status, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(status, LV_LABEL_LONG_WRAP);
    muted(status);
    s_as_status_lbl = status;
    alarm_status_refresh();
}

static void on_alarm_row_click(lv_event_t *e)
{
    s_alarm_edit_idx = (int)(intptr_t)lv_event_get_user_data(e);
    show(build_alarm_edit);
}

// Debug-nav only: open alarm 1's editor directly so a remote screenshot can
// reach the source dropdown without simulating the two list taps (same trick
// as "game_play").
static void build_alarm_edit_nav(lv_obj_t *scr)
{
    s_alarm_edit_idx = 0;
    build_alarm_edit(scr);
}

// Alarm list: one card row per alarms[] entry (time, on/off, day letters),
// tapping opens build_alarm_edit bound to that index. This is the settings
// screen's entry point ("settings_alarm" in NAV_SCREENS / POST /api/debug/nav),
// unchanged from the single-alarm days of this screen.
static void build_settings_alarm(lv_obj_t *scr)
{
    add_back_cb(scr, on_settings_back);
    add_title_wide(scr, T(STR_ALARM));

    const config_t *c = config_store_get();

    lv_obj_t *content = lv_obj_create(scr);
    lv_obj_set_pos(content, 0, 52);
    lv_obj_set_size(content, scr_w(), scr_h() - 52);
    lv_obj_set_style_bg_opa(content, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(content, 0, 0);
    lv_obj_set_style_pad_hor(content, PAD_SIDE, 0);
    lv_obj_set_style_pad_top(content, 4, 0);
    lv_obj_set_style_pad_bottom(content, MINI_CLEAR, 0);
    lv_obj_set_style_pad_row(content, 10, 0);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);

    lv_obj_t *list = list_create(content);
    lv_obj_set_width(list, LV_PCT(100));
    lv_obj_set_height(list, LV_SIZE_CONTENT);
    lv_obj_set_scrollable(list, false);

    const char *letters = T(STR_DAY_LETTERS);
    for (int i = 0; i < CFG_MAX_ALARMS; i++) {
        const config_alarm_t *ca = &c->alarms[i];
        char name[24];
        snprintf(name, sizeof(name), T(STR_ALARM_N_FMT), i + 1);
        char label[64];
        if (!ca->enabled) {
            snprintf(label, sizeof(label), "%s  %02d:%02d  %s", name, ca->hour, ca->minute, T(STR_ALARM_OFF));
        } else {
            char days[8];
            int di = 0;
            for (int d = 0; d < 7 && di < 7; d++) {
                if (ca->days & (1 << d)) days[di++] = letters[d];
            }
            days[di] = '\0';
            snprintf(label, sizeof(label), "%s  %02d:%02d  %s", name, ca->hour, ca->minute, days);
        }
        lv_obj_t *btn = list_add_row(list, LV_SYMBOL_BELL, label);
        lv_obj_add_event_cb(btn, on_alarm_row_click, LV_EVENT_CLICKED, (void *)(intptr_t)i);
    }
}

static void on_open_settings_alarm(lv_event_t *e) { (void)e; show(build_settings_alarm); }

static uint16_t s_lamp_h = 0; // Hue (0-360)
static uint8_t s_lamp_v = 100; // Brightness (0-100)

static void send_lamp_color(void) {
    float h = s_lamp_h;
    float s = 1.0f;
    float v = s_lamp_v / 100.0f;
    float c = v * s;
    float x = c * (1 - fabs(fmod(h / 60.0, 2) - 1));
    float m = v - c;
    float rs = 0, gs = 0, bs = 0;
    if(h >= 0 && h < 60) { rs = c; gs = x; bs = 0; }
    else if(h >= 60 && h < 120) { rs = x; gs = c; bs = 0; }
    else if(h >= 120 && h < 180) { rs = 0; gs = c; bs = x; }
    else if(h >= 180 && h < 240) { rs = 0; gs = x; bs = c; }
    else if(h >= 240 && h < 300) { rs = x; gs = 0; bs = c; }
    else if(h >= 300 && h < 360) { rs = c; gs = 0; bs = x; }
    uint8_t r = (rs + m) * 255;
    uint8_t g = (gs + m) * 255;
    uint8_t b = (bs + m) * 255;
    uint8_t brightness = s_lamp_v * 2.55f;
    ha_client_set_light_color(r, g, b, brightness);
}

static void on_lamp_hue_changed(lv_event_t *e) {
    lv_obj_t *arc = lv_event_get_target(e);
    s_lamp_h = lv_arc_get_value(arc);
    send_lamp_color();
}

static void on_lamp_bri_changed(lv_event_t *e) {
    lv_obj_t *slider = lv_event_get_target(e);
    s_lamp_v = lv_slider_get_value(slider);
    send_lamp_color();
}

static void on_lamp_toggle(lv_event_t *e) {
    (void)e;
    ha_client_toggle_light();
}

static void build_lamp(lv_obj_t *scr);
static void on_open_lamp(lv_event_t *e) { (void)e; show(build_lamp); }

static void build_lamp(lv_obj_t *scr)
{
    add_back_button(scr);
    add_title(scr, T(STR_LAMP));

    // Hue Arc
    lv_obj_t *arc = lv_arc_create(scr);
    lv_obj_set_size(arc, 160, 160);
    lv_arc_set_rotation(arc, 135);
    lv_arc_set_bg_angles(arc, 0, 360);
    lv_arc_set_range(arc, 0, 360);
    lv_arc_set_value(arc, s_lamp_h);
    lv_obj_align(arc, LV_ALIGN_CENTER, 0, -10);
    lv_obj_add_event_cb(arc, on_lamp_hue_changed, LV_EVENT_VALUE_CHANGED, NULL);

    // Toggle button in the center
    lv_obj_t *btn_toggle = make_round_btn(scr, LV_SYMBOL_POWER, 64, true, on_lamp_toggle);
    lv_obj_align(btn_toggle, LV_ALIGN_CENTER, 0, -10);

    // Brightness Slider
    lv_obj_t *slider = lv_slider_create(scr);
    lv_obj_set_size(slider, 200, 15);
    lv_slider_set_range(slider, 1, 100);
    lv_slider_set_value(slider, s_lamp_v, LV_ANIM_OFF);
    lv_obj_align(slider, LV_ALIGN_BOTTOM_MID, 0, -30);
    lv_obj_add_event_cb(slider, on_lamp_bri_changed, LV_EVENT_VALUE_CHANGED, NULL);
}


// ---- Settings > Update: device-side GitHub OTA check/install ----

// State of the manual check/install flow, shown by build_settings_update.
// Written by the one-shot ghupd task below and read by upd_screen_refresh on
// the LVGL task: plain volatile words, like the other cross-task flags here.
typedef enum {
    UPD_IDLE,            // nothing since boot
    UPD_NEED_WIFI,       // tapped while offline (LVGL task only, no task spawned)
    UPD_NO_SERVICE,      // web_config not up: fn pointers NULL
    UPD_CHECKING,
    UPD_UPTODATE,
    UPD_AVAILABLE,
    UPD_CHECK_FAILED,
    UPD_INSTALLING,
    UPD_REBOOTING,       // installed; the task restarts the device momentarily
    UPD_INSTALL_FAILED,
    UPD_BUSY,            // another OTA (web page) holds the flash slot
} upd_state_t;

static volatile upd_state_t s_upd_state = UPD_IDLE;
static char s_upd_latest[32];      // version reported by the last check
static bool s_upd_badge;           // last known "update available" (menu dot)

// One-flight guard around the ghupd task (ha_client pattern): taps while busy
// are ignored, never queued. The task runs on an INTERNAL stack on purpose:
// web_config_gh_install writes flash, so a PSRAM stack would die when the
// flash cache maps out; 12 KB matches what these same handlers use on the
// httpd task (TLS handshake included).
static portMUX_TYPE s_upd_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_upd_busy;

// What the last check (manual or the daily auto-check) concluded. False when
// web_config never came up or no check ran yet (RAM-only cache).
static bool upd_cache_update(void)
{
    char latest[32];
    bool update = false;
    return s_ghota_status_fn && s_ghota_status_fn(latest, sizeof(latest), &update) && update;
}

static void upd_ota_task(void *arg)
{
    bool install = (bool)(intptr_t)arg;
    if (!install) {
        char latest[32] = "";
        bool update = false;
        esp_err_t err = s_ghota_check_fn ? s_ghota_check_fn(latest, sizeof(latest), &update)
                                         : ESP_ERR_INVALID_STATE;
        if (err != ESP_OK) {
            s_upd_state = UPD_CHECK_FAILED;
        } else {
            strlcpy(s_upd_latest, latest, sizeof(s_upd_latest));
            s_upd_state = update ? UPD_AVAILABLE : UPD_UPTODATE;
        }
    } else {
        esp_err_t err = s_ghota_install_fn ? s_ghota_install_fn() : ESP_ERR_INVALID_STATE;
        if (err == ESP_ERR_NOT_FINISHED) {
            s_upd_state = UPD_BUSY;
        } else if (err != ESP_OK) {
            s_upd_state = UPD_INSTALL_FAILED;
        } else {
            s_upd_state = UPD_REBOOTING;
            vTaskDelay(pdMS_TO_TICKS(1500));  // let the tick paint the status line
            esp_restart();
        }
    }
    portENTER_CRITICAL(&s_upd_lock);
    s_upd_busy = false;
    portEXIT_CRITICAL(&s_upd_lock);
    vTaskDelete(NULL);
}

static void upd_spawn(bool install)
{
    bool busy;
    portENTER_CRITICAL(&s_upd_lock);
    busy = s_upd_busy;
    if (!busy) s_upd_busy = true;
    portEXIT_CRITICAL(&s_upd_lock);
    if (busy) return;  // a check or install is already running: newest tap loses
    s_upd_state = install ? UPD_INSTALLING : UPD_CHECKING;
    if (xTaskCreate(upd_ota_task, "ghupd", 12288, (void *)(intptr_t)install, 4, NULL) != pdPASS) {
        // No task: report it as a failed action instead of a stuck "Checking".
        s_upd_busy = false;
        s_upd_state = install ? UPD_INSTALL_FAILED : UPD_CHECK_FAILED;
    }
}

static void on_upd_check(lv_event_t *e)
{
    (void)e;
    if (!s_ghota_check_fn) { s_upd_state = UPD_NO_SERVICE; return; }
    if (net_state() != NET_STATE_CONNECTED) { s_upd_state = UPD_NEED_WIFI; return; }
    upd_spawn(false);
}

static void on_upd_cancel(lv_event_t *e)
{
    (void)e;
    modal_close();
}

static void on_upd_confirm(lv_event_t *e)
{
    (void)e;
    modal_close();
    // Surface a changed situation instead of closing silently (Wi-Fi may have
    // dropped between "Install" and this tap).
    if (!s_ghota_install_fn) { s_upd_state = UPD_NO_SERVICE; return; }
    if (net_state() != NET_STATE_CONNECTED) { s_upd_state = UPD_NEED_WIFI; return; }
    upd_spawn(true);  // this screen stays up; the tick shows the progress states
}

// Confirmation modal ("Install version X?"), same structure as the podcast
// resume dialog: full-screen backdrop on the top layer, content card, and the
// explicit bugne_font_14 (top-layer widgets do not inherit screen fonts).
static void show_upd_modal(void)
{
    modal_close();
    lv_obj_t *backdrop = lv_obj_create(lv_layer_top());
    s_modal = backdrop;
    lv_obj_set_size(backdrop, scr_w(), scr_h());
    lv_obj_set_style_bg_color(backdrop, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(backdrop, LV_OPA_50, 0);
    lv_obj_set_style_border_width(backdrop, 0, 0);
    lv_obj_align(backdrop, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_clickable(backdrop, true);
    lv_obj_add_event_cb(backdrop, on_backdrop_clicked, LV_EVENT_CLICKED, NULL);

    lv_obj_t *modal = lv_obj_create(backdrop);
    lv_obj_set_width(modal, scr_w() - 40);
    lv_obj_set_height(modal, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(modal, col_surface(), 0);
    lv_obj_set_style_border_width(modal, 0, 0);
    lv_obj_set_style_radius(modal, RADIUS_BTN, 0);
    lv_obj_set_style_pad_all(modal, 16, 0);
    lv_obj_align(modal, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_scrollable(modal, false);
    lv_obj_set_flex_flow(modal, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(modal, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(modal, 12, 0);
    lv_obj_set_style_text_font(modal, &bugne_font_14, 0);

    char buf[64];
    snprintf(buf, sizeof(buf), T(STR_UPD_CONFIRM_FMT), s_upd_latest);
    lv_obj_t *title = lv_label_create(modal);
    lv_label_set_text(title, buf);
    lv_obj_set_style_text_font(title, &bugne_font_20, 0);
    lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(title, LV_PCT(100));

    lv_obj_t *body = lv_label_create(modal);
    lv_label_set_long_mode(body, LV_LABEL_LONG_WRAP);
    lv_label_set_text(body, T(STR_UPD_CONFIRM_BODY));
    muted(body);
    lv_obj_set_style_text_align(body, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(body, LV_PCT(100));

    lv_obj_t *ok = lv_button_create(modal);
    lv_obj_set_width(ok, LV_PCT(100));
    lv_obj_set_height(ok, 40);
    lv_obj_set_user_data(ok, backdrop);
    lv_obj_add_event_cb(ok, on_upd_confirm, LV_EVENT_CLICKED, NULL);
    lv_obj_t *ok_l = lv_label_create(ok);
    lv_label_set_text(ok_l, T(STR_UPD_INSTALL));
    lv_obj_center(ok_l);

    lv_obj_t *no = lv_button_create(modal);
    lv_obj_set_width(no, LV_PCT(100));
    lv_obj_set_height(no, 40);
    lv_obj_set_style_bg_color(no, col_surface(), 0);
    lv_obj_set_style_bg_color(no, col_surface_pr(), LV_STATE_PRESSED);
    lv_obj_set_user_data(no, backdrop);
    lv_obj_add_event_cb(no, on_upd_cancel, LV_EVENT_CLICKED, NULL);
    lv_obj_t *no_l = lv_label_create(no);
    lv_label_set_text(no_l, T(STR_CANCEL));
    lv_obj_center(no_l);
}

static void upd_screen_refresh(void);

static void on_upd_install_click(lv_event_t *e)
{
    (void)e;
    show_upd_modal();
}

// Update screen: current version, status line refreshed at 1 Hz by
// upd_screen_refresh, round Check button top-right (mirrors the back button,
// hence add_title not add_title_wide), and an Install button that only shows
// once a check found something.
static void build_settings_update(lv_obj_t *scr)
{
    add_back_cb(scr, on_settings_back);
    add_title(scr, T(STR_UPDATE));
    lv_obj_t *chk = make_round_btn(scr, LV_SYMBOL_REFRESH, 44, true, on_upd_check);
    lv_obj_align(chk, LV_ALIGN_TOP_RIGHT, -8, 8);
    s_upd_check_btn = chk;

    char buf[64];
    snprintf(buf, sizeof(buf), T(STR_UPD_CURRENT_FMT), esp_app_get_description()->version);
    lv_obj_t *ver = lv_label_create(scr);
    lv_label_set_long_mode(ver, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(ver, scr_w() - 40);
    lv_obj_set_style_text_align(ver, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(ver, buf);
    lv_obj_align(ver, LV_ALIGN_TOP_MID, 0, 76);

    lv_obj_t *st = lv_label_create(scr);
    lv_label_set_long_mode(st, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(st, scr_w() - 40);
    lv_obj_set_style_text_align(st, LV_TEXT_ALIGN_CENTER, 0);
    muted(st);
    lv_obj_align(st, LV_ALIGN_TOP_MID, 0, 106);
    s_upd_status_lbl = st;

    lv_obj_t *inst = lv_button_create(scr);
    lv_obj_set_size(inst, 190, 44);
    lv_obj_align(inst, LV_ALIGN_TOP_MID, 0, 160);
    lv_obj_set_hidden(inst, true);  // shown when a check finds one
    lv_obj_add_event_cb(inst, on_upd_install_click, LV_EVENT_CLICKED, NULL);
    lv_obj_t *il = lv_label_create(inst);
    lv_label_set_text(il, T(STR_UPD_INSTALL));
    lv_obj_center(il);
    s_upd_install_btn = inst;

    upd_screen_refresh();  // paint the state we may already be in
}

// 1 Hz refresh of an open update screen: status text per state plus the
// enable/visibility of the two buttons, all patched IN PLACE (the state
// machine lives outside any widget, so nothing needs a rebuild). Also drives
// the settings-menu red dot: re-read the check cache every tick and rebuild
// build_settings on the edge (same trick as tick_favorites). Position in the
// tick list not load-bearing.
static void upd_screen_refresh(void)
{
    bool badge = upd_cache_update();
    if (badge != s_upd_badge) {
        s_upd_badge = badge;
        if (s_active_builder == build_settings) {
            show(build_settings);
            return;
        }
    }

    if (s_active_builder != build_settings_update || !s_upd_status_lbl) return;

    static char txt[80];
    switch (s_upd_state) {
    case UPD_IDLE:           strlcpy(txt, T(STR_UPD_HINT), sizeof(txt)); break;
    case UPD_NEED_WIFI:      strlcpy(txt, T(STR_UPD_NEED_WIFI), sizeof(txt)); break;
    case UPD_NO_SERVICE:     strlcpy(txt, T(STR_UPD_UNAVAILABLE), sizeof(txt)); break;
    case UPD_CHECKING:       strlcpy(txt, T(STR_UPD_CHECKING), sizeof(txt)); break;
    case UPD_UPTODATE:       strlcpy(txt, T(STR_UPD_UPTODATE), sizeof(txt)); break;
    case UPD_AVAILABLE:      snprintf(txt, sizeof(txt), T(STR_UPD_AVAIL_FMT), s_upd_latest); break;
    case UPD_CHECK_FAILED:   strlcpy(txt, T(STR_UPD_FAILED), sizeof(txt)); break;
    case UPD_INSTALLING:     strlcpy(txt, T(STR_UPD_INSTALLING), sizeof(txt)); break;
    case UPD_REBOOTING:      strlcpy(txt, T(STR_UPD_REBOOTING), sizeof(txt)); break;
    case UPD_INSTALL_FAILED: strlcpy(txt, T(STR_UPD_INSTALL_FAILED), sizeof(txt)); break;
    case UPD_BUSY:           strlcpy(txt, T(STR_UPD_BUSY), sizeof(txt)); break;
    }
    if (strcmp(lv_label_get_text(s_upd_status_lbl), txt) != 0) {
        lv_label_set_text(s_upd_status_lbl, txt);
    }

    bool busy = (s_upd_state == UPD_CHECKING || s_upd_state == UPD_INSTALLING ||
                 s_upd_state == UPD_REBOOTING);
    if (s_upd_check_btn) {
        if (busy) lv_obj_add_state(s_upd_check_btn, LV_STATE_DISABLED);
        else lv_obj_remove_state(s_upd_check_btn, LV_STATE_DISABLED);
    }
    if (s_upd_install_btn) {
        if (s_upd_state == UPD_AVAILABLE) lv_obj_set_hidden(s_upd_install_btn, false);
        else lv_obj_set_hidden(s_upd_install_btn, true);
    }
}

static void on_open_update(lv_event_t *e) { (void)e; show(build_settings_update); }

static void build_settings(lv_obj_t *scr)
{
    add_back_button(scr);
    add_title_wide(scr, T(STR_SETTINGS));
    // A scrolling card list, like the other list screens: 7 entries no longer
    // fit the band above the mini bar as buttons of a usable size (they had
    // shrunk to 28 px as rows were added), while list rows keep the 44 px tap
    // target and the full labels in both orientations.
    static const struct { const char *icon; str_id_t id; lv_event_cb_t cb; } ROWS[] = {
        { LV_SYMBOL_WIFI,     STR_CONFIG_PAGE_QR,   on_set_web },
        { LV_SYMBOL_WIFI,     STR_SETUP_HOTSPOT_QR, on_set_ap },
        { LV_SYMBOL_BELL,     STR_ALARM,            on_open_settings_alarm },
        { LV_SYMBOL_TINT,     STR_THEME,            on_open_theme },
        { LV_SYMBOL_LOOP,     STR_ORIENTATION,      on_toggle_orientation },
        { LV_SYMBOL_BARS,     STR_LISTEN_TIME,      on_open_usage },
        { LV_SYMBOL_DOWNLOAD, STR_UPDATE,           on_open_update },
    };
    lv_obj_t *list = list_create(scr);
    lv_obj_set_size(list, scr_w(), scr_h() - 56);  // below the 44 px round back button (8+44)
    lv_obj_set_style_pad_bottom(list, MINI_CLEAR, 0);  // last row scrolls clear of the floating mini bar
    lv_obj_align(list, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_t *upd_row = NULL;
    for (size_t i = 0; i < sizeof(ROWS) / sizeof(ROWS[0]); i++) {
        lv_obj_t *btn = list_add_row(list, ROWS[i].icon, T(ROWS[i].id));
        lv_obj_add_event_cb(btn, ROWS[i].cb, LV_EVENT_CLICKED, NULL);
        if (ROWS[i].cb == on_open_update) upd_row = btn;
    }
    list_titles_static(list);  // before the dot below: it expects the label last
    // Red dot when the last GitHub check (manual or daily auto-check) already
    // knows about an update; refreshed by the tick edge in upd_screen_refresh.
    s_upd_badge = upd_cache_update();
    if (s_upd_badge && upd_row) {
        lv_obj_t *dot = lv_obj_create(upd_row);
        lv_obj_set_ignore_layout(dot, true);  // list rows are flex rows
        lv_obj_set_size(dot, 12, 12);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(dot, lv_color_hex(0xE53935), 0);  // notification red
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(dot, lv_color_white(), 0);    // ring: visible on any surface
        lv_obj_set_style_border_width(dot, 2, 0);
        lv_obj_set_style_pad_all(dot, 0, 0);
        lv_obj_align(dot, LV_ALIGN_RIGHT_MID, -4, 0);
        lv_obj_set_clickable(dot, false);
        lv_obj_set_scrollable(dot, false);
    }
}

// ---- Toast (brief top-layer message, survives screen changes) ----

static void toast_del_cb(lv_timer_t *t)
{
    lv_obj_delete((lv_obj_t *)lv_timer_get_user_data(t));
}

// Show a short auto-dismissing message above the mini bar. For cues that have
// no natural screen to live on (e.g. end of a list after navigating away).
static void toast_for(const char *text, uint32_t ms)
{
    lv_obj_t *box = lv_obj_create(lv_layer_top());
    lv_obj_set_style_text_font(box, &bugne_font_14, 0);  // top layer: set it here
    lv_obj_set_style_radius(box, RADIUS_TOAST, 0);
    lv_obj_set_style_bg_color(box, col_surface(), 0);
    lv_obj_set_style_border_width(box, 0, 0);
    lv_obj_set_style_pad_ver(box, 12, 0);
    lv_obj_set_style_pad_hor(box, 14, 0);
    lv_obj_set_size(box, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_max_width(box, scr_w() - 20, 0);
    lv_obj_align(box, LV_ALIGN_BOTTOM_MID, 0, -MINI_CLEAR);  // clear of the mini bar
    lv_obj_set_scrollable(box, false);
    lv_obj_t *l = lv_label_create(box);
    lv_obj_set_style_max_width(l, scr_w() - 48, 0);  // long text wraps inside the box
    lv_label_set_text(l, text);
    lv_obj_center(l);
    lv_timer_t *t = lv_timer_create(toast_del_cb, ms, box);
    lv_timer_set_repeat_count(t, 1);  // LVGL deletes the timer after one run
}

static void toast(const char *text)
{
    toast_for(text, 3000);
}

// ---- Now-playing mini bar (persistent across screens) ----


// What is currently playing. Sendspin wins if engaged; otherwise any open local
// source (the audio layer is open between audio_open/close).
static np_source_t np_current(void)
{
    // A memo playing/previewing stays out of the mini bar and the home clock
    // logic: it is a seconds-long message tied to its own screen, and the
    // s_now_* metadata still describes the previous source.
    if (audio_arbiter_active() == AUDIO_SOURCE_MEMO) return NP_NONE;
    if (audio_arbiter_active() == AUDIO_SOURCE_TONE) return NP_NONE;  // owned by its own screen
    np_source_t real = source_sendspin_session_active() ? NP_SENDSPIN
                     : audio_is_active() ? NP_LOCAL : NP_NONE;
    if (s_user_stopped) {
        // Keep reporting "nothing playing" until the source has finished tearing
        // down, then re-arm so the next playback shows the bar normally.
        if (real == NP_NONE) s_user_stopped = false;
        return NP_NONE;
    }
    return real;
}

static bool np_is_paused(np_source_t np)
{
    return (np == NP_SENDSPIN) ? !source_sendspin_active() : audio_is_paused();
}

static void np_fill_title(np_source_t np, char *buf, size_t size)
{
    if (np == NP_SENDSPIN) {
        ss_fill_title(buf, size);
    } else {
        // Prefer the SD tag title when known; else the file name / episode title.
        strlcpy(buf, s_meta_title[0] ? s_meta_title : s_now_title, size);
    }
}

static void on_mini_pause(lv_event_t *e)
{
    (void)e;
    if (source_sendspin_session_active()) {
        if (!source_sendspin_active() && revision_denied()) return;  // resume = new listening
        source_sendspin_command(source_sendspin_active() ? SENDSPIN_CMD_PAUSE : SENDSPIN_CMD_PLAY);
    } else {
        if (generated_source_active()) return;
        if (audio_is_paused() && revision_denied()) return;
        bool paused = !audio_is_paused();
        audio_set_paused(paused);
        if (paused) {
            podcast_resume_save_current_position();
        }
    }
}

// Tapping the bar opens the relevant full now-playing screen.
static void on_mini_open(lv_event_t *e)
{
    (void)e;
    if (source_sendspin_session_active()) show(build_sendspin_playing);
    else if (audio_is_active()) show(build_now_playing);
}

static void create_mini_bar(void)
{
    // Floating rounded accent card. ALL its geometry lives here: rotation and
    // theme switches delete + recreate it (sleep_timer_cb), the latter because
    // the accent bg below is a local style that report_style_change cannot
    // refresh.
    s_mini = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_mini, scr_w() - 2 * MINI_BAR_GAP, MINI_BAR_H);
    lv_obj_align(s_mini, LV_ALIGN_BOTTOM_MID, 0, -MINI_BAR_GAP);
    // The top layer is not covered by show()'s screen font, so set it here or the
    // mini-bar title would fall back to ASCII-only Montserrat (no accents).
    lv_obj_set_style_text_font(s_mini, &bugne_font_14, 0);
    lv_obj_set_style_pad_all(s_mini, 0, 0);  // children place themselves
    lv_obj_set_style_radius(s_mini, RADIUS_BAR, 0);
    lv_obj_set_style_bg_color(s_mini, col_accent(), 0);
    lv_obj_set_style_border_width(s_mini, 0, 0);
    lv_obj_set_scrollable(s_mini, false);
    lv_obj_set_hidden(s_mini, true);
    lv_obj_set_clickable(s_mini, true);
    lv_obj_add_event_cb(s_mini, on_mini_open, LV_EVENT_CLICKED, NULL);

    s_mini_title = lv_label_create(s_mini);
    lv_label_set_long_mode(s_mini_title, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_color(s_mini_title, lv_color_white(), 0);
    // Bar width minus left pad (14), pause button (40 + 8 right pad) and a gap.
    lv_obj_set_width(s_mini_title, scr_w() - 2 * MINI_BAR_GAP - 14 - 48 - 8);
    lv_obj_align(s_mini_title, LV_ALIGN_LEFT_MID, 14, 0);

    // Round translucent pause button: white at 25% opa over the accent works
    // on all five accents; a press deepens it for feedback.
    lv_obj_t *pb = lv_button_create(s_mini);
    lv_obj_set_size(pb, 40, 40);
    lv_obj_align(pb, LV_ALIGN_RIGHT_MID, -8, 0);
    lv_obj_set_style_radius(pb, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(pb, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(pb, 64, 0);  // 25%
    lv_obj_set_style_bg_color(pb, lv_color_white(), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(pb, LV_OPA_40, LV_STATE_PRESSED);
    lv_obj_set_style_text_color(pb, lv_color_white(), 0);
    s_mini_pause = lv_label_create(pb);
    lv_obj_center(s_mini_pause);
    lv_obj_add_event_cb(pb, on_mini_pause, LV_EVENT_CLICKED, NULL);
}

// Show/hide and refresh the mini bar. Hidden on the full now-playing screens.
static void mini_bar_update(void)
{
    if (!s_mini) return;
    np_source_t np = np_current();
    bool on_np = (s_active_builder == build_now_playing ||
                  s_active_builder == build_sendspin_playing ||
                  s_active_builder == build_lyrics_demo ||
                  s_active_builder == build_alarm_ringing ||
                  s_active_builder == build_timer_done);
    if (np == NP_NONE || on_np) {
        lv_obj_set_hidden(s_mini, true);
        return;
    }
    char title[96];
    np_fill_title(np, title, sizeof(title));
    if (strcmp(lv_label_get_text(s_mini_title), title) != 0) {
        lv_label_set_text(s_mini_title, title);
    }
    const char *icon = np_is_paused(np) ? LV_SYMBOL_PLAY : LV_SYMBOL_PAUSE;
    if (strcmp(lv_label_get_text(s_mini_pause), icon) != 0) {
        lv_label_set_text(s_mini_pause, icon);
    }
    lv_obj_set_hidden(s_mini, false);
}

// ---- Screen sleep ----

static void enter_sleep(void)
{
    bl_set(0);
    if (s_panel) esp_lcd_panel_disp_on_off(s_panel, false);
    s_asleep = true;
    ESP_LOGI(TAG, "screen sleep");
}

static void exit_sleep(void)
{
    if (s_panel) esp_lcd_panel_disp_on_off(s_panel, true);
    bl_set(100);
    s_asleep = false;
    // Swallow the touch that woke the screen so it does not also click whatever
    // button is under the finger (buttons fire on release; this cancels it).
    if (s_touch_indev) lv_indev_wait_release(s_touch_indev);
    ESP_LOGI(TAG, "screen wake");
}

// ---- Alarm engine ----

// Look up a configured web radio by its stable id (survives web reorder or
// delete). Returns NULL if the id no longer exists (the alarm then beeps).
static const config_webradio_t *find_radio_by_id(const config_t *c, int id)
{
    for (size_t i = 0; i < c->webradio_count; i++)
        if (c->webradios[i].id == id) return &c->webradios[i];
    return NULL;
}

// Start the alarm beep fallback (called on the LVGL task from the alarm engine).
// s_alarm_beeping stops the late-failure check re-firing and switches the ringing
// screen source line to STR_ALARM_BEEP. We first take over any active source the
// same way ui_play does: without this the worker would still be blocked inside a
// source _play() call and REQ_BEEP would wait behind it (the alarm must always
// sound). When nothing is playing these stops are harmless no-ops.
static void beep_takeover(const char *title);
static void beep_start(void)
{
    ESP_LOGI(TAG, "alarm: starting beep fallback");
    s_alarm_beeping = true;
    beep_takeover(T(STR_ALARM_BEEP));
}

// Take over whatever is playing and start the beep loop, titled `title` for
// GET /api/playback. Shared by the alarm fallback and the countdown timer.
static void beep_takeover(const char *title)
{
    tuner_stop_sync();  // free the arbiter: the alarm must always sound
    s_memo_stop = true; // a memo record/playback yields too: the alarm always sounds
    s_tone_stop = true; // so does a metronome / reference tone
    s_beep_stop = false;
    play_cancel();
    audio_set_paused(false);
    // Same metadata reset as ui_play(), so GET /api/playback (and any other reader
    // of s_now_title/s_meta_*) reports the beep cleanly instead of the previous
    // source's stale title/artist.
    strlcpy(s_now_title, title, sizeof(s_now_title));
    s_now_target[0] = '\0';  // the beep has no favorite identity (star button)
    s_now_is_file = false;   // and no progress row / seek
    s_meta_title[0] = '\0';
    s_meta_artist[0] = '\0';
    source_sd_stop();
    source_stream_stop();
    if (source_sendspin_session_active()) {
        source_sendspin_command(SENDSPIN_CMD_STOP);
    }
    // Same worker-yield as ui_play: REQ_BEEP shares the one worker task, so a
    // running episode download must be asked to stop or the beep waits behind
    // it for minutes (the alarm must always sound).
    if (s_downloading) s_dl_cancel = true;
    s_advance = false;  // same stale-end rule as ui_play
    play_req_t req = { .kind = REQ_BEEP };
    req_post(&req);
}

// ---- Chrono screens: stopwatch and countdown timer ----

static void on_open_chrono(lv_event_t *e)    { (void)e; show(build_chrono); }
static void on_chrono_back(lv_event_t *e)    { (void)e; show(build_chrono); }
static void on_open_stopwatch(lv_event_t *e) { (void)e; show(build_stopwatch); }
static void on_open_timer(lv_event_t *e)     { (void)e; s_tmr_sec_field = false; show(build_timer); }

// Chooser: two tiles, same layout as the Library chooser.
static void build_chrono(lv_obj_t *scr)
{
    add_back_button(scr);
    add_title_wide(scr, T(STR_TILE_CHRONO));
    const bool ls = scr_w() > scr_h();
    const int M = PAD_SIDE, G = 10, Y0 = 54;
    const int limit = scr_h() - MINI_CLEAR;
    if (ls) {
        const int w = scr_w() - 2 * M;
        const int h = (limit - Y0 - G) / 2;
        make_tile(scr, BUGNE_SYM_CHRONO, STR_STOPWATCH, M, Y0, w, h, true, on_open_stopwatch);
        make_tile(scr, LV_SYMBOL_BELL, STR_TIMER, M, Y0 + h + G, w, h, true, on_open_timer);
    } else {
        const int w2 = (scr_w() - 2 * M - G) / 2;
        const int h2 = (limit - Y0 - G) / 2;
        const int y = Y0 + (limit - Y0 - h2) / 2;
        make_tile(scr, BUGNE_SYM_CHRONO, STR_STOPWATCH, M, y, w2, h2, false, on_open_stopwatch);
        make_tile(scr, LV_SYMBOL_BELL, STR_TIMER, M + w2 + G, y, w2, h2, false, on_open_timer);
    }
}

static lv_obj_t *chrono_big_label(lv_obj_t *parent)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, &bugne_font_48, 0);
    return l;
}

static void on_sw_toggle(lv_event_t *e)
{
    (void)e;
    int64_t now = esp_timer_get_time();
    if (s_sw.running) chrono_sw_pause(&s_sw, now);
    else chrono_sw_start(&s_sw, now);
}

static void on_sw_reset(lv_event_t *e)
{
    (void)e;
    chrono_sw_reset(&s_sw);
}

// Big elapsed time, reset and start/pause. tick_chrono refreshes both.
static void build_stopwatch(lv_obj_t *scr)
{
    add_back_cb(scr, on_chrono_back);
    add_title_wide(scr, T(STR_STOPWATCH));
    lv_obj_t *c = tone_content(scr);
    s_sw_lbl = chrono_big_label(c);
    char b[16];
    chrono_fmt_sw(b, sizeof(b), chrono_sw_elapsed(&s_sw, esp_timer_get_time()));
    lv_label_set_text(s_sw_lbl, b);
    lv_obj_t *r = tone_row(c);
    make_round_btn(r, LV_SYMBOL_REFRESH, 44, false, on_sw_reset);
    s_sw_btn = make_round_btn(r, s_sw.running ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY, 60, true,
                              on_sw_toggle);
}

// Setting digits: the field edited by -/+ is drawn in the accent colour.
static void tmr_show_setting(void)
{
    if (!s_tmr_min_lbl || !s_tmr_sec_lbl) return;
    lv_label_set_text_fmt(s_tmr_min_lbl, "%02d", s_tmr_set_s / 60);
    lv_label_set_text_fmt(s_tmr_sec_lbl, "%02d", s_tmr_set_s % 60);
    lv_obj_t *on = s_tmr_sec_field ? s_tmr_sec_lbl : s_tmr_min_lbl;
    lv_obj_t *off = s_tmr_sec_field ? s_tmr_min_lbl : s_tmr_sec_lbl;
    lv_obj_set_style_text_color(on, col_accent(), 0);
    lv_obj_remove_local_style_prop(off, LV_STYLE_TEXT_COLOR, 0);
}

static void on_tmr_step(lv_event_t *e)
{
    s_tmr_set_s = chrono_tmr_step(s_tmr_set_s, s_tmr_sec_field,
                                  (int)(intptr_t)lv_event_get_user_data(e));
    tmr_show_setting();
}

static void on_tmr_preset(lv_event_t *e)
{
    s_tmr_set_s = chrono_tmr_clamp((int)(intptr_t)lv_event_get_user_data(e) * 60);
    tmr_show_setting();
}

// Tap the minutes or the seconds to pick what -/+ change.
static void on_tmr_field(lv_event_t *e)
{
    s_tmr_sec_field = (bool)(intptr_t)lv_event_get_user_data(e);
    tmr_show_setting();
}

static lv_obj_t *tmr_digit(lv_obj_t *row, bool sec)
{
    lv_obj_t *l = chrono_big_label(row);
    lv_obj_set_clickable(l, true);
    lv_obj_set_ext_click_area(l, 12);
    lv_obj_add_event_cb(l, on_tmr_field, LV_EVENT_CLICKED, (void *)(intptr_t)sec);
    return l;
}

static void on_tmr_start(lv_event_t *e)
{
    (void)e;
    chrono_tmr_start(&s_tmr, s_tmr_set_s, esp_timer_get_time());
    show(build_timer);
}

static void on_tmr_toggle(lv_event_t *e)
{
    (void)e;
    int64_t now = esp_timer_get_time();
    if (s_tmr.state == CHRONO_TMR_RUNNING) chrono_tmr_pause(&s_tmr, now);
    else chrono_tmr_resume(&s_tmr, now);
}

static void on_tmr_cancel(lv_event_t *e)
{
    (void)e;
    chrono_tmr_cancel(&s_tmr);
    show(build_timer);
}

// Setting (MM:SS digits, presets, -, start, +) while CHRONO_TMR_SET; tapping
// the minutes or the seconds picks the field -/+ edit. Otherwise the
// running countdown with cancel and pause/resume, refreshed by tick_chrono.
static void build_timer(lv_obj_t *scr)
{
    add_back_cb(scr, on_chrono_back);
    add_title_wide(scr, T(STR_TIMER));
    lv_obj_t *c = tone_content(scr);
    if (s_tmr.state == CHRONO_TMR_SET) {
        // Three rows: the 48 px "60:00" (~140 px) plus two 44 px buttons
        // does not fit the 240 px portrait width on one row.
        lv_obj_t *r1 = tone_row(c);
        lv_obj_set_style_pad_column(r1, 0, 0);
        s_tmr_min_lbl = tmr_digit(r1, false);
        lv_label_set_text(chrono_big_label(r1), ":");
        s_tmr_sec_lbl = tmr_digit(r1, true);
        tmr_show_setting();

        static const int presets[] = { 1, 3, 5, 10 };
        lv_obj_t *r2 = tone_row(c);
        lv_obj_set_style_pad_column(r2, 4, 0);  // four chips must fit 228 px (portrait)
        for (size_t i = 0; i < sizeof(presets) / sizeof(presets[0]); i++) {
            lv_obj_t *b = lv_button_create(r2);
            lv_obj_set_style_pad_hor(b, 6, 0);
            lv_obj_t *l = lv_label_create(b);
            char t[16];
            snprintf(t, sizeof(t), T(STR_TIMER_MIN_FMT), presets[i]);
            lv_label_set_text(l, t);
            lv_obj_center(l);
            lv_obj_add_event_cb(b, on_tmr_preset, LV_EVENT_CLICKED, (void *)(intptr_t)presets[i]);
        }
        lv_obj_t *r3 = tone_row(c);
        lv_obj_t *minus = make_round_btn(r3, LV_SYMBOL_MINUS, 44, false, NULL);
        lv_obj_add_event_cb(minus, on_tmr_step, LV_EVENT_CLICKED, (void *)(intptr_t)-1);
        lv_obj_add_event_cb(minus, on_tmr_step, LV_EVENT_LONG_PRESSED_REPEAT, (void *)(intptr_t)-1);
        make_round_btn(r3, LV_SYMBOL_PLAY, 60, true, on_tmr_start);
        lv_obj_t *plus = make_round_btn(r3, LV_SYMBOL_PLUS, 44, false, NULL);
        lv_obj_add_event_cb(plus, on_tmr_step, LV_EVENT_CLICKED, (void *)(intptr_t)1);
        lv_obj_add_event_cb(plus, on_tmr_step, LV_EVENT_LONG_PRESSED_REPEAT, (void *)(intptr_t)1);
    } else {
        s_tmr_lbl = chrono_big_label(c);
        char b[16];
        chrono_fmt_tmr(b, sizeof(b), chrono_tmr_left(&s_tmr, esp_timer_get_time()));
        lv_label_set_text(s_tmr_lbl, b);
        lv_obj_t *r = tone_row(c);
        make_round_btn(r, LV_SYMBOL_CLOSE, 44, false, on_tmr_cancel);
        s_tmr_btn = make_round_btn(r, s_tmr.state == CHRONO_TMR_RUNNING ? LV_SYMBOL_PAUSE
                                                                        : LV_SYMBOL_PLAY,
                                   60, true, on_tmr_toggle);
    }
}

// Stop our beep, unless an alarm took it over (the alarm owns it then).
static void timer_ring_end(void)
{
    s_tmr_ringing = false;
    // No "is the beep already sounding" test: a Stop tapped before the worker
    // reached beep_run must still cancel it, or the beep started afterwards
    // with no ring screen and no 60 s cap.
    if (s_alarm_state != ALARM_RINGING) s_beep_stop = true;
}

static void on_tmr_done_stop(lv_event_t *e)
{
    (void)e;
    timer_ring_end();
    show(build_timer);
}

// No back button, like the alarm: Stop is the way out (any nav also ends it).
static void build_timer_done(lv_obj_t *scr)
{
    lv_obj_t *title = lv_label_create(scr);
    char tbuf[40];
    snprintf(tbuf, sizeof(tbuf), LV_SYMBOL_BELL " %s", T(STR_TIMER));
    lv_label_set_text(title, tbuf);
    muted(title);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 14);
    lv_obj_t *c = tone_content(scr);
    lv_obj_t *big = chrono_big_label(c);
    lv_label_set_text(big, "00:00");
    lv_obj_t *msg = lv_label_create(c);
    lv_obj_set_style_text_font(msg, &bugne_font_20, 0);
    lv_label_set_text(msg, T(STR_TIMER_DONE));
    make_round_btn(c, LV_SYMBOL_STOP, 76, true, on_tmr_done_stop);
}

// The countdown reached zero (called from tick_chrono, LVGL task). Wakes the
// screen, takes over any playback with the beep, and shows the ring screen.
// Rings during quiet hours too, like the alarm: it is a signal, not listening.
// A ringing alarm wins: it keeps the sound and the screen, we only toast.
static void timer_ring_start(void)
{
    ESP_LOGI(TAG, "timer: time is up");
    if (s_asleep) exit_sleep();
    lv_display_trigger_activity(s_disp);
    if (s_alarm_state == ALARM_RINGING) {
        toast(T(STR_TIMER_DONE));
        return;
    }
    podcast_resume_save_current_position();  // the takeover ends a podcast like a stop
    // Like alarm_fire: an armed sleep timer would fade this beep, then stop
    // it at its deadline under a silent "time is up" screen.
    sleep_clear();
    beep_takeover(T(STR_TIMER_DONE));
    s_tmr_ringing = true;
    s_tmr_ring_start_us = esp_timer_get_time();
    show(build_timer_done);
}

// Fire latch key: the LOCAL day and minute, not the epoch minute. On the night
// the clocks go back, the same local hour:minute happens twice at two different
// epoch minutes, so an epoch latch let the alarm fire a second time.
static int64_t alarm_latch_key(const struct tm *t)
{
    return ((int64_t)(t->tm_year * 366 + t->tm_yday)) * 1440 + t->tm_hour * 60 + t->tm_min;
}

// Fire alarms[idx]: wake the screen, start the configured source (or the beep
// if it cannot play), set the ramp-start volume and show the ringing screen.
static void alarm_fire(int idx)
{
    const config_t *c = config_store_get();
    if (!c || idx < 0 || idx >= CFG_MAX_ALARMS) return;
    const config_alarm_t *ca = &c->alarms[idx];
    s_alarm_active_idx = idx;              // RINGING/SNOOZED code reads this alarm
    time_t fnow = time(NULL);
    struct tm ftm;
    localtime_r(&fnow, &ftm);
    s_alarm_fired_min[idx] = alarm_latch_key(&ftm);  // latch this minute: fires once
    // The alarm always wins over a sleep timer (A2). Cleared BEFORE the save:
    // it restores a volume the sleep fade may have lowered.
    sleep_clear();
    s_alarm_saved_vol = audio_get_volume(); // restored at alarm end
    s_alarm_beeping = false;
    s_alarm_beep_confirmed = false;
    s_alarm_ramp_done = false;

    if (s_asleep) exit_sleep();
    lv_display_trigger_activity(s_disp);

    // Resolve the source with a pre-flight check. If it cannot possibly play,
    // fall straight to the beep so the alarm always sounds.
    bool started = false;
    if (ca->source == 0) {
        const config_webradio_t *r = find_radio_by_id(c, ca->radio_id);
        if (r && net_state() == NET_STATE_CONNECTED) {
            s_play_ctx = PLAY_CTX_NONE;  // a single stream, no next/previous
            ui_play(false, r->url, r->name, 0);
            started = true;
        }
    } else {
        if (ca->sd_path[0] && source_sd_present()) {
            char path[16 + CFG_URL_MAX];
            snprintf(path, sizeof(path), "/sdcard/%s", ca->sd_path);
            struct stat st;
            if (stat(path, &st) == 0) {
                s_play_ctx = PLAY_CTX_NONE;  // a single track, no next/previous
                s_np_dur_override_ms = 0;
                ui_play(true, path,
                        ca->sd_title[0] ? ca->sd_title : ca->sd_path, 0);
                started = true;
            }
        }
    }
    if (!started) beep_start();

    // Ramp-start volume: 15% of the target, floor 5. The RINGING tick climbs it
    // to the target over 60 s. audio_set_volume clamps to volume_max.
    int target = ca->volume;
    int start = target * 15 / 100;
    if (start < 5) start = 5;
    audio_set_volume(start);

    s_alarm_ring_start_us = esp_timer_get_time();
    s_alarm_state = ALARM_RINGING;
    show(build_alarm_ringing);
}

// End the ring: stop playback the same way the Stop button does, restore the
// user's volume, then snooze (+10 min) or go idle, and return home.
static void alarm_finish(bool snooze)
{
    ui_stop();  // reuse the one stop path (A5 will also stop the beep here)
    audio_set_volume(s_alarm_saved_vol);
    if (snooze) {
        s_alarm_snooze_until = time(NULL) + 600;
        s_alarm_state = ALARM_SNOOZED;
    } else {
        s_alarm_state = ALARM_IDLE;
    }
    show(build_home);
}

// Latch the alarm occurrence the sunrise ramp was canceled for (index + fire
// epoch minute), so the entry check does not re-enter the same occurrence a
// few seconds later. The next day's occurrence has a different fire minute
// and enters normally.
static void sunrise_latch(const config_t *c, time_t wnow)
{
    struct tm tmv;
    localtime_r(&wnow, &tmv);
    int mu = 0;
    int nf = alarm_next_fire(c->alarms, CFG_MAX_ALARMS, &tmv, &mu);
    if (nf >= 0) {
        s_sunrise_block_idx = nf;
        s_sunrise_block_min = wnow / 60 + mu;
    }
}

// ---- Remote screenshot / navigation (for the web server) ----

// Take a screenshot of the current screen. Blocks until the LVGL task renders it
// (or timeout_ms elapses). On ESP_OK, *px points at a kept RGB565 buffer valid
// until ui_screenshot_release(). Serialized: one client at a time. The caller
// MUST call ui_screenshot_release() afterwards, on success or failure.
esp_err_t ui_screenshot(const uint8_t **px, int *w, int *h, uint32_t timeout_ms)
{
    if (!s_shot_lock || !s_shot_done) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_shot_lock, portMAX_DELAY);
    // Drain a stale completion left by a previously timed-out request, so this
    // client waits for its own snapshot and not the previous one.
    xSemaphoreTake(s_shot_done, 0);
    s_shot_ok = false;
    s_shot_req = true;
    if (xSemaphoreTake(s_shot_done, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        s_shot_req = false;  // the timer may still service it; drained next call
        return ESP_ERR_TIMEOUT;
    }
    if (!s_shot_ok || !s_shot_buf) return ESP_ERR_NO_MEM;
    *px = s_shot_buf;
    *w  = s_shot_w;
    *h  = s_shot_h;
    return ESP_OK;
}

void ui_screenshot_release(void)
{
    if (s_shot_lock) xSemaphoreGive(s_shot_lock);
}

// Screen name -> builder, for POST /api/debug/nav. All builders are defined
// above. Screens that need selection state their on_open handler normally sets
// (episodes, library_albums, game, game_play) are prepared by the applier in
// sleep_timer_cb. "game_play" jumps straight past the table picker into
// build_game (all tables enabled), for a remote screenshot of the game itself.
typedef struct { const char *name; screen_builder_t fn; } nav_screen_t;
// ---- External buttons (config "buttons") ----
// Polled on the 50 ms UI tick (no ISR, no extra task): the actions reuse the
// web remote paths on the UI task. Pins are (re)configured live whenever the
// config's button list changes. A pin removed from the list stays an input
// until the next reboot (UART0 pins only get their console back at reboot).
static config_button_t s_btn_applied[CFG_MAX_BUTTONS];
static size_t          s_btn_applied_n = SIZE_MAX;  // SIZE_MAX: never applied
static buttons_state_t s_btn_state[CFG_MAX_BUTTONS];

static void button_fire(const config_button_t *b, bool log)
{
    if (log) ESP_LOGI(TAG, "button IO%d: %s", b->gpio, button_action_name(b->action));
    lv_display_trigger_activity(s_disp);  // a press also wakes the screen
    switch (b->action) {
    case BUTTON_ACT_TOGGLE:
        ui_remote_apply(UI_REMOTE_TOGGLE, 0);
        break;
    case BUTTON_ACT_VOL_UP:
    case BUTTON_ACT_VOL_DOWN:
        ui_remote_apply(UI_REMOTE_VOLUME,
                        buttons_volume_step(audio_get_volume(),
                                            b->action == BUTTON_ACT_VOL_UP ? 1 : -1,
                                            audio_get_volume_limit()));
        break;
    default:
        break;
    }
}

static void tick_buttons(void)
{
    const config_t *c = config_store_get();
    if (!c) return;
    if (c->button_count != s_btn_applied_n ||
        memcmp(c->buttons, s_btn_applied, c->button_count * sizeof(c->buttons[0])) != 0) {
        for (size_t i = 0; i < c->button_count; i++) {
            gpio_config_t io = {
                .pin_bit_mask = 1ULL << c->buttons[i].gpio,
                .mode = GPIO_MODE_INPUT,
                .pull_up_en = GPIO_PULLUP_ENABLE,
                .pull_down_en = GPIO_PULLDOWN_DISABLE,
                .intr_type = GPIO_INTR_DISABLE,
            };
            esp_err_t err = gpio_config(&io);
            ESP_LOGI(TAG, "button on IO%d (%s): %s", c->buttons[i].gpio,
                     button_action_name(c->buttons[i].action), esp_err_to_name(err));
        }
        memcpy(s_btn_applied, c->buttons, c->button_count * sizeof(c->buttons[0]));
        s_btn_applied_n = c->button_count;
        memset(s_btn_state, 0, sizeof(s_btn_state));
        return;  // let the pull-ups settle before the first sample
    }
    uint32_t now = lv_tick_get();
    for (size_t i = 0; i < s_btn_applied_n; i++) {
        const config_button_t *b = &s_btn_applied[i];
        bool pressed = gpio_get_level(b->gpio) == 0;  // wired to GND, active low
        buttons_event_t ev = buttons_update(&s_btn_state[i], pressed, now,
                                            b->action != BUTTON_ACT_TOGGLE);
        if (ev != BUTTONS_EV_NONE) button_fire(b, ev == BUTTONS_EV_PRESS);
    }
}

static const nav_screen_t NAV_SCREENS[] = {
    { "home",              build_home },
    { "webradios",         build_webradios },
    { "podcasts",          build_podcasts },
    { "episodes",          build_episodes },
    { "sd",                build_sd },
    { "library",           build_library },
    { "library_artists",   build_library_artists },
    { "library_albums",    build_library_albums },
    { "playlists",         build_playlists },
    { "ma",                build_ma },       // Music Assistant: every "ma*" name is handled by ma_nav
    { "ma_artists",        build_ma_list },
    { "ma_albums",         build_ma_list },
    { "ma_tracks",         build_ma_list },
    { "ma_playlists",      build_ma_list },
    { "ma_genres",         build_ma_list },
    { "ma_tap1",           build_ma_list },  // tap row 1, 2 or 3
    { "ma_tap2",           build_ma_list },
    { "ma_tap3",           build_ma_list },
    { "ma_more",           build_ma_list },
    { "ma_back",           build_ma_list },
    { "ma_play",           build_ma_list },  // the round Play button of an album or a playlist
    { "playlist_tracks",   build_playlist_tracks },  // the first playlist, see tick_nav_request
    { "game",              build_game_setup },
    { "game_play",         build_game },
    { "revision",          build_game },         // same screen, forced revision mode
    { "tuner",             build_tuner },
    { "tuner_guitar",      build_tuner },        // same screen, guitar strings
    { "tuner_bass",        build_tuner },        // same screen, bass strings
    { "metronome",         build_metronome },
    { "metronome_play",    build_metronome },    // same screen, playing
    { "drone",             build_drone },
    { "drone_play",        build_drone },        // same screen, playing
    { "memo_play",         build_memo_play },    // bench hooks, see tick_nav_request
    { "memo_toggle",       build_memo_play },
    { "memo_stop",         build_memo_play },
    { "sd_low_alert",      build_home },         // bench hook: re-arm the low SD message
    { "memos",             build_memos },
    { "memo_record",       build_memo_record },
    { "talkie",            build_talkie },       // correspondent picker
    { "talkie_ready",      build_talkie },       // fake session peer, PTT state
    { "memo_send_self",    build_memo_record },  // bench hook: send .rec.wav to this device
    { "settings",          build_settings },
    { "settings_theme",    build_settings_theme },
    { "settings_alarm",    build_settings_alarm },
    { "settings_alarm_edit", build_alarm_edit_nav },  // alarm 1's editor, for remote screenshots
    { "settings_web",      build_settings_web },
    { "settings_ap",       build_settings_ap },
    { "settings_usage",    build_settings_usage },
    { "agenda",            build_agenda },
    { "notif",             build_notif },
    { "notif_act1",        build_notif },  // press the first answer (handled in tick_nav_request)
    { "notif_act2",        build_notif },  // press the second answer
    { "settings_update",   build_settings_update },
    { "setup",             build_setup },
    { "favorites",         build_favorites },
    { "now_playing",       build_now_playing },
    { "sendspin",          build_sendspin_playing },
    { "sendspin_cover",    build_sendspin_playing },  // same screen, with a test cover
    { "alarm_ringing",     build_alarm_ringing },
    { "lamp",              build_lamp },
    { "chrono",            build_chrono },
    { "stopwatch",         build_stopwatch },
    { "stopwatch_run",     build_stopwatch },    // bench hook: start the stopwatch
    { "timer",             build_timer },
    { "timer_5s",          build_timer },        // bench hook: 5 s countdown
    { "timer_sec",         build_timer },        // bench hook: seconds field, one - step
    { "lyrics",            build_now_playing },  // bench hook: turn the lyrics view on
    { "lyrics_off",        build_now_playing },  // bench hook: back to the controls view
    { "lyrics_demo",       build_lyrics_demo },  // synced view with invented lines
    { "button_0",          NULL },               // bench hook: press external button 0
    { "button_1",          NULL },               // bench hook: press external button 1
    { "button_2",          NULL },               // bench hook: press external button 2
};
#define NAV_SCREEN_COUNT ((int)(sizeof(NAV_SCREENS) / sizeof(NAV_SCREENS[0])))

// Validate the screen name synchronously (safe string compare from the web task)
// and queue it for the UI task. Returns false on an unknown name so the web
// handler can answer 400. Deviates from a void signature (see ui.h) so the
// endpoint can reject unknown screens without a round-trip to the UI task.
bool ui_remote_nav(const char *screen)
{
    if (!screen) return false;
    for (int i = 0; i < NAV_SCREEN_COUNT; i++) {
        if (strcmp(screen, NAV_SCREENS[i].name) == 0) {
            strlcpy(s_nav_req, screen, sizeof(s_nav_req));  // applied by sleep_timer_cb
            return true;
        }
    }
    return false;
}

// ---- UI tick engines ----
// The 50 ms UI timer multiplexes these independent engines. Each one is its own
// function and sleep_timer_cb calls them in a FIXED order: several pairs depend
// on it, and every such constraint is noted at the call site or in the engine's
// own comment. Split out of a single 1030-line callback on 2026-07-24; the code
// inside each function is unchanged.

// Serve a pending screenshot request (from the web server). Rendering must
// stay on this task. Works while the screen sleeps: the snapshot renders the
// widget tree off-screen, so do not wake the display or touch activity here.
static void tick_screenshot(void)
{
    if (s_shot_req) {
        s_shot_ok = false;
        lv_draw_buf_t *db = lv_snapshot_take(lv_screen_active(), LV_COLOR_FORMAT_RGB565);
        if (db) {
            int w = db->header.w, h = db->header.h;
            uint32_t stride = db->header.stride;
            if (!s_shot_buf) {
                s_shot_buf = heap_caps_malloc(LCD_HRES * LCD_VRES * 2, MALLOC_CAP_SPIRAM);
            }
            if (s_shot_buf && w > 0 && h > 0 && (w * h * 2) <= (LCD_HRES * LCD_VRES * 2)) {
                for (int y = 0; y < h; y++) {
                    memcpy(s_shot_buf + (size_t)y * w * 2,
                           db->data + (size_t)y * stride, (size_t)w * 2);
                }
                s_shot_w = w;
                s_shot_h = h;
                s_shot_ok = true;
            }
            lv_draw_buf_destroy(db);
        }
        // Composite the top layer (mini bar / toast) over the base image when it
        // has any visible child, so the screenshot matches the glass.
        if (s_shot_ok) {
            lv_obj_t *top = lv_layer_top();
            bool visible = false;
            uint32_t nc = lv_obj_get_child_count(top);
            for (uint32_t i = 0; i < nc; i++) {
                if (!lv_obj_is_hidden(lv_obj_get_child(top, i))) {
                    visible = true;
                    break;
                }
            }
            if (visible) {
                lv_draw_buf_t *tb = lv_snapshot_take(top, LV_COLOR_FORMAT_ARGB8888);
                if (tb) {
                    int tw = tb->header.w < s_shot_w ? tb->header.w : s_shot_w;
                    int th = tb->header.h < s_shot_h ? tb->header.h : s_shot_h;
                    for (int y = 0; y < th; y++) {
                        const uint32_t *src = (const uint32_t *)(tb->data + (size_t)y * tb->header.stride);
                        uint16_t *dst = (uint16_t *)(s_shot_buf + (size_t)y * s_shot_w * 2);
                        for (int x = 0; x < tw; x++) {
                            uint32_t p = src[x];
                            uint8_t a = p >> 24;
                            if (a == 0) continue;  // fully transparent: keep base pixel
                            uint8_t r = (p >> 16) & 0xFF, g = (p >> 8) & 0xFF, b = p & 0xFF;
                            if (a != 255) {
                                uint16_t d = dst[x];
                                uint8_t dr = ((d >> 11) & 0x1F) << 3;
                                uint8_t dg = ((d >> 5)  & 0x3F) << 2;
                                uint8_t db8 = (d & 0x1F) << 3;
                                r = (r * a + dr  * (255 - a)) / 255;
                                g = (g * a + dg  * (255 - a)) / 255;
                                b = (b * a + db8 * (255 - a)) / 255;
                            }
                            dst[x] = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
                        }
                    }
                    lv_draw_buf_destroy(tb);
                }
            }
        }
        s_shot_req = false;
        xSemaphoreGive(s_shot_done);
    }
}

// Apply a pending listening-stats reset (POST /api/stats/reset). Runs on the
// LVGL task, sole owner of the stats RAM and file.
static void tick_stats_reset(void)
{
    if (s_stats_reset_req) {
        s_stats_reset_req = false;
        stats_reset();
    }
}

// Take agenda data pushed by Home Assistant (ui_agenda_set) and track its
// freshness. The LVGL task is the only writer of s_agenda. The home screen is
// rebuilt only when what its clock card shows changed (freshness, weather
// icon, temperature): a push that only moves an event must not rebuild home
// under a finger. An open agenda screen follows every push and goes back home
// when the data becomes stale.
static void tick_agenda(void)
{
    bool got = false;
    bool changed = false;
    bool home_changed = false;
    portENTER_CRITICAL(&s_agenda_mux);
    if (s_agenda_pending_set) {
        changed = memcmp(&s_agenda, &s_agenda_pending, sizeof(s_agenda)) != 0;
        home_changed = strcmp(s_agenda.cond, s_agenda_pending.cond) != 0 ||
                       strcmp(s_agenda.temp, s_agenda_pending.temp) != 0;
        s_agenda = s_agenda_pending;
        s_agenda_pending_set = false;
        got = true;
    }
    portEXIT_CRITICAL(&s_agenda_mux);
    const int64_t now_s = esp_timer_get_time() / 1000000;
    if (got) {
        s_agenda_have = !agenda_empty(&s_agenda);
        s_agenda_rx_s = now_s;
        ESP_LOGI(TAG, "agenda: %d event(s), weather %s", s_agenda.count,
                 s_agenda.cond[0] ? s_agenda.cond : "none");
    }
    const bool fresh = agenda_fresh(s_agenda_have, s_agenda_rx_s, now_s);
    if (fresh != s_agenda_fresh) {
        s_agenda_fresh = fresh;
        home_changed = true;
        if (!fresh && !got) ESP_LOGI(TAG, "agenda: data is stale, hidden");
    } else if (!got) {
        return;
    }
    if (s_active_builder == build_home) {
        if (home_changed) show(build_home);
    } else if (s_active_builder == build_agenda) {
        // The integration re-sends unchanged data every 30 minutes: that must
        // not rebuild the screen under a finger on the back button.
        if (!fresh) show(build_home);
        else if (changed || home_changed) show(build_agenda);
    }
}

// Take a notification pushed by Home Assistant (ui_notif_set) and follow the
// answer being sent. The LVGL task is the only writer of s_notif. Arrival:
// a toast, nothing else (no sound, a sleeping screen stays off). Home is
// rebuilt on every change so the bell follows; that can happen under a
// finger, accepted: a notification is a rare event.
static void tick_notif(void)
{
    bool got = false;
    portENTER_CRITICAL(&s_notif_mux);
    if (s_notif_pending_set) {
        s_notif = s_notif_pending;
        s_notif_pending_set = false;
        got = true;
    }
    portEXIT_CRITICAL(&s_notif_mux);
    if (got) {
        const bool had = s_notif_have;
        s_notif_have = s_notif.message[0] != '\0';
        s_notif_gen++;
        if (s_notif_have) {
            ESP_LOGI(TAG, "notification: received, %d action(s)", s_notif.count);
            toast(s_notif.title[0] ? s_notif.title : T(STR_NOTIF_NEW));
        } else if (had) {
            ESP_LOGI(TAG, "notification: cleared");
        }
        if (s_active_builder == build_notif) show(s_notif_have ? build_notif : build_home);
        else if (s_active_builder == build_home && (had || s_notif_have)) show(build_home);
    }
    if (!s_notif_sending) return;
    const ha_reply_state_t st = ha_reply_poll();
    if (st != HA_REPLY_OK && st != HA_REPLY_FAIL) return;
    s_notif_sending = false;
    if (s_notif_send_gen != s_notif_gen) {
        // The notification was replaced or cleared meanwhile: this result is
        // about the old one. Only give the buttons back.
        notif_sync_sending();
        return;
    }
    if (st == HA_REPLY_OK) {
        notif_drop();
        toast(T(STR_NOTIF_SENT));
        if (s_active_builder == build_notif || s_active_builder == build_home) show(build_home);
    } else {
        toast(T(STR_NOTIF_FAIL));
        notif_sync_sending();
    }
}

// Apply a pending reset of today's usage (POST /api/usage/reset). Runs on the
// LVGL task, the only writer of the usage counter. The 0 is written to NVS at
// once: waiting for the next periodic save would let a reboot bring the old
// value back. The "5 minutes left" warning is re-armed for the day.
static void tick_usage_reset(void)
{
    if (!s_usage_reset_req) return;
    s_usage_reset_req = false;
    usage_reset();
    s_limit_warn_date = 0;
    if (usage_date() > 0) {
        config_saved(config_store_set_usage(usage_date(), 0));
    }
    ESP_LOGI(TAG, "daily limit: usage reset from the web");
}

// Apply a pending remote navigation request (POST /api/debug/nav).
static void tick_nav_request(void)
{
    if (s_nav_req[0]) {
        char name[sizeof(s_nav_req)];
        strlcpy(name, s_nav_req, sizeof(name));
        s_nav_req[0] = '\0';
        // Memo player bench hooks (no touch injection exists, same precedent as
        // "metronome_play"): "memo_play" opens and plays the first row of the
        // memos list (show "memos" first), "memo_toggle" and "memo_stop" press
        // the player's play/pause and stop buttons.
        // No touch injection: press the lyrics button of the playing screen
        // ("game_play" precedent). Needs ui.lyrics = 1, like the button.
        if (strcmp(name, "lyrics") == 0 || strcmp(name, "lyrics_off") == 0) {
            s_lyrics_on = name[6] == '\0' && lyrics_enabled();
            if (!s_lyrics_on) lyrics_cancel();
            show(source_sendspin_session_active() ? build_sendspin_playing : build_now_playing);
            return;
        }
        if (ma_nav(name)) return;
        if (strcmp(name, "sd_low_alert") == 0) {
            if (s_asleep) exit_sleep();  // the message only shows on an awake screen
            show(build_home);
            s_sd_alert_next_us = 0;
            s_sd_alert_shown_us = -1;
            return;
        }
        if (strcmp(name, "memo_play") == 0) {
            memo_open_row(0);
            return;
        }
        // No touch injection: press the first or second answer of the
        // notification held ("game_play" precedent).
        if (strcmp(name, "notif_act1") == 0 || strcmp(name, "notif_act2") == 0) {
            notif_answer(name[9] - '1');
            return;
        }
        if (strcmp(name, "playlist_tracks") == 0) {
            // No touch injection: open the first playlist (name order).
            s_pl_count = 0;
            playlist_list(s_pl_names, PLAYLIST_MAX_LISTS, &s_pl_count, PLAYLIST_UI_WAIT_MS);
            strlcpy(s_pl_name, s_pl_count ? s_pl_names[0] : "", sizeof(s_pl_name));
            show(build_playlist_tracks);
            return;
        }
        // "memo_send_self": send an uploaded memos/.rec.wav to this device over
        // loopback (fake single peer), exercising memo_send_run's keep path
        // without a second Bugne. The copy arrives here as rx-<name>-NNN.
        if (strcmp(name, "memo_send_self") == 0) {
            if (s_memo_state != MEMO_UI_IDLE && s_memo_state != MEMO_UI_PREVIEW) return;
            memset(&s_memo_peers[0], 0, sizeof(s_memo_peers[0]));
            strlcpy(s_memo_peers[0].name, "Self", sizeof(s_memo_peers[0].name));
            strlcpy(s_memo_peers[0].ip, "127.0.0.1", sizeof(s_memo_peers[0].ip));
            s_memo_peers[0].port = 80;
            s_memo_peer_count = 1;
            s_memo_state = MEMO_UI_SENDING;
            play_req_t req = { .kind = REQ_MEMO_SEND, .id = 0 };
            req_post(&req);
            show(build_memo_record);
            return;
        }
        if (strcmp(name, "memo_toggle") == 0 || strcmp(name, "memo_stop") == 0) {
            if (s_active_builder == build_memo_play) {
                if (name[5] == 't') on_memo_play_toggle(NULL);
                else on_memo_play_stop(NULL);
            }
            return;
        }
        // External button bench hook: fire button N's action as a press would.
        if (strncmp(name, "button_", 7) == 0) {
            const config_t *c = config_store_get();
            int n = atoi(name + 7);
            if (c && n >= 0 && (size_t)n < c->button_count) button_fire(&c->buttons[n], true);
            return;
        }
        // Chrono bench hooks: start the stopwatch, or a 5 s countdown (the
        // setting's minimum is 1 min) so the ring is reachable in a test.
        if (strcmp(name, "stopwatch_run") == 0) {
            chrono_sw_start(&s_sw, esp_timer_get_time());
        } else if (strcmp(name, "timer_5s") == 0) {
            s_tmr.state = CHRONO_TMR_RUNNING;
            s_tmr.end_us = esp_timer_get_time() + 5000000;
        } else if (strcmp(name, "timer_sec") == 0) {
            chrono_tmr_cancel(&s_tmr);  // back to the setting
            s_tmr_sec_field = true;     // as if the seconds were tapped, then -
            s_tmr_set_s = chrono_tmr_step(s_tmr_set_s, true, -1);
        }
        // Prepare selection state that these screens' on_open handlers normally set.
        if (strcmp(name, "episodes") == 0) {
            const config_t *c = config_store_get();
            if (s_nav_podcast_rss[0] == '\0' && c && c->podcast_count > 0) {
                s_nav_podcast_id = c->podcasts[0].id;  // first configured podcast
                strlcpy(s_nav_podcast_rss, c->podcasts[0].rss_url, sizeof(s_nav_podcast_rss));
            }
        } else if (strcmp(name, "library_albums") == 0) {
            if (s_lib_artist[0] == '\0') strlcpy(name, "library_artists", sizeof(name));  // no artist chosen
        } else if (strcmp(name, "revision") == 0) {
            // The forced-revision screen as a refused tap opens it, whatever
            // ui.revision says (remote screenshots). Back and success go home.
            if (parental_blocked()) strlcpy(name, "home", sizeof(name));
            else revision_prepare(build_home);
        } else if (strcmp(name, "game") == 0 || strcmp(name, "game_play") == 0) {
            if (parental_blocked()) {
                strlcpy(name, "home", sizeof(name));   // quiet hours / daily limit: refuse, go home
            } else {
                s_game_mode_revision = false;
                if (s_game_timer) { lv_timer_delete(s_game_timer); s_game_timer = NULL; }
                s_game_score = 0;                      // mimic on_open_game: fresh session
                s_game_best = config_store_get_highscore();
                // "game" mimics on_open_game (picker starts with nothing checked); "game_play"
                // bypasses the picker straight into build_game, so it needs a non-empty set.
                s_game_tables = (strcmp(name, "game_play") == 0) ? GAME_TABLES_ALL : 0;
                s_game_a = 0;
            }
        } else if (strcmp(name, "sendspin_cover") == 0) {
            // A generated test cover, so a remote screenshot can show the
            // landscape layout: a real one needs Music Assistant playing.
            uint16_t *px = heap_caps_malloc((size_t)ART_BOX * ART_BOX * 2, MALLOC_CAP_SPIRAM);
            if (px) {
                for (int y = 0; y < ART_BOX; y++) {
                    for (int x = 0; x < ART_BOX; x++) {
                        int r = x * 31 / (ART_BOX - 1), g = y * 63 / (ART_BOX - 1);
                        px[y * ART_BOX + x] = (uint16_t)((r << 11) | (g << 5) | (31 - r));
                    }
                }
                ss_art_set((uint8_t *)px, ART_BOX, ART_BOX);
            }
        } else if (strcmp(name, "tuner") == 0 || strcmp(name, "tuner_guitar") == 0 ||
                   strcmp(name, "tuner_bass") == 0) {
            // The mode tap cannot be synthesized: the two extra names set it.
            if (strcmp(name, "tuner_guitar") == 0) s_tuner_mode = TUNER_MODE_GUITAR;
            if (strcmp(name, "tuner_bass") == 0) s_tuner_mode = TUNER_MODE_BASS;
            tuner_begin();  // mimic on_open_tuner: takeover + capture task
        } else if (strcmp(name, "metronome_play") == 0 || strcmp(name, "drone_play") == 0) {
            // Press play remotely (no touch injection exists): same gate and
            // takeover as the button. The screen is shown right after, in this
            // tick, so tick_tone keeps the tone running.
            tone_start(strcmp(name, "drone_play") == 0 ? TONE_DRONE : TONE_METRO);
        } else if (strcmp(name, "memos") == 0 || strcmp(name, "memo_record") == 0 ||
                   strcmp(name, "talkie") == 0 || strcmp(name, "talkie_ready") == 0) {
            if (parental_blocked()) {
                strlcpy(name, "home", sizeof(name));  // same refusal as the tile
            } else if (strcmp(name, "memo_record") == 0) {
                s_memo_state = MEMO_UI_IDLE;  // mimic on_memo_new: fresh record screen
                s_memo_rec_ms = 0;
                s_memo_state_shown = MEMO_UI_IDLE;
            } else if (strcmp(name, "talkie") == 0) {
                // Mimic on_open_talkie: fresh session, browse for peers.
                s_memo_state = MEMO_UI_IDLE;
                s_talkie_have_peer = false;
                s_talkie_rx_pending = false;
                s_talkie_active = true;
                s_memo_peer_count = -1;
                play_req_t req = { .kind = REQ_MEMO_PEERS };
                req_post(&req);
            } else if (strcmp(name, "talkie_ready") == 0) {
                // Fake session peer so remote screenshots and the curl
                // auto-play bench test reach the PTT state without touch
                // taps (same precedent as "game_play").
                s_memo_state = MEMO_UI_IDLE;
                s_talkie_rx_pending = false;
                s_talkie_active = true;
                memset(&s_talkie_peer, 0, sizeof(s_talkie_peer));
                strlcpy(s_talkie_peer.name, "Bench", sizeof(s_talkie_peer.name));
                strlcpy(s_talkie_peer.ip, "192.0.2.1", sizeof(s_talkie_peer.ip));
                s_talkie_peer.port = 80;
                s_talkie_have_peer = true;
            }
        }
        for (int i = 0; i < NAV_SCREEN_COUNT; i++) {
            if (strcmp(name, NAV_SCREENS[i].name) == 0) { show(NAV_SCREENS[i].fn); break; }
        }
    }
}

// Background download scheduler. Run the persisted job only when audio has been
// idle for >5 min and Wi-Fi is up; pause it the instant audio plays. This also
// drives resume-after-reboot: the job is loaded at boot with the idle clock set
// far in the past, so it fires as soon as Wi-Fi is back.
static void tick_download_scheduler(void)
{
    {
        int64_t now = esp_timer_get_time();
        if (audio_is_active()) { s_audio_idle_since_us = now; s_played_since_maint = true; }
        bool idle_5min = (now - s_audio_idle_since_us) >= DL_IDLE_RESUME_US;
        bool net_ok = !s_refreshing && source_sd_present() && net_state() == NET_STATE_CONNECTED;
        // Daily update check. Its own block, BEFORE the job chain: a device
        // with no SD card can hold a persisted job that never resumes
        // (net_ok needs the card), and the check must not wait behind it.
        // Wi-Fi is tested alone here, never through net_ok. "Free" covers
        // every user of the worker: a queued request ends a memo recording.
        portENTER_CRITICAL(&s_upd_lock);
        bool upd_busy = s_upd_busy;
        portEXIT_CRITICAL(&s_upd_lock);
        bool dev_free = !s_play_worker_busy && !s_downloading && !s_dl_queued && !s_refreshing &&
                        uxQueueMessagesWaiting(s_play_q) == 0 && s_memo_state == MEMO_UI_IDLE &&
                        !s_tone_running && !s_tuner_active && !upd_busy;
        if (update_check_due(s_ghota_check_fn != NULL, net_state() == NET_STATE_CONNECTED,
                             idle_5min, dev_free, s_ghota_checked_once, now,
                             s_ghota_last_check_us, GHOTA_CHECK_INTERVAL_US)) {
            s_ghota_checked_once = true;
            s_ghota_last_check_us = now;
            ESP_LOGI(TAG, "ghota auto-check: queued");
            play_req_t req = { .kind = REQ_UPDATE_CHECK };
            req_post(&req);
            return;  // one request per tick: the job chain runs on the next one
        }
        if (s_downloading || s_dl_queued) {
            // Running or queued: pause it the moment audio plays (a queued job
            // picks the cancel up in worker_run_job's early guard).
            if (audio_is_active()) s_dl_cancel = true;
        } else if (s_dljob.active && net_ok && idle_5min && !s_play_worker_busy &&
                   uxQueueMessagesWaiting(s_play_q) == 0) {
            s_dl_queued = true;
            s_dl_cancel = false;
            play_req_t req = { .kind = REQ_DOWNLOAD_JOB };
            req_post(&req);
        } else if ((s_played_since_maint || !s_maint_done_since_boot) && net_ok && idle_5min) {
            // Auto-maintenance (#61): refresh all feeds and download new episodes when
            // idle 5 min -- once after each listening session, and also once after a
            // boot even with no listening (so a device left on still updates). Only
            // with enough SD space free, so it never thrashes against a full card.
            uint64_t freeb = 0;
            if (source_sd_usage(NULL, &freeb) && freeb >= DL_MIN_FREE_BYTES) {
                memset(&s_dljob, 0, sizeof(s_dljob));
                s_dljob.active = true;
                s_dljob.scope_all = true;  // force stays false: refresh + download-new
                s_dljob.maint = true;      // also rescan the music library at the end
                dljob_persist();
                s_dl_done = 0;
                s_dl_total = 0;
                s_dl_phase = UI_DL_SCHEDULED;
                s_played_since_maint = false;
                s_maint_done_since_boot = true;
                ESP_LOGI(TAG, "auto-maintenance: refresh + download-new (all) scheduled");
            }
        }
    }
}

// Apply a UI language change live (e.g. set from the web config). Fires once per
// change: after lang_set_code the codes match again.
static void tick_apply_config(void)
{
    if (strcmp(config_store_get()->ui.lang, lang_code()) != 0) {
        lang_set_code(config_store_get()->ui.lang);
        if (s_active_builder) show(s_active_builder);
    }

    // Apply a timezone change live (set from the web config), same
    // edge-triggered style. No rebuild needed: the 1 Hz clock tick below picks
    // up the new local time on its next run.
    if (strcmp(config_store_get()->ui.tz, s_tz_applied) != 0) {
        apply_tz(config_store_get()->ui.tz);
        strlcpy(s_tz_applied, config_store_get()->ui.tz, sizeof(s_tz_applied));
    }

    // Apply an orientation change live (set from the web config), same
    // edge-triggered style. The mini bar lives on the top layer and is not
    // rebuilt by show(), so recreate it (its geometry lives only in
    // create_mini_bar). No lock needed: this timer runs inside the LVGL task.
    // Fallback if hot rotation misbehaves on hardware: replace this block's
    // body with esp_restart(); (the boot path applies the stored orientation).
    bool want_ls = (config_store_get()->ui.orientation == 1);
    if (want_ls != s_landscape) {
        apply_orientation(want_ls);
        lv_obj_delete(s_mini);
        create_mini_bar();
        if (s_active_builder) show(s_active_builder);
    }

    // Apply a theme change live (picker tap or web config), edge-triggered.
    // apply_theme restyles every existing widget in place, so no rebuild is
    // needed, except the mini bar (accent bg is a local style: recreate it,
    // same as the orientation path) and the picker (rebuilt only to move its
    // checkmarks).
    if (config_store_get()->ui.dark != s_dark_applied ||
        config_store_get()->ui.accent != s_accent_applied) {
        apply_theme(config_store_get()->ui.dark == 1, config_store_get()->ui.accent);
        lv_obj_delete(s_mini);
        create_mini_bar();
        if (s_active_builder == build_settings_theme) show(build_settings_theme);
    }

    // Rebuild home when the game gets enabled/disabled from the web page.
    static int s_game_flag_applied = -1;
    if (config_store_get()->ui.game != s_game_flag_applied) {
        bool first = (s_game_flag_applied == -1);
        s_game_flag_applied = config_store_get()->ui.game;
        if (!first && s_active_builder == build_home) show(build_home);
    }

    // Same for the Music Assistant tile (address or token set or removed).
    static int s_ma_flag_applied = -1;
    if ((int)ma_configured() != s_ma_flag_applied) {
        bool first = (s_ma_flag_applied == -1);
        s_ma_flag_applied = ma_configured();
        if (!first && s_active_builder == build_home) show(build_home);
    }

    // Same for the tuner tile.
    static int s_tuner_flag_applied = -1;
    if (config_store_get()->ui.tuner != s_tuner_flag_applied) {
        bool first = (s_tuner_flag_applied == -1);
        s_tuner_flag_applied = config_store_get()->ui.tuner;
        if (!first && s_active_builder == build_home) show(build_home);
    }

    // New-episode dots: the setting toggles live, and a download that marked
    // an episode new refreshes the screens that show a dot (not the episode
    // list: a rebuild would lose its scroll position).
    static int s_podnew_applied = -1;
    bool podnew_set = config_store_get()->ui.podcast_new_badge != s_podnew_applied;
    if (podnew_set || s_podnew_flag) {
        bool first = (s_podnew_applied == -1);
        s_podnew_applied = config_store_get()->ui.podcast_new_badge;
        s_podnew_flag = false;
        if (!first && (s_active_builder == build_home || s_active_builder == build_podcasts))
            show(s_active_builder);
    }

    // Same for the chrono tile.
    static int s_timer_flag_applied = -1;
    if (config_store_get()->ui.timer != s_timer_flag_applied) {
        bool first = (s_timer_flag_applied == -1);
        s_timer_flag_applied = config_store_get()->ui.timer;
        if (!first && s_active_builder == build_home) show(build_home);
    }
}

// Countdown timer engine plus the chrono screens' refresh, every 50 ms (the
// stopwatch shows tenths). Runs on any screen: the timer rings wherever the
// child is. Placed before tick_1hz on purpose: if the timer and an alarm land
// on the same tick, the alarm fires after us and takes the sound and the
// screen over, which the next tick sees as the ring screen being left.
static void tick_chrono(void)
{
    int64_t now = esp_timer_get_time();
    if (chrono_tmr_expired(&s_tmr, now)) {
        chrono_tmr_cancel(&s_tmr);
        timer_ring_start();
    }
    if (s_tmr_ringing) {
        if (s_active_builder != build_timer_done) {
            timer_ring_end();  // left by a remote nav or an alarm
        } else {
            lv_display_trigger_activity(s_disp);  // never sleep mid-ring
            if (now - s_tmr_ring_start_us >= TIMER_RING_MAX_US) timer_ring_end();
        }
    }
    char b[16];
    if (s_sw_lbl) {
        chrono_fmt_sw(b, sizeof(b), chrono_sw_elapsed(&s_sw, now));
        if (strcmp(lv_label_get_text(s_sw_lbl), b) != 0) lv_label_set_text(s_sw_lbl, b);
    }
    if (s_sw_btn) {
        const char *want = s_sw.running ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY;
        lv_obj_t *icon = lv_obj_get_child(s_sw_btn, 0);
        if (strcmp(lv_label_get_text(icon), want) != 0) lv_label_set_text(icon, want);
    }
    if (s_tmr_lbl && s_tmr.state != CHRONO_TMR_SET) {
        chrono_fmt_tmr(b, sizeof(b), chrono_tmr_left(&s_tmr, now));
        if (strcmp(lv_label_get_text(s_tmr_lbl), b) != 0) lv_label_set_text(s_tmr_lbl, b);
    }
    if (s_tmr_btn) {
        const char *want = s_tmr.state == CHRONO_TMR_RUNNING ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY;
        lv_obj_t *icon = lv_obj_get_child(s_tmr_btn, 0);
        if (strcmp(lv_label_get_text(icon), want) != 0) lv_label_set_text(icon, want);
    }
}

// A tone plays only while its own screen is shown: leaving it by any path
// (back, remote nav, alarm ringing screen, parental kick) stops it. A rebuild
// (orientation, language) keeps the same builder, so the tone keeps playing.
static void tick_tone(void)
{
    bool metro = (s_active_builder == build_metronome);
    bool drone = (s_active_builder == build_drone);
    bool own = (metro && s_tone_mode == TONE_METRO) || (drone && s_tone_mode == TONE_DRONE);
    if (s_tone_running && !own) s_tone_stop = true;
    // Belt for the rule above generated_source_active(): never leave a
    // generated source paused, whatever path paused it.
    if (audio_is_paused() && generated_source_active()) audio_set_paused(false);
    if (!s_tone_btn) return;
    bool run = s_tone_running && own;
    lv_obj_t *icon = lv_obj_get_child(s_tone_btn, 0);
    const char *want = run ? LV_SYMBOL_STOP : LV_SYMBOL_PLAY;
    if (strcmp(lv_label_get_text(icon), want) != 0) lv_label_set_text(icon, want);
    if (!metro) return;
    int lit = run ? s_metro_beat : -1;
    for (int i = 0; i < TONE_BEATS_MAX; i++) {
        if (!s_metro_dots[i]) continue;
        lv_color_t want_c = (i == lit) ? col_accent() : col_muted();
        if (!lv_color_eq(lv_obj_get_style_bg_color(s_metro_dots[i], 0), want_c)) {
            lv_obj_set_style_bg_color(s_metro_dots[i], want_c, 0);
        }
    }
}

// The tuner runs only while its screen is shown: navigating away by any
// path (remote nav, alarm ringing screen, ...) ends the capture. The
// async flag is enough here; playback takeovers use tuner_stop_sync().
static void tick_tuner(void)
{
    if (s_tuner_active && s_active_builder != build_tuner) {
        s_tuner_run = false;
    }

    // Refresh the tuner readout from the capture task's published state.
    if (s_active_builder == build_tuner && s_tuner_note_lbl) {
        char txt[40], line[56];
        int64_t now = esp_timer_get_time();
        bool fresh = s_tuner_hit_us && (now - s_tuner_hit_us) < 800000;
        float freq = s_tuner_freq, a4 = s_a4_hz;  // one read each per tick
        if (fresh && freq > 0.0f) {
            // Frequency to note: the nearest note, or the nearest string of
            // the preset. Done here so a mode or reference change shows on
            // the next tick.
            int midi = 0;
            float cents = 0.0f;
            const uint8_t *set = s_tuner_mode == TUNER_MODE_GUITAR ? TUNER_GUITAR :
                                 s_tuner_mode == TUNER_MODE_BASS ? TUNER_BASS : NULL;
            int nset = s_tuner_mode == TUNER_MODE_GUITAR ? (int)sizeof(TUNER_GUITAR) :
                       s_tuner_mode == TUNER_MODE_BASS ? (int)sizeof(TUNER_BASS) : 0;
            int idx = 0;
            if (set && pitch_nearest_string(freq, a4, set, nset, &idx, &cents)) {
                midi = set[idx];
            } else {
                pitch_note_from_freq(freq, a4, &midi, &cents);
            }
            note_text(midi, txt, sizeof(txt));
            if (fabsf(cents) <= TUNER_IN_TUNE_CENTS) {
                lv_obj_set_style_text_color(s_tuner_note_lbl, col_accent(), 0);
            } else {
                lv_obj_remove_local_style_prop(s_tuner_note_lbl, LV_STYLE_TEXT_COLOR, 0);
            }
            if (strcmp(lv_label_get_text(s_tuner_note_lbl), txt) != 0) {
                lv_label_set_text(s_tuner_note_lbl, txt);
            }
            snprintf(line, sizeof(line), "%s \xC2\xB7 %.1f Hz", tuner_mode_name(), (double)freq);
            if (s_tuner_freq_lbl && strcmp(lv_label_get_text(s_tuner_freq_lbl), line) != 0) {
                lv_label_set_text(s_tuner_freq_lbl, line);
            }
            int c = (int)lroundf(cents);
            if (c < -50) c = -50;
            if (c > 50) c = 50;
            if (s_tuner_bar && lv_bar_get_value(s_tuner_bar) != c) {
                lv_bar_set_value(s_tuner_bar, c, LV_ANIM_OFF);
            }
        } else {
            lv_obj_remove_local_style_prop(s_tuner_note_lbl, LV_STYLE_TEXT_COLOR, 0);
            if (strcmp(lv_label_get_text(s_tuner_note_lbl), T(STR_TUNER_PLAY_NOTE)) != 0) {
                lv_label_set_text(s_tuner_note_lbl, T(STR_TUNER_PLAY_NOTE));
            }
            // Waiting: the mode and the reference pitch, rebuilt every tick so
            // a mode or reference change shows without a note.
            a4_text(txt, sizeof(txt));
            snprintf(line, sizeof(line), "%s \xC2\xB7 %s", tuner_mode_name(), txt);
            if (s_tuner_freq_lbl && strcmp(lv_label_get_text(s_tuner_freq_lbl), line) != 0) {
                lv_label_set_text(s_tuner_freq_lbl, line);
            }
            if (s_tuner_bar && lv_bar_get_value(s_tuner_bar) != 0) {
                lv_bar_set_value(s_tuner_bar, 0, LV_ANIM_OFF);
            }
        }
    }
}

// ---- Voice memo UI glue ----
// Rebuild the record screen on worker-driven state changes (capture
// finalized to preview, peer browse finished), refresh the live capture
// readout, stop a capture when the user navigates away, mirror the
// play/stop icon, surface one-shot results, and consume the receive flag
// set by the httpd task (toast + home badge / open list refresh).
static void tick_memo_talkie(void)
{
    {
        if (s_active_builder == build_memo_record) {
            if (s_memo_state != s_memo_state_shown ||
                (s_memo_state == MEMO_UI_PICK_PEER &&
                 s_memo_peer_count != s_memo_peers_shown)) {
                memo_show_record();
            } else if (s_memo_state == MEMO_UI_RECORDING && s_memo_time_lbl) {
                char tt[20];
                int sdur = s_memo_rec_ms / 1000;
                snprintf(tt, sizeof(tt), "%d:%02d / %d:00", sdur / 60, sdur % 60,
                         MEMO_MAX_MS / 60000);
                if (strcmp(lv_label_get_text(s_memo_time_lbl), tt) != 0) {
                    lv_label_set_text(s_memo_time_lbl, tt);
                }
                if (s_memo_prog_bar) {
                    lv_bar_set_value(s_memo_prog_bar, s_memo_rec_ms, LV_ANIM_OFF);
                }
            }
        } else if (s_active_builder != build_talkie) {  // talkie records off this screen
            if (s_memo_state == MEMO_UI_RECORDING) s_memo_stop = true;  // capture ends off-screen
            s_memo_state_shown = s_memo_state;  // track silently for a fresh re-entry
            s_memo_peers_shown = s_memo_peer_count;
        }
        // A paused memo only makes sense on its player screen. Leaving it any
        // other way than the back arrow (a nav request, SD removal, home
        // rebuild) must not leave the worker parked in audio_write with the
        // file open: end the playback, like on_memo_play_back does.
        if (s_memo_playing && audio_is_paused() && s_active_builder != build_memo_play) {
            // On the talkie screen the message is ephemeral (deleted after
            // playback): stopping it here would lose it unheard, so a pause
            // from the external button or the web is just undone.
            if (s_active_builder != build_talkie) s_memo_stop = true;
            audio_set_paused(false);
        }
        if (s_memo_play_btn && s_active_builder == build_memo_play) {
            lv_obj_t *icon = lv_obj_get_child(s_memo_play_btn, 0);
            const char *want = memo_play_symbol();
            if (icon && strcmp(lv_label_get_text(icon), want) != 0) {
                lv_label_set_text(icon, want);
            }
        }
        if (s_memo_result != 0) {
            int r = s_memo_result;
            s_memo_result = 0;
            // On the talkie screen a failed capture is a too-short tap, not an
            // error: hint at the hold gesture instead of "Recording failed".
            toast(r == 1 ? T(STR_MEMO_SENT)
                : r == 2 ? T(STR_TALKIE_LEFT_MEMO)
                : r == 3 ? T(STR_MEMO_SENT_NOT_KEPT)
                : r == -1 ? T(STR_MEMO_SEND_FAILED)
                : (s_active_builder == build_talkie ? T(STR_TALKIE_HOLD_HINT)
                                                    : T(STR_MEMO_REC_FAILED)));
            if ((r == 1 || r == 3) && s_active_builder == build_memo_record) show(build_memos);
        }
        if (s_memo_rx_flag) {
            s_memo_rx_flag = false;
            char nice[MEMO_SENDER_MAX], msg[64];
            strlcpy(nice, s_memo_rx_from, sizeof(nice));
            for (char *p = nice; *p; p++) {
                if (*p == '-') *p = ' ';
            }
            snprintf(msg, sizeof(msg), T(STR_MEMO_NEW_FROM_FMT), nice);
            toast(msg);
            if (s_active_builder == build_home || s_active_builder == build_memos) {
                show(s_active_builder);  // badge dot / new list row appears
            }
        }

        // ---- Walkie-talkie glue ----
        bool is_talkie = (s_active_builder == build_talkie);
        static bool s_was_talkie;
        if (s_was_talkie && !is_talkie) talkie_session_end();
        s_was_talkie = is_talkie;
        s_talkie_active = is_talkie;
        if (is_talkie && !s_talkie_have_peer) {
            // Correspondent picker: rebuild when the mDNS browse lands.
            if (s_memo_peer_count != s_talkie_peers_shown) show(build_talkie);
        } else if (is_talkie) {
            // Auto-send: the capture just finalized (.rec.wav ready). Queue
            // only when the depth-1 queue is empty so a just-queued alarm
            // beep is never stomped (retried next tick).
            if (s_memo_state == MEMO_UI_PREVIEW &&
                uxQueueMessagesWaiting(s_play_q) == 0) {
                s_memo_state = MEMO_UI_SENDING;
                play_req_t req = { .kind = REQ_TALKIE_SEND };
                req_post(&req);
            }
            // Auto-play a pending incoming message once the worker is free.
            // memo_request, not a bare queue write: it must take the arbiter
            // over from a still-playing source or the bounded acquire loop in
            // memo_play_run would give up and the message would die unheard.
            if (s_talkie_rx_pending && s_memo_state == MEMO_UI_IDLE &&
                uxQueueMessagesWaiting(s_play_q) == 0 && !play_denied()) {
                char path[sizeof(s_talkie_rx_path)];
                taskENTER_CRITICAL(&s_talkie_rx_mux);  // see ui_talkie_received
                strlcpy(path, s_talkie_rx_path, sizeof(path));
                taskEXIT_CRITICAL(&s_talkie_rx_mux);
                s_talkie_rx_pending = false;
                memo_request(REQ_TALKIE_PLAY, path);
            }
            // Status line, updated IN PLACE (never rebuild this layout: the
            // PTT button may be under the child's finger).
            if (s_talkie_status_lbl) {
                char buf[64];
                const char *want;
                if (s_memo_state == MEMO_UI_RECORDING) {
                    int sdur = s_memo_rec_ms / 1000;
                    snprintf(buf, sizeof(buf), "%d:%02d / %d:00", sdur / 60,
                             sdur % 60, MEMO_MAX_MS / 60000);
                    want = buf;
                } else if (s_memo_state == MEMO_UI_PREVIEW ||
                           s_memo_state == MEMO_UI_SENDING) {
                    want = T(STR_MEMO_SENDING);
                } else if (s_memo_playing) {
                    char nice[MEMO_SENDER_MAX];
                    strlcpy(nice, s_talkie_rx_from, sizeof(nice));
                    for (char *p = nice; *p; p++) {
                        if (*p == '-') *p = ' ';
                    }
                    snprintf(buf, sizeof(buf), T(STR_MEMO_FROM_FMT), nice);
                    want = buf;
                } else {
                    want = T(STR_TALKIE_HOLD);
                }
                if (strcmp(lv_label_get_text(s_talkie_status_lbl), want) != 0) {
                    lv_label_set_text(s_talkie_status_lbl, want);
                }
            }
        } else if (s_talkie_rx_pending) {
            // Stored between the httpd-side ui_talkie_active check and this
            // tick, but the screen is gone: drop it (the sender was already
            // answered 200; walkie messages are ephemeral).
            remove(s_talkie_rx_path);
            s_talkie_rx_pending = false;
        }
    }
}

// Rebuild home when the SD card comes or goes: the memos tile (grey state
// and unread badge) keys off it. The SD browser handles its own message.
// Low SD space message on the home screen: first check 20 s after boot, then
// every 10 min, shown at most once a day. Only on an awake home screen, so it
// never covers a game or a playing screen. The fix (episode limits) lives on
// the web page, which shows the same alert.
#define SD_ALERT_CHECK_US  (10LL * 60 * 1000000)
#define SD_ALERT_REPEAT_US (24LL * 3600 * 1000000)

static void tick_sd_low_alert(void)
{
    int64_t now = esp_timer_get_time();
    if (now < s_sd_alert_next_us || s_asleep || s_active_builder != build_home ||
        !source_sd_present()) return;
    s_sd_alert_next_us = now + SD_ALERT_CHECK_US;
    if (s_sd_alert_shown_us >= 0 && now - s_sd_alert_shown_us < SD_ALERT_REPEAT_US) return;
    uint64_t total = 0, freeb = 0;
    if (!source_sd_usage(&total, &freeb) || total == 0 || freeb >= SD_LOW_ALERT_BYTES) return;
    char msg[96];
    snprintf(msg, sizeof(msg), T(STR_SD_LOW_FMT), (int)(freeb / (1024 * 1024)));
    toast_for(msg, 8000);
    s_sd_alert_shown_us = now;
    ESP_LOGW(TAG, "SD almost full: %llu MB free, alert shown",
             (unsigned long long)(freeb / (1024 * 1024)));
}

static void tick_sd_presence(void)
{
    // Hot insert/remove probe. Only when nothing can hold the card busy: the
    // poll's unmount-on-vanish path must never race an open FILE*. Any active
    // playback blocks it, radio included (audio_is_active and the worker flag
    // cannot tell sources apart), so a card pulled during a radio is noticed
    // when it stops. Memo playback holds the arbiter from before its fopen to
    // after its fclose, a window audio_is_active does not cover.
    if (!audio_is_active() && !s_downloading && !s_refreshing && !s_play_worker_busy &&
        uxQueueMessagesWaiting(s_play_q) == 0 && s_memo_state == MEMO_UI_IDLE &&
        audio_arbiter_active() != AUDIO_SOURCE_MEMO) {
        source_sd_poll();
    }
    static int s_sd_present_applied = -1;
    if ((int)source_sd_present() != s_sd_present_applied) {
        bool first = (s_sd_present_applied == -1);
        s_sd_present_applied = (int)source_sd_present();
        // A card that was out during a config save kept the manifests of the
        // podcasts deleted then, and a reused id would read them: prune now.
        // Never on a config that failed to load (it lists the defaults only).
        if (!first && s_sd_present_applied && config_store_loaded()) {
            const config_t *c = config_store_get();
            int ids[CFG_MAX_PODCASTS];
            for (size_t i = 0; i < c->podcast_count; i++) ids[i] = c->podcasts[i].id;
            podcast_prune_manifests(ids, c->podcast_count);
        }
        if (!first && s_active_builder == build_home) show(build_home);
    }
}

// Rebuild home (the Favorites tile appears/disappears) and an open
// favorites screen when the list changes from the web page, same
// edge-triggered pattern. Device star taps pass through here harmlessly
// (now-playing is neither screen; home rebuilds on its own next show).
static void tick_favorites(void)
{
    static int s_fav_count_applied = -1;
    if ((int)config_store_get()->favorite_count != s_fav_count_applied) {
        bool first = (s_fav_count_applied == -1);
        s_fav_count_applied = (int)config_store_get()->favorite_count;
        if (!first) {
            if (s_active_builder == build_home) show(build_home);
            else if (s_active_builder == build_favorites) show(build_favorites);
        }
    }
}

// Apply a volume-ceiling change live (set from the web config). The limit
// clamps inside audio_set_volume; rebuild an open now-playing screen so
// its volume slider range matches the new ceiling.
static void tick_volume_limit(void)
{
    if (config_store_get()->ui.volume_max != audio_get_volume_limit()) {
        audio_set_volume_limit(config_store_get()->ui.volume_max);
        // NOT build_talkie: a rebuild while the child holds the PTT button
        // would destroy it under the finger and lose the release event; its
        // slider range goes stale but audio_set_volume clamps anyway.
        if (s_active_builder == build_now_playing ||
            s_active_builder == build_sendspin_playing ||
            s_active_builder == build_memo_play) {
            show(s_active_builder);
        }
    }
}

// Follow the Sendspin stream, edge-triggered: open the now-playing screen when
// Music Assistant STARTS a stream, but let the user navigate away afterwards
// (the mini bar keeps it reachable). Return home when the stream ends only if
// still on that screen. Refresh the title/progress while it is shown.
static void tick_sendspin(void)
{
    bool ss = source_sendspin_session_active();
    if (ss && !s_ss_prev) {
        if (play_denied()) {  // parental block: refuse the Music Assistant stream
            source_sendspin_command(SENDSPIN_CMD_STOP);
        } else if (s_tuner_active) {
            // Someone is tuning an instrument in front of the device: the
            // local user wins over a remote Music Assistant push (which
            // could not play anyway, the tuner holds the arbiter).
            source_sendspin_command(SENDSPIN_CMD_STOP);
        } else {
            rev_grant("Music Assistant session");  // a remote start opens a session
            show(build_sendspin_playing);
        }
    } else if (!ss && s_ss_prev) {
        if (s_active_builder == build_sendspin_playing) show(build_home);
    } else if (ss && s_active_builder == build_sendspin_playing) {
        ss_refresh();
    }
    s_ss_prev = ss;
}

// Point the Music Assistant image descriptor at a bitmap the UI now owns.
static void ss_art_set(uint8_t *px, uint16_t w, uint16_t h)
{
    if (s_ss_art_px) heap_caps_free(s_ss_art_px);
    s_ss_art_px = px;
    if (!px) return;
    s_ss_art_dsc.header.magic  = LV_IMAGE_HEADER_MAGIC;
    s_ss_art_dsc.header.cf     = LV_COLOR_FORMAT_RGB565;
    s_ss_art_dsc.header.w      = w;
    s_ss_art_dsc.header.h      = h;
    s_ss_art_dsc.header.stride = (uint32_t)w * 2;
    s_ss_art_dsc.data          = px;
    s_ss_art_dsc.data_size     = (uint32_t)w * h * 2;
}

// Music Assistant cover: take a newly committed bitmap (or notice a clear)
// and rebuild the Sendspin screen, whose layout depends on it.
static void tick_ss_art(void)
{
    if (art_ss_gen() == s_ss_art_gen_seen) return;
    const bool shown = s_active_builder == build_sendspin_playing;
    // Never while a finger is down on that screen: a rebuild under a dragged
    // seek or volume slider orphans the press. Nothing is taken or freed yet
    // either (the live image still points at the old bitmap); the change is
    // applied on a later tick, once the touch is released.
    if (shown && s_touch_indev && lv_indev_get_state(s_touch_indev) == LV_INDEV_STATE_PRESSED) return;

    uint8_t *px = NULL;
    uint16_t w = 0, h = 0;
    // The generation is recorded from the take itself (same lock), never
    // from a separate read: see art.h.
    bool got = art_ss_take(&px, &w, &h, &s_ss_art_gen_seen);
    if (!got && !s_ss_art_px) return;  // cleared and nothing was shown: no rebuild
    ss_art_set(got ? px : NULL, w, h);
    // The image is only drawn in landscape: a portrait screen needs no rebuild.
    if (shown && scr_w() > scr_h()) show(build_sendspin_playing);
}

// Playback died on its own (unreachable stream, lost connection, decode
// error): tell the user on the now-playing screen instead of leaving a
// normal-looking screen with permanent silence. Reuses the ICY line (radio)
// or the time line (podcast/SD); cleared by the next play (ui_play). A
// local-file failure gets its own wording: "check the connection" would
// point the user at Wi-Fi for a corrupt SD file.
// Pick up a cover produced by the worker (tag callback or podcast file) and
// hand it to LVGL. The bitmap is TAKEN, so this task owns it from here on and
// frees the previous one only once no widget can still point at it: the
// screen is rebuilt in the same call. Cheap when nothing changed (one
// counter read), so it rides the 50 ms tick and the cover appears as soon as
// the decoder reaches the tag.
static void tick_art(void)
{
    uint32_t gen = art_gen();
    if (gen == s_art_gen_seen) return;
    s_art_gen_seen = gen;

    uint8_t *px = NULL;
    uint16_t w = 0, h = 0;
    bool got = art_take(&px, &w, &h);
    if (got && !play_worker_current()) {
        free(px);
        px = NULL;
        got = false;
    }
    if (!got && !s_art_px) return;  // cleared and nothing was shown: no rebuild

    bool was_shown = s_art_px != NULL && s_active_builder == build_now_playing;
    if (s_art_px) { heap_caps_free(s_art_px); s_art_px = NULL; }
    if (got) {
        s_art_px = px;
        s_art_dsc.header.magic  = LV_IMAGE_HEADER_MAGIC;
        s_art_dsc.header.cf     = LV_COLOR_FORMAT_RGB565;
        s_art_dsc.header.w      = w;
        s_art_dsc.header.h      = h;
        s_art_dsc.header.stride = (uint32_t)w * 2;
        s_art_dsc.data          = s_art_px;
        s_art_dsc.data_size     = (uint32_t)w * h * 2;
    }
    // The cover is part of the layout (the text column shifts beside it), so
    // an arrival or a departure needs a rebuild, not a widget tweak.
    if ((was_shown || s_art_px) && s_active_builder == build_now_playing) {
        show(build_now_playing);
    }
}

static void tick_now_playing(void)
{
    if (s_play_failed && s_active_builder == build_now_playing) {
        lv_obj_t *lbl = s_np_icy_lbl ? s_np_icy_lbl : s_np_prog_time;
        const char *txt = T(s_play_failed_local ? STR_PLAYBACK_FAILED : STR_STREAM_FAILED);
        if (lbl && strcmp(lv_label_get_text(lbl), txt) != 0) {
            lv_obj_set_style_text_color(lbl, lv_palette_main(LV_PALETTE_RED), 0);
            lv_label_set_text(lbl, txt);
        }
    }

    // Stream reconnect in progress (play_task retry loop): explain the silence
    // on the same line, normal color. The red failure text only shows if the
    // retries give up.
    if (s_play_retrying && !s_play_failed && s_active_builder == build_now_playing) {
        lv_obj_t *lbl = s_np_icy_lbl ? s_np_icy_lbl : s_np_prog_time;
        const char *txt = T(STR_RECONNECTING);
        if (lbl && strcmp(lv_label_get_text(lbl), txt) != 0) {
            lv_label_set_text(lbl, txt);
        }
    }

    // Live-update the web radio ICY "now playing" line on the local screen.
    if (!s_play_failed && !s_play_retrying && s_active_builder == build_now_playing && s_np_icy_lbl) {
        char icy[128];
        source_stream_title(icy, sizeof(icy));
        if (strcmp(lv_label_get_text(s_np_icy_lbl), icy) != 0) {
            lv_label_set_text(s_np_icy_lbl, icy);
        }
    }

    // The ICY line scrolls only while the panel is on: a circular scroll is a
    // running animation, and asleep it would keep rendering and SPI-flushing
    // that strip into a powered-off panel (same reason as the slider below).
    if (s_active_builder == build_now_playing && s_np_icy_lbl) {
        lv_label_long_mode_t want = s_asleep ? LV_LABEL_LONG_DOT : LV_LABEL_LONG_SCROLL_CIRCULAR;
        if (lv_label_get_long_mode(s_np_icy_lbl) != want) lv_label_set_long_mode(s_np_icy_lbl, want);
    }

    // Live-update the SD file progress slider/time (unless the user is dragging,
    // or the screen is asleep: LVGL would re-render and SPI-flush the strip every
    // second into the powered-off panel; on wake the next tick repaints).
    if (!s_asleep && !s_play_failed && s_active_builder == build_now_playing &&
        s_np_prog && !s_np_seeking) {
        uint32_t pos = 0, dur = 0;
        decode_progress(&pos, &dur);
        if (s_np_dur_override_ms > 0) {
            dur = s_np_dur_override_ms;  // exact RSS duration for podcasts
        }
        if (dur > 0) {
            lv_slider_set_value(s_np_prog, (int)((uint64_t)pos * 1000 / dur), LV_ANIM_OFF);
        }
        if (s_np_prog_time) {
            char tm[32], a[12], b[12];
            ss_fmt_time(a, sizeof(a), pos);
            ss_fmt_time(b, sizeof(b), dur);
            snprintf(tm, sizeof(tm), "%s / %s", a, b);
            if (strcmp(lv_label_get_text(s_np_prog_time), tm) != 0) {
                lv_label_set_text(s_np_prog_time, tm);
            }
        }
    }

    // Persist the podcast playback position periodically, regardless of which
    // screen is shown, so it survives a power loss (there is no shutdown hook
    // to save on instead). Throttled: only every RESUME_WRITE_INTERVAL_US, and
    // only once the position has actually moved.
    if (s_play_ctx == PLAY_CTX_PODCAST && s_resume.active &&
        (audio_is_active() || s_play_retrying) && play_worker_current()) {
        uint32_t pos = 0, dur = 0;
        decode_progress(&pos, &dur);
        uint32_t abs_pos = s_resume.cached_trimmed_mp3
                                ? pos + (uint32_t)s_play_podcast_skip_s * 1000
                                : pos;
        int64_t now = esp_timer_get_time();
        if (abs_pos != s_resume_last_pos_ms && now - s_resume_last_write_us >= RESUME_WRITE_INTERVAL_US) {
            s_resume.pos_ms = abs_pos;
            resume_persist();
            s_resume_last_pos_ms = abs_pos;
            s_resume_last_write_us = now;

            // Auto-mark as played if we reach 3/4 of the total duration.
            uint32_t total_dur = (s_np_dur_override_ms > 0) ? s_np_dur_override_ms : dur;
            if (total_dur > 0 && abs_pos >= (total_dur / 4) * 3) {
                if (s_play_eps && s_play_index >= 0 && (size_t)s_play_index < s_play_ep_count) {
                    played_mark(s_play_eps[s_play_index].episode_url);
                }
            }
        }
    }

    // Persist the generic/podcast/SD resume position periodically to the generic
    // resume store so it can be resumed across sessions when browsing SD files/podcasts.
    if ((s_play_ctx == PLAY_CTX_PODCAST || s_play_ctx == PLAY_CTX_SD) && audio_is_active() && play_worker_current()) {
        char path_or_url[PODCAST_URL_MAX + 1];  // full-length: the reader hashes the same string
        if (get_current_playing_path_or_url(path_or_url, sizeof(path_or_url))) {
            uint32_t pos = 0, dur = 0;
            decode_progress(&pos, &dur);
            uint32_t total_dur = (s_play_ctx == PLAY_CTX_PODCAST && s_np_dur_override_ms > 0)
                                 ? s_np_dur_override_ms : dur;
            int64_t now = esp_timer_get_time();
            if (pos != s_generic_resume_last_pos_ms && now - s_generic_resume_last_write_us >= RESUME_WRITE_INTERVAL_US) {
                podcast_resume_set(path_or_url, pos, total_dur);
                s_generic_resume_last_pos_ms = pos;
                s_generic_resume_last_write_us = now;
            }
        }
    }

    // Track the SD file's title/artist once the decoder has parsed the tags
    // (ID3v2 / Vorbis comments). Kept current whenever SD is playing so the mini
    // bar shows the title too; the now-playing labels update only while shown.
    if (s_play_ctx == PLAY_CTX_SD) {
        char t[64], a[64];
        decode_metadata(t, sizeof(t), a, sizeof(a));
        if (strcmp(t, s_meta_title) != 0) {
            strlcpy(s_meta_title, t, sizeof(s_meta_title));
            if (s_active_builder == build_now_playing && s_np_name) {
                lv_label_set_text(s_np_name, s_meta_title[0] ? s_meta_title : s_now_title);
            }
        }
        if (strcmp(a, s_meta_artist) != 0) {
            strlcpy(s_meta_artist, a, sizeof(s_meta_artist));
            if (s_active_builder == build_now_playing && s_np_artist) {
                lv_label_set_text(s_np_artist, s_meta_artist);
            }
        }
    }
}

// Apply a pending web remote command on the UI task (LVGL-safe).
static void tick_remote(void)
{
    if (s_remote_cmd >= 0) {
        int cmd = s_remote_cmd;
        s_remote_cmd = -1;
        s_rev_remote = true;  // a web command is not gated by the revision
        ui_remote_apply((ui_remote_t)cmd, s_remote_arg);
        s_rev_remote = false;
    }
}

// A track finished on its own: play the next item in the same list (SD folder
// or podcast episodes), or stop at the end of the list. Runs on the UI task so
// play_ctx_at (LVGL) is safe.
static void tick_advance(void)
{
    taskENTER_CRITICAL(&s_play_mux);
    bool advance = s_advance && s_advance_generation == s_play_generation && !s_stop_requested;
    s_advance = false;
    taskEXIT_CRITICAL(&s_play_mux);
    if (advance) {
        podcast_resume_clear(s_now_target);
        if (s_play_ctx == PLAY_CTX_PODCAST && s_resume.active) {
            s_resume.active = false;
            resume_persist();
        }
        // A3: the episode that just ended reached a real natural end (s_advance
        // is only set by play_task on source_sd_completed()/source_stream_completed(),
        // never on a user stop). Mark it played. This runs on the UI (LVGL) task,
        // same as played_contains() in build_episodes/ep_table_draw_cb, so
        // played.c needs no lock (see played.h).
        if (s_play_ctx == PLAY_CTX_PODCAST && s_play_eps &&
            s_play_index >= 0 && (size_t)s_play_index < s_play_ep_count) {
            played_mark(s_play_eps[s_play_index].episode_url);
            ESP_LOGI(TAG, "played: marked");
        }
        if (s_sleep_end_of_track) {
            // Sleep timer armed for "end of track": stop here instead of moving
            // to the next item. ui_stop() clears the timer (sleep_clear).
            ui_stop();
            toast(T(STR_SLEEP_STOPPED));
            ESP_LOGI(TAG, "sleep timer: fired");
            if (s_active_builder == build_now_playing) show(build_home);
        } else {
            int n = (s_play_ctx == PLAY_CTX_SD)      ? (int)s_play_sd_count
                  : (s_play_ctx == PLAY_CTX_PODCAST) ? (int)s_play_ep_count
                  : (s_play_ctx == PLAY_CTX_LIBRARY) ? (int)s_play_lib_count
                  : 0;
            if (n > 0) {
                if (s_play_index + 1 < n) {
                    play_ctx_at_ex(s_play_index + 1, s_active_builder == build_now_playing);
                } else {
                    // End of the list: explicitly stop. The natural decode end alone
                    // does not reliably silence the output when no next track reopens
                    // it (the symptom: sound lingers until Stop). ui_stop() runs the
                    // same path as the Stop button, which clears it. The toast tells
                    // the user why the sound ended, wherever they navigated to.
                    ui_stop();
                    toast(T(STR_END_OF_LIST));
                    if (s_active_builder == build_now_playing) show(build_home);
                }
            }
        }
    }
}

// Per-second context, built once by tick_1hz so every engine below sees the
// same instant and the SNTP step guard is evaluated in one place. cfg may be
// NULL, in which case the sunrise and alarm engines are skipped entirely.
typedef struct {
    const config_t *cfg;
    time_t          wall;     // epoch seconds
    struct tm       local;    // localtime_r of wall
    bool            step_ok;  // false on the tick that carries an SNTP jump
} tick_sec_t;

// ---- Listening stats (C3) ----
// Count one second of real listening (not paused, not the alarm
// beep) into today's bucket when the clock is valid. Persist on the
// periodic/rollover signal from stats_tick and on the play->idle
// edge, so a stopped session lands on flash promptly.
static void tick_stats_and_usage(void)
{
        static bool s_stats_session_prev;
        stats_source_t ssrc = STATS_SRC_RADIO;
        const char *stitle = "";
        bool listening = stats_classify(&ssrc, &stitle);
        if (listening && time_valid()) {
            time_t st = time(NULL);
            struct tm stm;
            localtime_r(&st, &stm);
            int date = (stm.tm_year + 1900) * 10000 + (stm.tm_mon + 1) * 100 + stm.tm_mday;
            if (stats_tick(date, ssrc, stitle)) stats_flush();
        }
        audio_source_t sa = audio_arbiter_active();
        bool session = (sa != AUDIO_SOURCE_NONE && sa != AUDIO_SOURCE_BEEP &&
                        sa != AUDIO_SOURCE_TUNER && sa != AUDIO_SOURCE_MEMO &&
                        sa != AUDIO_SOURCE_TONE) ||
                       source_sendspin_session_active();
        if (s_stats_session_prev && !session) stats_flush();  // play -> idle edge
        s_stats_session_prev = session;

        // ---- Parental daily usage limit accumulation ----
        // One second of usage = audible listening (same classification
        // as the stats: beep and tuner never count) or time with the
        // display awake. The alarm is exempt: its ring must never burn
        // the child's quota. Persisted to NVS on usage_tick's ~1/min
        // signal and on the play -> idle edge, so a power cycle loses
        // at most the last unsaved minute.
        static bool s_usage_counting_prev;
        bool counting = (listening || !s_asleep) &&
                        s_alarm_state != ALARM_RINGING && !s_alarm_beeping;
        int today = date_today();
        if (counting && today > 0) {
            if (usage_tick(today))
                config_saved(config_store_set_usage(usage_date(), usage_seconds()));
            // One-shot warning per day when 5 minutes of quota remain.
            const config_t *lc = config_store_get();
            if (lc && lc->daily_limit.enabled && s_limit_warn_date != today) {
                int rem = lc->daily_limit.minutes * 60 - usage_today(today);
                if (rem > 0 && rem <= 300) {
                    s_limit_warn_date = today;
                    toast(T(STR_LIMIT_5MIN));
                }
            }
        }
        if (s_usage_counting_prev && !counting && usage_date() > 0)
            config_saved(config_store_set_usage(usage_date(), usage_seconds()));
        s_usage_counting_prev = counting;
}

// Refresh the HH:MM labels that show a wall clock: the home screen clock and
// the alarm screens. Only while the screen owning them is active.
static void tick_clock_labels(void)
{
        // Not while asleep: nothing is rendered into a powered-off panel.
        if (s_active_builder == build_home && !s_asleep) home_header_sync();
        if (s_home_clock && s_active_builder == build_home) {
            bool visible = (np_current() == NP_NONE) && time_valid() && !s_asleep;
            if (visible) {
                time_t nowt = time(NULL);
                struct tm tmv;
                localtime_r(&nowt, &tmv);
                char buf[8];
                snprintf(buf, sizeof(buf), "%02d:%02d", tmv.tm_hour, tmv.tm_min);
                if (strcmp(lv_label_get_text(s_home_clock), buf) != 0) {
                    lv_label_set_text(s_home_clock, buf);
                }
            }
            // The weather card, when built, is what shows and hides.
            lv_obj_set_hidden(s_home_card ? s_home_card : s_home_clock, !visible);
        }
        if (s_agenda_date && s_active_builder == build_agenda) {
            char date[48];
            agenda_date_now(date, sizeof(date));
            if (strcmp(lv_label_get_text(s_agenda_date), date) != 0) {
                lv_label_set_text(s_agenda_date, date);
            }
        }
        if (s_alarm_time_lbl) {
            time_t nowt = time(NULL);
            struct tm tmv;
            localtime_r(&nowt, &tmv);
            char buf[8];
            snprintf(buf, sizeof(buf), "%02d:%02d", tmv.tm_hour, tmv.tm_min);
            if (strcmp(lv_label_get_text(s_alarm_time_lbl), buf) != 0) {
                lv_label_set_text(s_alarm_time_lbl, buf);
            }
        }
}

// ---- Sunrise light (C1), BEFORE the alarm block on purpose:
// on the fire tick the alarm takes over (alarm_fire runs
// exit_sleep, backlight 100, ringing screen) and this block
// sees the state change on its next tick (handoff). Quiet
// hours never block it: this path drives the panel and
// backlight directly, it passes through no user entry-point
// gate (same exemption-by-construction as alarm_fire). ----
static void tick_sunrise(const tick_sec_t *s)
{
        if (!s_sunrise_active) {
            if (s_alarm_state == ALARM_IDLE && time_valid() && s->step_ok &&
                s_asleep && !audio_is_active() && !source_sendspin_session_active()) {
                int mu = 0;
                int nf = alarm_next_fire(s->cfg->alarms, CFG_MAX_ALARMS, &s->local, &mu);
                if (nf >= 0 && s->cfg->alarms[nf].sunrise > 0 &&
                    mu >= 1 && mu <= s->cfg->alarms[nf].sunrise &&
                    !(nf == s_sunrise_block_idx &&
                      s->wall / 60 + mu == s_sunrise_block_min)) {
                    s_sunrise_active = true;
                    s_sunrise_idx = nf;
                    s_sunrise_pct = 5;
                    s_sunrise_log_tick = 0;
                    // Panel on, but s_asleep stays true (see the
                    // statics comment: neutralizes the sleep
                    // countdown, touch rides the normal wake path).
                    if (s_panel) esp_lcd_panel_disp_on_off(s_panel, true);
                    show(build_sunrise);
                    bl_set(5);
                    ESP_LOGI(TAG, "sunrise: start (alarm %d, %d min)",
                             nf + 1, s->cfg->alarms[nf].sunrise);
                }
            }
        } else if (s_alarm_state != ALARM_IDLE) {
            // The alarm fired last tick: the ringing screen is up at
            // backlight 100. Just end the ramp, no screen change.
            s_sunrise_active = false;
            ESP_LOGI(TAG, "sunrise: handoff to alarm");
        } else if (!s_asleep) {
            // Touch: the 50 ms wake check already ran exit_sleep
            // (backlight 100, touch swallowed). Normal wake = home.
            s_sunrise_active = false;
            sunrise_latch(s->cfg, s->wall);
            show(build_home);
            ESP_LOGI(TAG, "sunrise: canceled (touch)");
        } else if (audio_is_active() || source_sendspin_session_active()) {
            // Playback started (web remote / Music Assistant): full
            // brightness, keep a now-playing screen if one took over
            // (the Sendspin edge above may have shown it), else home.
            s_sunrise_active = false;
            sunrise_latch(s->cfg, s->wall);
            s_asleep = false;
            bl_set(100);
            lv_display_trigger_activity(s_disp);  // restart the sleep countdown
            if (s_active_builder != build_now_playing &&
                s_active_builder != build_sendspin_playing) show(build_home);
            ESP_LOGI(TAG, "sunrise: canceled (play)");
        } else if (s->step_ok) {
            // Ramp tick: recompute everything from the wall clock (an
            // SNTP step tick is skipped entirely via s->step_ok).
            int mu = 0;
            int nf = alarm_next_fire(s->cfg->alarms, CFG_MAX_ALARMS, &s->local, &mu);
            int sr = (nf >= 0) ? s->cfg->alarms[nf].sunrise : 0;
            if (nf != s_sunrise_idx || sr <= 0 || mu > sr) {
                // Disabled or retimed mid-ramp: back to the sleeping
                // state (home behind a dark panel, s_asleep stays true).
                s_sunrise_active = false;
                show(build_home);
                bl_set(0);
                if (s_panel) esp_lcd_panel_disp_on_off(s_panel, false);
                ESP_LOGI(TAG, "sunrise: canceled (disabled)");
            } else {
                int total = sr * 60;
                int left = (int)((s->wall / 60 + mu) * 60 - s->wall);  // seconds to fire
                int pct = 5 + 95 * (total - left) / total;
                if (pct < 5) pct = 5;
                if (pct > 100) pct = 100;
                if (pct != s_sunrise_pct) {
                    s_sunrise_pct = pct;
                    bl_set(pct);
                }
                if (++s_sunrise_log_tick >= 30) {  // ramp evidence in /api/logs
                    s_sunrise_log_tick = 0;
                    ESP_LOGI(TAG, "sunrise: ramp %d%%", pct);
                }
            }
        }
}

// The alarm state machine: fire on a matching minute (latched), re-fire a
// snooze, and drive a ringing alarm (volume ramp, beep fallback, auto-stop).
static void tick_alarm(const tick_sec_t *s)
{
        switch (s_alarm_state) {
        case ALARM_IDLE:
            // Fire on the exact minute of an enabled day, once per alarm
            // (latched). The step guard drops the tick that carries an
            // SNTP jump. When several alarms match the same minute, the
            // lowest index wins (first hit in the loop fires and breaks).
            for (int ai = 0; ai < CFG_MAX_ALARMS; ai++) {
                const config_alarm_t *aa = &s->cfg->alarms[ai];
                if (aa->enabled && time_valid() && s->step_ok &&
                    s->local.tm_hour == aa->hour && s->local.tm_min == aa->minute &&
                    (aa->days & (1 << ((s->local.tm_wday + 6) % 7))) &&
                    (alarm_latch_key(&s->local) != s_alarm_fired_min[ai])) {
                    alarm_fire(ai);
                    break;
                }
            }
            break;
        case ALARM_SNOOZED:
            if (!s->cfg->alarms[s_alarm_active_idx].enabled) {
                s_alarm_state = ALARM_IDLE;  // disabled while snoozed
            } else if (s->wall >= s_alarm_snooze_until) {
                alarm_fire(s_alarm_active_idx);  // epoch math, no step guard needed
            }
            break;
        case ALARM_RINGING: {
            lv_display_trigger_activity(s_disp);  // never sleep mid-ring
            long elapsed_s = (long)((esp_timer_get_time() - s_alarm_ring_start_us) / 1000000);
            // Volume ramp: the ramp owns the volume for the first 60 s,
            // v = start + (target-start)*elapsed/60, then it lands on the
            // target ONCE and hands the volume back. Re-asserting the
            // target every tick after that fought a sleepy human turning
            // the volume down, which contradicts the 60 s contract.
            // audio_set_volume clamps to volume_max.
            int target = s->cfg->alarms[s_alarm_active_idx].volume;
            int rstart = target * 15 / 100;
            if (rstart < 5) rstart = 5;
            if (elapsed_s < 60) {
                int v = rstart + (int)((target - rstart) * elapsed_s / 60);
                if (v != audio_get_volume()) audio_set_volume(v);
            } else if (!s_alarm_ramp_done) {
                s_alarm_ramp_done = true;
                audio_set_volume(target);
            }
            // Late failure: the source never produced audio (unreachable
            // stream, or a track shorter than the ring). Beep instead so
            // the alarm keeps sounding. s_play_failed is read-only here;
            // the now-playing consumer never runs on the ringing screen.
            // Gate on the beep actually SOUNDING (arbiter == BEEP), not on
            // s_alarm_beeping: if a REQ_BEEP was clobbered in the queue or
            // beep_run could not acquire the arbiter, s_alarm_beeping would
            // wedge the retry and the alarm would stay silent. Re-firing an
            // already-pending beep is harmless (single-slot queue).
            if (audio_arbiter_active() == AUDIO_SOURCE_BEEP && audio_is_active()) {
                s_alarm_beep_confirmed = true;
            }
            if (!s_alarm_beep_confirmed &&
                (s_play_failed || (!audio_is_active() && elapsed_s > 20))) {
                beep_start();
            }
            // Reflect the beep takeover on the ringing screen's source line.
            if (s_alarm_beeping && s_alarm_src_lbl &&
                strcmp(lv_label_get_text(s_alarm_src_lbl), T(STR_ALARM_BEEP)) != 0) {
                lv_label_set_text(s_alarm_src_lbl, T(STR_ALARM_BEEP));
            }
            // Auto-stop at 30 min, or the instant this alarm is disabled
            // (the kill switch): it targets the active alarm only.
            if (elapsed_s >= 30 * 60 || !s->cfg->alarms[s_alarm_active_idx].enabled) {
                alarm_finish(false);
            }
            break;
        }
        }
}

// Edge-triggered home rebuild on an alarm-state change, so the snooze
// reminder line appears/disappears (net-state rebuild pattern).
static void tick_alarm_screen_edge(void)
{
        if (s_alarm_state != s_alarm_state_shown) {
            s_alarm_state_shown = s_alarm_state;
            if (s_active_builder == build_home) show(build_home);
        }
}

// ---- Sleep timer engine (A2) ----
// esp_timer based, so an SNTP wall-clock jump cannot affect it. Runs
// after the alarm block on purpose: alarm_fire() (above) already
// clears the sleep timer, so if both would land on the same tick the
// alarm wins and s_sleep_stop_at_us is already 0 here.
// End-of-track only fires from the s_advance hook, which the current
// source may not have anymore (armed on an SD/podcast/library list,
// then the user switched to a radio or Sendspin took over). Convert
// to the 60-minute deadline, same rule as arming on such a source.
static void tick_sleep_engine(int64_t now_us)
{
        if (s_sleep_end_of_track && !sleep_has_track_end()) {
            ESP_LOGI(TAG, "sleep timer: no track end anymore, falling back to 60 min");
            sleep_arm(60);
        }
        // Fade-out in the last SLEEP_FADE_MS. Not during a Sendspin session:
        // local volume edges are published to Music Assistant, which would
        // record the ramp as the user's volume.
        if (s_sleep_stop_at_us != 0 && !s_sleep_fade_off &&
            !source_sendspin_session_active()) {
            int64_t left_ms = (s_sleep_stop_at_us - now_us) / 1000;
            if (left_ms < SLEEP_FADE_MS && left_ms > 0) {
                if (s_sleep_fade_saved < 0) {
                    s_sleep_fade_saved = audio_get_volume();
                    s_sleep_fade_last = s_sleep_fade_saved;
                    ESP_LOGI(TAG, "sleep timer: fading out from volume %d", s_sleep_fade_saved);
                }
                if (audio_get_volume() != s_sleep_fade_last) {
                    // The user moved the volume: keep theirs, stop fading.
                    ESP_LOGI(TAG, "sleep timer: fade cancelled by a volume change");
                    s_sleep_fade_saved = -1;
                    s_sleep_fade_off = true;
                } else {
                    s_sleep_fade_last = sleep_fade_vol(s_sleep_fade_saved, left_ms, SLEEP_FADE_MS);
                    audio_set_volume(s_sleep_fade_last);
                }
            }
        }
        if (s_sleep_stop_at_us != 0 && now_us >= s_sleep_stop_at_us) {
            ESP_LOGI(TAG, "sleep timer: fired");
            if (source_sendspin_session_active()) source_sendspin_command(SENDSPIN_CMD_STOP);
            if (audio_is_active()) ui_stop();
            if (s_active_builder == build_now_playing ||
                s_active_builder == build_sendspin_playing) show(build_home);
            toast(T(STR_SLEEP_STOPPED));
            sleep_clear();  // ui_stop() already does this when local audio was active
        }
        // Idle safety net: a source can die on its own (dead stream, decode
        // error) without ever calling ui_stop, which would otherwise leave
        // the timer armed with nothing left to stop. Debounced 5 s: right
        // after arming, audio_is_active() (s_open in audio.c) can still read
        // false for a moment while a radio/podcast stream is connecting
        // (TLS handshake, CDN redirect, prebuffer), and a bare one-tick check
        // would wrongly disarm a timer set during that window.
        static int s_sleep_idle_ticks;
        if (s_sleep_choice != 0 && !audio_is_active() && !source_sendspin_session_active()) {
            if (++s_sleep_idle_ticks >= 5) sleep_clear();
        } else {
            s_sleep_idle_ticks = 0;
        }
        // Countdown label, only while a screen showing it is active (same
        // gating as the alarm/home clock labels above).
        if (s_active_builder == build_now_playing || s_active_builder == build_sendspin_playing) {
            sleep_label_refresh();
        }
}

// Parental block (quiet hours or exhausted daily limit),
// edge-triggered. Runs after the alarm block on purpose: if the
// alarm minute equals the block start, the alarm fires first and
// the enter-edge skips the stop (the alarm always wins).
static void tick_parental_block(void)
{
        bool q = quiet_active();
        bool blocked = q || limit_hit();
        if ((int)blocked != s_block_applied) {
            bool first = (s_block_applied == -1);
            s_block_applied = (int)blocked;
            if (blocked && !first && s_alarm_state == ALARM_IDLE && !s_alarm_beeping &&
                !s_tmr_ringing) {  // the countdown ring is exempt, like the alarm
                if (source_sendspin_session_active())
                    source_sendspin_command(SENDSPIN_CMD_STOP);
                // Also stop a stream reconnect in progress (audio is inactive
                // between attempts, but the retry loop would otherwise bring
                // the stream back during the window). ui_stop sets
                // s_stop_requested, which ends the retries.
                if (audio_is_active() || s_play_retrying) ui_stop();
                if (s_active_builder == build_now_playing ||
                    s_active_builder == build_sendspin_playing ||
                    s_active_builder == build_game ||
                    s_active_builder == build_game_setup ||
                    s_active_builder == build_talkie ||
                    s_active_builder == build_metronome ||
                    s_active_builder == build_drone) show(build_home);
                toast(q ? T(STR_QUIET_HOURS) : T(STR_LIMIT_REACHED));
                ESP_LOGI(TAG, "%s, playback stopped",
                         q ? "quiet hours: window opened" : "daily limit: quota reached");
            }
            if (!blocked && !first) ESP_LOGI(TAG, "parental block lifted");
            if (s_active_builder == build_home) show(build_home);  // grey/un-grey tiles
        }
}

// The once-per-second half of the UI tick. The call order below is load-bearing:
// each constraint is stated at its call site.
static void tick_1hz(void)
{
    static int64_t s_clock_last_us;
    int64_t now = esp_timer_get_time();
    if (now - s_clock_last_us < 1000000) return;
    s_clock_last_us = now;

    tick_stats_and_usage();
    tick_clock_labels();
    usage_screen_refresh();  // display only, position in this list not load-bearing
    upd_screen_refresh();    // same: status line, buttons, and the menu-dot edge

    tick_sec_t sec = { .cfg = config_store_get(), .wall = time(NULL) };
    long step = (long)(sec.wall - s_last_wall);
    s_last_wall = sec.wall;
    sec.step_ok = (step >= 0 && step <= 5);  // skip SNTP correction ticks
    localtime_r(&sec.wall, &sec.local);
    if (sec.cfg) {
        tick_sunrise(&sec);  // BEFORE the alarm on purpose (see the function)
        tick_alarm(&sec);
    }
    tick_alarm_screen_edge();
    // AFTER the alarm on purpose: alarm_fire() already cleared the sleep timer,
    // so when both land on the same tick the alarm wins.
    tick_sleep_engine(now);
    // AFTER the alarm on purpose: if the alarm minute equals the window start,
    // the alarm fires first and the enter-edge skips the stop.
    tick_parental_block();
    tick_revision();  // position not load-bearing
}


// Reload the episodes screen once a podcast refresh finishes on the worker,
// and surface a failed refresh instead of silently showing the stale list.
static void tick_refresh_done(void)
{
    taskENTER_CRITICAL(&s_refresh_mux);
    bool done = s_refresh_done;
    bool ok = s_refresh_ok;
    s_refresh_done = false;
    taskEXIT_CRITICAL(&s_refresh_mux);
    if (done) {
        if (s_active_builder == build_episodes) {
            show(build_episodes);
            if (!ok && s_ep_msg) {
                lv_label_set_text(s_ep_msg, T(STR_REFRESH_FAILED));
            }
        }
    }
}

// Rebuild the home screen when connectivity changes, so the network sources
// grey out or re-enable themselves without the user leaving the screen. Also
// leave the provisioning screen as soon as Wi-Fi connects (net keeps retrying
// in the background while the setup AP is up): without this the user is
// stranded on the QR screen even though the device is already online.
static void tick_net_change(void)
{
    net_state_t ns = net_state();
    if (ns != s_last_net) {
        s_last_net = ns;
        if (s_active_builder == build_setup && ns == NET_STATE_CONNECTED) {
            show(build_home);
        } else if (ns == NET_STATE_PROVISIONING && esp_timer_get_time() < 15 * 1000000LL) {
            // A device with no credentials reaches PROVISIONING moments after
            // boot (the UI starts before the network now): show the setup QR
            // screen, whatever is on screen (this early the user cannot be deep
            // into anything, and without Wi-Fi nothing else works). Only early
            // in boot: the late (~30 s) fallback AP must not hijack the screen
            // from a user already navigating or playing SD.
            show(build_setup);
        } else if (s_active_builder == build_home) {
            show(build_home);
        } else if (s_active_builder == build_episodes) {
            // Re-grey / un-grey the non-downloaded episodes on Wi-Fi changes.
            show(build_episodes);
        }
    }
}

// Wake on the BOOT button, then the screen-sleep countdown. Last on purpose:
// every engine above may have called lv_display_trigger_activity().
static void tick_wake_and_sleep(void)
{
    if (gpio_get_level(BOARD_BOOT_BTN_GPIO) == 0) {  // BOOT pressed (active low)
        lv_display_trigger_activity(s_disp);
    }
    uint32_t inactive = lv_display_get_inactive_time(s_disp);
    if (s_asleep) {
        if (inactive < 400) exit_sleep();
    } else if (s_sleep_ms > 0 && inactive >= s_sleep_ms &&
               s_active_builder != build_tuner &&
               s_active_builder != build_talkie &&
               !s_tone_running &&
               !lyrics_keeps_awake() &&
               !(s_active_builder == build_stopwatch && s_sw.running) &&
               !(s_active_builder == build_timer && s_tmr.state == CHRONO_TMR_RUNNING) &&
               s_memo_state != MEMO_UI_RECORDING) {
        // No screen sleep while tuning, recording a memo, playing a tone
        // (the player watches the beat), or in a talkie session: the user watches without touching (and waits for the
        // correspondent's messages, which must not play to a dark panel).
        enter_sleep();
    }
}

static void tick_config_save(void)
{
    if (s_alarm_rebuild_pending) {
        s_alarm_rebuild_pending = false;
        if (s_active_builder == build_alarm_edit) show(build_alarm_edit);
    }
    if (__atomic_exchange_n(&s_save_failed_pending, false, __ATOMIC_ACQ_REL))
        toast(T(STR_SAVE_FAILED));
}

static void sleep_timer_cb(lv_timer_t *t)
{
    (void)t;

    tick_screenshot();
    tick_stats_reset();
    tick_usage_reset();  // before tick_1hz and tick_parental_block: the block lifts in this tick
    tick_agenda();  // before tick_nav_request: a debug-nav to the agenda sees the data just pushed
    tick_notif();   // same reason, for "notif" and "notif_act1"
    tick_nav_request();
    tick_download_scheduler();
    tick_apply_config();
    tick_tuner();
    tick_tone();
    tick_chrono();
    tick_memo_talkie();
    tick_sd_presence();
    tick_sd_low_alert();
    tick_favorites();
    tick_volume_limit();
    tick_sendspin();
    tick_art();  // before tick_now_playing: a rebuild here re-creates its labels
    tick_ss_art();  // after tick_sendspin: a rebuild here re-creates its labels too
    tick_now_playing();
    tick_ma();      // its own screens only; position not load-bearing
    tick_lyrics();  // after tick_art, tick_ss_art and tick_now_playing: it may rebuild the playing screen they just refreshed
    tick_remote();
    tick_advance();
    mini_bar_update();  // persistent now-playing bar across screens
    tick_1hz();
    tick_refresh_done();
    tick_config_save();
    tick_net_change();
    tick_buttons();  // before tick_wake_and_sleep: a press triggers activity
    tick_wake_and_sleep();
}

esp_err_t ui_start(i2c_master_bus_handle_t i2c_bus)
{
    s_play_q = xQueueCreate(1, sizeof(play_req_t));
    ESP_RETURN_ON_FALSE(s_play_q, ESP_ERR_NO_MEM, TAG, "play queue alloc failed");

    // SD and library browse name tables (~18 KB): PSRAM, not internal .bss
    // (internal RAM is the scarce resource; these are task-only data buffers).
    s_sd_names = heap_caps_calloc(SD_LIST_MAX, sizeof(*s_sd_names), MALLOC_CAP_SPIRAM);
    s_lib_names = heap_caps_calloc(LIB_DISP_MAX, sizeof(*s_lib_names), MALLOC_CAP_SPIRAM);
    s_lib_albumartists = heap_caps_calloc(LIB_DISP_MAX, sizeof(*s_lib_albumartists), MALLOC_CAP_SPIRAM);
    s_as_dd_opts = heap_caps_calloc(1, AS_DD_OPTS_SIZE, MALLOC_CAP_SPIRAM);
    ESP_RETURN_ON_FALSE(s_sd_names && s_lib_names && s_lib_albumartists && s_as_dd_opts,
                        ESP_ERR_NO_MEM, TAG, "browse tables alloc failed");

    // Resume any persisted background download job after a reboot. Set the idle
    // clock far in the past so the scheduler can start it as soon as Wi-Fi is up.
    if (config_store_get_dljob(&s_dljob) != ESP_OK) memset(&s_dljob, 0, sizeof(s_dljob));
    // Load a persisted podcast resume point, if any. Not acted on here: it is
    // used lazily when the user re-selects that episode (play_ctx_at_ex).
    if (config_store_get_resume(&s_resume) != ESP_OK) memset(&s_resume, 0, sizeof(s_resume));
    // Seed the daily usage counter so a power cycle cannot reset the child's
    // consumed time (a stale day is discarded by usage.c on the first tick).
    uint32_t use_day = 0, use_sec = 0;
    if (config_store_get_usage(&use_day, &use_sec) == ESP_OK)
        usage_seed((int)use_day, (int)use_sec);
    s_audio_idle_since_us = esp_timer_get_time();  // idle measured from boot: jobs and
                                                   // auto-maintenance run after 5 min idle
    lang_set_code(config_store_get()->ui.lang);    // apply the saved UI language
    apply_tz(config_store_get()->ui.tz);            // apply the saved timezone
    strlcpy(s_tz_applied, config_store_get()->ui.tz, sizeof(s_tz_applied));
    // 16 KB stack: enough now that the decoders are heap-allocated. (32 KB could
    // not be allocated contiguously this late in boot and failed silently.)
    // Pin to core 1 so the decoder always has CPU even while WiFi (core 0) and
    // the LVGL UI render a fast scroll: otherwise the decode wake-up can slip
    // past the I2S DMA drain and the audio drops out.
    // The stack MUST stay in internal RAM (no xTaskCreateWithCaps/PSRAM here):
    // this task writes to flash (dljob/resume persist in NVS, RSS manifests on
    // LittleFS), and flash writes disable the cache, making a PSRAM stack
    // unreachable mid-operation (crash).
    if (xTaskCreatePinnedToCore(play_task, "ui_play", 16384, NULL, 5, NULL, 1) != pdPASS) {
        ESP_LOGE(TAG, "failed to create play task");
    }

    esp_lcd_panel_io_handle_t io = NULL;
    ESP_LOGI(TAG, "display: panel_invert=%d panel_mirror_x=%d",
             config_store_get()->ui.panel_invert, config_store_get()->ui.panel_mirror_x);
    ESP_RETURN_ON_ERROR(init_display(&io, &s_panel), TAG, "display init failed");

    lvgl_port_cfg_t port_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    port_cfg.task_affinity = 0;  // keep LVGL on core 0; core 1 is reserved for audio
    ESP_RETURN_ON_ERROR(lvgl_port_init(&port_cfg), TAG, "lvgl port init failed");

    lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = io,
        .panel_handle = s_panel,
        .buffer_size = LCD_HRES * 40,
        // Single internal-RAM DMA buffer. A PSRAM double buffer made scrolling
        // smoother but pushed render+flush traffic onto the PSRAM bus, which
        // contended with the audio pipeline and caused dropouts while scrolling
        // large lists. Smooth scrolling comes from the static row titles instead.
        .double_buffer = false,
        .hres = LCD_HRES,
        .vres = LCD_VRES,
        .monochrome = false,
        // The ES3C28P panel is mirrored on X by default; ui.panel_mirror_x
        // (default 1) is the web-page escape hatch for another panel batch.
        // Boot-applied: the port derives every later rotation from this base.
        .rotation = { .mirror_x = config_store_get()->ui.panel_mirror_x != 0 },
        .flags = {
            .buff_dma = true,
            .swap_bytes = true,
        },
    };
    s_disp = lvgl_port_add_disp(&disp_cfg);
    ESP_RETURN_ON_FALSE(s_disp, ESP_FAIL, TAG, "add disp failed");

    esp_lcd_touch_handle_t touch = NULL;
    if (init_touch(i2c_bus, &touch) == ESP_OK) {
        lvgl_port_touch_cfg_t touch_cfg = { .disp = s_disp, .handle = touch };
        s_touch_indev = lvgl_port_add_touch(&touch_cfg);
    } else {
        ESP_LOGW(TAG, "touch init failed, continuing without touch");
    }

    gpio_config_t btn = {
        .pin_bit_mask = 1ULL << BOARD_BOOT_BTN_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&btn);

    const config_t *cfg = config_store_get();
    s_sleep_ms = (cfg && cfg->ui.screen_sleep_seconds > 0)
                 ? (uint32_t)cfg->ui.screen_sleep_seconds * 1000 : 0;
    if (cfg) audio_set_volume_limit(cfg->ui.volume_max);  // before the volume
    if (cfg && cfg->ui.volume >= 0 && cfg->ui.volume <= 100) {
        audio_set_volume(cfg->ui.volume);  // apply the configured default volume
    }

    // Screenshot handoff primitives (web server -> LVGL task). Created before the
    // timer so a request can never race an unbuilt semaphore.
    s_shot_lock = xSemaphoreCreateMutex();
    s_shot_done = xSemaphoreCreateBinary();

    if (lvgl_port_lock(0)) {
        // Register our child theme once: it inherits the LVGL default theme
        // (parent applies first) and its apply_cb attaches the per-theme style
        // layer to every new screen and button (see bugne_theme_apply).
        for (int i = 0; i < THEME_STYLE_COUNT; i++) lv_style_init(THEME_STYLES[i]);
        lv_theme_t *base = lv_display_get_theme(s_disp);
        s_bugne_theme = *base;
        lv_theme_set_parent(&s_bugne_theme, base);
        lv_theme_set_apply_cb(&s_bugne_theme, bugne_theme_apply);
        lv_display_set_theme(s_disp, &s_bugne_theme);
        // Apply the stored orientation and theme before anything is built, so
        // the first screen and the mini bar come up right.
        if (cfg && cfg->ui.orientation == 1) apply_orientation(true);
        if (cfg) apply_theme(cfg->ui.dark == 1, cfg->ui.accent);
        create_mini_bar();  // on the top layer, persists across screen changes
        show(net_state() == NET_STATE_PROVISIONING ? build_setup : build_home);
        // Poll often (50 ms) so a wake-up touch is caught and cancelled before
        // the finger lifts, otherwise it would click the button underneath.
        lv_timer_create(sleep_timer_cb, 50, NULL);
        lvgl_port_unlock();
    }
    // Backlight stayed off through init (no boot flash); the LVGL task renders
    // the first frame within one refresh period, so a tiny delay is enough to
    // light up on a drawn home screen instead of calling lv_refr_now from this
    // task (rendering from outside the LVGL task proved unsafe at boot).
    vTaskDelay(pdMS_TO_TICKS(120));
    bl_set(100);

    ESP_LOGI(TAG, "UI started");
    return ESP_OK;
}
