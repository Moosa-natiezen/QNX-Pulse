/*
 * src/pulse_stress.c -- QNX-Pulse real-time workload and fault generator.
 *
 * Phase 1 client. It measures the one thing a developer tool for QNX has to
 * measure honestly: how late a real-time thread actually wakes up.
 *
 *   - a measurement thread is created with PTHREAD_EXPLICIT_SCHED, SCHED_FIFO
 *     (or SCHED_RR) and a caller-chosen priority,
 *   - every wake-up is an absolute clock_nanosleep(CLOCK_MONOTONIC,
 *     TIMER_ABSTIME) deadline, so the timestamps cannot drift,
 *   - the observed wake-up is timestamped with ClockCycles() and compared
 *     against the deadline converted to cycles with
 *     SYSPAGE_ENTRY(qtime)->cycles_per_sec; the difference is real nanosecond
 *     jitter, not wall-clock rounding,
 *   - the run is reported to pulsed as pulse_event_t records through
 *     devctl(fd, DCMD_PULSE_EMIT, ...): a heartbeat before the run, one
 *     deadline_miss per violating sample, an ipc_latency summary and a
 *     client_exit record at the end.
 *
 * The devctl() calls happen outside the measurement thread on purpose: issuing
 * an IPC from inside the measured loop would perturb the very jitter being
 * measured.
 *
 * Four modes (--mode):
 *   normal     the measurement run above, one jitter sample per period
 *   burst      the same run at a short period with SCHED_FIFO spinners one
 *              priority below the measured thread, so the CPU is not idle
 *   inversion  a deliberate priority inversion: a low-priority thread holds a
 *              PTHREAD_PRIO_NONE mutex, a medium-priority spinner preempts the
 *              holder, and a high-priority SCHED_FIFO thread measures how long
 *              it waits for the lock. The wait is reported as
 *              PULSE_EVT_PRIO_INVERSION. PRIO_NONE is deliberate: with
 *              inheritance there would be no inversion left to measure.
 *   crash      heartbeat plus a few real latency samples, then raise(SIGKILL)
 *              while the /dev/pulse fd is still open: no close(), no
 *              PULSE_EVT_CLIENT_EXIT. The kernel destroys the connection and
 *              pulsed attributes the death to this pid (Phase 2b), which is the
 *              fault-isolation demo `slay` cannot script by itself.
 *
 * Build (QNX cross-compile only):
 *   source scripts/verify-env.sh
 *   make                    # -> build/pulse_stress
 *
 * Run (QEMU guest, as root, with pulsed serving):
 *   /data/home/root/pulsed &
 *   /data/home/root/pulse_stress --iterations 500 --period-us 1000 --priority 20
 *
 * UNVERIFIED until it is actually run on QNX SDP 8.0.
 */

#ifndef _QNX_SOURCE
#define _QNX_SOURCE 1 /* QNX POSIX extensions, before any system header */
#endif

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifndef __QNX__
#error "pulse_stress must be cross-compiled for QNX Neutrino 8.0 (qcc -Vgcc_ntox86_64)."
#endif

#include <sys/neutrino.h>
#include <sys/syspage.h>

#include "pulse_protocol.h"

#define PULSE_MAX_ITERATIONS 1000000u
#define PULSE_NS_PER_SEC     1000000000ULL

/* --mode values */
#define PULSE_MODE_NORMAL    0
#define PULSE_MODE_BURST     1
#define PULSE_MODE_INVERSION 2
#define PULSE_MODE_CRASH     3

/* Priority inversion scenario: LOW < MEDIUM < HIGH, so only the medium spinner
 * can keep the low-priority mutex holder off the CPU while HIGH waits. */
#define PULSE_INV_LOW_PRIO    10
#define PULSE_INV_MEDIUM_PRIO 20
#define PULSE_INV_HIGH_PRIO   30
#define PULSE_INV_HOLD_MS     350u
#define PULSE_INV_SPIN_MS     900u
#define PULSE_INV_REPORT_NS   5000000ULL /* above this, a real inversion */

typedef struct pulse_run {
    uint32_t iterations;
    uint32_t period_us;
    uint64_t cycles_per_sec;
    uint64_t *jitter_ns; /* one entry per completed sample */
    uint32_t samples;
} pulse_run_t;

static uint8_t g_policy = PULSE_POLICY_FIFO;
static int g_verbose;
static int g_mode = PULSE_MODE_NORMAL;

/* Priority inversion scenario state. */
typedef struct pulse_inversion {
    pthread_mutex_t gate;     /* protects holder_ready + the condvar wait */
    pthread_cond_t  gate_cv;
    pthread_mutex_t lock;     /* the contended mutex, created PRIO_NONE */
    int             holder_ready;
    uint64_t        wait_ns;  /* how long the high-priority thread waited */
    uint64_t        cycles_per_sec;
} pulse_inversion_t;

static pulse_inversion_t g_inv;

/* Burst-mode CPU load. */
static volatile int g_spin_stop;
static uint64_t g_spin_until;

/* --------------------------------------------------------------------------
 * Helpers
 * ------------------------------------------------------------------------ */

static uint8_t pulse_my_priority(void)
{
    struct sched_param sp;

    memset(&sp, 0, sizeof sp);
    if (SchedGet(0, 0, &sp) != 0) {
        return 0u;
    }
    if (sp.sched_priority < 0) {
        return 0u;
    }
    if (sp.sched_priority > 255) {
        return 255u;
    }
    return (uint8_t)sp.sched_priority;
}

/* pulse_parse_u32() itself lives in pulse_core.h: it is pure, so the strict
 * "reject junk / negative / >32-bit" behaviour is unit-tested on the host
 * instead of only being exercised by typing bad flags on QNX. */

/* Submit one record to /dev/pulse. */
static int pulse_emit(int fd, uint16_t event_type, uint64_t latency_ns, const char *label)
{
    pulse_event_t ev;

    memset(&ev, 0, sizeof ev);
    ev.timestamp_cycles = (uint64_t)ClockCycles();
    ev.latency_ns = latency_ns;
    ev.pid = getpid();
    ev.tid = (int32_t)pthread_self();
    ev.priority = pulse_my_priority();
    ev.policy = g_policy;
    ev.event_type = event_type;
    strncpy(ev.label, label, sizeof ev.label - 1u);

    if (devctl(fd, DCMD_PULSE_EMIT, &ev, sizeof ev, NULL) != EOK) {
        fprintf(stderr, "pulse_stress: devctl(DCMD_PULSE_EMIT, %s): %s\n",
                pulse_event_type_name(event_type), strerror(errno));
        return -1;
    }

    if (g_verbose) {
        fprintf(stderr, "pulse_stress: emitted %s latency %llu ns (%s)\n",
                pulse_event_type_name(event_type),
                (unsigned long long)latency_ns, ev.label);
    }
    return 0;
}

/* --------------------------------------------------------------------------
 * The measurement thread
 * ------------------------------------------------------------------------ */

static void *pulse_measure_thread(void *arg)
{
    pulse_run_t *run = (pulse_run_t *)arg;
    struct timespec next;
    uint64_t period_ns = (uint64_t)run->period_us * 1000u;
    /* Cycles per period, rounded up, so the expected deadline never lands
     * before the wake-up the kernel actually scheduled. */
    uint64_t period_cycles = (run->cycles_per_sec * (uint64_t)run->period_us + 999999u)
                             / 1000000u;
    uint64_t start;
    uint32_t i;

    clock_gettime(CLOCK_MONOTONIC, &next);
    start = (uint64_t)ClockCycles();

    for (i = 0; i < run->iterations; i++) {
        uint64_t expected_cycles;
        uint64_t observed_cycles;
        int64_t delta;

        /* Absolute deadline: add the period to the previous deadline, never to
         * "now", so scheduling delays cannot accumulate into clock drift. */
        next.tv_nsec += (long)(period_ns % PULSE_NS_PER_SEC);
        next.tv_sec += (time_t)(period_ns / PULSE_NS_PER_SEC);
        while (next.tv_nsec >= 1000000000L) {
            next.tv_nsec -= 1000000000L;
            next.tv_sec += 1;
        }

        if (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL) != 0) {
            break; /* the process is going away; report what we have */
        }

        observed_cycles = (uint64_t)ClockCycles();
        expected_cycles = start + period_cycles * (uint64_t)(i + 1u);

        /* Unsigned wraparound cast back to signed gives the signed lateness. */
        delta = (int64_t)(observed_cycles - expected_cycles);
        run->jitter_ns[i] = (uint64_t)((delta >= 0) ? delta : -delta);
        run->samples = i + 1u;
    }

    return NULL;
}

static int pulse_start_thread(pthread_t *tid, pulse_run_t *run, int priority)
{
    pthread_attr_t attr;
    struct sched_param sp;
    int rc;

    pthread_attr_init(&attr);
    /* Without EXPLICIT_SCHED the thread silently inherits the creator's
     * policy and the SCHED_FIFO request below would be ignored. */
    pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&attr,
                               (g_policy == PULSE_POLICY_RR) ? SCHED_RR : SCHED_FIFO);

    memset(&sp, 0, sizeof sp);
    sp.sched_priority = priority;
    pthread_attr_setschedparam(&attr, &sp);

    rc = pthread_create(tid, &attr, pulse_measure_thread, (void *)run);
    pthread_attr_destroy(&attr);

    if (rc != 0) {
        fprintf(stderr, "pulse_stress: pthread_create(%s prio %d): %s\n"
                        "  hint: creating a FIFO thread needs root or the "
                        "PROCMGR_AID_PRIORITY ability\n",
                pulse_policy_name(g_policy), priority, strerror(rc));
        return -1;
    }
    return 0;
}

/* --------------------------------------------------------------------------
 * Load and fault injection
 * ------------------------------------------------------------------------ */

/* Absolute CLOCK_MONOTONIC sleep: relative sleeps would let the hold window
 * drift when the thread is preempted, which is the whole point here. */
static void pulse_sleep_ms(uint32_t ms)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += (time_t)(ms / 1000u);
    ts.tv_nsec += (long)((ms % 1000u) * 1000000u);
    while (ts.tv_nsec >= 1000000000L) {
        ts.tv_nsec -= 1000000000L;
        ts.tv_sec += 1;
    }
    (void)clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
}

/* Burn the CPU for a wall-clock window. ClockCycles() is a real call, so the
 * loop cannot be optimised into nothing. */
static void pulse_busy_ms(uint32_t ms)
{
    uint64_t start = (uint64_t)ClockCycles();
    uint64_t span = (g_inv.cycles_per_sec / 1000u) * (uint64_t)ms;

    while ((uint64_t)ClockCycles() - start < span) {
        /* deliberate CPU load */
    }
}

static void *pulse_inv_low(void *arg)
{
    (void)arg;

    pthread_mutex_lock(&g_inv.gate);
    pthread_mutex_lock(&g_inv.lock);
    g_inv.holder_ready = 1;
    pthread_cond_broadcast(&g_inv.gate_cv);
    pthread_mutex_unlock(&g_inv.gate);

    /* Holds the mutex across a sleep: a legacy (non-thread-safe by design)
     * pattern that is exactly what an inversion needs. */
    pulse_sleep_ms(PULSE_INV_HOLD_MS);

    pthread_mutex_unlock(&g_inv.lock);
    return NULL;
}

static void *pulse_inv_medium(void *arg)
{
    (void)arg;

    pthread_mutex_lock(&g_inv.gate);
    while (!g_inv.holder_ready) {
        pthread_cond_wait(&g_inv.gate_cv, &g_inv.gate);
    }
    pthread_mutex_unlock(&g_inv.gate);

    pulse_busy_ms(PULSE_INV_SPIN_MS);
    return NULL;
}

static void *pulse_inv_high(void *arg)
{
    uint64_t start;

    (void)arg;

    pthread_mutex_lock(&g_inv.gate);
    while (!g_inv.holder_ready) {
        pthread_cond_wait(&g_inv.gate_cv, &g_inv.gate);
    }
    pthread_mutex_unlock(&g_inv.gate);

    start = (uint64_t)ClockCycles();
    pthread_mutex_lock(&g_inv.lock); /* blocks behind the low-priority holder */
    g_inv.wait_ns = pulse_cycles_to_ns((uint64_t)ClockCycles() - start,
                                       g_inv.cycles_per_sec);
    pthread_mutex_unlock(&g_inv.lock);
    return NULL;
}

static int pulse_create_fifo(pthread_t *tid, void *(*fn)(void *), int priority)
{
    pthread_attr_t attr;
    struct sched_param sp;
    int rc;

    pthread_attr_init(&attr);
    pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&attr, SCHED_FIFO);

    memset(&sp, 0, sizeof sp);
    sp.sched_priority = priority;
    pthread_attr_setschedparam(&attr, &sp);

    rc = pthread_create(tid, &attr, fn, NULL);
    pthread_attr_destroy(&attr);
    return rc;
}

static void *pulse_spin_thread(void *arg)
{
    (void)arg;

    while (!g_spin_stop && (uint64_t)ClockCycles() < g_spin_until) {
        /* keep the core busy for the duration of the burst */
    }
    return NULL;
}

/* --mode inversion: prove the inversion, then report the measured wait. */
static int pulse_run_inversion(int fd)
{
    pthread_mutexattr_t mattr;
    pthread_t low;
    pthread_t medium;
    pthread_t high;
    char lat[32];
    int failures = 0;
    int rc;

    memset(&g_inv, 0, sizeof g_inv);
    g_inv.cycles_per_sec = (uint64_t)SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    if (g_inv.cycles_per_sec == 0u) {
        fprintf(stderr, "pulse_stress: SYSPAGE_ENTRY(qtime)->cycles_per_sec is 0\n");
        return EXIT_FAILURE;
    }

    pthread_mutex_init(&g_inv.gate, NULL);
    pthread_cond_init(&g_inv.gate_cv, NULL);

    pthread_mutexattr_init(&mattr);
    /* No priority inheritance on purpose: this is the failure mode the tool
     * exists to expose. PTHREAD_PRIO_INHERIT would hide it. */
    pthread_mutexattr_setprotocol(&mattr, PTHREAD_PRIO_NONE);
    pthread_mutex_init(&g_inv.lock, &mattr);
    pthread_mutexattr_destroy(&mattr);

    printf("  scenario  : priority inversion, mutex protocol PTHREAD_PRIO_NONE\n");
    printf("  low       : SCHED_FIFO %d holds the mutex for %u ms\n",
           PULSE_INV_LOW_PRIO, (unsigned)PULSE_INV_HOLD_MS);
    printf("  medium    : SCHED_FIFO %d spins for %u ms (preempts low)\n",
           PULSE_INV_MEDIUM_PRIO, (unsigned)PULSE_INV_SPIN_MS);
    printf("  high      : SCHED_FIFO %d waits for the mutex\n", PULSE_INV_HIGH_PRIO);
    fflush(stdout);

    if (pulse_emit(fd, PULSE_EVT_HEARTBEAT, 0u, "inversion-scenario") == 0) {
        /* counted on success only so a refused devctl() is visible below */
    } else {
        failures++;
    }

    rc = pulse_create_fifo(&low, pulse_inv_low, PULSE_INV_LOW_PRIO);
    if (rc == 0) {
        rc = pulse_create_fifo(&medium, pulse_inv_medium, PULSE_INV_MEDIUM_PRIO);
    }
    if (rc == 0) {
        rc = pulse_create_fifo(&high, pulse_inv_high, PULSE_INV_HIGH_PRIO);
    }

    if (rc != 0) {
        fprintf(stderr, "pulse_stress: cannot create the SCHED_FIFO threads: %s\n"
                        "  hint: this needs root or the PROCMGR_AID_PRIORITY ability\n",
                strerror(rc));
        return EXIT_FAILURE;
    }

    pthread_join(low, NULL);
    pthread_join(medium, NULL);
    pthread_join(high, NULL);

    pulse_format_latency(lat, sizeof lat, g_inv.wait_ns);
    printf("  measured  : high waited %s for the mutex\n", lat);

    if (pulse_emit(fd, PULSE_EVT_PRIO_INVERSION, g_inv.wait_ns, "mutex-wait") != 0) {
        failures++;
    }
    if (pulse_emit(fd, PULSE_EVT_CLIENT_EXIT, 0u, "done") != 0) {
        failures++;
    }

    pthread_mutex_destroy(&g_inv.lock);
    pthread_cond_destroy(&g_inv.gate_cv);
    pthread_mutex_destroy(&g_inv.gate);

    printf("  verdict   : %s\n",
           g_inv.wait_ns >= PULSE_INV_REPORT_NS
               ? "INVERSION OBSERVED -- a medium-priority spinner delayed the "
                 "low-priority lock holder"
               : "no inversion observed -- the high-priority thread got the lock "
                 "without a long wait");
    printf("\nRESULT: %s\n",
           failures == 0 ? "OK -- inversion latency recorded to /dev/pulse"
                         : "FAILED -- see the lines above");
    return (failures == 0) ? EXIT_SUCCESS : EXIT_FAILURE;
}

/* --mode crash: the Phase 2b demo. Emit a heartbeat and a few real latency
 * samples, then kill this process with SIGKILL while the /dev/pulse fd is still
 * open. Nothing here closes the fd or reports PULSE_EVT_CLIENT_EXIT, so the only
 * way pulsed can learn about the death is the connection teardown QNX performs
 * on its behalf. */
static int pulse_run_crash(int fd, uint32_t iterations, uint32_t period_us)
{
    uint64_t period_ns = (uint64_t)period_us * 1000u;
    uint64_t cycles_per_sec = (uint64_t)SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    uint64_t period_cycles;
    uint64_t start;
    struct timespec next;
    uint32_t i;

    if (cycles_per_sec == 0u) {
        fprintf(stderr, "pulse_stress: SYSPAGE_ENTRY(qtime)->cycles_per_sec is 0\n");
        return EXIT_FAILURE;
    }
    if (iterations > 1000u) {
        iterations = 1000u; /* a demo, not a benchmark */
    }
    period_cycles = (cycles_per_sec * (uint64_t)period_us + 999999u) / 1000000u;

    printf("  scenario  : simulated crash, %u sample(s) at %u us, then SIGKILL\n",
           (unsigned)iterations, (unsigned)period_us);
    fflush(stdout);

    if (pulse_emit(fd, PULSE_EVT_HEARTBEAT, 0u, "crash-demo") != 0) {
        return EXIT_FAILURE;
    }

    clock_gettime(CLOCK_MONOTONIC, &next);
    start = (uint64_t)ClockCycles();

    for (i = 0; i < iterations; i++) {
        uint64_t observed;
        uint64_t expected;
        int64_t delta;
        char label[PULSE_LABEL_MAX];

        next.tv_nsec += (long)(period_ns % PULSE_NS_PER_SEC);
        next.tv_sec += (time_t)(period_ns / PULSE_NS_PER_SEC);
        while (next.tv_nsec >= 1000000000L) {
            next.tv_nsec -= 1000000000L;
            next.tv_sec += 1;
        }
        if (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL) != 0) {
            break;
        }

        observed = (uint64_t)ClockCycles();
        expected = start + period_cycles * (uint64_t)(i + 1u);
        delta = (int64_t)(observed - expected);
        snprintf(label, sizeof label, "pre-crash-%u", (unsigned)i);
        (void)pulse_emit(fd, PULSE_EVT_IPC_LATENCY,
                         (uint64_t)((delta >= 0) ? delta : -delta), label);
    }

    printf("  crash     : raising SIGKILL against pid %d with %s still open\n",
           (int)getpid(), PULSE_DEV_PATH);
    fflush(stdout);

    /* Nothing below runs normally: SIGKILL cannot be caught, blocked or ignored,
     * and this process never closes fd. */
    (void)raise(SIGKILL);
    abort(); /* defensive: only reached if SIGKILL delivery itself failed */

    return EXIT_FAILURE;
}

/* --------------------------------------------------------------------------
 * Entry point
 * ------------------------------------------------------------------------ */

static void pulse_stress_usage(void)
{
    printf("usage: pulse_stress [--mode normal|burst|inversion|crash] [--iterations N]\n"
           "                    [--period-us N] [--deadline-us N] [--priority N]\n"
           "                    [--policy fifo|rr] [--dev PATH] [-v|--help]\n"
           "\n"
           "  --mode M         normal (default), burst, inversion, or crash\n"
           "  --iterations N   wake-ups to measure   (default 200, burst 1500)\n"
           "  --period-us N    requested period, microseconds (default 1000,\n"
           "                   burst 250)\n"
           "  --deadline-us N  jitter counted as a miss, microseconds\n"
           "                   (default: the period)\n"
           "  --priority N     SCHED_FIFO/RR priority       (default 20)\n"
           "  --policy P       fifo (default) or rr\n"
           "  --dev PATH       telemetry device (default " PULSE_DEV_PATH ")\n");
}

int main(int argc, char **argv)
{
    pulse_run_t run;
    const char *dev = PULSE_DEV_PATH;
    uint32_t iterations = 200u;
    uint32_t period_us = 1000u;
    uint32_t deadline_us = 0u;
    int priority = 20;
    int iterations_set = 0;
    int period_set = 0;
    int priority_set = 0;
    uint64_t deadline_ns;
    uint64_t jitter_min = UINT64_MAX;
    uint64_t jitter_max = 0u;
    uint64_t jitter_sum = 0u;
    uint32_t misses = 0u;
    uint32_t emitted = 0u;
    uint32_t emit_failures = 0u;
    pthread_t tid;
    int fd;
    int rc = EXIT_SUCCESS;
    int i;

    for (i = 1; i < argc; i++) {
        const char *arg = argv[i];

        if ((strcmp(arg, "--iterations") == 0 || strcmp(arg, "--period-us") == 0
             || strcmp(arg, "--deadline-us") == 0 || strcmp(arg, "--priority") == 0
             || strcmp(arg, "--policy") == 0 || strcmp(arg, "--dev") == 0
             || strcmp(arg, "--mode") == 0)) {
            if (i + 1 >= argc) {
                fprintf(stderr, "pulse_stress: %s needs a value\n", arg);
                return 2;
            }
            i++;
        }

        if (strcmp(arg, "--iterations") == 0) {
            if (pulse_parse_u32(argv[i], &iterations) != 0 || iterations == 0u
                || iterations > PULSE_MAX_ITERATIONS) {
                fprintf(stderr, "pulse_stress: bad iteration count: %s\n", argv[i]);
                return 2;
            }
            iterations_set = 1;
        } else if (strcmp(arg, "--period-us") == 0) {
            if (pulse_parse_u32(argv[i], &period_us) != 0 || period_us == 0u) {
                fprintf(stderr, "pulse_stress: bad period: %s\n", argv[i]);
                return 2;
            }
            period_set = 1;
        } else if (strcmp(arg, "--deadline-us") == 0) {
            if (pulse_parse_u32(argv[i], &deadline_us) != 0) {
                fprintf(stderr, "pulse_stress: bad deadline: %s\n", argv[i]);
                return 2;
            }
        } else if (strcmp(arg, "--priority") == 0) {
            uint32_t parsed;
            if (pulse_parse_u32(argv[i], &parsed) != 0 || parsed > 255u) {
                fprintf(stderr, "pulse_stress: bad priority: %s\n", argv[i]);
                return 2;
            }
            priority = (int)parsed;
            priority_set = 1;
        } else if (strcmp(arg, "--policy") == 0) {
            if (strcmp(argv[i], "fifo") == 0) {
                g_policy = PULSE_POLICY_FIFO;
            } else if (strcmp(argv[i], "rr") == 0) {
                g_policy = PULSE_POLICY_RR;
            } else {
                fprintf(stderr, "pulse_stress: unknown policy: %s\n", argv[i]);
                return 2;
            }
        } else if (strcmp(arg, "--mode") == 0) {
            if (strcmp(argv[i], "normal") == 0) {
                g_mode = PULSE_MODE_NORMAL;
            } else if (strcmp(argv[i], "burst") == 0) {
                g_mode = PULSE_MODE_BURST;
            } else if (strcmp(argv[i], "inversion") == 0) {
                g_mode = PULSE_MODE_INVERSION;
            } else if (strcmp(argv[i], "crash") == 0) {
                g_mode = PULSE_MODE_CRASH;
            } else {
                fprintf(stderr, "pulse_stress: unknown mode: %s\n", argv[i]);
                return 2;
            }
        } else if (strcmp(arg, "--dev") == 0) {
            dev = argv[i];
        } else if (strcmp(arg, "-v") == 0 || strcmp(arg, "--verbose") == 0) {
            g_verbose = 1;
        } else if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            pulse_stress_usage();
            return EXIT_SUCCESS;
        } else {
            fprintf(stderr, "pulse_stress: unknown argument: %s\n", arg);
            pulse_stress_usage();
            return 2;
        }
    }

    /* Burst is a loaded run, not a longer one: short period, more samples, and
     * a measured thread one step above the spinners. Anything the operator set
     * explicitly still wins. */
    if (g_mode == PULSE_MODE_BURST) {
        if (!iterations_set) {
            iterations = 1500u;
        }
        if (!period_set) {
            period_us = 250u;
        }
        if (!priority_set) {
            priority = 25;
        }
    }

    /* Crash is a demo of the death path, not a load test: a handful of samples
     * is enough to prove the client was streaming before it was killed. */
    if (g_mode == PULSE_MODE_CRASH) {
        if (!iterations_set) {
            iterations = 5u;
        }
        if (!period_set) {
            period_us = 1000u;
        }
    }

    if (deadline_us == 0u) {
        deadline_us = period_us;
    }
    deadline_ns = (uint64_t)deadline_us * 1000u;

    memset(&run, 0, sizeof run);
    run.iterations = iterations;
    run.period_us = period_us;
    run.cycles_per_sec = (uint64_t)SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    if (run.cycles_per_sec == 0u) {
        fprintf(stderr, "pulse_stress: SYSPAGE_ENTRY(qtime)->cycles_per_sec is 0\n");
        return EXIT_FAILURE;
    }

    run.jitter_ns = calloc(iterations, sizeof *run.jitter_ns);
    if (run.jitter_ns == NULL) {
        fprintf(stderr, "pulse_stress: out of memory (%u samples)\n", (unsigned)iterations);
        return EXIT_FAILURE;
    }

    fd = open(dev, O_RDWR);
    if (fd == -1) {
        fprintf(stderr, "pulse_stress: open(%s): %s\n"
                        "  is the resource manager running? try: pulsed &\n",
                dev, strerror(errno));
        free(run.jitter_ns);
        return EXIT_FAILURE;
    }

    printf("pulse_stress -- QNX-Pulse client\n");
    printf("  device    : %s\n", dev);

    /* Inversion mode is its own scenario; it does not run the jitter loop. */
    if (g_mode == PULSE_MODE_INVERSION) {
        rc = pulse_run_inversion(fd);
        close(fd);
        free(run.jitter_ns);
        return rc;
    }

    /* Crash mode never returns: SIGKILL ends the process with fd still open. */
    if (g_mode == PULSE_MODE_CRASH) {
        rc = pulse_run_crash(fd, iterations, period_us);
        close(fd);
        free(run.jitter_ns);
        return rc;
    }

    printf("  schedule  : %s prio %d requested, running prio %u\n",
           pulse_policy_name(g_policy), priority, (unsigned)pulse_my_priority());
    printf("  samples   : %u x %u us (deadline %u us)\n",
           (unsigned)iterations, (unsigned)period_us, (unsigned)deadline_us);
    fflush(stdout);

    /* Heartbeat first, so `cat /dev/pulse` shows the client before the run. */
    if (pulse_emit(fd, PULSE_EVT_HEARTBEAT, 0u, "start") == 0) {
        emitted++;
    } else {
        emit_failures++;
    }

    {
        pthread_t spinners[2];
        int spinner_count = 0;
        int s;

        if (g_mode == PULSE_MODE_BURST) {
            /* One clock window covers the whole run plus half a second so the
             * spinners never outlive the measurement. */
            uint64_t window_cycles = (run.cycles_per_sec / 1000000u)
                                     * ((uint64_t)iterations * (uint64_t)period_us
                                        + 500000u);
            int spin_priority = (priority > 1) ? priority - 1 : 1;

            g_spin_stop = 0;
            g_spin_until = (uint64_t)ClockCycles() + window_cycles;
            for (s = 0; s < 2; s++) {
                if (pulse_create_fifo(&spinners[s], pulse_spin_thread, spin_priority) == 0) {
                    spinner_count++;
                }
            }
            printf("  burst     : %d SCHED_FIFO spinner(s) at prio %d\n",
                   spinner_count, spin_priority);
            fflush(stdout);
        }

        if (pulse_start_thread(&tid, &run, priority) != 0) {
            g_spin_stop = 1;
            for (s = 0; s < spinner_count; s++) {
                pthread_join(spinners[s], NULL);
            }
            close(fd);
            free(run.jitter_ns);
            return EXIT_FAILURE;
        }
        pthread_join(tid, NULL);

        g_spin_stop = 1;
        for (s = 0; s < spinner_count; s++) {
            pthread_join(spinners[s], NULL);
        }
    }

    for (i = 0; (uint32_t)i < run.samples; i++) {
        uint64_t sample = run.jitter_ns[i];

        if (sample < jitter_min) {
            jitter_min = sample;
        }
        if (sample > jitter_max) {
            jitter_max = sample;
        }
        jitter_sum += sample;

        if (sample > deadline_ns) {
            char label[PULSE_LABEL_MAX];
            misses++;
            snprintf(label, sizeof label, "sample=%d", i);
            if (pulse_emit(fd, PULSE_EVT_DEADLINE_MISS, sample, label) == 0) {
                emitted++;
            } else {
                emit_failures++;
            }
        }
    }

    if (run.samples == 0u) {
        jitter_min = 0u;
    }

    {
        uint64_t mean = (run.samples > 0u) ? (jitter_sum / run.samples) : 0u;
        char lat_min[32];
        char lat_mean[32];
        char lat_max[32];

        pulse_format_latency(lat_min, sizeof lat_min, jitter_min);
        pulse_format_latency(lat_mean, sizeof lat_mean, mean);
        pulse_format_latency(lat_max, sizeof lat_max, jitter_max);

        if (pulse_emit(fd, PULSE_EVT_IPC_LATENCY, mean, "mean") == 0) {
            emitted++;
        } else {
            emit_failures++;
        }
        if (pulse_emit(fd, PULSE_EVT_CLIENT_EXIT, 0u, "done") == 0) {
            emitted++;
        } else {
            emit_failures++;
        }

        printf("  wake-ups  : %u\n", (unsigned)run.samples);
        printf("  jitter    : min %s  mean %s  max %s\n", lat_min, lat_mean, lat_max);
        printf("  misses    : %u of %u (jitter > %u us)\n",
               (unsigned)misses, (unsigned)run.samples, (unsigned)deadline_us);
        printf("  emitted   : %u record(s)%s\n",
               (unsigned)emitted,
               (emit_failures > 0u) ? ", some devctl() calls failed" : "");
    }

    close(fd);
    free(run.jitter_ns);

    printf("\nRESULT: %s\n",
           emit_failures == 0u && run.samples == iterations
               ? "OK -- jitter measured and reported to /dev/pulse"
               : "FAILED -- see the lines above");
    return (emit_failures == 0u && run.samples == iterations) ? EXIT_SUCCESS
                                                              : EXIT_FAILURE;
}
