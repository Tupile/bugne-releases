// Host tests for the sample-table bounds in the vendored minimp4 demuxer.
// A table's declared entry count must fit in the bytes left in its box:
// on the 32-bit target a larger count wrapped the allocation size and the
// fill loop wrote past the block (code review 2026-11-10, A1).
// Honest limit: the size_t truncation itself needs a 32-bit host; these
// cases pin the contract (count checked against the payload).
#define _POSIX_C_SOURCE 200809L  // strdup, used by minimp4's muxer half
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Live-allocation counter: a leak inside the demuxer shows as a non-zero
// count after MP4D_close.
static long live_allocs;
static void *t_malloc(size_t n) { void *p = malloc(n); if (p) live_allocs++; return p; }
static void *t_realloc(void *o, size_t n) { void *p = realloc(o, n); if (p && !o) live_allocs++; return p; }
static void t_free(void *p) { if (p) live_allocs--; free(p); }
#define malloc t_malloc
#define realloc t_realloc
#define free t_free

#define MINIMP4_IMPLEMENTATION
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#include "minimp4.h"
#pragma GCC diagnostic pop
#undef malloc
#undef realloc
#undef free

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

typedef struct { uint8_t d[4096]; size_t n; } buf_t;

static void put32(buf_t *b, uint32_t v)
{
    b->d[b->n++] = v >> 24; b->d[b->n++] = v >> 16; b->d[b->n++] = v >> 8; b->d[b->n++] = v;
}
static size_t box_begin(buf_t *b, const char *name)
{
    size_t at = b->n;
    put32(b, 0);
    memcpy(b->d + b->n, name, 4); b->n += 4;
    return at;
}
static void box_end(buf_t *b, size_t at)
{
    uint32_t sz = (uint32_t)(b->n - at);
    b->d[at] = sz >> 24; b->d[at + 1] = sz >> 16; b->d[at + 2] = sz >> 8; b->d[at + 3] = sz;
}

static int rd(int64_t off, void *out, size_t size, void *tok)
{
    buf_t *b = tok;
    if (off < 0 || (uint64_t)off + size > b->n) return 1;
    memcpy(out, b->d + off, size);
    return 0;
}

// moov/trak/mdia/minf/stbl with one table box. `count` is the declared
// entry count, `entries` the number actually present.
enum { T_STSZ, T_STSC, T_STCO, T_CO64, T_STTS };
static void build(buf_t *b, int table, uint32_t count, unsigned entries)
{
    static const char *names[] = { "stsz", "stsc", "stco", "co64", "stts" };
    b->n = 0;
    size_t moov = box_begin(b, "moov"), trak = box_begin(b, "trak");
    size_t mdia = box_begin(b, "mdia"), minf = box_begin(b, "minf");
    size_t stbl = box_begin(b, "stbl");
    size_t t = box_begin(b, names[table]);
    put32(b, 0);                       // version + flags
    if (table == T_STSZ) put32(b, 0);  // sample_size 0: per-sample table
    put32(b, count);
    for (unsigned i = 0; i < entries; i++) {
        switch (table) {
        case T_STSZ: put32(b, 100); break;
        case T_STSC: put32(b, 1); put32(b, 1); put32(b, 1); break;
        case T_STCO: put32(b, 64); break;
        case T_CO64: put32(b, 0); put32(b, 64); break;
        case T_STTS: put32(b, 1); put32(b, 1024); break;
        }
    }
    box_end(b, t); box_end(b, stbl); box_end(b, minf); box_end(b, mdia);
    box_end(b, trak); box_end(b, moov);
}

static void put8(buf_t *b, unsigned v) { b->d[b->n++] = (uint8_t)v; }
static void zeros(buf_t *b, unsigned n) { while (n--) put8(b, 0); }

// One valid track (stsz with two samples), closed, inside an open moov.
static size_t moov_with_track(buf_t *b)
{
    b->n = 0;
    size_t moov = box_begin(b, "moov"), trak = box_begin(b, "trak");
    size_t mdia = box_begin(b, "mdia"), minf = box_begin(b, "minf");
    size_t stbl = box_begin(b, "stbl"), t = box_begin(b, "stsz");
    put32(b, 0); put32(b, 0); put32(b, 2); put32(b, 100); put32(b, 100);
    box_end(b, t); box_end(b, stbl); box_end(b, minf); box_end(b, mdia);
    box_end(b, trak);
    return moov;
}

// moov with a track, then `levels` nested "meta" boxes written the broken
// Android way (no version/flags word, the child starts right away). Each
// level takes two stack slots, one of them through the parser's meta
// workaround.
static void build_meta_chain(buf_t *b, unsigned levels)
{
    size_t moov = moov_with_track(b);
    size_t at[200];
    for (unsigned i = 0; i < levels; i++) at[i] = box_begin(b, "meta");
    put32(b, 0); put32(b, 0); put32(b, 0); put32(b, 0);   // innermost: a plain FullBox meta
    for (unsigned i = levels; i-- > 0;) {
        // A sibling after the child: the workaround only fires when the
        // child is smaller than its parent's payload.
        size_t f = box_begin(b, "free");
        box_end(b, f);
        box_end(b, at[i]);
    }
    box_end(b, moov);
}

// moov/trak/mdia/minf/stbl with a sample entry box inside stsd. Returns
// with the sample entry open; `open` receives the boxes to close.
static void entry_begin(buf_t *b, const char *entry, unsigned prefix, size_t open[7])
{
    b->n = 0;
    open[0] = box_begin(b, "moov"); open[1] = box_begin(b, "trak");
    open[2] = box_begin(b, "mdia"); open[3] = box_begin(b, "minf");
    open[4] = box_begin(b, "stbl"); open[5] = box_begin(b, "stsd");
    put32(b, 0); put32(b, 1);          // version + flags, entry_count
    open[6] = box_begin(b, entry);
    zeros(b, prefix);                  // the fixed sample entry fields
}
static void entry_end(buf_t *b, size_t open[7])
{
    for (int i = 6; i >= 0; i--) box_end(b, open[i]);
}

// An esds whose first descriptor declares a length that wraps the 64-bit
// box size to exactly 0: 1 tag byte + 10 length bytes + payload.
static void build_od_wrap(buf_t *b)
{
    size_t open[7];
    entry_begin(b, "mp4a", 28, open);
    size_t esds = box_begin(b, "esds");
    put32(b, 0);                       // version + flags
    put8(b, 0x03);                     // ES_Descriptor tag
    uint64_t payload = 0 - (uint64_t)11;
    for (int g = 9; g >= 0; g--) put8(b, (unsigned)((payload >> (7 * g)) & 0x7F) | (g ? 0x80 : 0));
    zeros(b, 16);
    box_end(b, esds);
    entry_end(b, open);
}

// avc1 with `copies` avcC boxes (no parameter sets).
static void build_avcc(buf_t *b, unsigned copies)
{
    size_t open[7];
    entry_begin(b, "avc1", 78, open);
    for (unsigned i = 0; i < copies; i++) {
        size_t c = box_begin(b, "avcC");
        put8(b, 1); put8(b, 66); put8(b, 0); put8(b, 30); put8(b, 0xFF);
        put8(b, 0xE0); put8(b, 0);     // zero SPS, zero PPS
        box_end(b, c);
    }
    entry_end(b, open);
}

// stz2 with an invalid field size (valid ones are 4, 8 and 16).
static void build_stz2_bad_field(buf_t *b, unsigned count)
{
    b->n = 0;
    size_t moov = box_begin(b, "moov"), trak = box_begin(b, "trak");
    size_t mdia = box_begin(b, "mdia"), minf = box_begin(b, "minf");
    size_t stbl = box_begin(b, "stbl"), t = box_begin(b, "stz2");
    put32(b, 0); put32(b, 32); put32(b, count);
    zeros(b, count * 4);
    box_end(b, t); box_end(b, stbl); box_end(b, minf); box_end(b, mdia);
    box_end(b, trak); box_end(b, moov);
}

static int open_it(buf_t *b, MP4D_demux_t *mp4)
{
    return MP4D_open(mp4, rd, b, (int64_t)b->n);
}

int main(int argc, char **argv)
{
    // Optional argument: run one of the hardening cases alone.
    const char *only = argc > 1 ? argv[1] : NULL;
#define CASE(name) if (!only || !strcmp(only, name))
    static buf_t b;
    MP4D_demux_t mp4;
    static const char *names[] = { "stsz", "stsc", "stco", "co64", "stts" };

    // An honest table still opens.
    for (int t = T_STSZ; t <= T_STTS; t++) {
        build(&b, t, 2, 2);
        int ok = open_it(&b, &mp4);
        if (!ok) printf("valid %s rejected\n", names[t]);
        CHECK(ok);
        if (ok) {
            if (t == T_STSZ) CHECK(mp4.track[0].sample_count == 2 && mp4.track[0].entry_size[1] == 100);
            if (t == T_STCO) CHECK(mp4.track[0].chunk_count == 2 && mp4.track[0].chunk_offset[1] == 64);
            MP4D_close(&mp4);
        }
    }

    // A count larger than the box can hold is refused, whatever its size:
    // one entry too many, a mid-size lie, and the 32-bit wrap values.
    static const uint32_t lies[] = { 3, 100000, 0x15555556u, 0x20000001u, 0x40000001u };
    for (int t = T_STSZ; t <= T_STTS; t++) {
        for (size_t k = 0; k < sizeof(lies) / sizeof(lies[0]); k++) {
            build(&b, t, lies[k], 2);
            int ok = open_it(&b, &mp4);
            if (ok) { printf("%s count %u accepted\n", names[t], (unsigned)lies[k]); MP4D_close(&mp4); }
            CHECK(!ok);
        }
    }

    // Hardening ported from upstream minimp4 (2026-11-14 to 2026-12-18).

    // The Android "meta" workaround took a stack slot without a bound.
    CASE("meta") {
        build_meta_chain(&b, 5);       // a shallow chain still opens
        int ok = open_it(&b, &mp4);
        CHECK(ok);
        if (ok) MP4D_close(&mp4);
        build_meta_chain(&b, 150);     // deeper than MAX_CHUNKS_DEPTH: refused
        ok = open_it(&b, &mp4);
        CHECK(!ok);
        if (ok) MP4D_close(&mp4);
    }

    // A descriptor size that wraps to 0 hit assert(box_bytes > 0).
    CASE("od") {
        build_od_wrap(&b);
        int ok = open_it(&b, &mp4);    // must return, whatever the verdict
        if (ok) MP4D_close(&mp4);
    }

    // An unknown stz2 field size left the sample sizes uninitialized.
    CASE("stz2") {
        enum { N = 64 };
        unsigned *dirty = malloc(N * 4);
        if (dirty) { memset(dirty, 0xAA, N * 4); free(dirty); }
        build_stz2_bad_field(&b, N);
        int ok = open_it(&b, &mp4);
        CHECK(ok);
        if (ok) {
            int zero = mp4.track[0].sample_count == N;
            for (unsigned i = 0; zero && i < N; i++) zero = mp4.track[0].entry_size[i] == 0;
            CHECK(zero);
            MP4D_close(&mp4);
        }
    }

    // A second avcC box leaked the first one's buffer.
    CASE("avcc") {
        for (unsigned copies = 1; copies <= 3; copies += 2) {
            long before = live_allocs;
            build_avcc(&b, copies);
            int ok = open_it(&b, &mp4);
            CHECK(ok);
            if (ok) { CHECK(mp4.track[0].dsi != NULL); MP4D_close(&mp4); }
            if (live_allocs != before) printf("avcC x%u: %ld block(s) leaked\n", copies, live_allocs - before);
            CHECK(live_allocs == before);
        }
    }

    if (fails) { printf("minimp4 bounds: %d FAILED\n", fails); return 1; }
    printf("minimp4 bounds: valid tables open, oversized counts refused, upstream hardening cases: passed\n");
    return 0;
}
