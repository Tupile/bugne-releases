// ma_fetch: the Music Assistant HTTP calls, on their own task. See
// ma_client.h and ma_parse.h.
//
// API (trial of 2026-11-30, server 2.10.14): POST <url>/api with
// "Authorization: Bearer <token>" and {"command":..,"args":{..}}; the answer
// body is the bare JSON result, errors are plain text with 401 / 403.
//
// The task has a PSRAM stack: it never touches flash (NVS, LittleFS, OTA).
// That is why the address and the token are read by the caller and copied
// into the request. Every buffer here is PSRAM. The token is never logged.
#include "ma_client.h"
#include "source_sendspin.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "board.h"
#include "config_store.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"  // xTaskCreateWithCaps (PSRAM stack)
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "http_util.h"

static const char *TAG = "ma";

#define TASK_STACK      8192
#define HTTP_TIMEOUT_MS 8000
#define CHUNK           2048
#define BODY_MAX        512     // request bodies
#define NAME_MAX_LEN    64

typedef struct {
    char url[CFG_MA_URL_MAX];
    char token[CFG_MA_TOKEN_MAX];
    char device_id[8];
    char client_id[MA_PLAYER_ID_MAX];  // Sendspin client id, empty before it started
    char name[NAME_MAX_LEN];    // the name Music Assistant shows for this device
} creds_t;

typedef struct {
    creds_t  creds;
    // list slot
    bool     list_pending;
    uint32_t list_gen;          // bumped by every request and cancel
    ma_list_t kind;
    int      offset;
    char     parent[MA_ID_MAX];
    ma_state_t list_state;
    ma_item_t *items;           // result, owned here until ma_take
    int      count;
    bool     more;
    // play slot
    bool     play_pending;
    char     uri[MA_URI_MAX];
    char     start[MA_URI_MAX];
    bool     shuffle;
    ma_state_t play_state;
    // player found for these credentials
    char     player[MA_PLAYER_ID_MAX];
    uint32_t player_gen;        // bumped by ma_forget_player
} ctx_t;

static SemaphoreHandle_t s_lock;   // guards *s
static SemaphoreHandle_t s_wake;
static ctx_t *s;                   // PSRAM
static bool s_task_started;

// ---- one HTTP call -------------------------------------------------------

// feed returns false to stop reading (enough items, or the request is stale).
typedef bool (*feed_fn)(const char *data, size_t n, void *ctx);

// Returns the HTTP status, or -1 on a transport failure.
static int ma_post(const creds_t *c, const char *body, feed_fn feed, void *ctx)
{
    char url[CFG_MA_URL_MAX + 8];
    size_t n = strlen(c->url);
    while (n > 0 && c->url[n - 1] == '/') n--;
    snprintf(url, sizeof(url), "%.*s/api", (int)n, c->url);

    static bool warned_cleartext;
    if (!warned_cleartext && strncmp(url, "http://", 7) == 0) {
        warned_cleartext = true;
        ESP_LOGW(TAG, "ma.url is http:// : the account token travels unencrypted");
    }

    char *auth = heap_caps_malloc(CFG_MA_TOKEN_MAX + 8, MALLOC_CAP_SPIRAM);
    char *chunk = heap_caps_malloc(CHUNK, MALLOC_CAP_SPIRAM);
    int status = -1;
    esp_http_client_handle_t client = NULL;
    if (!auth || !chunk) goto done;
    snprintf(auth, CFG_MA_TOKEN_MAX + 8, "Bearer %s", c->token);

    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = HTTP_TIMEOUT_MS,
        .buffer_size = 2048,
        .buffer_size_tx = 2048,     // the Authorization header is up to 775 bytes
    };
    client = http_util_client_init(&cfg);
    if (!client) goto done;
    esp_http_client_set_header(client, "Authorization", auth);
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_header(client, "Accept-Encoding", "identity");
    int len = (int)strlen(body);
    if (esp_http_client_open(client, len) != ESP_OK) goto done;
    if (esp_http_client_write(client, body, len) != len) goto done;
    if (esp_http_client_fetch_headers(client) < 0) goto done;
    status = esp_http_client_get_status_code(client);
    if (status == 200 && feed) {
        for (;;) {
            int r = esp_http_client_read(client, chunk, CHUNK);
            if (r < 0) { status = -1; break; }
            if (r == 0) {
                // 0 is also what a timeout returns: only a complete body counts.
                if (!esp_http_client_is_complete_data_received(client)) status = -1;
                break;
            }
            if (!feed(chunk, (size_t)r, ctx)) break;
        }
    }
done:
    if (client) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
    }
    free(auth);
    free(chunk);
    return status;
}

static ma_state_t state_of(int status)
{
    if (status == 200) return MA_DONE;
    if (status == 401) return MA_ERR_AUTH;
    if (status == 403) return MA_ERR_DENIED;
    if (status < 0)    return MA_ERR_NET;
    return MA_ERR_OTHER;
}

// ---- list ----------------------------------------------------------------

typedef struct {
    ma_split_t sp;
    uint32_t   gen;
    ma_item_t *items;
    int        count;
    int        raw;     // objects received, refused ones included
    int        max;
    bool       over;    // one more item than max arrived
} list_run_t;

static void list_on_obj(const char *obj, size_t len, void *ctx)
{
    (void)len;
    list_run_t *r = ctx;
    r->raw++;
    if (r->count >= r->max) { r->over = true; return; }
    if (ma_item_from_json(obj, &r->items[r->count])) r->count++;
}

static bool list_feed(const char *data, size_t n, void *ctx)
{
    list_run_t *r = ctx;
    if (!ma_split_feed(&r->sp, data, n, list_on_obj, r)) return false;
    if (r->over) return false;
    return r->gen == s->list_gen;   // stale: stop reading
}

static void run_list(const creds_t *c, uint32_t gen, ma_list_t kind, const char *parent, int offset)
{
    bool paged = ma_list_paged(kind);
    list_run_t *r = heap_caps_calloc(1, sizeof(*r), MALLOC_CAP_SPIRAM);
    char *obj = heap_caps_malloc(MA_OBJ_MAX, MALLOC_CAP_SPIRAM);
    char body[BODY_MAX];
    ma_state_t state = MA_ERR_OTHER;
    if (r && obj) {
        r->gen = gen;
        r->max = paged ? MA_PAGE : MA_ITEMS_MAX;
        r->items = heap_caps_calloc((size_t)r->max, sizeof(ma_item_t), MALLOC_CAP_SPIRAM);
        ma_split_init(&r->sp, obj, MA_OBJ_MAX);
        if (r->items && ma_body_list(body, sizeof(body), kind, parent, MA_PAGE, offset)) {
            state = state_of(ma_post(c, body, list_feed, r));
            // A 200 whose body is not an array, or was cut, is not a list.
            if (state == MA_DONE && !r->over && (r->sp.bad || !r->sp.done)) state = MA_ERR_OTHER;
        }
    }
    if (gen != s->list_gen) {
        // Replaced or cancelled while reading: the read was stopped on
        // purpose, this is not a failure.
        ESP_LOGI(TAG, "list %d dropped (a newer request came)", (int)kind);
    } else if (r && state == MA_DONE) {
        ESP_LOGI(TAG, "list %d offset %d: %d items%s%s", (int)kind, offset, r->count,
                 r->over ? " (cut)" : "", r->sp.skipped ? ", some skipped" : "");
    } else {
        ESP_LOGW(TAG, "list %d failed (state %d)", (int)kind, (int)state);
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (gen == s->list_gen) {
        free(s->items);
        s->items = NULL;
        s->count = 0;
        s->more = false;
        if (r && state == MA_DONE) {
            s->items = r->items;
            s->count = r->count;
            // A full page may have a next one; a cut sub-list says so too.
            // Counted on what the server sent: an item we refused must not
            // hide the next page.
            s->more = paged ? (r->raw + r->sp.skipped >= MA_PAGE) : r->over;
            r->items = NULL;
        }
        s->list_state = state;
    }
    xSemaphoreGive(s_lock);
    if (r) free(r->items);   // stale or failed
    free(r);
    free(obj);
}

// ---- play ----------------------------------------------------------------

typedef struct {
    ma_split_t sp;
    ma_pick_t  pick;
    const creds_t *c;
} pick_run_t;

static void pick_on_obj(const char *obj, size_t len, void *ctx)
{
    (void)len;
    pick_run_t *r = ctx;
    ma_pick_feed(&r->pick, obj, r->c->device_id, r->c->name, r->c->client_id);
}

static bool pick_feed(const char *data, size_t n, void *ctx)
{
    pick_run_t *r = ctx;
    return ma_split_feed(&r->sp, data, n, pick_on_obj, r);
}

// Finds this device among the players the account may use.
static ma_state_t find_player(const creds_t *c, char *out, size_t size)
{
    pick_run_t *r = heap_caps_calloc(1, sizeof(*r), MALLOC_CAP_SPIRAM);
    char *obj = heap_caps_malloc(MA_OBJ_MAX, MALLOC_CAP_SPIRAM);
    ma_state_t state = MA_ERR_OTHER;
    if (r && obj) {
        r->c = c;
        ma_pick_init(&r->pick);
        ma_split_init(&r->sp, obj, MA_OBJ_MAX);
        state = state_of(ma_post(c, "{\"command\":\"players/all\"}", pick_feed, r));
        if (state == MA_DONE && !ma_pick_result(&r->pick, out, size)) {
            ESP_LOGW(TAG, "this device is not among the %d player(s) of the account", r->pick.count);
            state = MA_ERR_PLAYER;
        }
    }
    free(r);
    free(obj);
    return state;
}

static void run_play(const creds_t *c, const char *uri, const char *start, bool shuffle)
{
    char player[MA_PLAYER_ID_MAX];
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(player, s->player, sizeof(player));
    uint32_t pgen = s->player_gen;
    xSemaphoreGive(s_lock);

    ma_state_t state = MA_DONE;
    if (!player[0]) state = find_player(c, player, sizeof(player));
    if (state == MA_DONE) {
        char body[BODY_MAX];
        if (ma_body_play(body, sizeof(body), player, uri, start, shuffle)) {
            state = state_of(ma_post(c, body, NULL, NULL));
        } else {
            state = MA_ERR_OTHER;
        }
    }
    if (state == MA_DONE) ESP_LOGI(TAG, "play: sent to player %s", player);
    else ESP_LOGW(TAG, "play failed (state %d)", (int)state);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    // Keep the player while it works; look it up again after a refusal.
    // Not when the token or the address changed during this play: the id
    // belongs to the old account.
    if (state == MA_DONE) { if (pgen == s->player_gen) strlcpy(s->player, player, sizeof(s->player)); }
    else if (state == MA_ERR_DENIED || state == MA_ERR_OTHER) s->player[0] = '\0';
    if (!s->play_pending) s->play_state = state;   // a newer play is waiting: its result counts
    xSemaphoreGive(s_lock);
}

// ---- task ----------------------------------------------------------------

static void ma_task(void *arg)
{
    (void)arg;
    creds_t *c = heap_caps_malloc(sizeof(*c), MALLOC_CAP_SPIRAM);
    for (;;) {
        xSemaphoreTake(s_wake, portMAX_DELAY);
        for (;;) {
            bool play = false, list = false;
            uint32_t gen = 0;
            ma_list_t kind = MA_LIST_ARTISTS;
            int offset = 0;
            char parent[MA_ID_MAX], uri[MA_URI_MAX], start[MA_URI_MAX];
            bool shuffle = false;
            xSemaphoreTake(s_lock, portMAX_DELAY);
            if (c) *c = s->creds;
            if (s->play_pending) {          // a play goes before a list
                play = true;
                s->play_pending = false;
                strlcpy(uri, s->uri, sizeof(uri));
                strlcpy(start, s->start, sizeof(start));
                shuffle = s->shuffle;
            } else if (s->list_pending) {
                list = true;
                s->list_pending = false;
                gen = s->list_gen;
                kind = s->kind;
                offset = s->offset;
                strlcpy(parent, s->parent, sizeof(parent));
            }
            xSemaphoreGive(s_lock);
            if (!play && !list) break;
            if (!c) {   // no memory for the credentials copy: fail the request
                xSemaphoreTake(s_lock, portMAX_DELAY);
                if (play) s->play_state = MA_ERR_OTHER;
                else if (gen == s->list_gen) s->list_state = MA_ERR_OTHER;
                xSemaphoreGive(s_lock);
                continue;
            }
            if (play) run_play(c, uri, start, shuffle);
            else run_list(c, gen, kind, parent, offset);
        }
    }
}

// ---- API -----------------------------------------------------------------

void ma_client_init(void)
{
    if (s) return;
    s_lock = xSemaphoreCreateMutex();
    s_wake = xSemaphoreCreateBinary();
    s = heap_caps_calloc(1, sizeof(*s), MALLOC_CAP_SPIRAM);
    if (!s_lock || !s_wake || !s) {
        ESP_LOGW(TAG, "no memory: Music Assistant browsing unavailable");
        free(s);
        s = NULL;
    }
}

bool ma_configured(void)
{
    return config_store_get()->ma.url[0] && config_store_ma_token_set();
}

// Reads the address, the token and the names on the CALLER's task (NVS).
static bool load_creds(creds_t *c)
{
    memset(c, 0, sizeof(*c));
    const config_t *cfg = config_store_get();
    strlcpy(c->url, cfg->ma.url, sizeof(c->url));
    if (!c->url[0]) return false;
    if (config_store_get_ma_token(c->token, sizeof(c->token)) != ESP_OK || !c->token[0]) return false;
    strlcpy(c->device_id, board_device_id(), sizeof(c->device_id));
    source_sendspin_client_id(c->client_id, sizeof(c->client_id));
    // Same rule as the Sendspin player name (source_sendspin_init).
    if (cfg->device_name[0]) strlcpy(c->name, cfg->device_name, sizeof(c->name));
    else snprintf(c->name, sizeof(c->name), "Bugne %s", c->device_id);
    return true;
}

// Called with s_lock held.
static bool start_task_locked(void)
{
    if (s_task_started) return true;
    if (xTaskCreateWithCaps(ma_task, "ma", TASK_STACK, NULL, 3, NULL, MALLOC_CAP_SPIRAM) != pdPASS) {
        ESP_LOGW(TAG, "task not created");
        return false;
    }
    s_task_started = true;
    return true;
}

void ma_request_list(ma_list_t kind, const char *parent_id, int offset)
{
    if (!s) return;
    creds_t *c = heap_caps_malloc(sizeof(*c), MALLOC_CAP_SPIRAM);
    bool ok = c && load_creds(c);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s->list_gen++;
    free(s->items);
    s->items = NULL;
    s->count = 0;
    s->more = false;
    if (ok && start_task_locked()) {
        s->creds = *c;
        s->kind = kind;
        s->offset = offset;
        strlcpy(s->parent, parent_id ? parent_id : "", sizeof(s->parent));
        s->list_pending = true;
        s->list_state = MA_BUSY;
    } else {
        s->list_pending = false;
        s->list_state = MA_ERR_OTHER;
    }
    xSemaphoreGive(s_lock);
    free(c);
    xSemaphoreGive(s_wake);
}

ma_state_t ma_list_state(void)
{
    if (!s) return MA_ERR_OTHER;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    ma_state_t st = s->list_state;
    xSemaphoreGive(s_lock);
    return st;
}

ma_item_t *ma_take(int *count, bool *more)
{
    if (count) *count = 0;
    if (more) *more = false;
    if (!s) return NULL;
    ma_item_t *items = NULL;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s->list_state == MA_DONE) {
        items = s->items;
        if (count) *count = s->count;
        if (more) *more = s->more;
        s->items = NULL;
        s->count = 0;
        s->list_state = MA_IDLE;
    }
    xSemaphoreGive(s_lock);
    if (items && count && *count == 0) {
        free(items);
        items = NULL;
    }
    return items;
}

void ma_cancel(void)
{
    if (!s) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s->list_gen++;
    s->list_pending = false;
    free(s->items);
    s->items = NULL;
    s->count = 0;
    s->list_state = MA_IDLE;
    xSemaphoreGive(s_lock);
}

void ma_play(const char *uri, const char *start_uri, bool shuffle)
{
    if (!s || !uri) return;
    creds_t *c = heap_caps_malloc(sizeof(*c), MALLOC_CAP_SPIRAM);
    bool ok = c && load_creds(c);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (ok && start_task_locked()) {
        s->creds = *c;
        strlcpy(s->uri, uri, sizeof(s->uri));
        strlcpy(s->start, start_uri ? start_uri : "", sizeof(s->start));
        s->shuffle = shuffle;
        s->play_pending = true;
        s->play_state = MA_BUSY;
    } else {
        s->play_pending = false;
        s->play_state = MA_ERR_OTHER;
    }
    xSemaphoreGive(s_lock);
    free(c);
    xSemaphoreGive(s_wake);
}

ma_state_t ma_play_state(void)
{
    if (!s) return MA_IDLE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    ma_state_t st = s->play_state;
    if (st != MA_BUSY) s->play_state = MA_IDLE;   // a final state is reported once
    xSemaphoreGive(s_lock);
    return st;
}

void ma_forget_player(void)
{
    if (!s) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s->player[0] = '\0';
    s->player_gen++;
    xSemaphoreGive(s_lock);
}

typedef struct {
    char   body[4096];      // auth/me carries the account's filters and preferences
    size_t len;
} test_run_t;

static bool test_feed(const char *data, size_t n, void *ctx)
{
    test_run_t *t = ctx;
    if (t->len + n >= sizeof(t->body)) return false;   // not the small answer we expect
    memcpy(t->body + t->len, data, n);
    t->len += n;
    t->body[t->len] = '\0';
    return true;
}

ma_state_t ma_test(char *user, size_t size)
{
    if (user && size) user[0] = '\0';
    creds_t *c = heap_caps_malloc(sizeof(*c), MALLOC_CAP_SPIRAM);
    test_run_t *t = heap_caps_calloc(1, sizeof(*t), MALLOC_CAP_SPIRAM);
    ma_state_t state = MA_ERR_OTHER;
    if (c && t && load_creds(c)) {
        state = state_of(ma_post(c, "{\"command\":\"auth/me\"}", test_feed, t));
        if (state == MA_DONE && !(user && ma_user_from_json(t->body, user, size))) state = MA_ERR_OTHER;
    }
    free(c);
    free(t);
    return state;
}
