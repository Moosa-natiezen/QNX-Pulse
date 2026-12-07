/*
 * include/pulse_core.h -- QNX-Pulse portable core (wire format + pure logic).
 *
 * Everything in this header is plain C11: no QNX header, no syscall, no
 * clock. It is the part of QNX-Pulse that can be compiled and unit-tested with
 * a host compiler (`make test`, and the GitHub Actions workflow), because CI
 * runners have no QNX SDP 8.0 and therefore cannot run `qcc`.
 *
 * This split is deliberate and narrow (AGENTS.md section 2):
 *
 *   pulse_core.h      wire-format types + deterministic helpers  <-- tested on the host
 *   pulse_protocol.h  the QNX-only surface (devctl.h, __DIOT/__DIOF) <-- QNX only
 *
 * A host build of *this* file is not evidence about QNX. It proves that the
 * record validation, latency arithmetic, ring indexing, JSON escaping and
 * request parsing are correct, so a bug there cannot hide behind "it only
 * builds on QNX". The resource manager, `/proc` walk, ClockCycles() timing and
 * the HTTP/SSE server stay in src/pulsed.c and are verified only by the QNX
 * runs recorded under docs/evidence/.
 *
 * Both the server and the client include this through pulse_protocol.h, so the
 * wire format still lives in exactly one place (AGENTS.md 8.1).
 */
#ifndef QNX_PULSE_CORE_H
#define QNX_PULSE_CORE_H

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PULSE_PROTOCOL_VERSION 1u

/* The namespace entry pulsed attaches; see pulse_attach() in src/pulsed.c. */
#define PULSE_DEV_PATH "/dev/pulse"

/* --------------------------------------------------------------------------
 * Event types
 *
 * Clients tag every record with one of these. PULSE_EVT_MAX is the highest
 * valid type and the number of per-type counters a summary carries, so the
 * numbering must stay dense.
 * ------------------------------------------------------------------------ */
#define PULSE_EVT_HEARTBEAT      1u /* client started, no latency yet */
#define PULSE_EVT_IPC_LATENCY    2u /* measured wake-up / round-trip latency */
#define PULSE_EVT_DEADLINE_MISS  3u /* latency exceeded the requested period */
#define PULSE_EVT_PRIO_INVERSION 4u /* priority inversion suspected */
#define PULSE_EVT_CLIENT_EXIT    5u /* client finished cleanly */
#define PULSE_EVT_MAX            PULSE_EVT_CLIENT_EXIT

#define PULSE_LABEL_MAX 32u

/* Scheduling policy as recorded in pulse_event_t.policy. These are QNX-Pulse
 * values, not raw SCHED_* constants, so the record stays well defined even if
 * a client is built against a different header revision. */
#define PULSE_POLICY_OTHER 0u /* SCHED_OTHER (FIFO/RR not requested) */
#define PULSE_POLICY_FIFO  1u /* SCHED_FIFO */
#define PULSE_POLICY_RR    2u /* SCHED_RR */

/* --------------------------------------------------------------------------
 * One telemetry record, as submitted with DCMD_PULSE_EMIT.
 *
 * 60 bytes of fields plus natural alignment padding; the padding is harmless
 * because both sides of the devctl() call compile this same definition. The
 * label is a fixed-width, NUL-padded field, never a pointer.
 * ------------------------------------------------------------------------ */
typedef struct pulse_event {
    uint64_t timestamp_cycles; /* ClockCycles() when the client saw the event */
    uint64_t latency_ns;       /* 0 for events that carry no latency */
    int32_t  pid;              /* submitting process */
    int32_t  tid;              /* submitting thread */
    uint8_t  priority;         /* thread priority at submission time */
    uint8_t  policy;           /* PULSE_POLICY_* */
    uint16_t event_type;       /* PULSE_EVT_* */
    char     label[PULSE_LABEL_MAX]; /* free-form tag, e.g. "period=1000us" */
} pulse_event_t;

/* --------------------------------------------------------------------------
 * Aggregated counters, as returned by DCMD_PULSE_SNAPSHOT (and rendered by
 * `cat /dev/pulse`). Append new fields at the end and bump
 * PULSE_PROTOCOL_VERSION; never reorder what is already here.
 * ------------------------------------------------------------------------ */
typedef struct pulse_summary {
    uint32_t version;   /* PULSE_PROTOCOL_VERSION */
    uint32_t processes; /* live /proc/<pid> directories scanned */
    uint32_t threads;   /* sum of procfs_info.num_threads */
    uint32_t threads_fifo;
    uint32_t threads_rr;
    uint32_t threads_other;
    uint32_t highest_priority; /* highest real_priority seen by the /proc walk */
    uint32_t clients;          /* distinct pids that submitted events */
    uint32_t events_total;
    uint32_t event_count[PULSE_EVT_MAX + 1]; /* [0] is unused */
    uint32_t latency_samples;
    uint64_t latency_min_ns;
    uint64_t latency_max_ns;
    uint64_t latency_sum_ns;
    uint64_t uptime_ns; /* since pulsed attached the path */
} pulse_summary_t;

/* --------------------------------------------------------------------------
 * Record validation
 * ------------------------------------------------------------------------ */

/* 1 when the record may be accepted, 0 when it must be refused with EINVAL.
 * The type must be inside the dense PULSE_EVT_* range; anything else would
 * index past event_count[]. */
static inline int pulse_event_valid(const pulse_event_t *ev)
{
    if (ev == NULL) {
        return 0;
    }
    if (ev->event_type == 0u || ev->event_type > PULSE_EVT_MAX) {
        return 0;
    }
    return 1;
}

/* The label is a fixed-width field, not a string: a client can fill all 32
 * bytes and leave no terminator, so the server always re-terminates the tail
 * before it treats the field as text. */
static inline void pulse_label_terminate(char *label, size_t len)
{
    if (label != NULL && len > 0u) {
        label[len - 1u] = '\0';
    }
}

/* --------------------------------------------------------------------------
 * Latency accumulator
 *
 * min/max/sum/count of the latencies that actually carry a measurement. A
 * zero latency means "this event has no timing" (heartbeat, clean exit) and
 * must not drag min down or land in the mean.
 * ------------------------------------------------------------------------ */
typedef struct pulse_latency_acc {
    uint64_t count;
    uint64_t min_ns;
    uint64_t max_ns;
    uint64_t sum_ns;
} pulse_latency_acc_t;

static inline void pulse_latency_note(pulse_latency_acc_t *acc, uint64_t latency_ns)
{
    if (acc == NULL || latency_ns == 0u) {
        return;
    }

    if (acc->count == 0u || latency_ns < acc->min_ns) {
        acc->min_ns = latency_ns;
    }
    if (latency_ns > acc->max_ns) {
        acc->max_ns = latency_ns;
    }
    acc->sum_ns += latency_ns;
    acc->count++;
}

/* Mean latency, or 0 when nothing has been measured (never divides by zero). */
static inline uint64_t pulse_latency_mean_ns(const pulse_latency_acc_t *acc)
{
    if (acc == NULL || acc->count == 0u) {
        return 0u;
    }
    return acc->sum_ns / acc->count;
}

/* --------------------------------------------------------------------------
 * Ring buffer indexing
 *
 * The recent-event ring is a fixed array of PULSE_RECENT_MAX slots. Indexing
 * goes through this so a capacity change can never produce an out-of-range
 * slot, and a zero capacity (which would divide by zero) is refused.
 * ------------------------------------------------------------------------ */
static inline uint32_t pulse_ring_next(uint32_t head, uint32_t capacity)
{
    if (capacity == 0u) {
        return 0u;
    }
    return (head + 1u) % capacity;
}

/* --------------------------------------------------------------------------
 * Small shared helpers
 * ------------------------------------------------------------------------ */

static inline const char *pulse_event_type_name(uint16_t event_type)
{
    switch (event_type) {
    case PULSE_EVT_HEARTBEAT:      return "heartbeat";
    case PULSE_EVT_IPC_LATENCY:    return "ipc_latency";
    case PULSE_EVT_DEADLINE_MISS:  return "deadline_miss";
    case PULSE_EVT_PRIO_INVERSION: return "prio_inversion";
    case PULSE_EVT_CLIENT_EXIT:    return "client_exit";
    default:                       return "unknown";
    }
}

static inline const char *pulse_policy_name(uint8_t policy)
{
    switch (policy) {
    case PULSE_POLICY_FIFO: return "fifo";
    case PULSE_POLICY_RR:   return "rr";
    default:                return "other";
    }
}

/* Render a duration as "n ns" / "n.nnn us" / "n.nnn ms". Shared so the server
 * and the client never disagree about how a latency is displayed. */
static inline void pulse_format_latency(char *buf, size_t len, uint64_t latency_ns)
{
    if (len == 0u) {
        return;
    }

    if (latency_ns < 1000u) {
        snprintf(buf, len, "%llu ns", (unsigned long long)latency_ns);
    } else if (latency_ns < 1000000u) {
        snprintf(buf, len, "%llu.%03llu us",
                 (unsigned long long)(latency_ns / 1000u),
                 (unsigned long long)(latency_ns % 1000u));
    } else {
        snprintf(buf, len, "%llu.%03llu ms",
                 (unsigned long long)(latency_ns / 1000000u),
                 (unsigned long long)((latency_ns % 1000000u) / 1000u));
    }
}

/* Convert a ClockCycles() delta to nanoseconds using
 * SYSPAGE_ENTRY(qtime)->cycles_per_sec.
 *
 * Split into whole seconds plus remainder before scaling: cycles * 1e9 would
 * overflow uint64_t after ~18 s at 1 GHz. */
static inline uint64_t pulse_cycles_to_ns(uint64_t cycles, uint64_t cycles_per_sec)
{
    if (cycles_per_sec == 0u) {
        return 0u;
    }
    return (cycles / cycles_per_sec) * 1000000000ULL
         + ((cycles % cycles_per_sec) * 1000000000ULL) / cycles_per_sec;
}

/* Escape a client-supplied label into a JSON string body. Returns the number
 * of bytes written, excluding the terminating NUL. The output is truncated
 * rather than allowed to overflow `dst_len`, and it is always NUL-terminated
 * when dst_len > 0. */
static inline size_t pulse_json_escape(char *dst, size_t dst_len, const char *src)
{
    size_t used = 0u;
    size_t i;

    if (dst == NULL || dst_len == 0u) {
        return 0u;
    }
    if (src == NULL) {
        src = "";
    }

    for (i = 0; src[i] != '\0' && used + 7u < dst_len; i++) {
        unsigned char ch = (unsigned char)src[i];

        switch (ch) {
        case '"':
        case '\\':
            dst[used++] = '\\';
            dst[used++] = (char)ch;
            break;
        case '\n':
            dst[used++] = '\\';
            dst[used++] = 'n';
            break;
        case '\r':
            dst[used++] = '\\';
            dst[used++] = 'r';
            break;
        case '\t':
            dst[used++] = '\\';
            dst[used++] = 't';
            break;
        default:
            if (ch < 0x20u) {
                snprintf(dst + used, dst_len - used, "\\u%04x", (unsigned)ch);
                used += 6u;
            } else {
                dst[used++] = (char)ch;
            }
            break;
        }
    }
    dst[used] = '\0';

    return used;
}

/* Strict decimal -> uint32. Rejects "", "12x", "-1", and anything that does
 * not fit in 32 bits, so a crafted query string cannot wrap a parameter. */
static inline int pulse_parse_u32(const char *text, uint32_t *out)
{
    char *end = NULL;
    unsigned long value;

    if (text == NULL || *text == '\0' || out == NULL) {
        return -1;
    }

    errno = 0;
    value = strtoul(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0' || value > 0xffffffffUL) {
        return -1;
    }

    *out = (uint32_t)value;
    return 0;
}

/* Read key=value out of an "a=1&b=2" query string. Returns 0 when the key was
 * found, -1 otherwise; the value is always NUL-terminated and truncated to
 * `len - 1` bytes. */
static inline int pulse_query_value(const char *query, const char *key,
                                    char *out, size_t len)
{
    size_t key_len;
    const char *cursor;
    const char *value;
    const char *end;
    size_t n;

    if (query == NULL || key == NULL || out == NULL || len == 0u) {
        return -1;
    }

    key_len = strlen(key);
    cursor = query;

    while (cursor != NULL && *cursor != '\0') {
        if (strncmp(cursor, key, key_len) == 0 && cursor[key_len] == '=') {
            value = cursor + key_len + 1u;
            end = strchr(value, '&');
            n = (end != NULL) ? (size_t)(end - value) : strlen(value);

            if (n >= len) {
                n = len - 1u;
            }
            memcpy(out, value, n);
            out[n] = '\0';
            return 0;
        }
        cursor = strchr(cursor, '&');
        if (cursor != NULL) {
            cursor++;
        }
    }
    return -1;
}

#endif /* QNX_PULSE_CORE_H */
