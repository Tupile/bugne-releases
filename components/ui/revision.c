// revision: pure helpers for the forced times-table revision. See revision.h.
#include "revision.h"

// Days since 1970-01-01 of a civil date (proleptic Gregorian calendar).
static int64_t days_from_civil(int y, int m, int d)
{
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int yoe = (int)(y - era * 400);
    int doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

int revision_week(int year, int month, int day)
{
    // 1970-01-01 was a Thursday: + 3 puts the week boundary on Monday.
    int64_t n = days_from_civil(year, month, day) + 3;
    return (int)(n >= 0 ? n / 7 : -((-n + 6) / 7));
}

// Integer mixer (the murmur3 finalizer): consecutive weeks give unrelated
// values.
static uint32_t mix(uint32_t x)
{
    x ^= x >> 16;
    x *= 0x85EBCA6Bu;
    x ^= x >> 13;
    x *= 0xC2B2AE35u;
    x ^= x >> 16;
    return x;
}

int revision_table(uint32_t week, uint32_t seed)
{
    uint32_t h = mix(week ^ mix(seed + 0x9E3779B9u));
    return REVISION_TABLE_MIN + (int)(h % (REVISION_TABLE_MAX - REVISION_TABLE_MIN + 1));
}

int revision_operand(int prev, uint32_t rnd)
{
    const int span = REVISION_OPERAND_MAX - REVISION_OPERAND_MIN + 1;
    rnd = mix(rnd);
    if (prev < REVISION_OPERAND_MIN || prev > REVISION_OPERAND_MAX)
        return REVISION_OPERAND_MIN + (int)(rnd % span);
    // Draw among the other values: a step of 1..span-1 from the previous one.
    int step = 1 + (int)(rnd % (span - 1));
    return REVISION_OPERAND_MIN + (prev - REVISION_OPERAND_MIN + step) % span;
}

void revision_grant(revision_session_t *s, int64_t now_s)
{
    s->unlocked = true;
    s->last_active_s = now_s;
}

void revision_tick(revision_session_t *s, bool audio_active, int64_t now_s)
{
    if (!s->unlocked) return;
    if (audio_active) s->last_active_s = now_s;
    else if (now_s - s->last_active_s >= REVISION_IDLE_S) s->unlocked = false;
}

bool revision_required(const revision_session_t *s)
{
    return !s->unlocked;
}
