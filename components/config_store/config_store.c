// config_store: NVS + LittleFS, plus loading and validating config.json.
#include "config_store.h"
#include "button_pins.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_littlefs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "cJSON.h"
#include "psa/crypto.h"

static const char *TAG = "config_store";

#define LFS_BASE_PATH    "/littlefs"
#define LFS_PARTITION    "littlefs"
#define CONFIG_PATH      LFS_BASE_PATH "/config.json"
#define CONFIG_TMP_PATH  LFS_BASE_PATH "/config.tmp"
#define CONFIG_FILE_MAX  32768  // hard cap on config.json size

// The in-memory config is ~31 KB (dominated by the 50 podcast slots): it is
// allocated from PSRAM at the top of config_store_init instead of sitting in
// internal .bss (the scarce resource). The alias macro keeps every existing
// s_config.x / &s_config call site unchanged. Nothing touches the config
// before config_store_init (it is the first init in app_main, and fatal).
static config_t *s_cfg;
#define s_config (*s_cfg)
static bool s_ready;
// True when s_config reflects config.json (parsed, or freshly written as
// defaults). False when the file exists but could not be used and the device
// runs on in-memory defaults: see config_store_loaded().
static bool s_cfg_loaded;
static SemaphoreHandle_t s_lock;

static int clampi(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static void set_defaults(config_t *c)
{
    memset(c, 0, sizeof(*c));
    c->schema_version = CFG_SCHEMA_VERSION;
    c->device_name[0] = '\0';  // empty -> consumers fall back to "Bugne <id>"
    c->ha.url[0] = '\0';
    c->ha.entity_id[0] = '\0';
    c->ma.url[0] = '\0';
    c->webradio_count = 0;
    c->podcast_count = 1;
    c->podcasts[0].id = 1;
    strlcpy(c->podcasts[0].title, "Les P'tits Bateaux", sizeof(c->podcasts[0].title));
    strlcpy(c->podcasts[0].rss_url, "https://radiofrance-podcast.net/podcast09/rss_10019.xml", sizeof(c->podcasts[0].rss_url));
    c->podcasts[0].skip_seconds = 0;
    c->ui.volume = 60;
    c->ui.volume_max = 100;
    c->ui.screen_sleep_seconds = 30;
    strlcpy(c->ui.lang, "en", sizeof(c->ui.lang));
    c->ui.orientation = 0;
    c->ui.panel_invert = 1;   // the ES3C28P panel needs both (AGENTS.md display notes)
    c->ui.panel_mirror_x = 1;
    c->ui.dark = 1;    // dark: matches the look Bugne always had
    c->ui.accent = 0;  // blue
    c->ui.game = 1;    // times-tables game shown on home
    c->ui.revision = 0;  // forced revision off
    c->ui.tuner = 1;   // instrument tuner shown on home
    c->ui.lyrics = 0;  // lyrics are unfiltered text: a parent turns them on
    c->ui.timer = 0;   // chrono tile hidden: existing configs see no change
    c->ui.memo_rx = 1; // accept voice memos from other Bugnes
    c->ui.podcast_new_badge = 0;  // new-episode dots off: existing configs see no change
    strlcpy(c->ui.tz, "CET-1CEST,M3.5.0,M10.5.0/3", sizeof(c->ui.tz));  // Paris

    for (int i = 0; i < CFG_MAX_ALARMS; i++) {
        c->alarms[i].enabled = 0;
        c->alarms[i].hour = 7;
        c->alarms[i].minute = 0;
        c->alarms[i].days = 0x7F;  // every day
        c->alarms[i].source = 0;   // web radio
        c->alarms[i].radio_id = 0;
        c->alarms[i].sd_path[0] = '\0';
        c->alarms[i].sd_title[0] = '\0';
        c->alarms[i].volume = 50;
        c->alarms[i].sunrise = 5;  // sunrise light on by default (only acts while asleep)
    }

    // Quiet hours: prefills only, both windows disabled by default.
    c->quiet[0].enabled = 0;
    c->quiet[0].start_hour = 19;
    c->quiet[0].start_minute = 0;
    c->quiet[0].end_hour = 7;
    c->quiet[0].end_minute = 0;
    c->quiet[0].days = 0x7F;  // every day
    c->quiet[1].enabled = 0;
    c->quiet[1].start_hour = 13;
    c->quiet[1].start_minute = 0;
    c->quiet[1].end_hour = 14;
    c->quiet[1].end_minute = 0;
    c->quiet[1].days = 0x7F;  // every day

    // Daily usage limit: prefill only, disabled by default.
    c->daily_limit.enabled = 0;
    c->daily_limit.minutes = 120;
}

// Overlay one alarm object's fields onto an already-defaulted config_alarm_t.
// Shared by the legacy single "alarm" object and each entry of the "alarms"
// array, so both parse and clamp identically.
static void parse_one_alarm(const cJSON *alarm, config_alarm_t *a)
{
    const cJSON *en = cJSON_GetObjectItemCaseSensitive(alarm, "enabled");
    if (cJSON_IsNumber(en)) a->enabled = clampi(en->valueint, 0, 1);
    const cJSON *hr = cJSON_GetObjectItemCaseSensitive(alarm, "hour");
    if (cJSON_IsNumber(hr)) a->hour = clampi(hr->valueint, 0, 23);
    const cJSON *mn = cJSON_GetObjectItemCaseSensitive(alarm, "minute");
    if (cJSON_IsNumber(mn)) a->minute = clampi(mn->valueint, 0, 59);
    const cJSON *dy = cJSON_GetObjectItemCaseSensitive(alarm, "days");
    if (cJSON_IsNumber(dy)) {
        int d = dy->valueint & 0x7F;
        a->days = d ? d : 0x7F;  // 0 or missing -> every day
    }
    const cJSON *src = cJSON_GetObjectItemCaseSensitive(alarm, "source");
    if (cJSON_IsNumber(src)) a->source = clampi(src->valueint, 0, 1);
    const cJSON *rid = cJSON_GetObjectItemCaseSensitive(alarm, "radio_id");
    if (cJSON_IsNumber(rid)) a->radio_id = rid->valueint;
    const cJSON *sp = cJSON_GetObjectItemCaseSensitive(alarm, "sd_path");
    if (cJSON_IsString(sp) && sp->valuestring)
        strlcpy(a->sd_path, sp->valuestring, sizeof(a->sd_path));
    const cJSON *st = cJSON_GetObjectItemCaseSensitive(alarm, "sd_title");
    if (cJSON_IsString(st) && st->valuestring)
        strlcpy(a->sd_title, st->valuestring, sizeof(a->sd_title));
    const cJSON *vol = cJSON_GetObjectItemCaseSensitive(alarm, "volume");
    if (cJSON_IsNumber(vol)) a->volume = clampi(vol->valueint, 5, 100);
    const cJSON *sr = cJSON_GetObjectItemCaseSensitive(alarm, "sunrise");
    if (cJSON_IsNumber(sr)) a->sunrise = clampi(sr->valueint, 0, 15);
}

// Ids must be unique and positive: alarms and favorites reference a webradio BY
// ID (deliberately, so a web reorder cannot repoint them), and the fallback id
// for an entry that has none is positional, so a hand-edited or restored config
// can collide. Renumbers only the offenders, so every well-formed id survives.
static void dedup_ids(int *ids, size_t n)
{
    int max = 0;
    for (size_t i = 0; i < n; i++) {
        if (ids[i] > max) max = ids[i];
    }
    for (size_t i = 0; i < n; i++) {
        bool dup = (ids[i] <= 0);
        for (size_t j = 0; !dup && j < i; j++) {
            if (ids[j] == ids[i]) dup = true;
        }
        if (dup) ids[i] = ++max;
    }
}

// Overlay parsed JSON onto an already-defaulted config. Missing fields keep
// their defaults. All strings are bounded. An entry without its required URL is
// skipped. Treat every value as untrusted. Takes the target explicitly so a web
// full-replace can parse into scratch memory and leave the live config alone
// until the save is known to have succeeded.
static void load_from_json(config_t *c, const cJSON *root)
{
    const cJSON *dev = cJSON_GetObjectItemCaseSensitive(root, "device");
    if (cJSON_IsObject(dev)) {
        const cJSON *name = cJSON_GetObjectItemCaseSensitive(dev, "name");
        if (cJSON_IsString(name) && name->valuestring) {
            strlcpy(c->device_name, name->valuestring, sizeof(c->device_name));
        }
    }

    const cJSON *ha = cJSON_GetObjectItemCaseSensitive(root, "ha");
    if (cJSON_IsObject(ha)) {
        const cJSON *url = cJSON_GetObjectItemCaseSensitive(ha, "url");
        if (cJSON_IsString(url) && url->valuestring) {
            strlcpy(c->ha.url, url->valuestring, sizeof(c->ha.url));
        }
        const cJSON *eid = cJSON_GetObjectItemCaseSensitive(ha, "entity_id");
        if (cJSON_IsString(eid) && eid->valuestring) {
            strlcpy(c->ha.entity_id, eid->valuestring, sizeof(c->ha.entity_id));
        }
    }

    const cJSON *ma = cJSON_GetObjectItemCaseSensitive(root, "ma");
    if (cJSON_IsObject(ma)) {
        const cJSON *url = cJSON_GetObjectItemCaseSensitive(ma, "url");
        if (cJSON_IsString(url) && url->valuestring) {
            strlcpy(c->ma.url, url->valuestring, sizeof(c->ma.url));
        }
    }

    const cJSON *radios = cJSON_GetObjectItemCaseSensitive(root, "webradios");
    if (cJSON_IsArray(radios)) {
        // A present array REPLACES the list: load_from_json overlays onto a
        // defaulted config (both at boot and in config_store_write_json), so
        // without this reset the default entry stayed at index 0 and every
        // parse appended the file's list after it (bench-proven 2026-08-23:
        // the default podcast reappeared and dedup_ids renumbered the real
        // first feed). An ABSENT key keeps the defaults (partial-post rule).
        c->webradio_count = 0;
        int n = cJSON_GetArraySize(radios);
        for (int i = 0; i < n && c->webradio_count < CFG_MAX_WEBRADIOS; i++) {
            const cJSON *it = cJSON_GetArrayItem(radios, i);
            if (!cJSON_IsObject(it)) continue;
            const cJSON *url = cJSON_GetObjectItemCaseSensitive(it, "url");
            if (!cJSON_IsString(url) || !url->valuestring || url->valuestring[0] == '\0') continue;
            const cJSON *id = cJSON_GetObjectItemCaseSensitive(it, "id");
            const cJSON *nm = cJSON_GetObjectItemCaseSensitive(it, "name");
            config_webradio_t *w = &c->webradios[c->webradio_count++];
            w->id = cJSON_IsNumber(id) ? id->valueint : (int)c->webradio_count;
            strlcpy(w->name, (cJSON_IsString(nm) && nm->valuestring) ? nm->valuestring : "", sizeof(w->name));
            strlcpy(w->url, url->valuestring, sizeof(w->url));
            // The web form posts checkbox values as a number; accept a string too.
            const cJSON *sp = cJSON_GetObjectItemCaseSensitive(it, "skip_preroll");
            int spv = cJSON_IsNumber(sp) ? sp->valueint
                    : (cJSON_IsString(sp) && sp->valuestring) ? atoi(sp->valuestring) : 0;
            w->skip_preroll = spv ? 1 : 0;
        }
        int ids[CFG_MAX_WEBRADIOS];
        for (size_t i = 0; i < c->webradio_count; i++) ids[i] = c->webradios[i].id;
        dedup_ids(ids, c->webradio_count);
        for (size_t i = 0; i < c->webradio_count; i++) c->webradios[i].id = ids[i];
    }

    const cJSON *pods = cJSON_GetObjectItemCaseSensitive(root, "podcasts");
    if (cJSON_IsArray(pods)) {
        c->podcast_count = 0;  // present array replaces the list (see webradios)
        int n = cJSON_GetArraySize(pods);
        for (int i = 0; i < n && c->podcast_count < CFG_MAX_PODCASTS; i++) {
            const cJSON *it = cJSON_GetArrayItem(pods, i);
            if (!cJSON_IsObject(it)) continue;
            const cJSON *rss = cJSON_GetObjectItemCaseSensitive(it, "rss_url");
            if (!cJSON_IsString(rss) || !rss->valuestring || rss->valuestring[0] == '\0') continue;
            const cJSON *id = cJSON_GetObjectItemCaseSensitive(it, "id");
            const cJSON *title = cJSON_GetObjectItemCaseSensitive(it, "title");
            config_podcast_t *p = &c->podcasts[c->podcast_count++];
            p->id = cJSON_IsNumber(id) ? id->valueint : (int)c->podcast_count;
            strlcpy(p->title, (cJSON_IsString(title) && title->valuestring) ? title->valuestring : "", sizeof(p->title));
            strlcpy(p->rss_url, rss->valuestring, sizeof(p->rss_url));
            // The web form posts numbers as strings, so accept both forms.
            const cJSON *skip = cJSON_GetObjectItemCaseSensitive(it, "skip_seconds");
            int sk = cJSON_IsNumber(skip) ? skip->valueint
                   : (cJSON_IsString(skip) && skip->valuestring) ? atoi(skip->valuestring) : 0;
            p->skip_seconds = sk < 0 ? 0 : sk;
            const cJSON *keep = cJSON_GetObjectItemCaseSensitive(it, "keep_episodes");
            int kp = cJSON_IsNumber(keep) ? keep->valueint
                   : (cJSON_IsString(keep) && keep->valuestring) ? atoi(keep->valuestring) : 0;
            p->keep_episodes = kp < 0 ? 0 : (kp > PODCAST_KEEP_MAX ? PODCAST_KEEP_MAX : kp);
        }
        int ids[CFG_MAX_PODCASTS];
        for (size_t i = 0; i < c->podcast_count; i++) ids[i] = c->podcasts[i].id;
        dedup_ids(ids, c->podcast_count);
        for (size_t i = 0; i < c->podcast_count; i++) c->podcasts[i].id = ids[i];
    }

    const cJSON *ui = cJSON_GetObjectItemCaseSensitive(root, "ui");
    if (cJSON_IsObject(ui)) {
        const cJSON *vol = cJSON_GetObjectItemCaseSensitive(ui, "volume");
        if (cJSON_IsNumber(vol)) c->ui.volume = clampi(vol->valueint, 0, 100);
        const cJSON *vmax = cJSON_GetObjectItemCaseSensitive(ui, "volume_max");
        if (cJSON_IsNumber(vmax)) c->ui.volume_max = clampi(vmax->valueint, 1, 100);
        const cJSON *ss = cJSON_GetObjectItemCaseSensitive(ui, "screen_sleep_seconds");
        if (cJSON_IsNumber(ss)) c->ui.screen_sleep_seconds = ss->valueint < 0 ? 0 : ss->valueint;
        const cJSON *lang = cJSON_GetObjectItemCaseSensitive(ui, "lang");
        if (cJSON_IsString(lang) && lang->valuestring && lang->valuestring[0])
            strlcpy(c->ui.lang, lang->valuestring, sizeof(c->ui.lang));
        const cJSON *ori = cJSON_GetObjectItemCaseSensitive(ui, "orientation");
        if (cJSON_IsNumber(ori)) c->ui.orientation = clampi(ori->valueint, 0, 1);
        const cJSON *pinv = cJSON_GetObjectItemCaseSensitive(ui, "panel_invert");
        if (cJSON_IsNumber(pinv)) c->ui.panel_invert = clampi(pinv->valueint, 0, 1);
        const cJSON *pmx = cJSON_GetObjectItemCaseSensitive(ui, "panel_mirror_x");
        if (cJSON_IsNumber(pmx)) c->ui.panel_mirror_x = clampi(pmx->valueint, 0, 1);
        const cJSON *dk = cJSON_GetObjectItemCaseSensitive(ui, "dark");
        if (cJSON_IsNumber(dk)) c->ui.dark = clampi(dk->valueint, 0, 1);
        const cJSON *ac = cJSON_GetObjectItemCaseSensitive(ui, "accent");
        if (cJSON_IsNumber(ac)) c->ui.accent = clampi(ac->valueint, 0, 4);
        const cJSON *gm = cJSON_GetObjectItemCaseSensitive(ui, "game");
        if (cJSON_IsNumber(gm)) c->ui.game = clampi(gm->valueint, 0, 1);
        const cJSON *rv = cJSON_GetObjectItemCaseSensitive(ui, "revision");
        if (cJSON_IsNumber(rv)) c->ui.revision = clampi(rv->valueint, 0, 1);
        const cJSON *tn = cJSON_GetObjectItemCaseSensitive(ui, "tuner");
        if (cJSON_IsNumber(tn)) c->ui.tuner = clampi(tn->valueint, 0, 1);
        const cJSON *ly = cJSON_GetObjectItemCaseSensitive(ui, "lyrics");
        if (cJSON_IsNumber(ly)) c->ui.lyrics = clampi(ly->valueint, 0, 1);
        const cJSON *tm = cJSON_GetObjectItemCaseSensitive(ui, "timer");
        if (cJSON_IsNumber(tm)) c->ui.timer = clampi(tm->valueint, 0, 1);
        const cJSON *mr = cJSON_GetObjectItemCaseSensitive(ui, "memo_rx");
        if (cJSON_IsNumber(mr)) c->ui.memo_rx = clampi(mr->valueint, 0, 1);
        const cJSON *pnb = cJSON_GetObjectItemCaseSensitive(ui, "podcast_new_badge");
        if (cJSON_IsNumber(pnb)) c->ui.podcast_new_badge = clampi(pnb->valueint, 0, 1);
        const cJSON *tz = cJSON_GetObjectItemCaseSensitive(ui, "tz");
        if (cJSON_IsString(tz) && tz->valuestring && tz->valuestring[0])
            strlcpy(c->ui.tz, tz->valuestring, sizeof(c->ui.tz));
    }

    // Legacy single "alarm" object, kept forever for backward compat: maps to
    // alarms[0]. Parsed BEFORE "alarms" below so a config carrying both (a
    // page saved by old firmware, mid-transition) has the array win.
    const cJSON *alarm = cJSON_GetObjectItemCaseSensitive(root, "alarm");
    if (cJSON_IsObject(alarm)) {
        parse_one_alarm(alarm, &c->alarms[0]);
    }

    const cJSON *alarms = cJSON_GetObjectItemCaseSensitive(root, "alarms");
    if (cJSON_IsArray(alarms)) {
        int n = cJSON_GetArraySize(alarms);
        if (n > CFG_MAX_ALARMS) n = CFG_MAX_ALARMS;
        for (int i = 0; i < n; i++) {
            const cJSON *it = cJSON_GetArrayItem(alarms, i);
            if (!cJSON_IsObject(it)) continue;
            parse_one_alarm(it, &c->alarms[i]);
        }
    }

    const cJSON *favs = cJSON_GetObjectItemCaseSensitive(root, "favorites");
    if (cJSON_IsArray(favs)) {
        c->favorite_count = 0;  // present array replaces the list (see webradios)
        int n = cJSON_GetArraySize(favs);
        for (int i = 0; i < n && c->favorite_count < CFG_MAX_FAVORITES; i++) {
            const cJSON *it = cJSON_GetArrayItem(favs, i);
            if (!cJSON_IsObject(it)) continue;
            const cJSON *ty = cJSON_GetObjectItemCaseSensitive(it, "type");
            int type = cJSON_IsNumber(ty) ? clampi(ty->valueint, 0, 1) : 0;
            const cJSON *pa = cJSON_GetObjectItemCaseSensitive(it, "path");
            // An SD favorite without its path is unplayable: skip it.
            if (type == 1 && (!cJSON_IsString(pa) || !pa->valuestring || pa->valuestring[0] == '\0')) continue;
            config_favorite_t *f = &c->favorites[c->favorite_count++];
            f->type = type;
            const cJSON *rid = cJSON_GetObjectItemCaseSensitive(it, "radio_id");
            f->radio_id = cJSON_IsNumber(rid) ? rid->valueint : 0;
            strlcpy(f->path, (type == 1) ? pa->valuestring : "", sizeof(f->path));
            const cJSON *ti = cJSON_GetObjectItemCaseSensitive(it, "title");
            strlcpy(f->title, (cJSON_IsString(ti) && ti->valuestring) ? ti->valuestring : "", sizeof(f->title));
        }
    }

    // External buttons: a present array replaces the list. Entries with a pin
    // the board uses, an unknown action or an already-used pin are dropped, so
    // a bad config can never reconfigure the display, SD or flash pins.
    const cJSON *btns = cJSON_GetObjectItemCaseSensitive(root, "buttons");
    if (cJSON_IsArray(btns)) {
        c->button_count = 0;
        int n = cJSON_GetArraySize(btns);
        for (int i = 0; i < n && c->button_count < CFG_MAX_BUTTONS; i++) {
            const cJSON *it = cJSON_GetArrayItem(btns, i);
            if (!cJSON_IsObject(it)) continue;
            const cJSON *gp = cJSON_GetObjectItemCaseSensitive(it, "gpio");
            const cJSON *ac = cJSON_GetObjectItemCaseSensitive(it, "action");
            if (!cJSON_IsNumber(gp) || !button_pin_allowed(gp->valueint)) continue;
            int action = cJSON_IsString(ac) ? button_action_from_name(ac->valuestring) : -1;
            if (action < 0) continue;
            bool dup = false;
            for (size_t j = 0; j < c->button_count; j++) dup |= (c->buttons[j].gpio == gp->valueint);
            if (dup) continue;
            c->buttons[c->button_count].gpio = gp->valueint;
            c->buttons[c->button_count].action = action;
            c->button_count++;
        }
    }

    const cJSON *quiet = cJSON_GetObjectItemCaseSensitive(root, "quiet");
    if (cJSON_IsArray(quiet)) {
        int n = cJSON_GetArraySize(quiet);
        if (n > CFG_QUIET_WINDOWS) n = CFG_QUIET_WINDOWS;
        for (int i = 0; i < n; i++) {
            const cJSON *it = cJSON_GetArrayItem(quiet, i);
            if (!cJSON_IsObject(it)) continue;
            config_quiet_window_t *q = &c->quiet[i];
            const cJSON *en = cJSON_GetObjectItemCaseSensitive(it, "enabled");
            if (cJSON_IsNumber(en)) q->enabled = clampi(en->valueint, 0, 1);
            const cJSON *sh = cJSON_GetObjectItemCaseSensitive(it, "start_hour");
            if (cJSON_IsNumber(sh)) q->start_hour = clampi(sh->valueint, 0, 23);
            const cJSON *sm = cJSON_GetObjectItemCaseSensitive(it, "start_minute");
            if (cJSON_IsNumber(sm)) q->start_minute = clampi(sm->valueint, 0, 59);
            const cJSON *eh = cJSON_GetObjectItemCaseSensitive(it, "end_hour");
            if (cJSON_IsNumber(eh)) q->end_hour = clampi(eh->valueint, 0, 23);
            const cJSON *em = cJSON_GetObjectItemCaseSensitive(it, "end_minute");
            if (cJSON_IsNumber(em)) q->end_minute = clampi(em->valueint, 0, 59);
            const cJSON *dy = cJSON_GetObjectItemCaseSensitive(it, "days");
            if (cJSON_IsNumber(dy)) {
                int d = dy->valueint & 0x7F;
                q->days = d ? d : 0x7F;  // 0 or missing -> every day
            }
        }
    }

    const cJSON *lim = cJSON_GetObjectItemCaseSensitive(root, "daily_limit");
    if (cJSON_IsObject(lim)) {
        const cJSON *en = cJSON_GetObjectItemCaseSensitive(lim, "enabled");
        if (cJSON_IsNumber(en)) c->daily_limit.enabled = clampi(en->valueint, 0, 1);
        const cJSON *mi = cJSON_GetObjectItemCaseSensitive(lim, "minutes");
        if (cJSON_IsNumber(mi)) c->daily_limit.minutes = clampi(mi->valueint, 5, 720);
    }
}

// Serialize a config to config.json. Writes a temp file then renames it, so a
// crash mid-write never corrupts the live config.
static esp_err_t save_to_disk(const config_t *c)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) return ESP_ERR_NO_MEM;

    if (!cJSON_AddNumberToObject(root, "schema_version", c->schema_version)) goto no_mem;
    cJSON *dev = cJSON_AddObjectToObject(root, "device");
    if (!dev || !cJSON_AddStringToObject(dev, "name", c->device_name)) goto no_mem;

    cJSON *ha = cJSON_AddObjectToObject(root, "ha");
    if (!ha ||
        !cJSON_AddStringToObject(ha, "url", c->ha.url) ||
        !cJSON_AddStringToObject(ha, "entity_id", c->ha.entity_id)) goto no_mem;

    cJSON *ma = cJSON_AddObjectToObject(root, "ma");
    if (!ma || !cJSON_AddStringToObject(ma, "url", c->ma.url)) goto no_mem;

    cJSON *radios = cJSON_AddArrayToObject(root, "webradios");
    if (!radios) goto no_mem;
    for (size_t i = 0; i < c->webradio_count; i++) {
        cJSON *o = cJSON_CreateObject();
        if (!o || !cJSON_AddItemToArray(radios, o)) {
            cJSON_Delete(o);
            goto no_mem;
        }
        if (!cJSON_AddNumberToObject(o, "id", c->webradios[i].id) ||
            !cJSON_AddStringToObject(o, "name", c->webradios[i].name) ||
            !cJSON_AddStringToObject(o, "url", c->webradios[i].url) ||
            !cJSON_AddNumberToObject(o, "skip_preroll", c->webradios[i].skip_preroll)) goto no_mem;
    }

    cJSON *pods = cJSON_AddArrayToObject(root, "podcasts");
    if (!pods) goto no_mem;
    for (size_t i = 0; i < c->podcast_count; i++) {
        cJSON *o = cJSON_CreateObject();
        if (!o || !cJSON_AddItemToArray(pods, o)) {
            cJSON_Delete(o);
            goto no_mem;
        }
        if (!cJSON_AddNumberToObject(o, "id", c->podcasts[i].id) ||
            !cJSON_AddStringToObject(o, "title", c->podcasts[i].title) ||
            !cJSON_AddStringToObject(o, "rss_url", c->podcasts[i].rss_url) ||
            !cJSON_AddNumberToObject(o, "skip_seconds", c->podcasts[i].skip_seconds) ||
            !cJSON_AddNumberToObject(o, "keep_episodes", c->podcasts[i].keep_episodes)) goto no_mem;
    }

    cJSON *ui = cJSON_AddObjectToObject(root, "ui");
    if (!ui ||
        !cJSON_AddNumberToObject(ui, "volume", c->ui.volume) ||
        !cJSON_AddNumberToObject(ui, "volume_max", c->ui.volume_max) ||
        !cJSON_AddNumberToObject(ui, "screen_sleep_seconds", c->ui.screen_sleep_seconds) ||
        !cJSON_AddStringToObject(ui, "lang", c->ui.lang[0] ? c->ui.lang : "en") ||
        !cJSON_AddNumberToObject(ui, "orientation", c->ui.orientation) ||
        !cJSON_AddNumberToObject(ui, "panel_invert", c->ui.panel_invert) ||
        !cJSON_AddNumberToObject(ui, "panel_mirror_x", c->ui.panel_mirror_x) ||
        !cJSON_AddNumberToObject(ui, "dark", c->ui.dark) ||
        !cJSON_AddNumberToObject(ui, "accent", c->ui.accent) ||
        !cJSON_AddNumberToObject(ui, "game", c->ui.game) ||
        !cJSON_AddNumberToObject(ui, "revision", c->ui.revision) ||
        !cJSON_AddNumberToObject(ui, "tuner", c->ui.tuner) ||
        !cJSON_AddNumberToObject(ui, "lyrics", c->ui.lyrics) ||
        !cJSON_AddNumberToObject(ui, "timer", c->ui.timer) ||
        !cJSON_AddNumberToObject(ui, "memo_rx", c->ui.memo_rx) ||
        !cJSON_AddNumberToObject(ui, "podcast_new_badge", c->ui.podcast_new_badge) ||
        !cJSON_AddStringToObject(ui, "tz", c->ui.tz[0] ? c->ui.tz : "CET-1CEST,M3.5.0,M10.5.0/3")) goto no_mem;

    // Only "alarms" is written (the legacy "alarm" object is read forever but
    // never re-emitted): a save always upgrades a config to the new shape.
    cJSON *alarms = cJSON_AddArrayToObject(root, "alarms");
    if (!alarms) goto no_mem;
    for (int i = 0; i < CFG_MAX_ALARMS; i++) {
        const config_alarm_t *a = &c->alarms[i];
        cJSON *o = cJSON_CreateObject();
        if (!o || !cJSON_AddItemToArray(alarms, o)) {
            cJSON_Delete(o);
            goto no_mem;
        }
        if (!cJSON_AddNumberToObject(o, "enabled", a->enabled) ||
            !cJSON_AddNumberToObject(o, "hour", a->hour) ||
            !cJSON_AddNumberToObject(o, "minute", a->minute) ||
            !cJSON_AddNumberToObject(o, "days", a->days) ||
            !cJSON_AddNumberToObject(o, "source", a->source) ||
            !cJSON_AddNumberToObject(o, "radio_id", a->radio_id) ||
            !cJSON_AddStringToObject(o, "sd_path", a->sd_path) ||
            !cJSON_AddStringToObject(o, "sd_title", a->sd_title) ||
            !cJSON_AddNumberToObject(o, "volume", a->volume) ||
            !cJSON_AddNumberToObject(o, "sunrise", a->sunrise)) goto no_mem;
    }

    cJSON *favs = cJSON_AddArrayToObject(root, "favorites");
    if (!favs) goto no_mem;
    for (size_t i = 0; i < c->favorite_count; i++) {
        cJSON *o = cJSON_CreateObject();
        if (!o || !cJSON_AddItemToArray(favs, o)) {
            cJSON_Delete(o);
            goto no_mem;
        }
        if (!cJSON_AddNumberToObject(o, "type", c->favorites[i].type) ||
            !cJSON_AddNumberToObject(o, "radio_id", c->favorites[i].radio_id) ||
            !cJSON_AddStringToObject(o, "path", c->favorites[i].path) ||
            !cJSON_AddStringToObject(o, "title", c->favorites[i].title)) goto no_mem;
    }

    cJSON *btns = cJSON_AddArrayToObject(root, "buttons");
    if (!btns) goto no_mem;
    for (size_t i = 0; i < c->button_count; i++) {
        cJSON *o = cJSON_CreateObject();
        if (!o || !cJSON_AddItemToArray(btns, o)) {
            cJSON_Delete(o);
            goto no_mem;
        }
        if (!cJSON_AddNumberToObject(o, "gpio", c->buttons[i].gpio) ||
            !cJSON_AddStringToObject(o, "action", button_action_name(c->buttons[i].action))) goto no_mem;
    }

    cJSON *quiet = cJSON_AddArrayToObject(root, "quiet");
    if (!quiet) goto no_mem;
    for (int i = 0; i < CFG_QUIET_WINDOWS; i++) {
        cJSON *o = cJSON_CreateObject();
        if (!o || !cJSON_AddItemToArray(quiet, o)) {
            cJSON_Delete(o);
            goto no_mem;
        }
        if (!cJSON_AddNumberToObject(o, "enabled", c->quiet[i].enabled) ||
            !cJSON_AddNumberToObject(o, "start_hour", c->quiet[i].start_hour) ||
            !cJSON_AddNumberToObject(o, "start_minute", c->quiet[i].start_minute) ||
            !cJSON_AddNumberToObject(o, "end_hour", c->quiet[i].end_hour) ||
            !cJSON_AddNumberToObject(o, "end_minute", c->quiet[i].end_minute) ||
            !cJSON_AddNumberToObject(o, "days", c->quiet[i].days)) goto no_mem;
    }

    cJSON *lim = cJSON_AddObjectToObject(root, "daily_limit");
    if (!lim ||
        !cJSON_AddNumberToObject(lim, "enabled", c->daily_limit.enabled) ||
        !cJSON_AddNumberToObject(lim, "minutes", c->daily_limit.minutes)) goto no_mem;

    char *txt = cJSON_Print(root);
    cJSON_Delete(root);
    if (!txt) return ESP_ERR_NO_MEM;

    // Refuse to write a config larger than load_config accepts: writing it would
    // succeed, but the next boot rejects it as out-of-bounds and overwrites with
    // defaults, silently wiping every radio/podcast/alarm/parental setting. Keep
    // the good on-disk config instead and surface the error to the caller.
    if (strlen(txt) >= CONFIG_FILE_MAX) {
        ESP_LOGE(TAG, "config too large to persist (%u >= %d), not written",
                 (unsigned)strlen(txt), CONFIG_FILE_MAX);
        cJSON_free(txt);
        return ESP_ERR_INVALID_SIZE;
    }

    esp_err_t err = ESP_OK;
    FILE *f = fopen(CONFIG_TMP_PATH, "w");
    if (!f) {
        ESP_LOGE(TAG, "cannot open %s for write", CONFIG_TMP_PATH);
        err = ESP_FAIL;
    } else {
        size_t len = strlen(txt);
        size_t wr = fwrite(txt, 1, len, f);
        // fclose can still fail (the final flush hits a full LittleFS): promoting
        // the temp file then would replace a good config with a truncated one.
        bool closed = (fclose(f) == 0);
        if (wr != len || !closed) {
            ESP_LOGE(TAG, "short write to %s", CONFIG_TMP_PATH);
            remove(CONFIG_TMP_PATH);
            err = ESP_FAIL;
        } else if (rename(CONFIG_TMP_PATH, CONFIG_PATH) != 0) {
            ESP_LOGE(TAG, "rename to %s failed", CONFIG_PATH);
            err = ESP_FAIL;
        }
    }

    cJSON_free(txt);
    return err;

no_mem:
    cJSON_Delete(root);
    return ESP_ERR_NO_MEM;
}

// Load config.json into s_config. Always leaves a valid in-memory config.
// A missing or empty file self-heals by writing defaults back to flash. A file
// that exists but cannot be used (too large, unparseable, unknown
// schema_version) is KEPT: it is the user's data, and overwriting it would wipe
// every radio, podcast, alarm and parental setting over what may be a transient
// failure (a low-memory boot fails the parse too). Defaults are used in memory
// and the error is logged; the file stays available for download and inspection.
static esp_err_t load_config(void)
{
    set_defaults(&s_config);
    s_cfg_loaded = false;

    FILE *f = fopen(CONFIG_PATH, "r");
    if (!f) {
        ESP_LOGW(TAG, "no config.json, writing defaults");
        s_cfg_loaded = true;  // the defaults ARE the config now
        return save_to_disk(&s_config);
    }

    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) {
        fclose(f);
        ESP_LOGE(TAG, "config.json is empty, writing defaults");
        s_cfg_loaded = true;
        return save_to_disk(&s_config);
    }
    if (sz > CONFIG_FILE_MAX) {
        fclose(f);
        ESP_LOGE(TAG, "config.json size %ld over the %d limit, using defaults "
                      "without overwriting the file", sz, CONFIG_FILE_MAX);
        return ESP_OK;
    }

    char *buf = malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        return ESP_ERR_NO_MEM;
    }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[rd] = '\0';

    cJSON *root = cJSON_Parse(buf);
    free(buf);
    if (!root) {
        ESP_LOGE(TAG, "config.json parse failed, using defaults without overwriting the file");
        return ESP_OK;
    }

    const cJSON *ver = cJSON_GetObjectItemCaseSensitive(root, "schema_version");
    if (!cJSON_IsNumber(ver) || ver->valueint != CFG_SCHEMA_VERSION) {
        ESP_LOGW(TAG, "unknown schema_version, using defaults without overwriting the file");
        cJSON_Delete(root);
        return ESP_OK;
    }

    load_from_json(&s_config, root);
    cJSON_Delete(root);
    s_cfg_loaded = true;
    ESP_LOGI(TAG, "config loaded: %u webradios, %u podcasts, %u favorites",
             (unsigned)s_config.webradio_count, (unsigned)s_config.podcast_count,
             (unsigned)s_config.favorite_count);
    return ESP_OK;
}

static esp_err_t init_nvs(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "erasing NVS (%s)", esp_err_to_name(err));
        ESP_RETURN_ON_ERROR(nvs_flash_erase(), TAG, "nvs erase failed");
        err = nvs_flash_init();
    }
    return err;
}

static esp_err_t mount_littlefs(void)
{
    esp_vfs_littlefs_conf_t conf = {
        .base_path = LFS_BASE_PATH,
        .partition_label = LFS_PARTITION,
        .format_if_mount_failed = true,
        .dont_mount = false,
    };
    esp_err_t err = esp_vfs_littlefs_register(&conf);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "littlefs mount failed: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t config_store_fs_usage(size_t *total, size_t *used)
{
    return esp_littlefs_info(LFS_PARTITION, total, used);
}

esp_err_t config_store_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_lock, ESP_ERR_NO_MEM, TAG, "mutex alloc failed");
    s_cfg = heap_caps_calloc(1, sizeof(*s_cfg), MALLOC_CAP_SPIRAM);
    if (!s_cfg) {
        vSemaphoreDelete(s_lock);
        s_lock = NULL;
        return ESP_ERR_NO_MEM;
    }
    ESP_RETURN_ON_ERROR(init_nvs(), TAG, "nvs init failed");
    ESP_RETURN_ON_ERROR(mount_littlefs(), TAG, "littlefs init failed");
    ESP_RETURN_ON_ERROR(load_config(), TAG, "config load failed");
    s_ready = true;
    return ESP_OK;
}

bool config_store_loaded(void)
{
    return s_cfg_loaded;
}

const config_t *config_store_get(void)
{
    if (!s_ready) {
        ESP_LOGE(TAG, "config_store_get before successful init");
    }
    return &s_config;
}

static esp_err_t candidate_begin(config_t **out)
{
    if (!s_ready || !s_lock) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = heap_caps_malloc(sizeof(**out), MALLOC_CAP_SPIRAM);
    if (!*out) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }
    memcpy(*out, s_cfg, sizeof(**out));
    return ESP_OK;
}

static esp_err_t candidate_finish(config_t *candidate)
{
    esp_err_t err = save_to_disk(candidate);
    if (err == ESP_OK) memcpy(s_cfg, candidate, sizeof(*candidate));
    free(candidate);
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t config_store_set_lang(const char *code)
{
    if (!code || !code[0]) return ESP_ERR_INVALID_ARG;
    config_t *candidate;
    esp_err_t err = candidate_begin(&candidate);
    if (err != ESP_OK) return err;
    strlcpy(candidate->ui.lang, code, sizeof(candidate->ui.lang));
    return candidate_finish(candidate);
}

esp_err_t config_store_set_orientation(int orientation)
{
    config_t *candidate;
    esp_err_t err = candidate_begin(&candidate);
    if (err != ESP_OK) return err;
    candidate->ui.orientation = (orientation == 1) ? 1 : 0;
    return candidate_finish(candidate);
}

esp_err_t config_store_set_theme(int dark, int accent)
{
    config_t *candidate;
    esp_err_t err = candidate_begin(&candidate);
    if (err != ESP_OK) return err;
    candidate->ui.dark = clampi(dark, 0, 1);
    candidate->ui.accent = clampi(accent, 0, 4);
    return candidate_finish(candidate);
}

esp_err_t config_store_set_alarm(int idx, const config_alarm_t *a)
{
    if (!a || idx < 0 || idx >= CFG_MAX_ALARMS) return ESP_ERR_INVALID_ARG;
    config_t *candidate;
    esp_err_t err = candidate_begin(&candidate);
    if (err != ESP_OK) return err;
    config_alarm_t *dst = &candidate->alarms[idx];
    dst->enabled = clampi(a->enabled, 0, 1);
    dst->hour = clampi(a->hour, 0, 23);
    dst->minute = clampi(a->minute, 0, 59);
    int d = a->days & 0x7F;
    dst->days = d ? d : 0x7F;  // 0 -> every day
    dst->source = clampi(a->source, 0, 1);
    dst->radio_id = a->radio_id;
    strlcpy(dst->sd_path, a->sd_path, sizeof(dst->sd_path));
    strlcpy(dst->sd_title, a->sd_title, sizeof(dst->sd_title));
    dst->volume = clampi(a->volume, 5, 100);
    dst->sunrise = clampi(a->sunrise, 0, 15);
    return candidate_finish(candidate);
}

esp_err_t config_store_favorite_add(const config_favorite_t *f)
{
    if (!f) return ESP_ERR_INVALID_ARG;
    int type = clampi(f->type, 0, 1);
    if (type == 1 && f->path[0] == '\0') return ESP_ERR_INVALID_ARG;
    config_t *candidate;
    esp_err_t err = candidate_begin(&candidate);
    if (err != ESP_OK) return err;
    if (candidate->favorite_count >= CFG_MAX_FAVORITES) {
        free(candidate);
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }
    config_favorite_t *dst = &candidate->favorites[candidate->favorite_count++];
    dst->type = type;
    dst->radio_id = f->radio_id;
    strlcpy(dst->path, (type == 1) ? f->path : "", sizeof(dst->path));
    strlcpy(dst->title, f->title, sizeof(dst->title));
    return candidate_finish(candidate);
}

esp_err_t config_store_favorite_remove(int index)
{
    config_t *candidate;
    esp_err_t err = candidate_begin(&candidate);
    if (err != ESP_OK) return err;
    if (index < 0 || (size_t)index >= candidate->favorite_count) {
        free(candidate);
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_ARG;
    }
    for (size_t i = (size_t)index; i + 1 < candidate->favorite_count; i++) {
        candidate->favorites[i] = candidate->favorites[i + 1];
    }
    candidate->favorite_count--;
    return candidate_finish(candidate);
}

#define NVS_NAMESPACE   "bugne"
#define NVS_KEY_SSID    "wifi_ssid"   // slot 0; higher slots use wifi_ssid<N+1> (see wifi_keys)
#define NVS_KEY_PASS    "wifi_pass"
#define NVS_KEY_PW_SALT "pw_salt"
#define NVS_KEY_PW_HASH "pw_hash"
#define NVS_KEY_HA_TOKN "ha_token"
#define NVS_KEY_MA_TOKN "ma_token"
#define NVS_KEY_DLJOB   "dljob"
#define NVS_KEY_RESUME  "resume"
#define NVS_KEY_HISCORE "highscore"
#define NVS_KEY_MAXSTRK "maxstreak"
#define NVS_KEY_LEITNER "leitner"
#define NVS_KEY_USE_DAY "use_day"
#define NVS_KEY_USE_SEC "use_sec"
#define PW_SALT_LEN     16
#define PW_HASH_LEN     32

// Slot 0 is the primary network, slots 1 and 2 are optional extra networks.
// Each slot is a pair of NVS keys.
// Backward-compatible NVS keys. Slot 0 keeps the original "wifi_ssid"/"wifi_pass";
// slot N>0 is "wifi_ssid<N+1>"/"wifi_pass<N+1>" (slot 1 -> wifi_ssid2, slot 2 ->
// wifi_ssid3, matching the previous 3-slot layout, and extending past it).
// Keys stay within NVS's 15-char limit through slot 15 ("wifi_ssid16").
static void wifi_keys(int slot, char *ssid_key, char *pass_key, size_t sz)
{
    if (slot <= 0) {
        strlcpy(ssid_key, NVS_KEY_SSID, sz);
        strlcpy(pass_key, NVS_KEY_PASS, sz);
    } else {
        snprintf(ssid_key, sz, "wifi_ssid%d", slot + 1);
        snprintf(pass_key, sz, "wifi_pass%d", slot + 1);
    }
}

esp_err_t config_store_get_wifi_slot(int slot, char *ssid, size_t ssid_size,
                                     char *pass, size_t pass_size)
{
    char ssid_key[24], pass_key[24];
    wifi_keys(slot, ssid_key, pass_key, sizeof(ssid_key));
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) {
        return err; // ESP_ERR_NVS_NOT_FOUND if the namespace was never written
    }
    size_t len = ssid_size;
    err = nvs_get_str(h, ssid_key, ssid, &len);
    if (err == ESP_OK) {
        len = pass_size;
        err = nvs_get_str(h, pass_key, pass, &len);
    }
    nvs_close(h);
    return err;
}

esp_err_t config_store_set_wifi_slot(int slot, const char *ssid, const char *pass)
{
    char ssid_key[24], pass_key[24];
    wifi_keys(slot, ssid_key, pass_key, sizeof(ssid_key));
    nvs_handle_t h;
    ESP_RETURN_ON_ERROR(nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h), TAG, "nvs open failed");
    esp_err_t err = nvs_set_str(h, ssid_key, ssid);
    if (err == ESP_OK) err = nvs_set_str(h, pass_key, pass);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

esp_err_t config_store_read_json(char *buf, size_t size, size_t *out_len)
{
    if (size == 0) return ESP_ERR_INVALID_ARG;
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    FILE *f = fopen(CONFIG_PATH, "r");
    if (!f) {
        if (s_lock) xSemaphoreGive(s_lock);
        return ESP_ERR_NOT_FOUND;
    }
    size_t n = fread(buf, 1, size - 1, f);
    fclose(f);
    if (s_lock) xSemaphoreGive(s_lock);
    buf[n] = '\0';
    if (out_len) *out_len = n;
    return ESP_OK;
}

esp_err_t config_store_write_json(const char *json)
{
    if (!json) return ESP_ERR_INVALID_ARG;
    if (!s_ready || !s_lock) return ESP_ERR_INVALID_STATE;
    cJSON *root = cJSON_Parse(json);
    if (!root) {
        return ESP_ERR_INVALID_ARG;
    }
    const cJSON *ver = cJSON_GetObjectItemCaseSensitive(root, "schema_version");
    if (!cJSON_IsNumber(ver) || ver->valueint != CFG_SCHEMA_VERSION ||
        cJSON_HasObjectItem(root, "ha_token") ||
        cJSON_HasObjectItem(root, "ma_token")) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_ARG;
    }

    // Parse into scratch memory and save THAT to disk first: if the save fails
    // (config over the size cap, full LittleFS), the live config must stay the
    // one on disk. Committing to RAM before the save used to leave RAM holding
    // the rejected config, which the next device-side setter then persisted.
    config_t *scratch = heap_caps_calloc(1, sizeof(*scratch), MALLOC_CAP_SPIRAM);
    if (!scratch) {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }
    set_defaults(scratch);
    load_from_json(scratch, root);
    cJSON_Delete(root);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    return candidate_finish(scratch);
}

static bool hash_password(const uint8_t *salt, const char *plain, uint8_t *out)
{
    // SHA-256(salt || plain), byte-identical to the pre-IDF-6 mbedtls_sha256
    // code, so stored hashes stay valid. psa_crypto_init is idempotent (IDF
    // already ran it at startup).
    psa_hash_operation_t op = PSA_HASH_OPERATION_INIT;
    size_t len = 0;
    if (psa_crypto_init() != PSA_SUCCESS ||
        psa_hash_setup(&op, PSA_ALG_SHA_256) != PSA_SUCCESS ||
        psa_hash_update(&op, salt, PW_SALT_LEN) != PSA_SUCCESS ||
        psa_hash_update(&op, (const uint8_t *)plain, strlen(plain)) != PSA_SUCCESS ||
        psa_hash_finish(&op, out, PW_HASH_LEN, &len) != PSA_SUCCESS) {
        psa_hash_abort(&op);
        ESP_LOGE(TAG, "password hash failed");
        return false;
    }
    return len == PW_HASH_LEN;
}

bool config_store_has_password(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t len = 0;
    esp_err_t err = nvs_get_blob(h, NVS_KEY_PW_HASH, NULL, &len);
    nvs_close(h);
    return err == ESP_OK && len == PW_HASH_LEN;
}

esp_err_t config_store_set_password(const char *plain)
{
    uint8_t salt[PW_SALT_LEN];
    esp_fill_random(salt, sizeof(salt));
    uint8_t hash[PW_HASH_LEN];
    if (!hash_password(salt, plain, hash)) return ESP_FAIL;

    nvs_handle_t h;
    ESP_RETURN_ON_ERROR(nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h), TAG, "nvs open failed");
    esp_err_t err = nvs_set_blob(h, NVS_KEY_PW_SALT, salt, sizeof(salt));
    if (err == ESP_OK) err = nvs_set_blob(h, NVS_KEY_PW_HASH, hash, sizeof(hash));
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

esp_err_t config_store_clear_password(void)
{
    nvs_handle_t h;
    ESP_RETURN_ON_ERROR(nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h), TAG, "nvs open failed");
    esp_err_t e1 = nvs_erase_key(h, NVS_KEY_PW_SALT);
    esp_err_t e2 = nvs_erase_key(h, NVS_KEY_PW_HASH);
    esp_err_t err = nvs_commit(h);
    nvs_close(h);
    // Already-absent keys count as cleared.
    if (e1 != ESP_OK && e1 != ESP_ERR_NVS_NOT_FOUND) return e1;
    if (e2 != ESP_OK && e2 != ESP_ERR_NVS_NOT_FOUND) return e2;
    return err;
}

esp_err_t config_store_check_password(const char *plain)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }
    uint8_t salt[PW_SALT_LEN];
    uint8_t stored[PW_HASH_LEN];
    size_t sl = sizeof(salt), hl = sizeof(stored);
    esp_err_t e1 = nvs_get_blob(h, NVS_KEY_PW_SALT, salt, &sl);
    esp_err_t e2 = nvs_get_blob(h, NVS_KEY_PW_HASH, stored, &hl);
    nvs_close(h);
    if (e1 != ESP_OK || e2 != ESP_OK || sl != PW_SALT_LEN || hl != PW_HASH_LEN) {
        return ESP_ERR_NOT_FOUND;
    }
    uint8_t calc[PW_HASH_LEN];
    if (!hash_password(salt, plain, calc)) return ESP_FAIL;  // reject, never "no password"
    // Constant-time compare to avoid leaking the hash via timing.
    uint8_t diff = 0;
    for (int i = 0; i < PW_HASH_LEN; i++) {
        diff |= calc[i] ^ stored[i];
    }
    return diff == 0 ? ESP_OK : ESP_FAIL;
}

esp_err_t config_store_get_ha_token(char *token, size_t max_len)
{
    if (!token || max_len == 0) return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) return err;
    size_t len = max_len;
    err = nvs_get_str(h, NVS_KEY_HA_TOKN, token, &len);
    nvs_close(h);
    return err;
}

esp_err_t config_store_set_ha_token(const char *token)
{
    if (!token) return ESP_ERR_INVALID_ARG;
    size_t len = strnlen(token, CFG_HA_TOKEN_MAX);
    if (len >= CFG_HA_TOKEN_MAX) return ESP_ERR_INVALID_SIZE;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)token[i];
        if (c < 0x21 || c > 0x7e) return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t h;
    ESP_RETURN_ON_ERROR(nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h), TAG, "nvs open failed");
    esp_err_t err;
    if (token && token[0]) {
        err = nvs_set_str(h, NVS_KEY_HA_TOKN, token);
    } else {
        err = nvs_erase_key(h, NVS_KEY_HA_TOKN);
        if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    }
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

// -1 = not read yet, 0 = no token, 1 = token stored.
static volatile int s_ma_token_state = -1;

esp_err_t config_store_get_ma_token(char *token, size_t max_len)
{
    if (!token || max_len == 0) return ESP_ERR_INVALID_ARG;
    token[0] = '\0';
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) return err;
    size_t len = max_len;
    err = nvs_get_str(h, NVS_KEY_MA_TOKN, token, &len);
    nvs_close(h);
    if (err != ESP_OK) token[0] = '\0';
    return err;
}

esp_err_t config_store_set_ma_token(const char *token)
{
    if (!token) return ESP_ERR_INVALID_ARG;
    size_t len = strnlen(token, CFG_MA_TOKEN_MAX);
    if (len >= CFG_MA_TOKEN_MAX) return ESP_ERR_INVALID_SIZE;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)token[i];
        if (c < 0x21 || c > 0x7e) return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t h;
    ESP_RETURN_ON_ERROR(nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h), TAG, "nvs open failed");
    esp_err_t err;
    if (token[0]) {
        err = nvs_set_str(h, NVS_KEY_MA_TOKN, token);
    } else {
        err = nvs_erase_key(h, NVS_KEY_MA_TOKN);
        if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    }
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err == ESP_OK) s_ma_token_state = token[0] ? 1 : 0;
    return err;
}

bool config_store_ma_token_set(void)
{
    if (s_ma_token_state < 0) {
        nvs_handle_t h;
        size_t len = 0;
        bool set = false;
        if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
            set = nvs_get_str(h, NVS_KEY_MA_TOKN, NULL, &len) == ESP_OK && len > 1;
            nvs_close(h);
        }
        s_ma_token_state = set ? 1 : 0;
    }
    return s_ma_token_state == 1;
}

esp_err_t config_store_get_dljob(config_dljob_t *job)
{
    if (!job) return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) return err;  // ESP_ERR_NVS_NOT_FOUND if never written
    size_t len = sizeof(*job);
    err = nvs_get_blob(h, NVS_KEY_DLJOB, job, &len);
    nvs_close(h);
    if (err != ESP_OK) return err;
    if (len != sizeof(*job)) return ESP_ERR_NVS_NOT_FOUND;  // layout changed: ignore
    return ESP_OK;
}

esp_err_t config_store_set_dljob(const config_dljob_t *job)
{
    if (!job) return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    ESP_RETURN_ON_ERROR(nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h), TAG, "nvs open failed");
    esp_err_t err = nvs_set_blob(h, NVS_KEY_DLJOB, job, sizeof(*job));
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

uint32_t config_store_get_highscore(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return 0;
    uint32_t score = 0;
    if (nvs_get_u32(h, NVS_KEY_HISCORE, &score) != ESP_OK) score = 0;
    nvs_close(h);
    return score;
}

esp_err_t config_store_set_highscore(uint32_t score)
{
    nvs_handle_t h;
    ESP_RETURN_ON_ERROR(nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h), TAG, "nvs open failed");
    esp_err_t err = nvs_set_u32(h, NVS_KEY_HISCORE, score);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

uint32_t config_store_get_maxstreak(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return 0;
    uint32_t streak = 0;
    if (nvs_get_u32(h, NVS_KEY_MAXSTRK, &streak) != ESP_OK) streak = 0;
    nvs_close(h);
    return streak;
}

esp_err_t config_store_set_maxstreak(uint32_t streak)
{
    nvs_handle_t h;
    ESP_RETURN_ON_ERROR(nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h), TAG, "nvs open failed");
    esp_err_t err = nvs_set_u32(h, NVS_KEY_MAXSTRK, streak);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

esp_err_t config_store_get_leitner(uint8_t boxes[100])
{
    if (!boxes) return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) {
        memset(boxes, 0, 100);
        return ESP_OK;
    }
    size_t len = 100;
    err = nvs_get_blob(h, NVS_KEY_LEITNER, boxes, &len);
    nvs_close(h);
    if (err != ESP_OK || len != 100) {
        memset(boxes, 0, 100);
    }
    return ESP_OK;
}

esp_err_t config_store_set_leitner(const uint8_t boxes[100])
{
    if (!boxes) return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    ESP_RETURN_ON_ERROR(nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h), TAG, "nvs open failed");
    esp_err_t err = nvs_set_blob(h, NVS_KEY_LEITNER, boxes, 100);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

esp_err_t config_store_get_usage(uint32_t *date, uint32_t *seconds)
{
    if (!date || !seconds) return ESP_ERR_INVALID_ARG;
    *date = 0;
    *seconds = 0;
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) return err;
    if (nvs_get_u32(h, NVS_KEY_USE_DAY, date) != ESP_OK) *date = 0;
    if (nvs_get_u32(h, NVS_KEY_USE_SEC, seconds) != ESP_OK) *seconds = 0;
    nvs_close(h);
    return ESP_OK;
}

esp_err_t config_store_set_usage(uint32_t date, uint32_t seconds)
{
    nvs_handle_t h;
    ESP_RETURN_ON_ERROR(nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h), TAG, "nvs open failed");
    esp_err_t err = nvs_set_u32(h, NVS_KEY_USE_DAY, date);
    if (err == ESP_OK) err = nvs_set_u32(h, NVS_KEY_USE_SEC, seconds);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

esp_err_t config_store_get_resume(config_resume_t *r)
{
    if (!r) return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) return err;  // ESP_ERR_NVS_NOT_FOUND if never written
    size_t len = sizeof(*r);
    err = nvs_get_blob(h, NVS_KEY_RESUME, r, &len);
    nvs_close(h);
    if (err != ESP_OK) return err;
    if (len != sizeof(*r)) return ESP_ERR_NVS_NOT_FOUND;  // layout changed: ignore
    return ESP_OK;
}

esp_err_t config_store_set_resume(const config_resume_t *r)
{
    if (!r) return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    ESP_RETURN_ON_ERROR(nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h), TAG, "nvs open failed");
    esp_err_t err = nvs_set_blob(h, NVS_KEY_RESUME, r, sizeof(*r));
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}
