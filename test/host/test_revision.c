// Host unit tests for the forced times-table revision helpers (revision.c).
// Build and run with test/host/run.sh. No ESP-IDF needed.
#include "revision.h"

#include <stdio.h>

static int g_fail;

#define CHECK(cond, ...) do { \
    if (!(cond)) { g_fail++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

#define CHECK_INT(got, want, what) \
    CHECK((got) == (want), "%s: got %d, want %d", (what), (int)(got), (int)(want))

static void test_week(void)
{
    // 2026-12-07 is a Monday, 2026-12-13 the Sunday of the same week.
    int w = revision_week(2026, 12, 7);
    for (int d = 8; d <= 13; d++)
        CHECK_INT(revision_week(2026, 12, d), w, "same week Monday to Sunday");
    CHECK_INT(revision_week(2026, 12, 6), w - 1, "Sunday belongs to the week before");
    CHECK_INT(revision_week(2026, 12, 14), w + 1, "next Monday starts a week");

    // A week across a year boundary: Monday 2026-12-28 to Sunday 2027-01-03.
    int y = revision_week(2026, 12, 28);
    CHECK_INT(revision_week(2026, 12, 31), y, "end of year, same week");
    CHECK_INT(revision_week(2027, 1, 1), y, "new year, same week");
    CHECK_INT(revision_week(2027, 1, 3), y, "Sunday after new year");
    CHECK_INT(revision_week(2027, 1, 4), y + 1, "first Monday of the year");

    // Leap day: Monday 2028-02-28 to Sunday 2028-03-05.
    int l = revision_week(2028, 2, 28);
    CHECK_INT(revision_week(2028, 2, 29), l, "leap day");
    CHECK_INT(revision_week(2028, 3, 5), l, "Sunday after the leap day");
    CHECK_INT(revision_week(2028, 3, 6), l + 1, "Monday after the leap day");

    // 1970-01-01 was a Thursday: its week started on Monday 1969-12-29.
    CHECK_INT(revision_week(1970, 1, 1), 0, "epoch week");
    CHECK_INT(revision_week(1970, 1, 5), 1, "first Monday after the epoch");
}

static void test_table(void)
{
    int seen[9] = {0};
    for (uint32_t w = 0; w < 600; w++) {
        int t = revision_table(w, 0xA1B2);
        CHECK(t >= REVISION_TABLE_MIN && t <= REVISION_TABLE_MAX, "table %d out of range", t);
        if (t >= 0 && t <= 8) seen[t]++;
        CHECK_INT(revision_table(w, 0xA1B2), t, "same week and seed, same table");
    }
    // Every table comes up, and none dominates (600 draws, 100 expected each).
    for (int t = REVISION_TABLE_MIN; t <= REVISION_TABLE_MAX; t++)
        CHECK(seen[t] >= 60 && seen[t] <= 140, "table %d drawn %d times of 600", t, seen[t]);

    // Two devices do not follow the same sequence.
    int differ = 0;
    for (uint32_t w = 0; w < 100; w++)
        if (revision_table(w, 0xA1B2) != revision_table(w, 0xC3D4)) differ++;
    CHECK(differ > 50, "two seeds differ on %d weeks of 100", differ);
}

static void test_operand(void)
{
    int seen[10] = {0};
    int prev = 0;
    for (uint32_t r = 0; r < 2000; r++) {
        int b = revision_operand(prev, r * 2654435761u);
        CHECK(b >= REVISION_OPERAND_MIN && b <= REVISION_OPERAND_MAX, "operand %d out of range", b);
        CHECK(b != prev, "operand %d repeated", b);
        if (b >= 0 && b <= 9) seen[b]++;
        prev = b;
    }
    for (int b = REVISION_OPERAND_MIN; b <= REVISION_OPERAND_MAX; b++)
        CHECK(seen[b] > 0, "operand %d never drawn", b);
    // Every random value gives a valid operand, with and without a previous one.
    for (uint32_t r = 0; r < 64; r++) {
        for (int p = 0; p <= 10; p++) {
            int b = revision_operand(p, r);
            CHECK(b >= REVISION_OPERAND_MIN && b <= REVISION_OPERAND_MAX && b != p,
                  "operand %d for prev %d rnd %u", b, p, (unsigned)r);
        }
    }
}

static void test_session(void)
{
    revision_session_t s = {0};
    CHECK_INT(revision_required(&s), true, "locked at boot");

    // Silence does not unlock anything.
    revision_tick(&s, false, 100);
    CHECK_INT(revision_required(&s), true, "still locked after a silent tick");
    // Sound alone (an alarm, a remote start that forgot the grant) does not
    // unlock either: only a grant does.
    revision_tick(&s, true, 101);
    CHECK_INT(revision_required(&s), true, "sound without a grant stays locked");

    revision_grant(&s, 1000);
    CHECK_INT(revision_required(&s), false, "granted");

    // The idle clock starts at the grant.
    revision_tick(&s, false, 1000 + REVISION_IDLE_S - 1);
    CHECK_INT(revision_required(&s), false, "one second before the idle limit");
    revision_tick(&s, false, 1000 + REVISION_IDLE_S);
    CHECK_INT(revision_required(&s), true, "locked at the idle limit");

    // Sound keeps the session open for hours, and the clock restarts when it ends.
    revision_grant(&s, 5000);
    for (int64_t t = 5001; t <= 5000 + 3 * 3600; t += 1)
        revision_tick(&s, true, t);
    CHECK_INT(revision_required(&s), false, "open after 3 hours of sound");
    int64_t end = 5000 + 3 * 3600;
    revision_tick(&s, false, end + REVISION_IDLE_S - 1);
    CHECK_INT(revision_required(&s), false, "open 599 s after the sound ended");
    revision_tick(&s, true, end + REVISION_IDLE_S - 1);  // sound again: clock restarts
    revision_tick(&s, false, end + 2 * REVISION_IDLE_S - 2);
    CHECK_INT(revision_required(&s), false, "the idle clock restarted");
    revision_tick(&s, false, end + 2 * REVISION_IDLE_S - 1);
    CHECK_INT(revision_required(&s), true, "locked 600 s after the last sound");

    // A second grant on an open session only restarts the clock.
    revision_grant(&s, 90000);
    revision_grant(&s, 90300);
    revision_tick(&s, false, 90000 + REVISION_IDLE_S);
    CHECK_INT(revision_required(&s), false, "the later grant counts");
    revision_tick(&s, false, 90300 + REVISION_IDLE_S);
    CHECK_INT(revision_required(&s), true, "locked 600 s after the later grant");
}

int main(void)
{
    test_week();
    test_table();
    test_operand();
    test_session();
    if (g_fail) { printf("revision: %d check(s) FAILED\n", g_fail); return 1; }
    printf("revision: all checks passed\n");
    return 0;
}
