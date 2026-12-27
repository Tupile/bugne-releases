// Pure helpers for the Music Assistant client: request bodies, a streaming
// splitter for the JSON arrays the server answers with, and readers for one
// item, one player and the account. No ESP dependency, host-tested in
// test/host/test_ma_parse.c.
//
// Why a splitter: one list item is 1 to 6 KB (it carries provider mappings
// and images even in summary form) and the sub-list commands have no paging,
// so an answer can reach megabytes. The body is never held whole: the
// splitter is fed chunk by chunk and hands out one top-level object at a
// time.
#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MA_ID_MAX        24     // "312"; provider ids are longer and refused
#define MA_NAME_MAX      96     // display only, cut with a UTF-8 trim
#define MA_SUB_MAX       48     // first artist of an album or a track
#define MA_URI_MAX       96     // "library://album/332", never cut
#define MA_PLAYER_ID_MAX 64
#define MA_USER_MAX      48
#define MA_OBJ_MAX       16384  // one object; larger ones are skipped
#define MA_DEPTH_MAX     12     // nesting inside one object (cJSON recurses)

typedef enum {
    MA_LIST_ARTISTS,
    MA_LIST_ALBUMS,
    MA_LIST_TRACKS,
    MA_LIST_PLAYLISTS,
    MA_LIST_ARTIST_ALBUMS,      // parent: an artist id
    MA_LIST_ALBUM_TRACKS,       // parent: an album id
    MA_LIST_PLAYLIST_TRACKS,    // parent: a playlist id
    MA_LIST_GENRES,             // only the genres that hold a track
    MA_LIST_GENRE_TRACKS,       // parent: a genre id
} ma_list_t;

typedef struct {
    char id[MA_ID_MAX];
    char name[MA_NAME_MAX];
    char sub[MA_SUB_MAX];
    char uri[MA_URI_MAX];
} ma_item_t;

// True for the lists the server pages (the library lists, the genres and
// the tracks of a genre), false for the three sub-lists it sends whole.
bool ma_list_paged(ma_list_t kind);

// Request bodies. Return false when the result does not fit or an argument
// is missing; `out` is then an empty string.
bool ma_body_list(char *out, size_t size, ma_list_t kind, const char *parent_id,
                  int limit, int offset);
bool ma_body_play(char *out, size_t size, const char *player_id, const char *uri,
                  const char *start_uri, bool shuffle);

// Streaming splitter. `buf` (cap bytes, MA_OBJ_MAX in the firmware) holds
// the object being read. The callback gets each complete top-level object,
// NUL-terminated. Objects that do not fit, or nest deeper than MA_DEPTH_MAX,
// are skipped; the rest still loads.
typedef struct {
    char  *buf;
    size_t cap;
    size_t len;
    int    depth;       // 0 = between elements of the top-level array
    bool   started;     // the opening '[' was seen
    bool   in_str;
    bool   esc;
    bool   is_obj;      // the element being read started with '{'
    bool   skip;        // the element being read is dropped
    bool   done;        // the closing ']' was seen
    bool   bad;         // the body is not a JSON array
    int    skipped;     // objects dropped (too large or too deep)
} ma_split_t;

typedef void (*ma_obj_cb)(const char *obj, size_t len, void *ctx);

void ma_split_init(ma_split_t *s, char *buf, size_t cap);
// Returns false once the body is known not to be an array.
bool ma_split_feed(ma_split_t *s, const char *data, size_t n, ma_obj_cb cb, void *ctx);

// One list item. False when the object has no usable id, name or uri (an
// id or a uri that does not fit is refused, never cut).
bool ma_item_from_json(const char *obj, ma_item_t *out);

// Player choice among the objects of players/all. Feed every object, then
// read the result. A player reported unavailable is ignored. Order of
// preference: the Sendspin client id (may be empty: rule skipped) as the
// player id or as device_info.identifiers.uuid, then
// id == "up" + device id in lower case, then name == the Sendspin name, then
// the only player returned.
typedef struct {
    char id[MA_PLAYER_ID_MAX];
    int  rank;
    int  count;
} ma_pick_t;

void ma_pick_init(ma_pick_t *p);
void ma_pick_feed(ma_pick_t *p, const char *obj, const char *device_id, const char *name,
                  const char *client_id);
bool ma_pick_result(const ma_pick_t *p, char *out, size_t size);

// True when no '{' or '[' of `json` nests deeper than max_depth (strings
// skipped). cJSON recurses once per level; call this before parsing a body
// that did not go through the splitter.
bool ma_json_depth_ok(const char *json, int max_depth);

// Account name from the auth/me answer (display_name, else username).
bool ma_user_from_json(const char *body, char *out, size_t size);

#ifdef __cplusplus
}
#endif
