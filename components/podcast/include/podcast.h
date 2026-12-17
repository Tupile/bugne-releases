// podcast: on-device RSS parsing to a manifest, and manifest reading.
//
// Streaming SAX parsing with yxml (vendored), never loading the whole XML in
// RAM. Caps at the most recent episodes. All RSS text is untrusted: lengths are
// bounded here and JSON-escaped on write. Produces the fixed-schema manifest
// (see docs/manifest_schema.md). The player only ever reads the manifest.
//
// Episode caching to SD is explicit and user-triggered; it is added with the UI
// that triggers it.
#pragma once

#include <stddef.h>
#include <stdbool.h>
#include "esp_err.h"

#define PODCAST_TITLE_MAX     128
#define PODCAST_DATE_MAX      40
#define PODCAST_URL_MAX       512   // episode URLs (e.g. Radio France) can be long
#define PODCAST_PATH_MAX      256   // holds /sdcard/podcasts/<title>/<episode>.<ext>
// Safety cap only: the manifest is written and read one episode at a time, so this
// just bounds a pathological feed. Kept in sync with RSS_MAX_EPISODES.
#define PODCAST_MAX_EPISODES  300

typedef struct {
    char title[PODCAST_TITLE_MAX];
    char date[PODCAST_DATE_MAX];      // raw RSS pubDate
    int  duration_seconds;
    char episode_url[PODCAST_URL_MAX];
    char cache_path[PODCAST_PATH_MAX];
    bool cached;
} podcast_episode_t;

// Fetch the RSS feed, parse it, and write the manifest for podcast `id`: to
// /sdcard/podcasts/.manifests/<id>.json when a card is mounted, else to
// /littlefs/podcasts/<id>.json (internal flash, so no SD card is needed).
// `name` is the podcast's display title (from the config): it names the SD
// folder for cached episodes. May be "" to fall back to the feed title.
// Blocks on the network fetch; call from a worker task, not the UI task.
esp_err_t podcast_refresh(int id, const char *name, const char *rss_url);
esp_err_t podcast_refresh_cancelable(int id, const char *name, const char *rss_url,
                                     volatile bool *cancel);

// Read the manifest for podcast `id` into the PSRAM array *eps, growing it as
// needed with heap_caps_realloc (*cap updated), so no sizing pass over the file
// is required first; *eps may be NULL/*cap 0 on entry. Sets *count. Returns
// ESP_ERR_NOT_FOUND if no manifest exists; ESP_ERR_NO_MEM if a grow fails
// (*eps may then hold a partial list, free it). Each episode's `cached` flag
// reflects whether its file actually exists on the SD card: one directory scan
// per call, plus a stat() only where the file name is actually present.
esp_err_t podcast_read_manifest(int id, podcast_episode_t **eps, size_t *cap, size_t *count);

// Number of episodes in podcast `id`'s manifest (0 if none). Streams the file,
// so it does not load the whole manifest into RAM.
size_t podcast_manifest_count(int id);

// Download an episode's audio to its cache_path on SD for offline playback.
// HTTP(S) GET following redirects, written atomically (a .part temp then
// renamed). When the file is MP3 and skip_seconds > 0, the first skip_seconds
// are trimmed off the saved file. *cancel is polled during the transfer: set it
// true to abort (the partial file is removed). Blocks; call from a worker task.
// Returns ESP_OK on success, ESP_ERR_INVALID_STATE if cancelled.
esp_err_t podcast_download_episode(const podcast_episode_t *ep, int skip_seconds, volatile bool *cancel);

// Absolute path of a feed's cached cover ("/sdcard/podcasts/<folder>/cover.jpg").
// `name` is the configured podcast title (NULL or empty falls back to the same
// default the manifest writer uses), so the folder matches the episodes'.
// The file may not exist: the UI treats a missing cover as "no artwork".
void podcast_cover_path(int id, const char *name, char *out, size_t out_size);

// Remove every manifest whose id is not in `ids` (the configured podcasts),
// in internal flash and, when a card is mounted, on the card. Deleting a podcast on the web page leaves its manifest
// behind otherwise, and a reused id would read it. Every other file in the
// folder (played.bin, .resume.bin, *.json.tmp) is left alone. Writes flash:
// call from a task with an internal stack. Returns the number removed.
int podcast_prune_manifests(const int *ids, size_t n);
