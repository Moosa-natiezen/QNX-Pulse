/*
 * tests/test_pulse_core.c -- host-portable unit tests for QNX-Pulse.
 *
 * These tests compile with a plain host compiler (gcc/cc/clang) and include
 * only include/pulse_core.h, the QNX-free half of the wire format. They exist
 * because a hosted CI runner has no QNX SDP 8.0 and no `qcc`, so the
 * deterministic logic around the real-time path would otherwise never be
 * executed outside a QEMU guest.
 *
 * What is covered here:
 *   1. event framing and record validation (what DCMD_PULSE_EMIT accepts)
 *   2. latency aggregation (min/max/sum/count/mean used by the snapshot)
 *   3. ClockCycles -> nanoseconds conversion, including the overflow split
 *   4. latency rendering ("n ns" / "n.nnn us" / "n.nnn ms")
 *   5. recent-event ring indexing (wrap-around, degenerate capacities)
 *   6. JSON escaping plus strict query/u32 parsing of untrusted client text
 *
 * What is deliberately NOT covered here, because it cannot be: the resource
 * manager, the /proc walk, ClockCycles() timing and the HTTP/SSE server. Those
 * are QNX-only and are evidenced by docs/evidence/qnx-8.0.0-run.md. A green
 * run of this binary is a logic check, never QNX evidence (AGENTS.md section 3).
 *
 * Run:
 *   make test
 *   # or directly:
 *   cc -std=c11 -Wall -Wextra -Werror -Iinclude tests/test_pulse_core.c \
 *      -o build/test_pulse_core && ./build/test_pulse_core
 */
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "pulse_core.h"

static int g_checks;
static int g_failures;

#define CHECK(cond)                                                            \
    do {                                                                       \
        g_checks++;                                                            \
        if (!(cond)) {                                                         \
            g_failures++;                                                      \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
        }                                                                      \
    } while (0)

#define CHECK_STR(got, want)                                                   \
    do {                                                                       \
        const char *g_ = (got);                                                \
        const char *w_ = (want);                                              \
        g_checks++;                                                            \
        if (strcmp(g_, w_) != 0) {                                             \
            g_failures++;                                                      \
            printf("  FAIL %s:%d: got \"%s\", want \"%s\"\n",                  \
                   __FILE__, __LINE__, g_, w_);                                \
        }                                                                      \
    } while (0)

/* -------------------------------------------------------------------------- */
/* 1. Event framing and record validation                                     */
/* -------------------------------------------------------------------------- */
static void test_event_framing_and_validation(void)
{
    /* The wire record must stay inside the 128-byte reply ceiling enforced by
     * pulse_protocol.h's static assert. This documents the actual layout so a
     * careless field addition fails here, on the host, instead of silently
     * changing what clients and the server believe they are exchanging. */
    CHECK(sizeof(pulse_event_t) == 64u);
    CHECK(offsetof(pulse_event_t, pid) == 16u);
    CHECK(offsetof(pulse_event_t, policy) == 25u);
    CHECK(offsetof(pulse_event_t, event_type) == 26u);
    CHECK(offsetof(pulse_event_t, label) == 28u);
    CHECK(PULSE_LABEL_MAX == 32u);

    {
        pulse_event_t ev;
        size_t i;

        memset(&ev, 0, sizeof ev);

        /* A NULL record is never acceptable. */
        CHECK(pulse_event_valid(NULL) == 0);

        /* Type 0 is outside the dense PULSE_EVT_* range. */
        ev.event_type = 0u;
        CHECK(pulse_event_valid(&ev) == 0);

        /* Every defined type is accepted... */
        CHECK(PULSE_EVT_HEARTBEAT == 1u);
        CHECK(PULSE_EVT_IPC_LATENCY == 2u);
        CHECK(PULSE_EVT_DEADLINE_MISS == 3u);
        CHECK(PULSE_EVT_PRIO_INVERSION == 4u);
        CHECK(PULSE_EVT_CLIENT_EXIT == 5u);
        CHECK(PULSE_EVT_MAX == PULSE_EVT_CLIENT_EXIT);
        for (ev.event_type = PULSE_EVT_HEARTBEAT; ev.event_type <= PULSE_EVT_MAX;
             ev.event_type++) {
            CHECK(pulse_event_valid(&ev) == 1);
        }

        /* ...and the first value past the end is rejected, which is what keeps
         * event_count[PULSE_EVT_MAX + 1] in bounds. */
        ev.event_type = (uint16_t)(PULSE_EVT_MAX + 1u);
        CHECK(pulse_event_valid(&ev) == 0);
        ev.event_type = 0xffffu;
        CHECK(pulse_event_valid(&ev) == 0);

        /* An unpaired client can fill all 32 label bytes with no terminator;
         * the server must still treat it as a bounded string. */
        for (i = 0; i < PULSE_LABEL_MAX; i++) {
            ev.label[i] = 'A';
        }
        pulse_label_terminate(ev.label, sizeof ev.label);
        CHECK(ev.label[PULSE_LABEL_MAX - 1u] == '\0');
        CHECK(strlen(ev.label) == PULSE_LABEL_MAX - 1u);

        /* Degenerate calls are no-ops, not crashes. */
        pulse_label_terminate(NULL, 16u);
        pulse_label_terminate(ev.label, 0u);
        CHECK(ev.label[PULSE_LABEL_MAX - 1u] == '\0');
    }

    /* Names shared by the server log, `cat /dev/pulse` and the cockpit. */
    CHECK(strcmp(pulse_event_type_name(PULSE_EVT_HEARTBEAT), "heartbeat") == 0);
    CHECK(strcmp(pulse_event_type_name(PULSE_EVT_IPC_LATENCY), "ipc_latency") == 0);
    CHECK(strcmp(pulse_event_type_name(PULSE_EVT_DEADLINE_MISS), "deadline_miss") == 0);
    CHECK(strcmp(pulse_event_type_name(PULSE_EVT_PRIO_INVERSION), "prio_inversion") == 0);
    CHECK(strcmp(pulse_event_type_name(PULSE_EVT_CLIENT_EXIT), "client_exit") == 0);
    CHECK(strcmp(pulse_event_type_name(0u), "unknown") == 0);
    CHECK(strcmp(pulse_event_type_name(99u), "unknown") == 0);

    CHECK(strcmp(pulse_policy_name(PULSE_POLICY_FIFO), "fifo") == 0);
    CHECK(strcmp(pulse_policy_name(PULSE_POLICY_RR), "rr") == 0);
    CHECK(strcmp(pulse_policy_name(PULSE_POLICY_OTHER), "other") == 0);
    CHECK(strcmp(pulse_policy_name(200u), "other") == 0);
}

/* -------------------------------------------------------------------------- */
/* 2. Latency aggregation                                                     */
/* -------------------------------------------------------------------------- */
static void test_latency_accumulator(void)
{
    pulse_latency_acc_t acc;

    memset(&acc, 0, sizeof acc);

    /* Nothing measured yet: the mean must be 0, never a division by zero. */
    CHECK(acc.count == 0u);
    CHECK(pulse_latency_mean_ns(&acc) == 0u);
    CHECK(pulse_latency_mean_ns(NULL) == 0u);

    /* Events that carry no timing (heartbeat, clean exit) are ignored. */
    pulse_latency_note(&acc, 0u);
    CHECK(acc.count == 0u);
    CHECK(acc.min_ns == 0u);
    CHECK(acc.max_ns == 0u);
    CHECK(acc.sum_ns == 0u);

    pulse_latency_note(&acc, 1000u);
    CHECK(acc.count == 1u);
    CHECK(acc.min_ns == 1000u);
    CHECK(acc.max_ns == 1000u);
    CHECK(acc.sum_ns == 1000u);
    CHECK(pulse_latency_mean_ns(&acc) == 1000u);

    /* min follows down, max follows up, sum and count accumulate. */
    pulse_latency_note(&acc, 3000u);
    CHECK(acc.count == 2u);
    CHECK(acc.min_ns == 1000u);
    CHECK(acc.max_ns == 3000u);
    CHECK(acc.sum_ns == 4000u);
    CHECK(pulse_latency_mean_ns(&acc) == 2000u);

    pulse_latency_note(&acc, 500u);
    CHECK(acc.count == 3u);
    CHECK(acc.min_ns == 500u);
    CHECK(acc.max_ns == 3000u);
    CHECK(acc.sum_ns == 4500u);
    CHECK(pulse_latency_mean_ns(&acc) == 1500u);

    /* A zero between real samples must not drag the minimum down to 0. */
    pulse_latency_note(&acc, 0u);
    CHECK(acc.count == 3u);
    CHECK(acc.min_ns == 500u);

    /* The recorded 351.45 ms priority inversion still aggregates correctly. */
    memset(&acc, 0, sizeof acc);
    pulse_latency_note(&acc, 351450000ULL);
    CHECK(acc.count == 1u);
    CHECK(acc.min_ns == 351450000ULL);
    CHECK(acc.max_ns == 351450000ULL);
    CHECK(pulse_latency_mean_ns(&acc) == 351450000ULL);

    /* The mean truncates (integer ns), it never rounds up past the max. */
    memset(&acc, 0, sizeof acc);
    pulse_latency_note(&acc, 1u);
    pulse_latency_note(&acc, 2u);
    CHECK(pulse_latency_mean_ns(&acc) == 1u);
    CHECK(pulse_latency_mean_ns(&acc) <= acc.max_ns);

    /* Defensive: a NULL accumulator is a no-op. */
    pulse_latency_note(NULL, 1234u);
}

/* -------------------------------------------------------------------------- */
/* 3. ClockCycles -> nanoseconds                                              */
/* -------------------------------------------------------------------------- */
static void test_cycles_to_ns(void)
{
    const uint64_t hz = 2430000000ULL; /* the recorded 8.0.0 guest: 2.43 GHz */

    /* Exactly one second of cycles is exactly one second of nanoseconds. */
    CHECK(pulse_cycles_to_ns(hz, hz) == 1000000000ULL);
    CHECK(pulse_cycles_to_ns(0u, hz) == 0u);

    /* One 1 kHz period is 2_430_000 cycles = 1_000_000 ns. */
    CHECK(pulse_cycles_to_ns(2430000ULL, hz) == 1000000ULL);

    /* Half a second, and a single cycle (which truncates to 0 ns). */
    CHECK(pulse_cycles_to_ns(hz / 2u, hz) == 500000000ULL);
    CHECK(pulse_cycles_to_ns(1u, hz) == 0u);

    /* An unset cycles_per_sec must yield 0 instead of dividing by zero. */
    CHECK(pulse_cycles_to_ns(12345ULL, 0u) == 0u);

    /* Non-integer ratio: 1e9/3 truncates like the whole-second split does. */
    CHECK(pulse_cycles_to_ns(1u, 3u) == 333333333ULL);

    /* The overflow reason for the seconds/remainder split: 1e11 cycles at
     * 1 GHz is 100 s, i.e. 1e11 ns. cycles * 1e9 would not fit the multiply
     * order used by the naive formula after ~18 s. */
    CHECK(pulse_cycles_to_ns(100000000000ULL, 1000000000ULL) == 100000000000ULL);

    /* Six hours of uptime stays exact (21600 s). */
    CHECK(pulse_cycles_to_ns(21600ULL * 1000000000ULL, 1000000000ULL)
          == 21600ULL * 1000000000ULL);
}

/* -------------------------------------------------------------------------- */
/* 4. Latency rendering                                                       */
/* -------------------------------------------------------------------------- */
static void test_format_latency(void)
{
    char buf[64];

    pulse_format_latency(buf, sizeof buf, 0u);
    CHECK_STR(buf, "0 ns");

    pulse_format_latency(buf, sizeof buf, 999u);
    CHECK_STR(buf, "999 ns");

    /* 1000 ns switches to microseconds, with three fixed decimals. */
    pulse_format_latency(buf, sizeof buf, 1000u);
    CHECK_STR(buf, "1.000 us");

    pulse_format_latency(buf, sizeof buf, 1234u);
    CHECK_STR(buf, "1.234 us");

    pulse_format_latency(buf, sizeof buf, 999999u);
    CHECK_STR(buf, "999.999 us");

    pulse_format_latency(buf, sizeof buf, 1000000u);
    CHECK_STR(buf, "1.000 ms");

    pulse_format_latency(buf, sizeof buf, 351450000ULL);
    CHECK_STR(buf, "351.450 ms");

    pulse_format_latency(buf, sizeof buf, 999999999ULL);
    CHECK_STR(buf, "999.999 ms");

    /* Milliseconds keep growing rather than switching unit again. */
    pulse_format_latency(buf, sizeof buf, 1234567890ULL);
    CHECK_STR(buf, "1234.567 ms");

    /* A short buffer truncates and still ends in NUL; len 0 writes nothing. */
    memset(buf, 'X', sizeof buf);
    pulse_format_latency(buf, 4u, 351450000ULL);
    CHECK(strcmp(buf, "351") == 0);
    CHECK(buf[3] == '\0');

    memset(buf, 'X', sizeof buf);
    pulse_format_latency(buf, 0u, 1000u);
    CHECK(buf[0] == 'X');
}

/* -------------------------------------------------------------------------- */
/* 5. Recent-event ring indexing                                              */
/* -------------------------------------------------------------------------- */
static void test_ring_index(void)
{
    uint32_t head = 0u;
    uint32_t i;

    /* A capacity of 1 always lands on slot 0. */
    CHECK(pulse_ring_next(0u, 1u) == 0u);
    CHECK(pulse_ring_next(7u, 1u) == 0u);

    /* A zero capacity must not divide by zero. */
    CHECK(pulse_ring_next(0u, 0u) == 0u);
    CHECK(pulse_ring_next(12345u, 0u) == 0u);

    /* Walking PULSE_RECENT_MAX-sized ring visits every slot exactly once and
     * wraps back to the start: the index never reaches the capacity. */
    for (i = 0; i < 8u; i++) {
        head = pulse_ring_next(head, 8u);
        CHECK(head == (i + 1u) % 8u);
        CHECK(head < 8u);
    }
    CHECK(head == 0u);

    /* 100 steps over a 7-slot ring stay in range for the whole run. */
    head = 0u;
    for (i = 0; i < 100u; i++) {
        head = pulse_ring_next(head, 7u);
        CHECK(head < 7u);
    }
    CHECK(head == 100u % 7u);
}

/* -------------------------------------------------------------------------- */
/* 6. JSON escaping and strict request parsing                                */
/* -------------------------------------------------------------------------- */
static void test_json_escape_and_query_parse(void)
{
    char dst[128];
    char out[32];
    uint32_t value;

    /* Quotes and backslashes are escaped, not passed through: a"b\c (5 bytes)
     * renders as a\"b\\c (7 bytes). */
    memset(dst, 0, sizeof dst);
    CHECK(pulse_json_escape(dst, sizeof dst, "a\"b\\c") == 7u);
    CHECK_STR(dst, "a\\\"b\\\\c");

    /* Whitespace controls get their short JSON escapes: x\ny\tz\r (6 bytes)
     * renders as x\\ny\\tz\\r (9 bytes). */
    CHECK(pulse_json_escape(dst, sizeof dst, "x\ny\tz\r") == 9u);
    CHECK_STR(dst, "x\\ny\\tz\\r");

    /* Other control bytes become \u00XX so a label can never break the frame. */
    CHECK(pulse_json_escape(dst, sizeof dst, "\x01") == 6u);
    CHECK_STR(dst, "\\u0001");

    /* Plain ASCII, including the label separator used by pulse_stress, is
     * left alone. */
    CHECK(pulse_json_escape(dst, sizeof dst, "period=1000us") == 13u);
    CHECK_STR(dst, "period=1000us");

    /* Empty and NULL sources produce an empty, terminated string. */
    memset(dst, 'X', sizeof dst);
    CHECK(pulse_json_escape(dst, sizeof dst, "") == 0u);
    CHECK_STR(dst, "");
    CHECK(pulse_json_escape(dst, sizeof dst, NULL) == 0u);
    CHECK_STR(dst, "");

    /* Degenerate destinations are refused without writing out of bounds. */
    CHECK(pulse_json_escape(NULL, 16u, "abc") == 0u);
    CHECK(pulse_json_escape(dst, 0u, "abc") == 0u);

    /* Truncation: a 32-byte label full of quotes cannot overflow an 8-byte
     * destination, and the result is still a terminated string. */
    {
        char full[PULSE_LABEL_MAX];
        size_t used;
        size_t i;

        for (i = 0; i < sizeof full - 1u; i++) {
            full[i] = '"';
        }
        full[sizeof full - 1u] = '\0';

        memset(dst, 'X', sizeof dst);
        used = pulse_json_escape(dst, 8u, full);
        CHECK(used < 8u);
        CHECK(dst[used] == '\0');
        CHECK(strlen(dst) == used);
    }

    /* Strict u32 parsing: only a complete decimal that fits 32 bits passes. */
    CHECK(pulse_parse_u32("0", &value) == 0 && value == 0u);
    CHECK(pulse_parse_u32("200", &value) == 0 && value == 200u);
    CHECK(pulse_parse_u32("1000", &value) == 0 && value == 1000u);
    CHECK(pulse_parse_u32("4294967295", &value) == 0 && value == 4294967295u);

    CHECK(pulse_parse_u32("", &value) == -1);
    CHECK(pulse_parse_u32(NULL, &value) == -1);
    CHECK(pulse_parse_u32("12x", &value) == -1);
    CHECK(pulse_parse_u32("burst", &value) == -1);
    CHECK(pulse_parse_u32("-1", &value) == -1);          /* would wrap to UINT32_MAX */
    CHECK(pulse_parse_u32("4294967296", &value) == -1);   /* one past UINT32_MAX */
    CHECK(pulse_parse_u32("99999999999999999999", &value) == -1);
    CHECK(pulse_parse_u32("200", NULL) == -1);

    /* Query-string extraction as POST /api/stress uses it. */
    CHECK(pulse_query_value("mode=burst&iterations=1500", "mode",
                            out, sizeof out) == 0);
    CHECK_STR(out, "burst");
    CHECK(pulse_query_value("mode=burst&iterations=1500", "iterations",
                            out, sizeof out) == 0);
    CHECK_STR(out, "1500");

    /* The last pair has no trailing '&'. */
    CHECK(pulse_query_value("iterations=1500", "iterations", out, sizeof out) == 0);
    CHECK_STR(out, "1500");

    /* A missing key is a miss, and a longer key must not match a prefix. */
    CHECK(pulse_query_value("mode=burst", "iterations", out, sizeof out) == -1);
    CHECK(pulse_query_value("modes=burst", "mode", out, sizeof out) == -1);
    CHECK(pulse_query_value("", "mode", out, sizeof out) == -1);
    CHECK(pulse_query_value(NULL, "mode", out, sizeof out) == -1);

    /* Values are truncated to len - 1 and stay terminated. */
    CHECK(pulse_query_value("mode=inversion", "mode", out, 3u) == 0);
    CHECK_STR(out, "in");
    CHECK(pulse_query_value("mode=inversion", "mode", out, 1u) == 0);
    CHECK_STR(out, "");
    CHECK(pulse_query_value("mode=inversion", "mode", out, 0u) == -1);
}

int main(void)
{
    printf("test_pulse_core -- host-portable QNX-Pulse logic tests\n");
    printf("-----------------------------------------------------\n");

    test_event_framing_and_validation();
    test_latency_accumulator();
    test_cycles_to_ns();
    test_format_latency();
    test_ring_index();
    test_json_escape_and_query_parse();

    printf("-----------------------------------------------------\n");
    if (g_failures == 0) {
        printf("RESULT: OK -- %d checks passed\n", g_checks);
        return 0;
    }

    printf("RESULT: FAILED -- %d of %d checks failed\n", g_failures, g_checks);
    return 1;
}
