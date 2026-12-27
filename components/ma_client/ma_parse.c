// Pure helpers for the Music Assistant client. See ma_parse.h.
#include "ma_parse.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "tags.h"

// ---- request bodies ------------------------------------------------------

typedef struct {
    char  *out;
    size_t size;
    size_t len;
    bool   ok;
} sb_t;

static void sb_raw(sb_t *b, const char *s)
{
    size_t n = strlen(s);
    if (!b->ok || b->len + n + 1 > b->size) { b->ok = false; return; }
    memcpy(b->out + b->len, s, n);
    b->len += n;
}

// A JSON string with its quotes. Ids and URIs come from the server, so they
// are escaped like any untrusted text.
static void sb_str(sb_t *b, const char *s)
{
    sb_raw(b, "\"");
    for (; *s && b->ok; s++) {
        unsigned char c = (unsigned char)*s;
        char e[8];
        if (c == '"' || c == '\\') snprintf(e, sizeof(e), "\\%c", c);
        else if (c < 0x20)         snprintf(e, sizeof(e), "\\u%04x", c);
        else                       snprintf(e, sizeof(e), "%c", c);
        sb_raw(b, e);
    }
    sb_raw(b, "\"");
}

static bool sb_end(sb_t *b)
{
    if (!b->ok) { if (b->size) b->out[0] = 0; return false; }
    b->out[b->len] = 0;
    return true;
}

bool ma_list_paged(ma_list_t kind)
{
    return kind == MA_LIST_ARTISTS || kind == MA_LIST_ALBUMS ||
           kind == MA_LIST_TRACKS || kind == MA_LIST_PLAYLISTS ||
           kind == MA_LIST_GENRES || kind == MA_LIST_GENRE_TRACKS;
}

bool ma_body_list(char *out, size_t size, ma_list_t kind, const char *parent_id,
                  int limit, int offset)
{
    sb_t b = { out, size, 0, out && size > 0 };
    const char *cmd = NULL;
    switch (kind) {
    case MA_LIST_ARTISTS:         cmd = "music/artists/library_items"; break;
    case MA_LIST_ALBUMS:          cmd = "music/albums/library_items"; break;
    case MA_LIST_TRACKS:          cmd = "music/tracks/library_items"; break;
    case MA_LIST_PLAYLISTS:       cmd = "music/playlists/library_items"; break;
    case MA_LIST_ARTIST_ALBUMS:   cmd = "music/artists/artist_albums"; break;
    case MA_LIST_ALBUM_TRACKS:    cmd = "music/albums/album_tracks"; break;
    case MA_LIST_PLAYLIST_TRACKS: cmd = "music/playlists/playlist_tracks"; break;
    case MA_LIST_GENRES:          cmd = "music/genres/library_items"; break;
    case MA_LIST_GENRE_TRACKS:    cmd = "music/genres/tracks"; break;
    }
    if (!cmd) b.ok = false;
    sb_raw(&b, "{\"command\":\"");
    if (cmd) sb_raw(&b, cmd);
    sb_raw(&b, "\",\"args\":{");
    if (ma_list_paged(kind)) {
        char n[48];
        snprintf(n, sizeof(n), "\"limit\":%d,\"offset\":%d", limit, offset);
        sb_raw(&b, n);
        // Without this the list also holds every artist only credited on a
        // track: they open on an empty album list (286 against 124 on the
        // trial server).
        if (kind == MA_LIST_ARTISTS) sb_raw(&b, ",\"album_artists_only\":true");
        // The server also lists genres that hold nothing the account can
        // play (26 of 65 on the trial server); this keeps the ones with a
        // track.
        if (kind == MA_LIST_GENRES) sb_raw(&b, ",\"hide_empty\":true,\"media_type\":\"track\"");
        if (kind == MA_LIST_GENRE_TRACKS) {
            if (!parent_id || !parent_id[0]) b.ok = false;
            sb_raw(&b, ",\"item_id\":");
            sb_str(&b, parent_id ? parent_id : "");
        }
    } else {
        if (!parent_id || !parent_id[0]) b.ok = false;
        sb_raw(&b, "\"item_id\":");
        sb_str(&b, parent_id ? parent_id : "");
        sb_raw(&b, ",\"provider_instance_id_or_domain\":\"library\"");
    }
    sb_raw(&b, "}}");
    return sb_end(&b);
}

bool ma_body_play(char *out, size_t size, const char *player_id, const char *uri,
                  const char *start_uri, bool shuffle)
{
    sb_t b = { out, size, 0, out && size > 0 };
    if (!player_id || !player_id[0] || !uri || !uri[0]) b.ok = false;
    sb_raw(&b, "{\"command\":\"player_queues/play_media\",\"args\":{\"queue_id\":");
    sb_str(&b, player_id ? player_id : "");
    sb_raw(&b, ",\"media\":");
    sb_str(&b, uri ? uri : "");
    sb_raw(&b, ",\"option\":\"replace\"");
    if (start_uri && start_uri[0]) {
        sb_raw(&b, ",\"start_item\":");
        sb_str(&b, start_uri);
    }
    // Sent only when asked: without it the server plays an album in order
    // and does not keep the shuffle of a previous play.
    if (shuffle) sb_raw(&b, ",\"shuffle\":true");
    sb_raw(&b, "}}");
    return sb_end(&b);
}

// ---- streaming splitter --------------------------------------------------

void ma_split_init(ma_split_t *s, char *buf, size_t cap)
{
    memset(s, 0, sizeof(*s));
    s->buf = buf;
    s->cap = cap;
}

static void split_keep(ma_split_t *s, char c)
{
    if (s->skip) return;
    if (s->len + 2 > s->cap) { s->skip = true; return; }   // room for the NUL
    s->buf[s->len++] = c;
}

bool ma_split_feed(ma_split_t *s, const char *data, size_t n, ma_obj_cb cb, void *ctx)
{
    for (size_t i = 0; i < n; i++) {
        if (s->bad) return false;
        if (s->done) return true;
        char c = data[i];
        if (!s->started) {
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
            if (c == '[') { s->started = true; continue; }
            s->bad = true;
            return false;
        }
        if (s->depth > 0) split_keep(s, c);
        if (s->in_str) {
            if (s->esc) s->esc = false;
            else if (c == '\\') s->esc = true;
            else if (c == '"') s->in_str = false;
            continue;
        }
        if (c == '"') { s->in_str = true; continue; }
        if (c == '{' || c == '[') {
            if (s->depth == 0) {
                s->len = 0;
                s->skip = false;
                s->is_obj = (c == '{');
                s->depth = 1;
                split_keep(s, c);
            } else if (++s->depth > MA_DEPTH_MAX) {
                s->skip = true;
            }
        } else if (c == '}' || c == ']') {
            if (s->depth == 0) {
                if (c == ']') s->done = true;
                continue;
            }
            if (--s->depth == 0 && s->is_obj) {
                if (s->skip) {
                    s->skipped++;
                } else {
                    s->buf[s->len] = 0;
                    if (cb) cb(s->buf, s->len, ctx);
                }
            }
        }
    }
    return !s->bad;
}

// ---- readers -------------------------------------------------------------

// Copies a JSON string member. exact: the value must fit whole.
static bool get_str(const cJSON *o, const char *key, char *out, size_t size, bool exact)
{
    out[0] = 0;
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    if (!cJSON_IsString(v) || !v->valuestring) return false;
    size_t n = strlen(v->valuestring);
    if (n == 0) return false;
    if (n >= size) {
        if (exact) return false;
        memcpy(out, v->valuestring, size - 1);
        out[size - 1] = 0;
        tags_utf8_trim_partial(out);
        return out[0] != 0;
    }
    memcpy(out, v->valuestring, n + 1);
    return true;
}

bool ma_item_from_json(const char *obj, ma_item_t *out)
{
    if (!obj || !out) return false;
    memset(out, 0, sizeof(*out));
    cJSON *o = cJSON_Parse(obj);
    bool ok = false;
    if (cJSON_IsObject(o)) {
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(o, "item_id");
        if (cJSON_IsNumber(id)) {
            // A plain non-negative integer only (exact in a double up to 2^53).
            double v = id->valuedouble;
            ok = v >= 0 && v <= 9007199254740992.0 && v == (double)(unsigned long long)v;
            if (ok) snprintf(out->id, sizeof(out->id), "%llu", (unsigned long long)v);
        } else {
            ok = get_str(o, "item_id", out->id, sizeof(out->id), true);
        }
        ok = ok && get_str(o, "uri", out->uri, sizeof(out->uri), true);
        ok = ok && get_str(o, "name", out->name, sizeof(out->name), false);
        const cJSON *artists = cJSON_GetObjectItemCaseSensitive(o, "artists");
        if (ok && cJSON_IsArray(artists)) {
            const cJSON *first = cJSON_GetArrayItem(artists, 0);
            if (cJSON_IsObject(first)) get_str(first, "name", out->sub, sizeof(out->sub), false);
        }
    }
    cJSON_Delete(o);
    if (!ok) memset(out, 0, sizeof(*out));
    return ok;
}

void ma_pick_init(ma_pick_t *p)
{
    memset(p, 0, sizeof(*p));
}

void ma_pick_feed(ma_pick_t *p, const char *obj, const char *device_id, const char *name,
                  const char *client_id)
{
    cJSON *o = obj ? cJSON_Parse(obj) : NULL;
    char id[MA_PLAYER_ID_MAX], pname[MA_NAME_MAX];
    // A player the server reports unavailable is never picked: after a
    // library update the old player of this device can still be listed, dead,
    // under the same name. It still counts, so that the "only player" guess
    // is not made on a stranger while this device's own player is down.
    bool dead = cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(o, "available"));
    if (cJSON_IsObject(o) && get_str(o, "player_id", id, sizeof(id), true)) p->count++;
    else dead = true;  // not a player object: nothing to rank
    if (!dead) {
        char want[MA_PLAYER_ID_MAX];
        size_t n = (size_t)snprintf(want, sizeof(want), "up%s", device_id ? device_id : "");
        for (size_t i = 0; i < n && i < sizeof(want); i++) want[i] = (char)tolower((unsigned char)want[i]);
        int rank = 1;
        // Music Assistant 2.11 gives a Bugne its own player id ("pl...") and
        // keeps the Sendspin client id in device_info.identifiers.uuid (bench,
        // 2026-12-27). Some clients have the client id as the player id.
        const cJSON *ids = cJSON_GetObjectItemCaseSensitive(
            cJSON_GetObjectItemCaseSensitive(o, "device_info"), "identifiers");
        const cJSON *uuid = cJSON_GetObjectItemCaseSensitive(ids, "uuid");
        bool is_me = client_id && client_id[0] &&
                     (!strcmp(id, client_id) ||
                      (cJSON_IsString(uuid) && !strcmp(uuid->valuestring, client_id)));
        if (is_me) rank = 4;
        else if (device_id && device_id[0] && !strcmp(id, want)) rank = 3;
        else if (name && name[0] && get_str(o, "name", pname, sizeof(pname), true) && !strcmp(pname, name)) rank = 2;
        if (rank > p->rank) {
            p->rank = rank;
            memcpy(p->id, id, sizeof(p->id));
        }
    }
    cJSON_Delete(o);
}

bool ma_pick_result(const ma_pick_t *p, char *out, size_t size)
{
    if (!out || size == 0) return false;
    out[0] = 0;
    // Rank 1 is "a player we know nothing about": only good when it is alone.
    if (p->rank == 0 || (p->rank == 1 && p->count != 1)) return false;
    if (strlen(p->id) >= size) return false;
    strcpy(out, p->id);
    return true;
}

bool ma_json_depth_ok(const char *json, int max_depth)
{
    if (!json) return false;
    int depth = 0;
    bool in_str = false;
    for (const char *p = json; *p; p++) {
        if (in_str) {
            if (*p == '\\' && p[1]) p++;
            else if (*p == '"') in_str = false;
        } else if (*p == '"') {
            in_str = true;
        } else if (*p == '{' || *p == '[') {
            if (++depth > max_depth) return false;
        } else if (*p == '}' || *p == ']') {
            depth--;
        }
    }
    return true;
}

bool ma_user_from_json(const char *body, char *out, size_t size)
{
    if (!out || size == 0) return false;
    out[0] = 0;
    cJSON *o = ma_json_depth_ok(body, MA_DEPTH_MAX) ? cJSON_Parse(body) : NULL;
    bool ok = cJSON_IsObject(o) &&
              (get_str(o, "display_name", out, size, false) ||
               get_str(o, "username", out, size, false));
    cJSON_Delete(o);
    return ok;
}
