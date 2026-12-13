// revision: pure helpers for the forced times-table revision.
//
// A parental option (ui.revision): before a new listening the child solves
// REVISION_GOAL multiplications of the table of the week. The table is
// computed from the week number and a per-device seed, never stored, so it
// survives a reboot with no flash write. Solving opens a session that lasts
// until REVISION_IDLE_S seconds without sound. Dependency-free so it can be
// unit-tested on a host, like quiet.c and usage.c.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define REVISION_TABLE_MIN   3
#define REVISION_TABLE_MAX   8
#define REVISION_OPERAND_MIN 3
#define REVISION_OPERAND_MAX 9
#define REVISION_GOAL        3    // correct answers that open a session
#define REVISION_IDLE_S      600  // silence that closes a session

// Monday-based week index of a civil date (local calendar). Week 0 holds
// 1970-01-01.
int revision_week(int year, int month, int day);

// Table of the week, REVISION_TABLE_MIN..MAX. `seed` makes two devices
// independent.
int revision_table(uint32_t week, uint32_t seed);

// Other operand of a question, REVISION_OPERAND_MIN..MAX, never equal to
// `prev` (pass 0 for the first question). `rnd` is any random value.
int revision_operand(int prev, uint32_t rnd);

typedef struct {
    bool    unlocked;
    int64_t last_active_s;  // last second with sound, or the grant time
} revision_session_t;

// Open the session (questions solved, or a remote start).
void revision_grant(revision_session_t *s, int64_t now_s);

// Call about once per second. `audio_active` is "sound is coming out": a
// paused player is silence. Closes the session after REVISION_IDLE_S of
// silence. Sound never opens a session by itself.
void revision_tick(revision_session_t *s, bool audio_active, int64_t now_s);

// True when the questions must be solved before a new listening.
bool revision_required(const revision_session_t *s);
