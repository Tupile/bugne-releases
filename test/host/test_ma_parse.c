// Host unit tests for the Music Assistant pure helpers (ma_parse.c).
// Build and run with test/host/run.sh. No ESP-IDF needed.
// Fixtures have the shape of real answers; every name is invented.
#include "ma_parse.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail;

#define CHECK(cond, ...) do { \
    if (!(cond)) { g_fail++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

// Three items: nested mappings and images, a name holding braces, brackets
// and an escaped quote, a backslash at the end of a string.
static const char LIST[] =
    "[{\"item_id\": \"12\", \"provider\": \"library\", \"name\": \"Blue {Tin} [Live] \\\"One\\\"\","
    " \"version\": \"\", \"uri\": \"library://album/12\", \"media_type\": \"album\","
    " \"artists\": [{\"item_id\": \"3\", \"provider\": \"library\", \"name\": \"The Paper Boats\","
    " \"uri\": \"library://artist/3\"}],"
    " \"provider_mappings\": [{\"item_id\": \"a/b.mp3\", \"provider_domain\": \"filesystem_local\","
    " \"audio_format\": {\"content_type\": \"mp3\", \"sample_rate\": 44100}}],"
    " \"metadata\": {\"images\": [{\"type\": \"thumb\", \"path\": \"C:\\\\x\\\\\"}]}},\n"
    " {\"item_id\": 13, \"provider\": \"library\", \"name\": \"Caf\xC3\xA9 du matin\","
    " \"uri\": \"library://album/13\", \"artists\": [], \"metadata\": {}},"
    "{\"item_id\":\"14\",\"name\":\"Third\",\"uri\":\"library://album/14\"}]";

typedef struct {
    int       count;
    ma_item_t items[8];
    int       bad;
} sink_t;

static void on_obj(const char *obj, size_t len, void *ctx)
{
    sink_t *s = ctx;
    CHECK(strlen(obj) == len, "object is NUL-terminated at len");
    ma_item_t it;
    if (!ma_item_from_json(obj, &it)) { s->bad++; return; }
    if (s->count < 8) s->items[s->count] = it;
    s->count++;
}

static void check_list(const sink_t *s, const char *what)
{
    CHECK(s->count == 3 && s->bad == 0, "%s: 3 items, got %d (%d bad)", what, s->count, s->bad);
    if (s->count != 3) return;
    CHECK(!strcmp(s->items[0].id, "12"), "%s: id 0", what);
    CHECK(!strcmp(s->items[0].name, "Blue {Tin} [Live] \"One\""), "%s: name 0 '%s'", what, s->items[0].name);
    CHECK(!strcmp(s->items[0].sub, "The Paper Boats"), "%s: sub 0", what);
    CHECK(!strcmp(s->items[0].uri, "library://album/12"), "%s: uri 0", what);
    CHECK(!strcmp(s->items[1].id, "13"), "%s: numeric id read as text", what);
    CHECK(!strcmp(s->items[1].name, "Caf\xC3\xA9 du matin"), "%s: name 1", what);
    CHECK(s->items[1].sub[0] == 0, "%s: no artist, empty sub", what);
    CHECK(!strcmp(s->items[2].uri, "library://album/14"), "%s: uri 2", what);
}

static void test_split_whole(void)
{
    static char buf[MA_OBJ_MAX];
    ma_split_t sp;
    sink_t s = {0};
    ma_split_init(&sp, buf, sizeof(buf));
    CHECK(ma_split_feed(&sp, LIST, strlen(LIST), on_obj, &s), "whole: accepted");
    CHECK(sp.done && !sp.bad && sp.skipped == 0, "whole: done");
    check_list(&s, "whole");
}

// The body cut in two at every byte offset, and fed one byte at a time.
static void test_split_every_cut(void)
{
    static char buf[MA_OBJ_MAX];
    size_t n = strlen(LIST);
    for (size_t cut = 0; cut <= n; cut++) {
        ma_split_t sp;
        sink_t s = {0};
        ma_split_init(&sp, buf, sizeof(buf));
        ma_split_feed(&sp, LIST, cut, on_obj, &s);
        ma_split_feed(&sp, LIST + cut, n - cut, on_obj, &s);
        if (s.count != 3 || !sp.done) { CHECK(0, "cut at %zu: %d items", cut, s.count); return; }
    }
    ma_split_t sp;
    sink_t s = {0};
    ma_split_init(&sp, buf, sizeof(buf));
    for (size_t i = 0; i < n; i++) ma_split_feed(&sp, LIST + i, 1, on_obj, &s);
    check_list(&s, "byte by byte");
}

static void test_split_truncated(void)
{
    static char buf[MA_OBJ_MAX];
    ma_split_t sp;
    sink_t s = {0};
    ma_split_init(&sp, buf, sizeof(buf));
    // Cut inside the third object: the two complete ones are kept.
    ma_split_feed(&sp, LIST, strlen(LIST) - 20, on_obj, &s);
    CHECK(s.count == 2 && !sp.done && !sp.bad, "cut body keeps 2 items, got %d", s.count);
}

static void test_split_not_array(void)
{
    static char buf[256];
    const char *bodies[] = { "{\"error\": \"x\"}", "null", "Invalid token", "  \"text\"", "" };
    for (int i = 0; i < 5; i++) {
        ma_split_t sp;
        sink_t s = {0};
        ma_split_init(&sp, buf, sizeof(buf));
        bool ok = ma_split_feed(&sp, bodies[i], strlen(bodies[i]), on_obj, &s);
        if (bodies[i][0]) CHECK(!ok && sp.bad, "not an array: '%s'", bodies[i]);
        CHECK(s.count == 0 && !sp.done, "not an array gives no item: '%s'", bodies[i]);
    }
    ma_split_t sp;
    sink_t s = {0};
    ma_split_init(&sp, buf, sizeof(buf));
    CHECK(ma_split_feed(&sp, " \r\n[ ]", 6, on_obj, &s) && sp.done && s.count == 0, "empty array");
}

static void test_split_odd_elements(void)
{
    static char buf[256];
    // Scalars, a string holding a brace, a nested array: all ignored.
    const char *b = "[1, \"a{b\", null, [ {\"item_id\":\"9\",\"name\":\"In\",\"uri\":\"u\"} ],"
                    " {\"item_id\":\"1\",\"name\":\"Ok\",\"uri\":\"library://track/1\"}]";
    ma_split_t sp;
    sink_t s = {0};
    ma_split_init(&sp, buf, sizeof(buf));
    CHECK(ma_split_feed(&sp, b, strlen(b), on_obj, &s) && sp.done, "odd elements accepted");
    CHECK(s.count == 1 && !strcmp(s.items[0].name, "Ok"), "only the top-level object is handed out");
}

static void test_split_oversize_and_deep(void)
{
    static char buf[128];
    char big[600];
    // First object larger than the buffer, second fits.
    int n = snprintf(big, sizeof(big), "[{\"item_id\":\"1\",\"name\":\"");
    memset(big + n, 'x', 300); n += 300;
    n += snprintf(big + n, sizeof(big) - n,
                  "\",\"uri\":\"u1\"},{\"item_id\":\"2\",\"name\":\"Small\",\"uri\":\"library://track/2\"}]");
    ma_split_t sp;
    sink_t s = {0};
    ma_split_init(&sp, buf, sizeof(buf));
    for (int i = 0; i < n; i++) ma_split_feed(&sp, big + i, 1, on_obj, &s);
    CHECK(sp.done && sp.skipped == 1, "oversize object skipped (%d)", sp.skipped);
    CHECK(s.count == 1 && !strcmp(s.items[0].id, "2"), "the next object still loads");

    // An object nested deeper than MA_DEPTH_MAX is skipped.
    char deep[256] = "[{\"a\":";
    for (int i = 0; i < MA_DEPTH_MAX + 2; i++) strcat(deep, "[");
    for (int i = 0; i < MA_DEPTH_MAX + 2; i++) strcat(deep, "]");
    strcat(deep, "},{\"item_id\":\"3\",\"name\":\"After\",\"uri\":\"library://track/3\"}]");
    static char buf2[512];
    sink_t s2 = {0};
    ma_split_init(&sp, buf2, sizeof(buf2));
    ma_split_feed(&sp, deep, strlen(deep), on_obj, &s2);
    CHECK(sp.done && sp.skipped == 1 && s2.count == 1, "deep object skipped, next kept");
}

static void test_item(void)
{
    ma_item_t it;
    CHECK(!ma_item_from_json("{\"item_id\":\"1\",\"name\":\"N\"}", &it), "no uri refused");
    CHECK(!ma_item_from_json("{\"item_id\":\"1\",\"uri\":\"u\"}", &it), "no name refused");
    CHECK(!ma_item_from_json("{\"name\":\"N\",\"uri\":\"u\"}", &it), "no id refused");
    CHECK(!ma_item_from_json("{\"item_id\":\"\",\"name\":\"N\",\"uri\":\"u\"}", &it), "empty id refused");
    CHECK(!ma_item_from_json("{\"item_id\":\"1\",\"name\":\"\",\"uri\":\"u\"}", &it), "empty name refused");
    CHECK(!ma_item_from_json("[1]", &it), "array refused");
    CHECK(!ma_item_from_json("{\"item_id\":", &it), "broken JSON refused");
    CHECK(!ma_item_from_json(NULL, &it), "NULL refused");

    // A uri or an id that does not fit is refused, never cut.
    char obj[400], longs[200];
    memset(longs, 'u', 150); longs[150] = 0;
    snprintf(obj, sizeof(obj), "{\"item_id\":\"1\",\"name\":\"N\",\"uri\":\"%s\"}", longs);
    CHECK(!ma_item_from_json(obj, &it), "long uri refused");
    snprintf(obj, sizeof(obj), "{\"item_id\":\"%s\",\"name\":\"N\",\"uri\":\"u\"}", longs);
    CHECK(!ma_item_from_json(obj, &it), "long id refused");

    // A long name is cut on a character boundary: 94 ASCII + "é" (2 bytes)
    // would need 97 bytes with the NUL, so the "é" goes whole.
    char name[200];
    memset(name, 'a', 94); strcpy(name + 94, "\xC3\xA9tail");
    snprintf(obj, sizeof(obj), "{\"item_id\":\"1\",\"name\":\"%s\",\"uri\":\"u\"}", name);
    CHECK(ma_item_from_json(obj, &it), "long name accepted");
    CHECK(strlen(it.name) == 94, "name cut before the split character, len %zu", strlen(it.name));

    // A numeric id must be a plain non-negative integer that fits whole.
    CHECK(!ma_item_from_json("{\"item_id\":-3,\"name\":\"N\",\"uri\":\"u\"}", &it), "negative id refused");
    CHECK(!ma_item_from_json("{\"item_id\":1e40,\"name\":\"N\",\"uri\":\"u\"}", &it), "huge id refused");
    CHECK(!ma_item_from_json("{\"item_id\":1.5,\"name\":\"N\",\"uri\":\"u\"}", &it), "fractional id refused");
    CHECK(ma_item_from_json("{\"item_id\":0,\"name\":\"N\",\"uri\":\"u\"}", &it) && !strcmp(it.id, "0"), "id 0 accepted");

    // The artist of a track.
    CHECK(ma_item_from_json("{\"item_id\":\"5\",\"name\":\"Song\",\"uri\":\"library://track/5\","
                            "\"artists\":[{\"name\":\"First\"},{\"name\":\"Second\"}]}", &it)
          && !strcmp(it.sub, "First"), "first artist is the sub line");
    CHECK(ma_item_from_json("{\"item_id\":\"5\",\"name\":\"Song\",\"uri\":\"u\",\"artists\":\"x\"}", &it)
          && it.sub[0] == 0, "artists of the wrong type ignored");
}

static void test_bodies(void)
{
    char b[256];
    CHECK(ma_body_list(b, sizeof(b), MA_LIST_ARTISTS, NULL, 50, 100), "artists body");
    CHECK(!strcmp(b, "{\"command\":\"music/artists/library_items\",\"args\":{\"limit\":50,\"offset\":100,"
                     "\"album_artists_only\":true}}"),
          "artists body text: %s", b);
    CHECK(ma_body_list(b, sizeof(b), MA_LIST_PLAYLISTS, NULL, 50, 0)
          && strstr(b, "music/playlists/library_items") && !strstr(b, "album_artists_only"),
          "playlists body, artist filter only on artists");
    CHECK(ma_body_list(b, sizeof(b), MA_LIST_ALBUM_TRACKS, "332", 0, 0), "album tracks body");
    CHECK(!strcmp(b, "{\"command\":\"music/albums/album_tracks\",\"args\":{\"item_id\":\"332\","
                     "\"provider_instance_id_or_domain\":\"library\"}}"), "album tracks text: %s", b);
    CHECK(ma_body_list(b, sizeof(b), MA_LIST_ARTIST_ALBUMS, "7", 0, 0)
          && strstr(b, "music/artists/artist_albums"), "artist albums body");
    CHECK(ma_body_list(b, sizeof(b), MA_LIST_PLAYLIST_TRACKS, "2", 0, 0)
          && strstr(b, "music/playlists/playlist_tracks"), "playlist tracks body");
    CHECK(!ma_body_list(b, sizeof(b), MA_LIST_ALBUM_TRACKS, NULL, 0, 0) && b[0] == 0, "sub-list needs a parent");
    CHECK(!ma_body_list(b, sizeof(b), MA_LIST_ALBUM_TRACKS, "", 0, 0), "empty parent refused");
    CHECK(!ma_body_list(b, 20, MA_LIST_ARTISTS, NULL, 50, 0) && b[0] == 0, "small buffer refused");
    CHECK(ma_body_list(b, sizeof(b), MA_LIST_ALBUM_TRACKS, "a\"b\\c", 0, 0)
          && strstr(b, "\"item_id\":\"a\\\"b\\\\c\""), "parent id is escaped: %s", b);

    CHECK(ma_body_play(b, sizeof(b), "upa1b2", "library://album/332", "library://track/2839", false), "play body");
    CHECK(!strcmp(b, "{\"command\":\"player_queues/play_media\",\"args\":{\"queue_id\":\"upa1b2\","
                     "\"media\":\"library://album/332\",\"option\":\"replace\","
                     "\"start_item\":\"library://track/2839\"}}"), "play text: %s", b);
    CHECK(ma_body_play(b, sizeof(b), "upa1b2", "library://track/1", NULL, false)
          && !strstr(b, "start_item"), "play without a start item");
    CHECK(ma_body_play(b, sizeof(b), "upa1b2", "library://track/1", "", false)
          && !strstr(b, "start_item"), "empty start item left out");
    CHECK(!ma_body_play(b, sizeof(b), "", "u", NULL, false), "play needs a player");
    CHECK(!ma_body_play(b, sizeof(b), "p", "", NULL, false), "play needs a uri");
    CHECK(ma_body_play(b, sizeof(b), "p", "x\ny", NULL, false) && strstr(b, "x\\u000ay"), "control char escaped: %s", b);

    CHECK(ma_list_paged(MA_LIST_TRACKS) && !ma_list_paged(MA_LIST_ALBUM_TRACKS), "paged kinds");

    // Lot 2: genres. Both lists are paged; the tracks of a genre also need
    // the genre id, and take no provider argument.
    CHECK(ma_list_paged(MA_LIST_GENRES) && ma_list_paged(MA_LIST_GENRE_TRACKS), "genre lists are paged");
    CHECK(ma_body_list(b, sizeof(b), MA_LIST_GENRES, NULL, 50, 0), "genres body");
    CHECK(!strcmp(b, "{\"command\":\"music/genres/library_items\",\"args\":{\"limit\":50,\"offset\":0,"
                     "\"hide_empty\":true,\"media_type\":\"track\"}}"), "genres text: %s", b);
    CHECK(ma_body_list(b, sizeof(b), MA_LIST_GENRE_TRACKS, "29", 50, 50), "genre tracks body");
    CHECK(!strcmp(b, "{\"command\":\"music/genres/tracks\",\"args\":{\"limit\":50,\"offset\":50,"
                     "\"item_id\":\"29\"}}"), "genre tracks text: %s", b);
    CHECK(!ma_body_list(b, sizeof(b), MA_LIST_GENRE_TRACKS, NULL, 50, 0) && b[0] == 0,
          "genre tracks need a genre");
    CHECK(ma_body_play(b, sizeof(b), "upa1b2", "library://genre/29", NULL, true), "shuffle play body");
    CHECK(!strcmp(b, "{\"command\":\"player_queues/play_media\",\"args\":{\"queue_id\":\"upa1b2\","
                     "\"media\":\"library://genre/29\",\"option\":\"replace\",\"shuffle\":true}}"),
          "shuffle play text: %s", b);
    ma_item_t g;
    CHECK(ma_item_from_json("{\"item_id\":\"29\",\"provider\":\"library\",\"name\":\"Jazz\","
                            "\"uri\":\"library://genre/29\",\"media_type\":\"genre\"}", &g)
          && !strcmp(g.id, "29") && !strcmp(g.name, "Jazz") && !strcmp(g.uri, "library://genre/29")
          && g.sub[0] == 0, "a genre item parses");
}

static void test_pick(void)
{
    ma_pick_t p;
    char id[MA_PLAYER_ID_MAX];
    const char *a = "{\"player_id\":\"up2cd26b8d1c32\",\"name\":\"Kitchen\"}";
    const char *b = "{\"player_id\":\"upa1b2\",\"name\":\"Renamed\"}";
    const char *c = "{\"player_id\":\"up81a861e1\",\"name\":\"Bugne Test\"}";

    ma_pick_init(&p);
    CHECK(!ma_pick_result(&p, id, sizeof(id)), "no player, no result");

    ma_pick_init(&p);
    ma_pick_feed(&p, a, "A1B2", "Bugne Test", "");
    ma_pick_feed(&p, c, "A1B2", "Bugne Test", "");
    ma_pick_feed(&p, b, "A1B2", "Bugne Test", "");
    CHECK(ma_pick_result(&p, id, sizeof(id)) && !strcmp(id, "upa1b2"), "id match wins over name: %s", id);

    ma_pick_init(&p);
    ma_pick_feed(&p, a, "FFFF", "Bugne Test", "");
    ma_pick_feed(&p, c, "FFFF", "Bugne Test", "");
    CHECK(ma_pick_result(&p, id, sizeof(id)) && !strcmp(id, "up81a861e1"), "name match: %s", id);

    ma_pick_init(&p);
    ma_pick_feed(&p, a, "FFFF", "Nobody", "");
    CHECK(ma_pick_result(&p, id, sizeof(id)) && !strcmp(id, "up2cd26b8d1c32"), "the only player");

    ma_pick_init(&p);
    ma_pick_feed(&p, a, "FFFF", "Nobody", "");
    ma_pick_feed(&p, c, "FFFF", "Nobody", "");
    CHECK(!ma_pick_result(&p, id, sizeof(id)), "two players, no match: no guess");

    ma_pick_init(&p);
    ma_pick_feed(&p, "{\"name\":\"No id\"}", "FFFF", "No id", "");
    ma_pick_feed(&p, "not json", "FFFF", "x", "");
    CHECK(!ma_pick_result(&p, id, sizeof(id)), "objects without an id are ignored");

    ma_pick_init(&p);
    ma_pick_feed(&p, b, "A1B2", "x", "");
    CHECK(!ma_pick_result(&p, id, 4), "result that does not fit is refused");

    // Sendspin client id (library 0.10.0 and later: the player id is the key).
    const char *key = "4AqeyLuyuKWN9z04qlQdFdOP0ln6p93Jx_mYYhwzNwg";
    const char *k = "{\"player_id\":\"4AqeyLuyuKWN9z04qlQdFdOP0ln6p93Jx_mYYhwzNwg\","
                    "\"name\":\"Other name\",\"available\":true}";
    const char *old_dead = "{\"player_id\":\"upa1b2\",\"name\":\"Bugne Test\",\"available\":false}";
    const char *new_live = "{\"player_id\":\"4AqeyLuyuKWN9z04qlQdFdOP0ln6p93Jx_mYYhwzNwg\","
                           "\"name\":\"Bugne Test\",\"available\":true}";

    ma_pick_init(&p);
    ma_pick_feed(&p, b, "A1B2", "Bugne Test", key);
    ma_pick_feed(&p, c, "A1B2", "Bugne Test", key);
    ma_pick_feed(&p, k, "A1B2", "Bugne Test", key);
    CHECK(ma_pick_result(&p, id, sizeof(id)) && !strcmp(id, key),
          "client id match wins over the up id and the name: %s", id);

    // The old player still exists, dead, listed first, same name.
    ma_pick_init(&p);
    ma_pick_feed(&p, old_dead, "A1B2", "Bugne Test", "");
    ma_pick_feed(&p, new_live, "A1B2", "Bugne Test", "");
    CHECK(ma_pick_result(&p, id, sizeof(id)) && !strcmp(id, key),
          "an unavailable player is ignored: %s", id);

    // An unavailable player is never picked, but it still counts: with this
    // device's own player down (reboot, Wi-Fi gap), a stranger that happens
    // to be the only live player must not be guessed.
    ma_pick_init(&p);
    ma_pick_feed(&p, old_dead, "FFFF", "Nobody", "");
    ma_pick_feed(&p, a, "FFFF", "Nobody", "");
    CHECK(!ma_pick_result(&p, id, sizeof(id)),
          "an unavailable player still blocks the only-player guess");

    const char *me_dead = "{\"player_id\":\"pl0000\",\"name\":\"Bugne Test\",\"available\":false,"
                          "\"device_info\":{\"identifiers\":{"
                          "\"uuid\":\"4AqeyLuyuKWN9z04qlQdFdOP0ln6p93Jx_mYYhwzNwg\"}}}";
    ma_pick_init(&p);
    ma_pick_feed(&p, me_dead, "FFFF", "Bugne Test", key);
    ma_pick_feed(&p, a, "FFFF", "Bugne Test", key);
    CHECK(!ma_pick_result(&p, id, sizeof(id)),
          "own player unavailable next to one stranger: no result");

    ma_pick_init(&p);
    ma_pick_feed(&p, old_dead, "A1B2", "Bugne Test", "");
    CHECK(!ma_pick_result(&p, id, sizeof(id)), "only an unavailable player: no result");

    // Music Assistant 2.11: the player id is its own ("pl..."), and the client
    // id sits in device_info.identifiers.uuid. It wins over a name match.
    const char *pl = "{\"player_id\":\"pl202ca16d349d\",\"name\":\"Renamed on the server\","
                     "\"available\":true,\"device_info\":{\"identifiers\":{"
                     "\"mac_address\":\"14:C1:9F:00:A1:B2\","
                     "\"uuid\":\"4AqeyLuyuKWN9z04qlQdFdOP0ln6p93Jx_mYYhwzNwg\"}}}";
    ma_pick_init(&p);
    ma_pick_feed(&p, c, "FFFF", "Bugne Test", key);
    ma_pick_feed(&p, pl, "FFFF", "Bugne Test", key);
    CHECK(ma_pick_result(&p, id, sizeof(id)) && !strcmp(id, "pl202ca16d349d"),
          "client id in the identifiers wins over the name: %s", id);

    ma_pick_init(&p);
    ma_pick_feed(&p, c, "FFFF", "Bugne Test", "");
    ma_pick_feed(&p, pl, "FFFF", "Bugne Test", "");
    CHECK(ma_pick_result(&p, id, sizeof(id)) && !strcmp(id, "up81a861e1"),
          "no client id: the identifiers are not used: %s", id);

    // A client id that is a prefix of the player id is not a match.
    ma_pick_init(&p);
    ma_pick_feed(&p, k, "FFFF", "Nobody", "4Aqey");
    ma_pick_feed(&p, a, "FFFF", "Nobody", "4Aqey");
    CHECK(!ma_pick_result(&p, id, sizeof(id)), "client id match is exact");
}

static void test_user(void)
{
    char u[MA_USER_MAX];
    CHECK(ma_user_from_json("{\"username\":\"bench\",\"display_name\":null}", u, sizeof(u))
          && !strcmp(u, "bench"), "username when no display name");
    CHECK(ma_user_from_json("{\"username\":\"bench\",\"display_name\":\"The Bench\"}", u, sizeof(u))
          && !strcmp(u, "The Bench"), "display name first");
    CHECK(ma_user_from_json("{\"username\":\"bench\",\"display_name\":\"\"}", u, sizeof(u))
          && !strcmp(u, "bench"), "empty display name falls back");
    CHECK(!ma_user_from_json("{}", u, sizeof(u)), "no name refused");
    CHECK(!ma_user_from_json("Invalid token", u, sizeof(u)), "plain text refused");
    CHECK(!ma_user_from_json(NULL, u, sizeof(u)), "NULL refused");
    // cJSON recurses once per level: a deep body must not reach it.
    char deep[600] = "";
    for (int i = 0; i < 200; i++) strcat(deep, "[");
    CHECK(!ma_json_depth_ok(deep, MA_DEPTH_MAX), "deep brackets refused");
    CHECK(!ma_user_from_json(deep, u, sizeof(u)), "deep body refused by the reader");
    CHECK(ma_json_depth_ok("{\"a\":[{\"b\":\"[[[[[[[[[[[[[[[[\"}]}", MA_DEPTH_MAX), "brackets inside a string do not count");
    CHECK(ma_json_depth_ok("{\"a\":\"x\\\"[[[[[[[[[[[[[[[[\"}", MA_DEPTH_MAX), "escaped quote keeps the string open");
    CHECK(!ma_json_depth_ok(NULL, MA_DEPTH_MAX), "NULL refused by the depth check");
}

int main(void)
{
    test_split_whole();
    test_split_every_cut();
    test_split_truncated();
    test_split_not_array();
    test_split_odd_elements();
    test_split_oversize_and_deep();
    test_item();
    test_bodies();
    test_pick();
    test_user();
    if (g_fail) { printf("ma_parse: %d FAILED\n", g_fail); return 1; }
    printf("ma_parse: all tests passed\n");
    return 0;
}
