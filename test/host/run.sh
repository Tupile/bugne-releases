#!/bin/bash
# Build and run the host unit tests. No ESP-IDF or hardware needed.
# These cover the pure-logic modules (no esp_* / FreeRTOS dependencies).
set -e
cd "$(dirname "$0")"

SRC=../../components/podcast
OUT=build
mkdir -p "$OUT"

echo "=== building rss_parse host tests ==="
# Compile vendored yxml separately without -Wextra (it has unused-parameter
# warnings in its generated code that are not ours to fix).
gcc -std=c11 -g -w -I "$SRC" -c "$SRC/yxml.c" -o "$OUT/yxml.o"
gcc -std=c11 -Wall -Wextra -g \
    -I "$SRC" \
    -o "$OUT/test_rss_parse" \
    test_rss_parse.c "$SRC/rss_parse.c" "$OUT/yxml.o"

echo "=== running ==="
"$OUT/test_rss_parse"

echo "=== building sd_path host tests ==="
# The real source_sd.h comes first so the podcast stub of the same name in
# stubs/ does not shadow it; stubs/ only provides esp_err.h.
gcc -std=c11 -Wall -Wextra -g \
    -I ../../components/source_sd/include -I stubs \
    -o "$OUT/test_sd_path" \
    test_sd_path.c

echo "=== running ==="
"$OUT/test_sd_path"

echo "=== building url_escape host tests ==="
gcc -std=c11 -Wall -Wextra -g \
    -I ../../components/http_util/include \
    -o "$OUT/test_url_escape" \
    test_url_escape.c ../../components/http_util/url_escape.c

echo "=== running ==="
"$OUT/test_url_escape"

echo "=== building http_util host tests ==="
# Single-TU build: the test includes http_util.c to share the scripted
# esp_http_client stub state.
gcc -std=c11 -Wall -Wextra -g \
    -I stubs \
    -I ../../components/http_util/include \
    -o "$OUT/test_http_util" \
    test_http_util.c ../../components/http_util/url_escape.c

echo "=== running ==="
"$OUT/test_http_util"

echo "=== building quiet host tests ==="
gcc -std=c11 -Wall -Wextra -g \
    -I ../../components/ui/include \
    -o "$OUT/test_quiet" \
    test_quiet.c ../../components/ui/quiet.c

echo "=== running ==="
"$OUT/test_quiet"

echo "=== building usage host tests ==="
gcc -std=c11 -Wall -Wextra -g \
    -I ../../components/ui/include \
    -o "$OUT/test_usage" \
    test_usage.c ../../components/ui/usage.c

echo "=== running ==="
"$OUT/test_usage"

echo "=== building revision host tests ==="
gcc -std=c11 -Wall -Wextra -g \
    -I ../../components/ui/include \
    -o "$OUT/test_revision" \
    test_revision.c ../../components/ui/revision.c

echo "=== running ==="
"$OUT/test_revision"

echo "=== building sleep_fade host tests ==="
gcc -std=c11 -Wall -Wextra -g \
    -I ../../components/ui/include \
    -o "$OUT/test_sleep_fade" \
    test_sleep_fade.c ../../components/ui/sleep_fade.c

echo "=== running ==="
"$OUT/test_sleep_fade"

echo "=== building updcheck host tests ==="
gcc -std=c11 -Wall -Wextra -g \
    -I ../../components/ui/include \
    -o "$OUT/test_updcheck" \
    test_updcheck.c ../../components/ui/updcheck.c

echo "=== running ==="
"$OUT/test_updcheck"

echo "=== building tone host tests ==="
gcc -std=c11 -Wall -Wextra -g \
    -I ../../components/ui/include \
    -o "$OUT/test_tone" \
    test_tone.c ../../components/ui/tone.c -lm

echo "=== running ==="
"$OUT/test_tone"

echo "=== building buttons host tests ==="
gcc -std=c11 -Wall -Wextra -g \
    -I ../../components/config_store/include \
    -I ../../components/ui/include \
    -o "$OUT/test_buttons" \
    test_buttons.c ../../components/config_store/button_pins.c ../../components/ui/buttons.c

echo "=== running ==="
"$OUT/test_buttons"

echo "=== building chrono host tests ==="
gcc -std=c11 -Wall -Wextra -g \
    -I ../../components/ui/include \
    -o "$OUT/test_chrono" \
    test_chrono.c ../../components/ui/chrono.c

echo "=== running ==="
"$OUT/test_chrono"

echo "=== building adts host tests ==="
gcc -std=c11 -Wall -Wextra -g \
    -I ../../components/decode \
    -o "$OUT/test_adts" \
    test_adts.c ../../components/decode/adts.c

echo "=== running ==="
"$OUT/test_adts"

echo "=== building minimp4 bounds host tests ==="
gcc -std=c11 -Wall -Wextra -g -fsanitize=address \
    -I ../../components/decode \
    -o "$OUT/test_minimp4_bounds" \
    test_minimp4_bounds.c

echo "=== running ==="
"$OUT/test_minimp4_bounds"

echo "=== building epmeta host tests ==="
gcc -std=c11 -Wall -Wextra -g \
    -I ../../components/ui/include \
    -I ../../components/decode/include -I ../../components/decode \
    -I "$SRC/include" \
    -o "$OUT/test_epmeta" \
    test_epmeta.c ../../components/ui/epmeta.c ../../components/decode/tags.c "$SRC/podcast_keep.c"

echo "=== running ==="
"$OUT/test_epmeta"

echo "=== building agenda host tests ==="
gcc -std=c11 -Wall -Wextra -g \
    -I ../../components/ui/include \
    -I ../../components/decode/include \
    -o "$OUT/test_agenda" \
    test_agenda.c ../../components/ui/agenda.c ../../components/decode/tags.c

echo "=== running ==="
"$OUT/test_agenda"

echo "=== building lyrics host tests ==="
gcc -std=c11 -Wall -Wextra -g \
    -I ../../components/ui/include \
    -I ../../components/decode/include \
    -o "$OUT/test_lyrics" \
    test_lyrics.c ../../components/ui/lyrics.c ../../components/decode/tags.c

echo "=== running ==="
"$OUT/test_lyrics"

echo "=== building notif host tests ==="
gcc -std=c11 -Wall -Wextra -g \
    -I ../../components/ha_client/include \
    -o "$OUT/test_notif" \
    test_notif.c ../../components/ha_client/notif.c

echo "=== running ==="
"$OUT/test_notif"

echo "=== building alarm_next host tests ==="
# config_store.h (included by alarm_next.h) pulls in esp_err.h and podcast.h
# just for a typedef and PODCAST_URL_MAX; stubs/ satisfies both without IDF.
gcc -std=c11 -Wall -Wextra -g \
    -I stubs \
    -I ../../components/ui/include \
    -I ../../components/config_store/include \
    -o "$OUT/test_alarm_next" \
    test_alarm_next.c ../../components/ui/alarm_next.c

echo "=== running ==="
"$OUT/test_alarm_next"

echo "=== building stats host tests ==="
# stats.c keeps its ESP persistence behind ESP_PLATFORM, so a plain gcc build
# compiles only the pure accumulation logic the test exercises.
gcc -std=c11 -Wall -Wextra -g \
    -I ../../components/stats/include \
    -o "$OUT/test_stats" \
    test_stats.c ../../components/stats/stats.c

echo "=== running ==="
"$OUT/test_stats"

echo "=== building rf_meta host tests ==="
gcc -std=c11 -Wall -Wextra -g \
    -I ../../components/source_stream \
    -o "$OUT/test_rf_meta" \
    test_rf_meta.c ../../components/source_stream/rf_meta.c

echo "=== running ==="
"$OUT/test_rf_meta"

echo "=== building pitch host tests ==="
gcc -std=c11 -Wall -Wextra -g \
    -I ../../components/tuner/include \
    -o "$OUT/test_pitch" \
    test_pitch.c ../../components/tuner/pitch.c -lm

echo "=== running ==="
"$OUT/test_pitch"

echo "=== building podcast_keep host tests ==="
gcc -std=c11 -Wall -Wextra -g \
    -I "$SRC/include" \
    -o "$OUT/test_podcast_keep" \
    test_podcast_keep.c "$SRC/podcast_keep.c"

echo "=== running ==="
"$OUT/test_podcast_keep"

echo "=== building lang host tests ==="
gcc -std=c11 -Wall -Wextra -g \
    -I ../../components/ui/include \
    -o "$OUT/test_lang" \
    test_lang.c ../../components/ui/lang.c

echo "=== running ==="
"$OUT/test_lang"

echo "=== building memo host tests ==="
# memo.h pulls esp_err.h only for the memo_send declaration; stubs/ covers it.
gcc -std=c11 -Wall -Wextra -g \
    -I stubs \
    -I ../../components/memo/include \
    -o "$OUT/test_memo_wav" \
    test_memo_wav.c ../../components/memo/memo_wav.c
gcc -std=c11 -Wall -Wextra -g \
    -I stubs \
    -I ../../components/memo/include \
    -o "$OUT/test_memo_name" \
    test_memo_name.c ../../components/memo/memo_name.c

echo "=== running ==="
"$OUT/test_memo_wav"
"$OUT/test_memo_name"

echo "=== building memo_store host tests ==="
# memo_store.c scans a real directory: MEMO_ABS_DIR is redirected to /tmp
# through the #ifndef seam in memo.h. _DEFAULT_SOURCE exposes glibc strlcpy.
gcc -std=c11 -Wall -Wextra -g -D_DEFAULT_SOURCE \
    -DMEMO_ABS_DIR='"/tmp/bugne-memo-test"' \
    -I stubs \
    -I ../../components/memo/include \
    -o "$OUT/test_memo_store" \
    test_memo_store.c ../../components/memo/memo_store.c ../../components/memo/memo_name.c

echo "=== building memo_send host tests ==="
# Single-TU build: the test includes memo_send.c to share the scripted
# esp_http_client stub state.
gcc -std=c11 -Wall -Wextra -g \
    -I stubs \
    -I ../../components/memo/include \
    -o "$OUT/test_memo_send" \
    test_memo_send.c

echo "=== running ==="
"$OUT/test_memo_store"
"$OUT/test_memo_send"

echo "=== building audio_arbiter host tests ==="
gcc -std=c11 -Wall -Wextra -g \
    -I stubs \
    -I ../../components/audio/include \
    -o "$OUT/test_audio_arbiter" \
    test_audio_arbiter.c

echo "=== running ==="
"$OUT/test_audio_arbiter"

echo "=== building played host tests ==="
# The storage paths are redirected to /tmp through the #ifndef seam.
gcc -std=c11 -Wall -Wextra -g \
    -DPLAYED_DIR='"/tmp/bugne-played-test"' \
    -I stubs \
    -I ../../components/podcast/include \
    -o "$OUT/test_played" \
    test_played.c ../../components/podcast/played.c

echo "=== running ==="
"$OUT/test_played"

echo "=== building podcast_new host tests ==="
# Storage redirected to /tmp, cap shrunk to 4 to exercise the ring.
gcc -std=c11 -Wall -Wextra -g \
    -DPODCAST_NEW_DIR='"/tmp/bugne-podnew-test"' -DPODCAST_NEW_CAP=4 \
    -I stubs \
    -I ../../components/podcast/include \
    -o "$OUT/test_podcast_new" \
    test_podcast_new.c ../../components/podcast/podcast_new.c -lpthread

echo "=== running ==="
"$OUT/test_podcast_new"

echo "=== building podcast_resume host tests ==="
gcc -std=c11 -Wall -Wextra -g \
    -DPODCAST_RESUME_DIR='"/tmp/bugne-resume-test"' \
    -I stubs \
    -I ../../components/podcast/include \
    -o "$OUT/test_podcast_resume" \
    test_podcast_resume.c ../../components/podcast/podcast_resume.c

echo "=== running ==="
"$OUT/test_podcast_resume"

echo "=== building logstore host tests ==="
# Single-TU build: the test includes logstore.c to drive its vprintf hook.
gcc -std=c11 -Wall -Wextra -g \
    -I stubs \
    -I ../../components/logstore/include \
    -o "$OUT/test_logstore" \
    test_logstore.c

echo "=== running ==="
"$OUT/test_logstore"

echo "=== building board host tests ==="
gcc -std=c11 -Wall -Wextra -g \
    -I stubs \
    -I ../../components/board/include \
    -o "$OUT/test_board" \
    test_board.c ../../components/board/board.c

echo "=== running ==="
"$OUT/test_board"

echo "=== building art host tests ==="
# art.c has an esp_jpeg dependency mocked in the test, so we include it directly
gcc -std=c11 -Wall -Wextra -g \
    -I stubs -I stubs/freertos \
    -I ../../components/decode/include \
    -o "$OUT/test_art" \
    test_art.c

echo "=== running ==="
"$OUT/test_art"

echo "=== building ma_parse host tests ==="
# ma_parse.c is pure; cJSON comes from the managed component (see below).
MA_CJSON="../../managed_components/espressif__cjson/cJSON"
[ -f "$MA_CJSON/cJSON.c" ] || { echo "missing $MA_CJSON: run idf.py reconfigure first"; exit 1; }
gcc -std=c11 -g -w -c "$MA_CJSON/cJSON.c" -o "$OUT/ma_cjson.o"
gcc -std=c11 -Wall -Wextra -g \
    -I ../../components/ma_client/include \
    -I ../../components/decode/include -I "$MA_CJSON" \
    -o "$OUT/test_ma_parse" \
    test_ma_parse.c ../../components/ma_client/ma_parse.c ../../components/decode/tags.c \
    "$OUT/ma_cjson.o" -lm

echo "=== running ==="
"$OUT/test_ma_parse"

echo "=== building tags host tests ==="
# tags.c is pure (no ESP dependency), so it compiles straight into the test.
gcc -std=c11 -Wall -Wextra -g \
    -I ../../components/decode/include \
    -o "$OUT/test_tags" \
    test_tags.c ../../components/decode/tags.c

echo "=== running ==="
"$OUT/test_tags"


echo "=== building playlist_m3u host tests ==="
# playlist_m3u.c has no ESP dependency; tags.c provides the UTF-8 trim. The
# real source_sd.h comes first (path-guard parity), stubs/ gives esp_err.h.
gcc -std=c11 -Wall -Wextra -g \
    -I ../../components/playlist/include -I ../../components/decode/include \
    -I ../../components/source_sd/include -I stubs \
    -o "$OUT/test_playlist_m3u" \
    test_playlist_m3u.c ../../components/playlist/playlist_m3u.c ../../components/decode/tags.c

echo "=== running ==="
"$OUT/test_playlist_m3u"

echo "=== building playlist_store host tests ==="
# playlist_store.c scans a real directory: PLAYLIST_ABS_DIR is redirected to
# /tmp through the #ifndef seam in playlist.h. _DEFAULT_SOURCE: strcasecmp.
gcc -std=c11 -Wall -Wextra -g -D_DEFAULT_SOURCE \
    -DPLAYLIST_ABS_DIR='"/tmp/bugne-playlist-test"' \
    -I stubs \
    -I ../../components/playlist/include -I ../../components/decode/include \
    -o "$OUT/test_playlist_store" \
    test_playlist_store.c ../../components/playlist/playlist_store.c \
    ../../components/playlist/playlist_m3u.c ../../components/decode/tags.c

echo "=== running ==="
"$OUT/test_playlist_store"

echo "=== building library host tests ==="
gcc -std=c11 -Wall -Wextra -g -D_DEFAULT_SOURCE \
    -DSD_MOUNT='"/tmp/bugne-lib-test"' \
    -DINDEX_PATH='"/tmp/bugne-lib-test/lib.tsv"' \
    -DINDEX_TMP='"/tmp/bugne-lib-test/lib.tsv.tmp"' \
    -I stubs -I stubs/freertos \
    -I ../../components/library/include \
    -I ../../components/decode/include \
    -I ../../components/source_sd/include \
    -o "$OUT/test_library" \
    test_library.c

echo "=== running ==="
"$OUT/test_library"

echo "=== checking config field parity ==="
# Not a C test: compares the fields config_store parses against the fields it
# writes back, which is the exact class that dropped the `quiet` array once.
python3 check_config_parity.py

echo "=== building review memo fault tests ==="
# Same memo_store.c as above, but with rename()/fopen() redirected through the
# test's own wrappers so the collision and rename-failure branches of
# reserve_part() are exercised (they cannot be provoked on a real filesystem).
gcc -std=c11 -Wall -Wextra -g -D_DEFAULT_SOURCE \
    -DMEMO_ABS_DIR='"/tmp/bugne-memo-fault-test"' \
    -I stubs \
    -I ../../components/memo/include \
    -o "$OUT/test_review_memo_faults" \
    test_review_memo_faults.c ../../components/memo/memo_name.c

echo "=== running ==="
"$OUT/test_review_memo_faults"

echo "=== building podcast storage/cancellation tests ==="
# podcast.c is included directly by the test, which redirects every stdio and
# dirent call plus esp_http_client so the storage faults, the MP3 trim, the
# cache scan and every cancellation point can be driven deterministically.
# podcast_lot23_stubs/ provides the ESP headers; stubs/podcast.h must NOT be on
# the include path here (it would shadow the real podcast.h).
# cJSON comes from the registry since ESP-IDF 6 (espressif/cjson), fetched into
# managed_components/ by the first idf.py reconfigure or build.
CJSON="../../managed_components/espressif__cjson/cJSON"
[ -f "$CJSON/cJSON.c" ] || { echo "missing $CJSON: run idf.py reconfigure first"; exit 1; }
LOT23_INC="$OUT/lot23_inc"
rm -rf "$LOT23_INC"; mkdir -p "$LOT23_INC"
for f in stubs/*; do
    [ "$(basename "$f")" = "podcast.h" ] && continue
    cp -r "$f" "$LOT23_INC/"
done
gcc -std=c11 -Wall -Wextra -g \
    -I podcast_lot23_stubs \
    -I "$LOT23_INC" \
    -I ../../components/podcast \
    -I ../../components/podcast/include \
    -I ../../components/http_util/include \
    -I "$CJSON" \
    -o "$OUT/test_podcast_lot23" \
    test_podcast_lot23.c ../../components/podcast/rss_parse.c "$OUT/yxml.o" "$CJSON/cJSON.c" \
    ../../components/http_util/http_util.c ../../components/http_util/url_escape.c

echo "=== running ==="
"$OUT/test_podcast_lot23"

echo "=== running source-level review tests ==="
# Not C tests of their own: each one extracts the functions it covers from the
# real source with a regex, compiles them against a scripted harness, and
# asserts on the behaviour. They cover the code that cannot be linked on a host
# (ui.c's worker, net.c's event handlers, config_store's transactions) and they
# break on purpose when those functions are refactored.
for t in test_review_playback_worker.py \
         test_review_playback_cancel.py \
         test_review_source_startup.py \
         test_review_ui_save_feedback.py \
         test_review_ui_remote.py \
         test_review_web_body_rules.py \
         test_review_playlist.py \
         test_review_web_config.py \
         test_review_net_task_faults.py \
         test_review_net.py \
         test_review_ha_tls.py \
         test_review_source_stream_utils.py \
         test_review_sendspin_api.py \
         test_lot4_config_transactions.py; do
    echo "--- $t"
    python3 "$t"
done

echo "=== running web page tests ==="
# Parses the embedded page, syntax-checks every inline script and inline event
# handler, then drives the save/install handlers against a scripted fetch.
node test_lot4_web_actions.js
node test_web_voice.js
node test_web_ids.js
node test_web_playlist.js
