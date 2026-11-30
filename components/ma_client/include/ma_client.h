// Music Assistant client: browse the library of the configured account and
// start playback on this device's own Music Assistant player.
//
// One task ("ma", PSRAM stack, no flash access) does the HTTP calls. The
// caller reads the server address and the token (NVS) on ITS task and the
// request carries a copy. Results are polled: no callback, no LVGL call
// from the task.
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "ma_parse.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MA_PAGE       50    // items per page of a library list
#define MA_ITEMS_MAX  128   // items kept from a sub-list (no paging there); same cap as the SD lists (LIB_DISP_MAX): about 6 ms of LVGL build per row

typedef enum {
    MA_IDLE,
    MA_BUSY,
    MA_DONE,
    MA_ERR_NET,      // server not reachable, timeout, cut answer
    MA_ERR_AUTH,     // 401: token refused or expired
    MA_ERR_DENIED,   // 403: the account may not do this
    MA_ERR_PLAYER,   // this device was not found among the account's players
    MA_ERR_OTHER,    // any other answer, or not configured
} ma_state_t;

// Once, before any other call (app_main).
void ma_client_init(void);

// True when the server address and the token are both set.
bool ma_configured(void);

// Ask for a list. A newer request replaces a waiting one and makes the
// running one stale. parent_id: the artist, album or playlist id for a
// sub-list, NULL otherwise. offset: first item of a library list page.
void ma_request_list(ma_list_t kind, const char *parent_id, int offset);
ma_state_t ma_list_state(void);
// When the state is MA_DONE: hands the items over ONCE (the caller frees
// them with free()) and returns the state to MA_IDLE. *more: a library
// list has a next page, or a sub-list was cut at MA_ITEMS_MAX.
// Returns NULL with *count = 0 for an empty list.
ma_item_t *ma_take(int *count, bool *more);
// Drop the waiting and running list request (leaving the screen).
void ma_cancel(void);

// Play `uri` on this device. start_uri: the track to start an album or a
// playlist from, NULL or "" for the whole. Poll ma_play_state(); a final
// state (MA_DONE or an error) is returned once, then MA_IDLE.
void ma_play(const char *uri, const char *start_uri, bool shuffle);
ma_state_t ma_play_state(void);

// Blocking check of the address and the token, on the caller's task (the
// web page's Test button): MA_DONE with the account name, or an error.
ma_state_t ma_test(char *user, size_t size);

// The token or the address changed: forget the player found for the old one.
void ma_forget_player(void);

#ifdef __cplusplus
}
#endif
