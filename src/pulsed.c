/*
 * src/pulsed.c -- QNX-Pulse: /dev/pulse resource manager and /proc inspector.
 *
 * Phase 2 of QNX-Pulse. This binary has three jobs:
 *
 *   1. Own a custom resource manager at /dev/pulse. Clients submit telemetry
 *      with devctl(fd, DCMD_PULSE_EMIT, &event, sizeof event, NULL); anyone can
 *      see the current picture with `cat /dev/pulse`, which runs the io_read
 *      handler below and prints a human-readable summary.
 *
 *   2. Inspect the live system. /proc/<pid>/as is opened read-only for every
 *      numeric /proc entry, then:
 *        DCMD_PROC_INFO       -> procfs_info    (per-process thread count)
 *        DCMD_PROC_TIDSTATUS  -> procfs_status  (per-thread priority + policy)
 *      The walk stops when the process manager returns ESRCH, i.e. when there
 *      is no thread with a higher TID than the one just described. Process
 *      names come from /proc/<pid>/cmdline; thread states stay raw because
 *      procfs_status.state is a bitmask, not an enum.
 *
 *   3. Serve the cockpit on 0.0.0.0:8080 (BSD sockets, -lsocket). The UI is
 *      compiled into this binary from web/index.html, never read from disk:
 *        GET  /               web/index.html, straight out of PULSE_UI_HTML
 *        GET  /api/snapshot   one JSON document incl. a fresh /proc scan
 *        GET  /api/events     text/event-stream, a JSON frame every 250 ms
 *        POST /api/stress     spawn pulse_stress (normal|burst|inversion|crash)
 *      The resmgr loop and the HTTP threads never race: every shared counter is
 *      read through g_lock (pulse_view_capture, pulse_recent_copy, and the
 *      cached /proc census).
 *
 *   4. Attribute client deaths (Phase 2b). Every open of /dev/pulse gets an
 *      extended OCB (pulse_client_ocb_t) holding ctp->info.pid and
 *      ctp->info.scoid, i.e. exactly which process owns that connection. When
 *      the client goes away - close(), exit(), or `slay` - the kernel destroys
 *      the connection and the resource-manager library runs the close_ocb
 *      callout for that OCB (QNX 8.0 Programmer's Guide, "Detecting client
 *      termination"). A client that streamed telemetry but never sent
 *      PULSE_EVT_CLIENT_EXIT is then booked as a crash: a synthesized
 *      client_exit record carrying the dead pid and a ClockCycles() timestamp,
 *      counted in client_crash, and visible in `cat /dev/pulse`, /api/snapshot
 *      and the SSE stream. QNX calls the client-side mirror of that event
 *      _PULSE_CODE_COIDDEATH (delivered to a client whose server connection
 *      died, with the coid as the pulse value); the server side is the
 *      disconnect the resmgr library turns into close_ocb, which is the hook
 *      this file installs.
 *
 * Modes:
 *   pulsed               attach /dev/pulse, serve, and start the cockpit
 *   pulsed --port N      cockpit port (default 8080; 8000 is qconn's)
 *   pulsed --no-http     attach /dev/pulse only, bind no socket
 *   pulsed --once        attach, prove the namespace entry, inspect /proc, exit
 *   pulsed --self-test   no attach: /proc walk, ClockCycles/qtime math, a real
 *                        pulse round trip (ChannelCreate + ConnectAttach +
 *                        MsgDeliverEvent + MsgReceivePulse), then exit 0/1
 *
 * Build (QNX cross-compile only):
 *   source scripts/verify-env.sh
 *   make                    # -> build/pulsed (embeds web/index.html)
 *
 * Run (QEMU guest, as root):
 *   /data/home/root/pulsed --self-test
 *   /data/home/root/pulsed --once          # then: ls -l /dev/pulse
 *   /data/home/root/pulsed &               # then: cat /dev/pulse
 *   # and on the host, with hostfwd=tcp::8080-:8080 (scripts/run-qemu.*):
 *   #   http://127.0.0.1:8080/
 *
 * UNVERIFIED until it is actually run on QNX SDP 8.0: this file is cross-
 * compiled by qcc, never by a host toolchain (see the #error below).
 */

#ifndef _QNX_SOURCE
#define _QNX_SOURCE 1 /* QNX POSIX extensions, before any system header */
#endif

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* Fail fast if this is ever compiled by a host toolchain: a glibc binary is
 * not evidence of a QNX build, and none of the headers below would be right. */
#ifndef __QNX__
#error "pulsed must be cross-compiled for QNX Neutrino 8.0 (qcc -Vgcc_ntox86_64)."
#endif

/* QNX 8.0 include order is load-bearing, not style.
 *
 * <sys/iofunc.h> is what declares the OCB type:
 *     typedef struct _iofunc_ocb { ... off_t offset; ... } iofunc_ocb_t;
 * <sys/dispatch.h> pulls in <sys/resmgr.h>, which declares every handler in
 * resmgr_io_funcs_t with an OCB argument:
 *     int (*read)(resmgr_context_t *, io_read_t *, RESMGR_OCB_T *);
 *     int (*devctl)(resmgr_context_t *, io_devctl_t *, RESMGR_OCB_T *);
 * so resmgr.h has to see the OCB type already declared. Including the
 * dispatch/resmgr pair first (or pinning RESMGR_OCB_T before iofunc.h) makes
 * qcc 8.0 report:
 *   error: unknown type name 'iofunc_ocb_t'
 *   error: 'resmgr_io_funcs_t' has no member named 'read'   (also 'devctl')
 * -- one root cause: every member typed with RESMGR_OCB_T is discarded once
 * that type fails to parse. The QNX SDP 8.0 C Library Reference states the
 * rule for resmgr_io_funcs_t directly:
 *   "In order to correctly define RESMGR_OCB_T, #include <sys/iofunc.h>
 *    before <sys/resmgr.h>."
 */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <spawn.h>
#include <sys/iofunc.h>
#include <sys/socket.h>
#include <sys/time.h>

/* Pin the hooks only now that iofunc_ocb_t exists (guarded, so a header that
 * already chose a different OCB type keeps it). Defining them any earlier is
 * exactly what produced "unknown type name 'iofunc_ocb_t'". */
#ifndef IOFUNC_OCB_T
#define IOFUNC_OCB_T iofunc_ocb_t
#endif
#ifndef RESMGR_OCB_T
#define RESMGR_OCB_T iofunc_ocb_t
#endif

#include <sys/dispatch.h> /* -> <sys/resmgr.h>, now with RESMGR_OCB_T known */
#include <sys/neutrino.h>
#include <sys/procfs.h>
#include <sys/stat.h>
#include <sys/syspage.h>
#include <sys/uio.h> /* SETIOV */

#include "pulse_protocol.h"
#include "pulse_ui_asset.h" /* generated from web/index.html at build time */

#define PULSE_RECENT_MAX    64   /* events in the ring served to the UI */
#define PULSE_TOP_MAX       12   /* busiest threads listed by /api/snapshot */
#define PULSE_CLIENT_MAX    8    /* distinct pids tracked */
#define PULSE_THREAD_GUARD  1024 /* hard cap on the per-process TID walk */
#define PULSE_TEXT_MAX      8192 /* `cat /dev/pulse` render buffer */
#define PULSE_CENSUS_MIN_MS 250  /* minimum gap between cached /proc walks */
#define PULSE_SELFTEST_CODE (_PULSE_CODE_MINAVAIL + 1)

/* Embedded HTTP/SSE cockpit. */
#define PULSE_HTTP_DEFAULT_PORT 8080
#define PULSE_HTTP_BACKLOG      8
#define PULSE_HTTP_REQUEST_MAX  2048
#define PULSE_HTTP_JSON_MAX     24576
#define PULSE_SSE_INTERVAL_MS   250

/* --------------------------------------------------------------------------
 * State
 *
 * Two kinds of reader touch this state: the resmgr dispatch thread (io_read,
 * io_devctl -> pulse_accept_event) and one detached thread per HTTP client.
 * Every field below is therefore guarded by g_lock, and no helper here may be
 * called with the lock already held. The slow part of a census (opendir, the
 * DCMD_PROC_* walk) deliberately runs outside the lock and the result is then
 * published in one assignment.
 * ------------------------------------------------------------------------ */

typedef struct pulse_proc_snapshot {
    uint32_t processes;
    uint32_t threads;
    uint32_t threads_fifo;
    uint32_t threads_rr;
    uint32_t threads_other;
    uint32_t highest_priority;
} pulse_proc_snapshot_t;

/* One /proc thread row, as the cockpit table renders it. */
typedef struct pulse_thread_row {
    int32_t  pid;
    int32_t  tid;
    uint32_t priority;      /* procfs_status.priority */
    uint32_t real_priority; /* procfs_status.real_priority */
    uint32_t policy;        /* SCHED_* as returned by the process manager */
    uint32_t state;         /* raw procfs_status.state bitmask */
    char     name[24];      /* basename of /proc/<pid>/cmdline */
} pulse_thread_row_t;

/* One complete /proc pass: counters plus the busiest threads it found. */
typedef struct pulse_census {
    pulse_proc_snapshot_t counts;
    pulse_thread_row_t    top[PULSE_TOP_MAX];
    uint32_t              top_count;
    uint64_t              scanned_cycles;
    int                   valid;
} pulse_census_t;

/* One open of /dev/pulse (Phase 2b). The iofunc OCB must stay the first member:
 * iofunc_close_ocb_default() and every io_funcs handler receive a RESMGR_OCB_T *
 * that is really this struct, and the library frees it through the mount's
 * ocb_free callout. The pid/scoid pair is what lets the close callout name the
 * process whose connection the kernel just destroyed. */
typedef struct pulse_client_ocb {
    iofunc_ocb_t ocb;           /* first member: the framework casts to this */
    int32_t      pid;           /* ctp->info.pid of the client process */
    int32_t      tid;           /* ctp->info.tid at open */
    int32_t      scoid;         /* ctp->info.scoid: this connection */
    uint64_t     opened_cycles; /* ClockCycles() at open */
    uint64_t     last_cycles;   /* last message or accepted record */
    uint64_t     events;        /* DCMD_PULSE_EMIT records accepted */
    int          clean_exit;    /* client sent PULSE_EVT_CLIENT_EXIT */
} pulse_client_ocb_t;

typedef struct pulse_server {
    uint64_t cycles_per_sec;
    uint64_t started_cycles;
    uint64_t events_total;
    uint64_t event_count[PULSE_EVT_MAX + 1];
    pulse_latency_acc_t latency; /* min/max/sum/count of reported latencies */
    uint32_t clients;
    int32_t client_pid[PULSE_CLIENT_MAX];
    pulse_event_t recent[PULSE_RECENT_MAX];
    uint64_t recent_seq[PULSE_RECENT_MAX]; /* monotonic id, lets the UI differ */
    uint32_t recent_head;                  /* next slot to write */
    uint32_t recent_count;                 /* valid entries, saturates */
    uint64_t event_seq;                    /* last seq handed to recent_seq */
    uint64_t client_crash;                 /* deaths attributed by close_ocb */
    int32_t  last_crash_pid;               /* pid of the last attributed death */
    uint64_t last_crash_cycles;            /* ClockCycles() when it was seen */
} pulse_server_t;

static pulse_server_t g_srv;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pulse_census_t g_census; /* last completed /proc pass, under g_lock */
static iofunc_attr_t g_attr;    /* the handle handed to resmgr_attach() */
static iofunc_funcs_t g_ocb_funcs; /* mount callouts: extended OCB alloc/free */
static iofunc_mount_t g_mount;
static int g_verbose;

/* io_read renders into this; it is only used by the dispatch thread, and
 * dispatch_handler() copies the reply before returning. */
static char g_text[PULSE_TEXT_MAX];

/* Embedded HTTP/SSE cockpit state (set once in main/pulse_serve, then read by
 * the HTTP threads; g_http_stop is only cleared on shutdown). */
static int g_http_enabled;
static int g_http_port = PULSE_HTTP_DEFAULT_PORT;
static int g_http_listen_fd = -1;
static volatile int g_http_stop;
static char g_stress_path[PATH_MAX];

/* --------------------------------------------------------------------------
 * Small helpers
 * ------------------------------------------------------------------------ */

static uint64_t pulse_now_cycles(void)
{
    return (uint64_t)ClockCycles();
}

static uint64_t pulse_cycles_per_sec(void)
{
    return (uint64_t)SYSPAGE_ENTRY(qtime)->cycles_per_sec;
}

/* Append to a bounded buffer without ever computing len - used < 0. */
static void pulse_appendf(char *buf, size_t len, size_t *used, const char *fmt, ...)
{
    va_list ap;
    int n;

    if (*used + 1u >= len) {
        return;
    }

    va_start(ap, fmt);
    n = vsnprintf(buf + *used, len - *used, fmt, ap);
    va_end(ap);

    if (n > 0) {
        size_t next = *used + (size_t)n;
        *used = (next < len) ? next : len - 1u;
    }
}

/* --------------------------------------------------------------------------
 * /proc inspection
 * ------------------------------------------------------------------------ */

/* Copy the basename of a process' argv[0] out of /proc/<pid>/cmdline.
 *
 * procfs_info carries no name, so the census takes one from the command line
 * the process was started with. Anything unreadable degrades to "pid <n>" so
 * the cockpit always has a row label instead of a blank cell. */
static void pulse_proc_name(int32_t pid, char *out, size_t len)
{
    char path[64];
    char buf[128];
    char base[64];
    char *slash;
    size_t i = 0;
    ssize_t n;
    int fd;

    if (len == 0u) {
        return;
    }
    out[0] = '\0';

    if (snprintf(path, sizeof path, "/proc/%d/cmdline", (int)pid) <= 0) {
        snprintf(out, len, "pid %d", (int)pid);
        return;
    }

    fd = open(path, O_RDONLY);
    if (fd == -1) {
        snprintf(out, len, "pid %d", (int)pid);
        return;
    }

    n = read(fd, buf, sizeof buf - 1u);
    close(fd);
    if (n <= 0) {
        snprintf(out, len, "pid %d", (int)pid);
        return;
    }
    buf[n] = '\0';

    /* argv[0] ends at the first NUL (or, defensively, space) in cmdline. */
    while (i + 1u < sizeof base && i < (size_t)n
           && buf[i] != '\0' && buf[i] != ' ') {
        base[i] = buf[i];
        i++;
    }
    base[i] = '\0';

    slash = strrchr(base, '/');
    snprintf(out, len, "%s", (slash != NULL && slash[1] != '\0') ? slash + 1 : base);
    if (out[0] == '\0') {
        snprintf(out, len, "pid %d", (int)pid);
    }
}

/* Keep the PULSE_TOP_MAX busiest threads, highest real priority first. The
 * list is tiny, so an insertion sort per row is cheaper than it looks and
 * keeps the ordering obvious. */
static void pulse_top_insert(pulse_census_t *census, const pulse_thread_row_t *row)
{
    uint32_t pos;

    if (census->top_count < PULSE_TOP_MAX) {
        census->top[census->top_count++] = *row;
    } else if (row->real_priority <= census->top[PULSE_TOP_MAX - 1u].real_priority) {
        return;
    } else {
        census->top[PULSE_TOP_MAX - 1u] = *row;
    }

    pos = census->top_count - 1u;
    while (pos > 0u
           && census->top[pos - 1u].real_priority < census->top[pos].real_priority) {
        pulse_thread_row_t swap = census->top[pos - 1u];
        census->top[pos - 1u] = census->top[pos];
        census->top[pos] = swap;
        pos--;
    }
}

/* Walk every thread of one process with DCMD_PROC_TIDSTATUS.
 *
 * The process manager answers for the requested tid, or for the next higher
 * thread ID when that thread is gone, and returns ESRCH once there is none
 * higher - so advancing by one past the tid actually described enumerates the
 * thread table even when TIDs are sparse. */
static void pulse_probe_threads(int fd, int32_t pid, const char *name,
                                pulse_census_t *census, uint32_t num_threads)
{
    procfs_status st;
    uint32_t probe = 1u;
    uint32_t guard = num_threads + 64u;

    if (guard > PULSE_THREAD_GUARD) {
        guard = PULSE_THREAD_GUARD;
    }

    while (guard-- > 0u) {
        memset(&st, 0, sizeof st);
        st.tid = probe; /* required input: the TID to describe */

        if (devctl(fd, DCMD_PROC_TIDSTATUS, &st, sizeof st, NULL) != EOK) {
            break; /* ESRCH: no thread at or above `probe` */
        }

        switch (st.policy) {
        case SCHED_FIFO:
            census->counts.threads_fifo++;
            break;
        case SCHED_RR:
            census->counts.threads_rr++;
            break;
        default:
            census->counts.threads_other++;
            break;
        }

        if ((uint32_t)st.real_priority > census->counts.highest_priority) {
            census->counts.highest_priority = (uint32_t)st.real_priority;
        }

        {
            pulse_thread_row_t row;

            memset(&row, 0, sizeof row);
            row.pid = pid;
            row.tid = (int32_t)st.tid;
            row.priority = (st.priority > 0) ? (uint32_t)st.priority : 0u;
            row.real_priority = (st.real_priority > 0) ? (uint32_t)st.real_priority : 0u;
            row.policy = (uint32_t)st.policy;
            row.state = (uint32_t)st.state;
            snprintf(row.name, sizeof row.name, "%s", name);
            pulse_top_insert(census, &row);
        }

        probe = (uint32_t)st.tid + 1u;
    }
}

/* One complete pass over the process manager: counts plus the top threads. */
static int pulse_scan_proc(pulse_census_t *census)
{
    DIR *dir;
    struct dirent *de;

    memset(census, 0, sizeof *census);

    dir = opendir("/proc");
    if (dir == NULL) {
        if (g_verbose) {
            fprintf(stderr, "pulsed: opendir(/proc): %s\n", strerror(errno));
        }
        return -1;
    }

    while ((de = readdir(dir)) != NULL) {
        char path[64];
        char name[24];
        procfs_info info;
        int32_t pid;
        int fd;
        int n;

        /* Only per-process directories: /proc/<pid> is all digits. */
        if (!isdigit((unsigned char)de->d_name[0])) {
            continue;
        }

        pid = (int32_t)strtol(de->d_name, NULL, 10);
        n = snprintf(path, sizeof path, "/proc/%s/as", de->d_name);
        if (n <= 0 || (size_t)n >= sizeof path) {
            continue;
        }

        fd = open(path, O_RDONLY);
        if (fd == -1) {
            continue; /* the process exited between readdir() and open() */
        }

        pulse_proc_name(pid, name, sizeof name);

        memset(&info, 0, sizeof info);
        if (devctl(fd, DCMD_PROC_INFO, &info, sizeof info, NULL) == EOK) {
            census->counts.processes++;
            census->counts.threads += (uint32_t)info.num_threads;
            pulse_probe_threads(fd, pid, name, census, (uint32_t)info.num_threads);
        }

        close(fd);
    }

    closedir(dir);

    census->scanned_cycles = pulse_now_cycles();
    census->valid = 1;
    return 0;
}

/* --------------------------------------------------------------------------
 * Telemetry accounting
 * ------------------------------------------------------------------------ */

static void pulse_note_client(int32_t pid)
{
    uint32_t i;

    for (i = 0; i < g_srv.clients && i < PULSE_CLIENT_MAX; i++) {
        if (g_srv.client_pid[i] == pid) {
            return;
        }
    }

    if (g_srv.clients < PULSE_CLIENT_MAX) {
        g_srv.client_pid[g_srv.clients] = pid;
    }
    g_srv.clients++; /* saturating at the tracked window is fine for a counter */
}

/* The aggregation itself is pure and host-tested (pulse_latency_note); this
 * wrapper only binds it to the server state, so the arithmetic proven by
 * `make test` is exactly the arithmetic the daemon runs. */
static void pulse_note_latency(uint64_t latency_ns)
{
    pulse_latency_note(&g_srv.latency, latency_ns);
}

/* Validate and take ownership of one submitted record. Returns an errno value.
 * `cocb` is the connection the record arrived on (NULL when the caller has no
 * OCB, e.g. --self-test): it is how a clean exit is remembered so the close
 * callout does not report the same client twice. */
static int pulse_accept_event(const void *data, size_t nbytes, pulse_client_ocb_t *cocb)
{
    pulse_event_t ev;

    if (data == NULL || nbytes < sizeof ev) {
        return EINVAL;
    }

    memcpy(&ev, data, sizeof ev);
    if (!pulse_event_valid(&ev)) {
        return EINVAL;
    }

    /* The label is a fixed-width field, not a string: never trust its tail. */
    pulse_label_terminate(ev.label, sizeof ev.label);

    /* Phase 2b bookkeeping: this connection is alive and streaming. If the
     * client says goodbye itself, its death is already accounted for. The OCB
     * is only ever touched by the dispatch thread, so no lock is needed. */
    if (cocb != NULL) {
        cocb->events++;
        cocb->last_cycles = pulse_now_cycles();
        if (ev.event_type == PULSE_EVT_CLIENT_EXIT) {
            cocb->clean_exit = 1;
        }
    }

    /* One lock region for the whole update: a JSON reader must never observe
     * events_total bumped without the matching ring slot. */
    pthread_mutex_lock(&g_lock);

    g_srv.events_total++;
    g_srv.event_count[ev.event_type]++;

    switch (ev.event_type) {
    case PULSE_EVT_IPC_LATENCY:
    case PULSE_EVT_DEADLINE_MISS:
    case PULSE_EVT_PRIO_INVERSION:
        pulse_note_latency(ev.latency_ns);
        break;
    default:
        break;
    }

    if (ev.pid > 0) {
        pulse_note_client(ev.pid);
    }

    g_srv.recent[g_srv.recent_head] = ev;
    g_srv.recent_seq[g_srv.recent_head] = ++g_srv.event_seq;
    g_srv.recent_head = pulse_ring_next(g_srv.recent_head, PULSE_RECENT_MAX);
    if (g_srv.recent_count < PULSE_RECENT_MAX) {
        g_srv.recent_count++;
    }

    pthread_mutex_unlock(&g_lock);

    if (g_verbose) {
        char lat[32];
        pulse_format_latency(lat, sizeof lat, ev.latency_ns);
        fprintf(stderr, "pulsed: %s pid=%d tid=%d prio=%u %s %s (%s)\n",
                pulse_event_type_name(ev.event_type), (int)ev.pid, (int)ev.tid,
                (unsigned)ev.priority, pulse_policy_name(ev.policy), lat, ev.label);
    }

    return EOK;
}

/* --------------------------------------------------------------------------
 * Client-death attribution (Phase 2b)
 *
 * QNX closes a dead client's connections for it: `slay pulse_stress` never runs
 * the client's close(fd). The kernel destroys the connection anyway, and the
 * resource-manager library answers that with the close_ocb callout for every
 * OCB attached to it - "the resource manager's io_close_dup() and
 * io_close_ocb() handlers, as well as the ocb_free() function, will be called
 * if a client is terminated for any reason" (QNX 8.0 Programmer's Guide,
 * "Detecting client termination"). That callout is this file's hook: the OCB
 * remembers ctp->info.pid, so the death is attributed to an exact process even
 * though the client never got to report anything.
 * ------------------------------------------------------------------------ */

/* Extended-OCB allocation. attr and the rest of iofunc_ocb_t are completed by
 * iofunc_ocb_attach() once the framework gets the pointer back. */
static IOFUNC_OCB_T *pulse_ocb_calloc(resmgr_context_t *ctp, IOFUNC_ATTR_T *attr)
{
    pulse_client_ocb_t *cocb = calloc(1, sizeof *cocb);

    if (cocb == NULL) {
        return NULL;
    }

    cocb->ocb.attr = attr;
    if (ctp != NULL) {
        cocb->pid = ctp->info.pid;
        cocb->tid = ctp->info.tid;
        cocb->scoid = ctp->info.scoid;
    }
    cocb->opened_cycles = pulse_now_cycles();
    cocb->last_cycles = cocb->opened_cycles;

    return &cocb->ocb;
}

/* Matched free. The extended OCB starts at offset 0, so the cast is exact. */
static void pulse_ocb_free(IOFUNC_OCB_T *ocb)
{
    free(ocb);
}

/* Refresh the identity from the message being handled. ctp->info.scoid is "a
 * unique server-side client process identifier, corresponding to a particular
 * process ID", which is why the pair is stored and not just the pid: a client
 * can reconnect, and a recycled pid must not inherit the old verdict. */
static void pulse_ocb_touch(resmgr_context_t *ctp, RESMGR_OCB_T *ocb)
{
    pulse_client_ocb_t *cocb = (pulse_client_ocb_t *)ocb;

    if (cocb == NULL) {
        return;
    }
    if (ctp != NULL) {
        if (ctp->info.pid > 0) {
            cocb->pid = ctp->info.pid;
        }
        if (ctp->info.scoid > 0) {
            cocb->scoid = ctp->info.scoid;
        }
    }
    cocb->last_cycles = pulse_now_cycles();
}

/* Book one connection that ended without a clean shutdown marker. A `cat
 * /dev/pulse` reader submits no telemetry, so it is not a crash: only a
 * connection that streamed at least one record and then vanished is attributed.
 * The record is a real pulse_event_t fed through pulse_accept_event(), so it
 * increments the client_exit counter, lands in the ring /api/events streams,
 * and shows up in `cat /dev/pulse` like any client-reported event. */
static void pulse_note_disconnect(const pulse_client_ocb_t *cocb, const char *label)
{
    pulse_event_t ev;
    uint64_t now;

    if (cocb == NULL || cocb->pid <= 0 || cocb->events == 0u || cocb->clean_exit) {
        return;
    }

    now = pulse_now_cycles();
    memset(&ev, 0, sizeof ev);
    ev.timestamp_cycles = now;
    ev.pid = cocb->pid;
    ev.priority = 0u;
    ev.policy = PULSE_POLICY_OTHER;
    ev.event_type = (uint16_t)PULSE_EVT_CLIENT_EXIT;
    snprintf(ev.label, sizeof ev.label, "%s", label);

    if (pulse_accept_event(&ev, sizeof ev, NULL) != EOK) {
        return;
    }

    pthread_mutex_lock(&g_lock);
    g_srv.client_crash++;
    g_srv.last_crash_pid = cocb->pid;
    g_srv.last_crash_cycles = now;
    pthread_mutex_unlock(&g_lock);

    if (g_verbose) {
        fprintf(stderr, "pulsed: %s attributed to pid %d (scoid %d, %llu event(s))\n",
                label, (int)cocb->pid, (int)cocb->scoid,
                (unsigned long long)cocb->events);
    }
}

/* The last reference to an OCB is gone: the client closed it, exited, or was
 * killed. ctp->rcvid is 0 and ctp->msg is not valid here, so the OCB is the
 * only witness of whose connection this was. */
static int pulse_io_close_ocb(resmgr_context_t *ctp, void *reserved, RESMGR_OCB_T *ocb)
{
    pulse_note_disconnect((const pulse_client_ocb_t *)ocb, "coiddeath");
    return iofunc_close_ocb_default(ctp, reserved, ocb);
}

/* A stable copy of the counters. Readers format or serialise from this, so the
 * lock is never held across a socket write or a printf. */
typedef struct pulse_view {
    uint64_t events_total;
    uint64_t event_count[PULSE_EVT_MAX + 1];
    uint64_t latency_count;
    uint64_t latency_min_ns;
    uint64_t latency_max_ns;
    uint64_t latency_sum_ns;
    uint32_t clients;
    uint64_t client_crash;
    int32_t  last_crash_pid;
    uint64_t last_crash_cycles;
    uint64_t uptime_ns;
} pulse_view_t;

static void pulse_view_capture(pulse_view_t *view)
{
    pthread_mutex_lock(&g_lock);
    view->events_total = g_srv.events_total;
    memcpy(view->event_count, g_srv.event_count, sizeof view->event_count);
    view->latency_count = g_srv.latency.count;
    view->latency_min_ns = g_srv.latency.min_ns;
    view->latency_max_ns = g_srv.latency.max_ns;
    view->latency_sum_ns = g_srv.latency.sum_ns;
    view->clients = g_srv.clients;
    view->client_crash = g_srv.client_crash;
    view->last_crash_pid = g_srv.last_crash_pid;
    view->last_crash_cycles = g_srv.last_crash_cycles;
    view->uptime_ns = pulse_cycles_to_ns(pulse_now_cycles() - g_srv.started_cycles,
                                        g_srv.cycles_per_sec);
    pthread_mutex_unlock(&g_lock);
}

/* Oldest first, so both the text summary and the JSON stream read naturally.
 * `seq` may be NULL when the caller does not need the event ids. */
static uint32_t pulse_recent_copy(pulse_event_t *dst, uint64_t *seq, uint32_t max)
{
    uint32_t count;
    uint32_t i;

    pthread_mutex_lock(&g_lock);
    count = (g_srv.recent_count < max) ? g_srv.recent_count : max;
    for (i = 0; i < count; i++) {
        uint32_t slot = (g_srv.recent_head + PULSE_RECENT_MAX - g_srv.recent_count + i)
                        % PULSE_RECENT_MAX;
        dst[i] = g_srv.recent[slot];
        if (seq != NULL) {
            seq[i] = g_srv.recent_seq[slot];
        }
    }
    pthread_mutex_unlock(&g_lock);
    return count;
}

/* Cached /proc census. A forced refresh walks the process manager every time
 * (/api/snapshot does, so the browser's Refresh is honest); an unforced one is
 * rate-limited to PULSE_CENSUS_MIN_MS, which is what the 250 ms SSE tick uses
 * so four clients cannot turn into a /proc flood. */
static void pulse_census_refresh(pulse_census_t *out, int force)
{
    uint64_t now = pulse_now_cycles();
    uint64_t min_gap = (g_srv.cycles_per_sec / 1000u) * PULSE_CENSUS_MIN_MS;

    pthread_mutex_lock(&g_lock);
    if (!force && g_census.valid && (now - g_census.scanned_cycles) < min_gap) {
        *out = g_census;
        pthread_mutex_unlock(&g_lock);
        return;
    }
    pthread_mutex_unlock(&g_lock);

    {
        pulse_census_t fresh;

        (void)pulse_scan_proc(&fresh); /* slow: opendir + devctl, outside the lock */

        pthread_mutex_lock(&g_lock);
        g_census = fresh;
        *out = g_census;
        pthread_mutex_unlock(&g_lock);
    }
}

static void pulse_fill_summary(pulse_summary_t *out)
{
    pulse_census_t census;
    pulse_view_t view;
    uint32_t i;

    pulse_census_refresh(&census, 1);
    pulse_view_capture(&view);

    memset(out, 0, sizeof *out);
    out->version = PULSE_PROTOCOL_VERSION;
    out->processes = census.counts.processes;
    out->threads = census.counts.threads;
    out->threads_fifo = census.counts.threads_fifo;
    out->threads_rr = census.counts.threads_rr;
    out->threads_other = census.counts.threads_other;
    out->highest_priority = census.counts.highest_priority;
    out->clients = view.clients;
    out->events_total = (uint32_t)view.events_total;
    out->latency_samples = (uint32_t)view.latency_count;
    out->latency_min_ns = view.latency_min_ns;
    out->latency_max_ns = view.latency_max_ns;
    out->latency_sum_ns = view.latency_sum_ns;
    out->uptime_ns = view.uptime_ns;

    for (i = 1; i <= PULSE_EVT_MAX; i++) {
        out->event_count[i] = (uint32_t)view.event_count[i];
    }
}

/* Render the summary a human can read with `cat /dev/pulse`. */
static void pulse_format_summary(char *buf, size_t len, size_t *used)
{
    pulse_census_t census;
    pulse_view_t view;
    pulse_event_t recent[PULSE_RECENT_MAX];
    uint32_t recent_count;
    uint64_t mean_ns = 0u;
    char lat_min[32];
    char lat_mean[32];
    char lat_max[32];
    uint32_t i;

    *used = 0;
    if (len == 0u) {
        return;
    }
    buf[0] = '\0';

    pulse_census_refresh(&census, 1);
    pulse_view_capture(&view);
    recent_count = pulse_recent_copy(recent, NULL, PULSE_RECENT_MAX);

    if (view.latency_count > 0u) {
        mean_ns = view.latency_sum_ns / view.latency_count;
    }

    pulse_format_latency(lat_min, sizeof lat_min, view.latency_min_ns);
    pulse_format_latency(lat_mean, sizeof lat_mean, mean_ns);
    pulse_format_latency(lat_max, sizeof lat_max, view.latency_max_ns);

    pulse_appendf(buf, len, used, "QNX-Pulse -- /dev/pulse telemetry\n");
    pulse_appendf(buf, len, used, "  device    : %s (pulsed pid %d)\n",
                  PULSE_DEV_PATH, (int)getpid());
    pulse_appendf(buf, len, used, "  uptime    : %llu.%09llu s  (ClockCycles @ %llu Hz)\n",
                  (unsigned long long)(view.uptime_ns / 1000000000ULL),
                  (unsigned long long)(view.uptime_ns % 1000000000ULL),
                  (unsigned long long)g_srv.cycles_per_sec);
    pulse_appendf(buf, len, used, "  cockpit   : %s\n",
                  g_http_enabled ? "listening on 0.0.0.0 (see the startup line)"
                                 : "disabled (--no-http)");
    pulse_appendf(buf, len, used,
                  "  /proc     : %u processes, %u threads "
                  "(fifo %u, rr %u, other %u, max prio %u)\n",
                  (unsigned)census.counts.processes, (unsigned)census.counts.threads,
                  (unsigned)census.counts.threads_fifo,
                  (unsigned)census.counts.threads_rr,
                  (unsigned)census.counts.threads_other,
                  (unsigned)census.counts.highest_priority);
    pulse_appendf(buf, len, used,
                  "  events    : %llu total (heartbeat %llu, ipc_latency %llu, "
                  "deadline_miss %llu, prio_inversion %llu, client_exit %llu)\n",
                  (unsigned long long)view.events_total,
                  (unsigned long long)view.event_count[PULSE_EVT_HEARTBEAT],
                  (unsigned long long)view.event_count[PULSE_EVT_IPC_LATENCY],
                  (unsigned long long)view.event_count[PULSE_EVT_DEADLINE_MISS],
                  (unsigned long long)view.event_count[PULSE_EVT_PRIO_INVERSION],
                  (unsigned long long)view.event_count[PULSE_EVT_CLIENT_EXIT]);
    pulse_appendf(buf, len, used, "  clients   : %u distinct pid\n", (unsigned)view.clients);

    if (view.client_crash > 0u) {
        char crash_age[32];
        uint64_t since = (view.last_crash_cycles > g_srv.started_cycles)
                             ? view.last_crash_cycles - g_srv.started_cycles
                             : 0u;

        pulse_format_latency(crash_age, sizeof crash_age,
                             pulse_cycles_to_ns(since, g_srv.cycles_per_sec));
        pulse_appendf(buf, len, used,
                      "  coiddeath : %llu crash(es) attributed, last pid %d %s after start\n",
                      (unsigned long long)view.client_crash,
                      (int)view.last_crash_pid, crash_age);
    } else {
        pulse_appendf(buf, len, used, "  coiddeath : none attributed\n");
    }
    pulse_appendf(buf, len, used, "  latency   : min %s  mean %s  max %s  (%llu samples)\n",
                  lat_min, lat_mean, lat_max,
                  (unsigned long long)view.latency_count);

    if (recent_count == 0u) {
        pulse_appendf(buf, len, used, "  recent    : none yet\n");
        return;
    }

    pulse_appendf(buf, len, used, "  recent    : (oldest first)\n");
    for (i = 0; i < recent_count; i++) {
        const pulse_event_t *ev = &recent[i];
        char lat[32];

        pulse_format_latency(lat, sizeof lat, ev->latency_ns);
        pulse_appendf(buf, len, used,
                      "    pid %-6d tid %-4d prio %-3u %-5s %-14s %10s  \"%s\"\n",
                      (int)ev->pid, (int)ev->tid, (unsigned)ev->priority,
                      pulse_policy_name(ev->policy),
                      pulse_event_type_name(ev->event_type), lat, ev->label);
    }
}

/* --------------------------------------------------------------------------
 * Resource manager handlers
 * ------------------------------------------------------------------------ */

static int pulse_io_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb)
{
    /* The dispatch layer hands back whatever RESMGR_OCB_T is; the explicit
     * cast keeps this correct even if a future build forgets the define. */
    iofunc_ocb_t *iocb = (iofunc_ocb_t *)ocb;
    size_t used = 0;
    size_t off;
    size_t nbytes;
    int status;

    if ((status = iofunc_read_verify(ctp, msg, ocb, NULL)) != EOK) {
        return status;
    }

    /* Pulses and other extended types are not part of this interface. */
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) {
        return ENOSYS;
    }

    pulse_ocb_touch(ctp, ocb);

    pulse_format_summary(g_text, sizeof g_text, &used);
    off = (iocb->offset > 0) ? (size_t)iocb->offset : 0u;

    if (off >= used) {
        _IO_SET_READ_NBYTES(ctp, 0);
        return _RESMGR_NPARTS(0);
    }

    nbytes = used - off;
    if (nbytes > (size_t)msg->i.nbytes) {
        nbytes = (size_t)msg->i.nbytes;
    }
    if (nbytes == 0u) {
        _IO_SET_READ_NBYTES(ctp, 0);
        return _RESMGR_NPARTS(0);
    }

    SETIOV(ctp->iov, g_text + off, nbytes);
    _IO_SET_READ_NBYTES(ctp, (int)nbytes);
    iocb->offset += (off_t)nbytes;

    return _RESMGR_NPARTS(1);
}

static int pulse_io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb)
{
    iofunc_ocb_t *iocb = (iofunc_ocb_t *)ocb; /* see pulse_io_read() */
    int status;

    /* Let iofunc handle the standard DCMD_ALL_* commands; it returns
     * _RESMGR_DEFAULT for anything that belongs to us. */
    if ((status = iofunc_devctl_default(ctp, msg, iocb)) != _RESMGR_DEFAULT) {
        return status;
    }

    switch (msg->i.dcmd) {
    case DCMD_PULSE_EMIT:
        pulse_ocb_touch(ctp, ocb);
        status = pulse_accept_event(_DEVCTL_DATA(msg->i), msg->i.nbytes,
                                    (pulse_client_ocb_t *)ocb);
        break;

    case DCMD_PULSE_SNAPSHOT:
        if (msg->i.nbytes < sizeof(pulse_summary_t)) {
            status = EINVAL; /* never truncate counters silently */
            break;
        }

        /* Clear the reply header first, then write the payload right behind it:
         * the reply buffer is ctp->msg, which stays alive until MsgReply(). */
        memset(&msg->o, 0, sizeof msg->o);
        msg->o.ret_val = EOK;
        msg->o.nbytes = (uint32_t)sizeof(pulse_summary_t);
        pulse_fill_summary((pulse_summary_t *)_DEVCTL_DATA(msg->o));
        return _RESMGR_PTR(ctp, &msg->o, sizeof msg->o + sizeof(pulse_summary_t));

    default:
        status = ENOTTY; /* unknown device command */
        break;
    }

    memset(&msg->o, 0, sizeof msg->o);
    msg->o.ret_val = status;
    return _RESMGR_PTR(ctp, &msg->o, sizeof msg->o);
}

/* --------------------------------------------------------------------------
 * Embedded HTTP/SSE cockpit
 *
 * One accept thread plus one detached thread per connection. Every route reads
 * the shared telemetry through g_lock (pulse_view_capture / pulse_recent_copy /
 * pulse_census_refresh) and never formats while holding it, so a slow browser
 * cannot stall the resmgr dispatch loop and the two never race.
 *
 * Every response is one HTTP/1.1 frame: "HTTP/1.1 <status> <reason>\r\n", then
 * CRLF-terminated headers, then a blank line, then a body whose length matches
 * Content-Length. Head and body are queued in a single write and the socket is
 * closed gracefully, so a client never receives a body without the status line
 * that makes it HTTP.
 * ------------------------------------------------------------------------ */

static const char *pulse_sched_name(uint32_t policy)
{
    switch ((int)policy) {
    case SCHED_FIFO: return "fifo";
    case SCHED_RR:   return "rr";
    default:         return "other";
    }
}

/* Queue every byte of one write on `fd`. A blocking socket normally takes the
 * whole buffer in a single send(), but io-sock may accept a short count - or
 * report a transient ENOBUFS while the peer window is closed - so a short write
 * is never treated as an error: the loop only gives up after ~1 s without
 * progress, and only an EPIPE/ECONNRESET ends it immediately. */
static int pulse_http_send_all(int fd, const char *data, size_t len)
{
    size_t sent = 0u;
    int stalls = 0;

    while (sent < len) {
        ssize_t n = send(fd, data + sent, len - sent, 0);

        if (n > 0) {
            sent += (size_t)n;
            stalls = 0;
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n == 0
            || (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOBUFS))) {
            if (stalls++ < 1000) {
                delay(1); /* transient: wait for the peer to drain */
                continue;
            }
        }
        return -1; /* EPIPE/ECONNRESET: the browser went away */
    }
    return 0;
}

/* RFC 7231 IMF-fixdate from tm fields, never strftime, so the cockpit cannot
 * emit a locale-specific (or non-ASCII) date. */
static void pulse_http_date(char *out, size_t len)
{
    static const char *const weekdays[7] = {
        "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"
    };
    static const char *const months[12] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };
    time_t now = time(NULL);
    struct tm tmv;

    memset(&tmv, 0, sizeof tmv);
    if (now == (time_t)-1 || gmtime_r(&now, &tmv) == NULL
        || tmv.tm_wday < 0 || tmv.tm_wday > 6
        || tmv.tm_mon < 0 || tmv.tm_mon > 11) {
        snprintf(out, len, "%s", "Thu, 01 Jan 1970 00:00:00 GMT");
        return;
    }

    snprintf(out, len, "%s, %02d %s %04d %02d:%02d:%02d GMT",
             weekdays[tmv.tm_wday], tmv.tm_mday, months[tmv.tm_mon],
             tmv.tm_year + 1900, tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
}

/* Head and body leave in ONE write. That is what keeps the response framing
 * valid no matter what the stack does with small segments: a client that is
 * handed the body without its status line reports exactly
 * "Received HTTP/0.9 when not allowed" (curl) or ERR_INVALID_HTTP_RESPONSE
 * (Chrome). Only an allocation failure falls back to two writes. */
static int pulse_http_send_response(int fd, const char *head, size_t head_len,
                                    const char *body, size_t body_len)
{
    char *frame;
    int rc;

    if (body_len == 0u) {
        return pulse_http_send_all(fd, head, head_len);
    }

    frame = (char *)malloc(head_len + body_len);
    if (frame == NULL) {
        if (pulse_http_send_all(fd, head, head_len) != 0) {
            return -1;
        }
        return pulse_http_send_all(fd, body, body_len);
    }

    memcpy(frame, head, head_len);
    memcpy(frame + head_len, body, body_len);
    rc = pulse_http_send_all(fd, frame, head_len + body_len);
    free(frame);
    return rc;
}

/* status line + CRLF headers + CRLF + body. `extra`, when not NULL, is pasted
 * verbatim into the header block and must end in CRLF (e.g. "Allow: GET\r\n"). */
static int pulse_http_send_body(int fd, int status, const char *reason,
                                const char *content_type, const char *extra,
                                const char *body, size_t len)
{
    char head[512];
    char date[40];
    int n;

    pulse_http_date(date, sizeof date);

    n = snprintf(head, sizeof head,
                 "HTTP/1.1 %d %s\r\n"
                 "Server: QNX-Pulse\r\n"
                 "Date: %s\r\n"
                 "Content-Type: %s\r\n"
                 "Content-Length: %llu\r\n"
                 "%s"
                 "Cache-Control: no-store\r\n"
                 "Connection: close\r\n"
                 "\r\n",
                 status, reason, date, content_type,
                 (unsigned long long)len, (extra != NULL) ? extra : "");
    if (n <= 0 || (size_t)n >= sizeof head) {
        return -1;
    }
    return pulse_http_send_response(fd, head, (size_t)n, body, len);
}

typedef struct pulse_http_request {
    char method[8];
    char path[256];
    char query[256];
} pulse_http_request_t;

/* Read just the request line and headers: every route here ignores bodies. */
static int pulse_http_read_request(int fd, pulse_http_request_t *req)
{
    char buf[PULSE_HTTP_REQUEST_MAX];
    size_t used = 0u;
    char *line_end;
    char *first_space;
    char *second_space;
    char *question;

    memset(req, 0, sizeof *req);
    buf[0] = '\0';

    while (used + 1u < sizeof buf) {
        ssize_t n = recv(fd, buf + used, sizeof buf - 1u - used, 0);

        if (n == 0) {
            break; /* client closed the sending side */
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        used += (size_t)n;
        buf[used] = '\0';
        if (strstr(buf, "\r\n\r\n") != NULL || strstr(buf, "\n\n") != NULL) {
            break;
        }
    }
    buf[used] = '\0';

    line_end = strstr(buf, "\r\n");
    if (line_end == NULL) {
        line_end = strchr(buf, '\n');
    }
    if (line_end == NULL) {
        return -1;
    }
    *line_end = '\0';

    first_space = strchr(buf, ' ');
    if (first_space == NULL) {
        return -1;
    }
    *first_space = '\0';
    second_space = strchr(first_space + 1, ' ');
    if (second_space != NULL) {
        *second_space = '\0';
    }

    snprintf(req->method, sizeof req->method, "%s", buf);
    snprintf(req->path, sizeof req->path, "%s", first_space + 1);

    question = strchr(req->path, '?');
    if (question != NULL) {
        *question = '\0';
        snprintf(req->query, sizeof req->query, "%s", question + 1);
    }
    return 0;
}

/* ?key=value out of a query string. Values are used as single argv tokens, so
 * a caller can never smuggle a second option in through one parameter. */
/* ---- bounded JSON writer ------------------------------------------------ */

typedef struct pulse_json {
    char  *buf;
    size_t len;
    size_t used;
    int    overflow;
} pulse_json_t;

static void pulse_json_init(pulse_json_t *json, char *buf, size_t len)
{
    json->buf = buf;
    json->len = len;
    json->used = 0u;
    json->overflow = 0;
    if (len > 0u) {
        buf[0] = '\0';
    }
}

static void pulse_json_add(pulse_json_t *json, const char *fmt, ...)
{
    va_list ap;
    int n;

    if (json->overflow || json->used + 1u >= json->len) {
        json->overflow = 1;
        return;
    }

    va_start(ap, fmt);
    n = vsnprintf(json->buf + json->used, json->len - json->used, fmt, ap);
    va_end(ap);

    if (n < 0) {
        json->overflow = 1;
        return;
    }
    if ((size_t)n >= json->len - json->used) {
        json->used = json->len - 1u;
        json->overflow = 1;
        return;
    }
    json->used += (size_t)n;
}

/* Event labels are free-form client input, so they are escaped, never pasted. */
static void pulse_json_add_string(pulse_json_t *json, const char *text)
{
    char escaped[PULSE_LABEL_MAX * 6u + 1u];

    if (text == NULL) {
        text = "";
    }

    /* The escaping rules are pure and host-tested (pulse_json_escape). */
    pulse_json_escape(escaped, sizeof escaped, text);

    pulse_json_add(json, "\"%s\"", escaped);
}

/* The whole cockpit document. force_scan=1 re-walks /proc (GET /api/snapshot),
 * force_scan=0 uses the 250 ms cache (the SSE tick). */
static void pulse_json_snapshot(char *buf, size_t len, int force_scan, size_t *out_len)
{
    pulse_json_t json;
    pulse_view_t view;
    pulse_census_t census;
    pulse_event_t recent[PULSE_RECENT_MAX];
    uint64_t seq[PULSE_RECENT_MAX];
    uint32_t recent_count;
    uint64_t mean_ns = 0u;
    uint32_t i;

    pulse_census_refresh(&census, force_scan);
    pulse_view_capture(&view);
    recent_count = pulse_recent_copy(recent, seq, PULSE_RECENT_MAX);

    if (view.latency_count > 0u) {
        mean_ns = view.latency_sum_ns / view.latency_count;
    }

    pulse_json_init(&json, buf, len);

    pulse_json_add(&json,
                   "{\"server\":\"QNX-Pulse\",\"protocol\":%u,\"pid\":%d,\"port\":%d,"
                   "\"clock_hz\":%llu,\"uptime_ns\":%llu,\"events_total\":%llu,"
                   "\"clients\":%u,",
                   (unsigned)PULSE_PROTOCOL_VERSION, (int)getpid(),
                   g_http_enabled ? g_http_port : 0,
                   (unsigned long long)g_srv.cycles_per_sec,
                   (unsigned long long)view.uptime_ns,
                   (unsigned long long)view.events_total,
                   (unsigned)view.clients);

    pulse_json_add(&json,
                   "\"proc\":{\"processes\":%u,\"threads\":%u,\"fifo\":%u,"
                   "\"rr\":%u,\"other\":%u,\"highest_priority\":%u},",
                   (unsigned)census.counts.processes,
                   (unsigned)census.counts.threads,
                   (unsigned)census.counts.threads_fifo,
                   (unsigned)census.counts.threads_rr,
                   (unsigned)census.counts.threads_other,
                   (unsigned)census.counts.highest_priority);

    pulse_json_add(&json,
                   "\"latency\":{\"min_ns\":%llu,\"mean_ns\":%llu,\"max_ns\":%llu,"
                   "\"samples\":%llu},",
                   (unsigned long long)view.latency_min_ns,
                   (unsigned long long)mean_ns,
                   (unsigned long long)view.latency_max_ns,
                   (unsigned long long)view.latency_count);

    pulse_json_add(&json,
                   "\"events\":{\"heartbeat\":%llu,\"ipc_latency\":%llu,"
                   "\"deadline_miss\":%llu,\"prio_inversion\":%llu,"
                   "\"client_exit\":%llu,\"client_crash\":%llu},",
                   (unsigned long long)view.event_count[PULSE_EVT_HEARTBEAT],
                   (unsigned long long)view.event_count[PULSE_EVT_IPC_LATENCY],
                   (unsigned long long)view.event_count[PULSE_EVT_DEADLINE_MISS],
                   (unsigned long long)view.event_count[PULSE_EVT_PRIO_INVERSION],
                   (unsigned long long)view.event_count[PULSE_EVT_CLIENT_EXIT],
                   (unsigned long long)view.client_crash);

    /* Phase 2b: who the kernel said died, and when it said so. */
    pulse_json_add(&json,
                   "\"attribution\":{\"last_crash_pid\":%d,\"last_crash_cycles\":%llu},",
                   (int)view.last_crash_pid,
                   (unsigned long long)view.last_crash_cycles);

    pulse_json_add(&json, "\"top\":[");
    for (i = 0; i < census.top_count; i++) {
        const pulse_thread_row_t *row = &census.top[i];

        pulse_json_add(&json, "%s{\"pid\":%d,\"tid\":%d,\"name\":",
                       (i == 0u) ? "" : ",", (int)row->pid, (int)row->tid);
        pulse_json_add_string(&json, row->name);
        pulse_json_add(&json,
                       ",\"priority\":%u,\"real_priority\":%u,\"policy\":\"%s\","
                       "\"state\":%u}",
                       (unsigned)row->priority, (unsigned)row->real_priority,
                       pulse_sched_name(row->policy), (unsigned)row->state);
    }

    pulse_json_add(&json, "],\"recent\":[");
    for (i = 0; i < recent_count; i++) {
        const pulse_event_t *ev = &recent[i];

        pulse_json_add(&json,
                       "%s{\"seq\":%llu,\"type\":\"%s\",\"id\":%u,\"pid\":%d,"
                       "\"tid\":%d,\"priority\":%u,\"policy\":\"%s\","
                       "\"latency_ns\":%llu,\"cycles\":%llu,\"label\":",
                       (i == 0u) ? "" : ",",
                       (unsigned long long)seq[i],
                       pulse_event_type_name(ev->event_type),
                       (unsigned)ev->event_type,
                       (int)ev->pid, (int)ev->tid, (unsigned)ev->priority,
                       pulse_policy_name(ev->policy),
                       (unsigned long long)ev->latency_ns,
                       (unsigned long long)ev->timestamp_cycles);
        pulse_json_add_string(&json, ev->label);
        pulse_json_add(&json, "}");
    }
    pulse_json_add(&json, "]}");

    if (json.overflow) {
        /* Never hand a browser half a document: say so in valid JSON. */
        snprintf(buf, len,
                 "{\"error\":\"snapshot overflow\",\"events_total\":%llu}",
                 (unsigned long long)view.events_total);
        *out_len = strlen(buf);
        return;
    }
    *out_len = json.used;
}

/* ---- routes ------------------------------------------------------------- */

static void pulse_http_snapshot(int fd, int force_scan)
{
    char *body = (char *)malloc(PULSE_HTTP_JSON_MAX);
    size_t len = 0u;

    if (body == NULL) {
        static const char oom[] = "{\"error\":\"out of memory\"}";
        (void)pulse_http_send_body(fd, 503, "Service Unavailable", "application/json",
                                   NULL, oom, sizeof oom - 1u);
        return;
    }

    pulse_json_snapshot(body, PULSE_HTTP_JSON_MAX, force_scan, &len);
    (void)pulse_http_send_body(fd, 200, "OK", "application/json", NULL, body, len);
    free(body);
}

/* text/event-stream. The loop ends when send() fails, i.e. the moment the
 * browser navigates away; SIGPIPE is ignored so that is a normal return. */
static void pulse_http_events(int fd)
{
    char head[320];
    char date[40];
    char *body;
    int n;

    /* No Content-Length: an event stream is close-delimited, which is legal
     * HTTP/1.1 because Connection: close says so. Header lines are CRLF; the
     * event-stream payload that follows uses LF, as that format requires. */
    pulse_http_date(date, sizeof date);
    n = snprintf(head, sizeof head,
                 "HTTP/1.1 200 OK\r\n"
                 "Server: QNX-Pulse\r\n"
                 "Date: %s\r\n"
                 "Content-Type: text/event-stream; charset=utf-8\r\n"
                 "Cache-Control: no-store\r\n"
                 "Connection: close\r\n"
                 "X-Accel-Buffering: no\r\n"
                 "\r\n",
                 date);
    if (n <= 0 || (size_t)n >= sizeof head) {
        return;
    }
    if (pulse_http_send_all(fd, head, (size_t)n) != 0
        || pulse_http_send_all(fd, "retry: 1000\n\n",
                               sizeof "retry: 1000\n\n" - 1u) != 0) {
        return;
    }

    body = (char *)malloc(PULSE_HTTP_JSON_MAX);
    if (body == NULL) {
        return;
    }

    while (!g_http_stop) {
        size_t len = 0u;

        pulse_json_snapshot(body, PULSE_HTTP_JSON_MAX, 0, &len);
        if (pulse_http_send_all(fd, "data: ", 6u) != 0
            || pulse_http_send_all(fd, body, len) != 0
            || pulse_http_send_all(fd, "\n\n", 2u) != 0) {
            break;
        }
        delay(PULSE_SSE_INTERVAL_MS);
    }

    free(body);
}

/* POST /api/stress?mode=normal|burst|inversion|crash[&iterations=N]
 * [&period_us=N][&priority=N] -- spawn the sibling pulse_stress so the browser
 * can drive real SCHED_FIFO workload inside the guest, or (mode=crash) kill a
 * client mid-stream so Phase 2b attribution has something to report. */
static void pulse_http_stress(int fd, const pulse_http_request_t *req)
{
    static char *const child_env[] = { (char *)"PATH=/usr/bin:/bin", NULL };
    const char *argv[10];
    posix_spawn_file_actions_t actions;
    char mode[16];
    char iterations[24];
    char period[24];
    char priority[24];
    char body[768];
    pulse_json_t json;
    pid_t pid = -1;
    int argc = 0;
    int rc;
    int status;

    if (pulse_query_value(req->query, "mode", mode, sizeof mode) != 0) {
        snprintf(mode, sizeof mode, "normal");
    }
    if (strcmp(mode, "normal") != 0 && strcmp(mode, "burst") != 0
        && strcmp(mode, "inversion") != 0 && strcmp(mode, "crash") != 0) {
        pulse_json_init(&json, body, sizeof body);
        pulse_json_add(&json, "{\"started\":false,\"error\":");
        pulse_json_add_string(&json, "mode must be normal, burst, inversion or crash");
        pulse_json_add(&json, "}");
        (void)pulse_http_send_body(fd, 400, "Bad Request", "application/json",
                                   NULL, body, json.used);
        return;
    }

    if (g_stress_path[0] == '\0') {
        pulse_json_init(&json, body, sizeof body);
        pulse_json_add(&json, "{\"started\":false,\"error\":");
        pulse_json_add_string(&json, "pulse_stress path is unresolved");
        pulse_json_add(&json, "}");
        (void)pulse_http_send_body(fd, 500, "Internal Server Error", "application/json",
                                   NULL, body, json.used);
        return;
    }

    argv[argc++] = g_stress_path;
    argv[argc++] = "--mode";
    argv[argc++] = mode;
    if (pulse_query_value(req->query, "iterations", iterations, sizeof iterations) == 0) {
        argv[argc++] = "--iterations";
        argv[argc++] = iterations;
    }
    if (pulse_query_value(req->query, "period_us", period, sizeof period) == 0) {
        argv[argc++] = "--period-us";
        argv[argc++] = period;
    }
    if (pulse_query_value(req->query, "priority", priority, sizeof priority) == 0) {
        argv[argc++] = "--priority";
        argv[argc++] = priority;
    }
    argv[argc] = NULL;

    status = posix_spawn_file_actions_init(&actions);
    if (status != 0) {
        pulse_json_init(&json, body, sizeof body);
        pulse_json_add(&json, "{\"started\":false,\"error\":");
        pulse_json_add_string(&json, strerror(status));
        pulse_json_add(&json, "}");
        (void)pulse_http_send_body(fd, 500, "Internal Server Error", "application/json",
                                   NULL, body, json.used);
        return;
    }

    /* The client's stdout is not a terminal here; drop it so a chatty run can
     * never fill a pipe nobody reads. */
    (void)posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null",
                                          O_WRONLY, 0);
    (void)posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null",
                                          O_WRONLY, 0);

    rc = posix_spawn(&pid, g_stress_path, &actions, NULL, (char *const *)argv, child_env);
    posix_spawn_file_actions_destroy(&actions);

    pulse_json_init(&json, body, sizeof body);
    if (rc != 0) {
        pulse_json_add(&json, "{\"started\":false,\"mode\":");
        pulse_json_add_string(&json, mode);
        pulse_json_add(&json, ",\"error\":");
        pulse_json_add_string(&json, strerror(rc));
        pulse_json_add(&json, "}");
        (void)pulse_http_send_body(fd, 500, "Internal Server Error", "application/json",
                                   NULL, body, json.used);
        return;
    }

    pulse_json_add(&json, "{\"started\":true,\"mode\":");
    pulse_json_add_string(&json, mode);
    pulse_json_add(&json, ",\"pid\":%d,\"binary\":", (int)pid);
    pulse_json_add_string(&json, g_stress_path);
    pulse_json_add(&json, "}");

    if (g_verbose) {
        fprintf(stderr, "pulsed: spawned %s --mode %s (pid %d)\n",
                g_stress_path, mode, (int)pid);
    }

    (void)pulse_http_send_body(fd, 202, "Accepted", "application/json", NULL,
                               body, json.used);
}

static int pulse_http_path_known(const char *path)
{
    return strcmp(path, "/") == 0
        || strcmp(path, "/index.html") == 0
        || strcmp(path, "/api/snapshot") == 0
        || strcmp(path, "/api/events") == 0
        || strcmp(path, "/api/stress") == 0;
}

/* Half-close, drain, close. shutdown(SHUT_RDWR) is abortive on a BSD-derived
 * stack such as io-sock whenever inbound bytes are still queued - a POST body is
 * one, because no route reads it - and the RST that follows can discard a
 * response the client has not read yet. That is one way a valid status line goes
 * missing while the body still arrives, which the client reports as HTTP/0.9.
 * SHUT_WR flushes our side and sends FIN; the short drain absorbs what the peer
 * already sent, so close() has no unread data left to reset the connection for. */
static void pulse_http_close(int fd)
{
    char scratch[256];
    int i;

    (void)shutdown(fd, SHUT_WR);

#ifdef SO_RCVTIMEO
    {
        struct timeval quick;

        quick.tv_sec = 0;
        quick.tv_usec = 200000; /* 200 ms: drain, never block on a dead peer */
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &quick, sizeof quick);
    }
#endif

    for (i = 0; i < 16; i++) {
        ssize_t n = recv(fd, scratch, sizeof scratch, 0);

        if (n > 0) {
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        break;
    }

    close(fd);
}

static void *pulse_http_client(void *arg)
{
    static const char not_found[] = "{\"error\":\"no such endpoint\"}";
    static const char malformed[] = "malformed request\n";
    int fd = (int)(intptr_t)arg;
    pulse_http_request_t req;

    if (pulse_http_read_request(fd, &req) != 0) {
        (void)pulse_http_send_body(fd, 400, "Bad Request", "text/plain; charset=utf-8",
                                   NULL, malformed, sizeof malformed - 1u);
    } else if (strcmp(req.method, "GET") == 0
               && (strcmp(req.path, "/") == 0 || strcmp(req.path, "/index.html") == 0)) {
        (void)pulse_http_send_body(fd, 200, "OK", "text/html; charset=utf-8",
                                   NULL, (const char *)PULSE_UI_HTML, PULSE_UI_HTML_LEN);
    } else if (strcmp(req.method, "GET") == 0 && strcmp(req.path, "/api/snapshot") == 0) {
        pulse_http_snapshot(fd, 1);
    } else if (strcmp(req.method, "GET") == 0 && strcmp(req.path, "/api/events") == 0) {
        pulse_http_events(fd);
    } else if (strcmp(req.method, "POST") == 0 && strcmp(req.path, "/api/stress") == 0) {
        pulse_http_stress(fd, &req);
    } else if (pulse_http_path_known(req.path)) {
        /* Right path, wrong verb: say which verb it takes rather than calling a
         * live endpoint "not found". */
        static const char not_allowed[] = "{\"error\":\"method not allowed\"}";
        const char *allow = (strcmp(req.path, "/api/stress") == 0) ? "POST" : "GET";
        char extra[24];

        snprintf(extra, sizeof extra, "Allow: %s\r\n", allow);
        (void)pulse_http_send_body(fd, 405, "Method Not Allowed", "application/json",
                                   extra, not_allowed, sizeof not_allowed - 1u);
    } else {
        (void)pulse_http_send_body(fd, 404, "Not Found", "application/json",
                                   NULL, not_found, sizeof not_found - 1u);
    }

    pulse_http_close(fd);
    return NULL;
}

static void *pulse_http_accept_thread(void *arg)
{
    pthread_attr_t attr;

    (void)arg;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);

    while (!g_http_stop) {
        struct sockaddr_in peer;
        socklen_t peer_len = sizeof peer;
        int fd;

        fd = accept(g_http_listen_fd, (struct sockaddr *)&peer, &peer_len);
        if (fd == -1) {
            if (errno == EINTR) {
                continue;
            }
            if (g_http_stop) {
                break;
            }
            delay(50); /* transient: do not spin on a dead listener */
            continue;
        }

#ifdef SO_RCVTIMEO
        {
            /* A client that opens a socket and never sends a request must not
             * pin a thread forever. */
            struct timeval timeout;

            timeout.tv_sec = 5;
            timeout.tv_usec = 0;
            (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
        }
#endif

        {
            pthread_t worker;

            if (pthread_create(&worker, &attr, pulse_http_client,
                               (void *)(intptr_t)fd) != 0) {
                close(fd);
            }
        }
    }

    pthread_attr_destroy(&attr);
    return NULL;
}

/* Bind 0.0.0.0:port and start the accept thread. Returns 0 on success; the
 * caller keeps serving /dev/pulse even when the socket cannot be bound. */
static int pulse_http_start(int port)
{
    struct sockaddr_in addr;
    pthread_t tid;
    int one = 1;

    if (port < 1 || port > 65535) {
        fprintf(stderr, "pulsed: refusing HTTP port %d\n", port);
        return -1;
    }

    g_http_listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (g_http_listen_fd == -1) {
        perror("pulsed: socket");
        return -1;
    }
    (void)setsockopt(g_http_listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);

    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(g_http_listen_fd, (struct sockaddr *)&addr, sizeof addr) == -1) {
        perror("pulsed: bind");
        close(g_http_listen_fd);
        g_http_listen_fd = -1;
        return -1;
    }
    if (listen(g_http_listen_fd, PULSE_HTTP_BACKLOG) == -1) {
        perror("pulsed: listen");
        close(g_http_listen_fd);
        g_http_listen_fd = -1;
        return -1;
    }
    if (pthread_create(&tid, NULL, pulse_http_accept_thread, NULL) != 0) {
        fprintf(stderr, "pulsed: cannot start the HTTP accept thread\n");
        close(g_http_listen_fd);
        g_http_listen_fd = -1;
        return -1;
    }
    pthread_detach(tid);

    g_http_enabled = 1;
    g_http_port = port;
    return 0;
}

/* pulse_stress lives next to pulsed when the payload was extracted as a set;
 * otherwise fall back to the documented guest install directory. */
static void pulse_resolve_stress_path(const char *argv0)
{
    static const char fallback[] = "/data/home/root/pulse_stress";
    char resolved[PATH_MAX];
    const char *slash;

    g_stress_path[0] = '\0';
    if (argv0 != NULL && argv0[0] != '\0') {
        if (realpath(argv0, resolved) != NULL) {
            slash = strrchr(resolved, '/');
            if (slash != NULL) {
                char candidate[PATH_MAX];
                int n = snprintf(candidate, sizeof candidate, "%.*s/pulse_stress",
                                 (int)(slash - resolved), resolved);

                if (n > 0 && (size_t)n < sizeof candidate
                    && access(candidate, X_OK) == 0) {
                    snprintf(g_stress_path, sizeof g_stress_path, "%s", candidate);
                }
            }
        }
    }

    if (g_stress_path[0] == '\0' && access(fallback, X_OK) == 0) {
        snprintf(g_stress_path, sizeof g_stress_path, "%s", fallback);
    }
}

/* --------------------------------------------------------------------------
 * Serving
 * ------------------------------------------------------------------------ */

static void pulse_print_snapshot(void)
{
    size_t used = 0;

    pulse_format_summary(g_text, sizeof g_text, &used);
    fputs(g_text, stdout);
    fflush(stdout);
}

static int pulse_serve(int once, int http_enabled, int http_port)
{
    dispatch_t *dpp;
    dispatch_context_t *ctp;
    resmgr_attr_t rattr;
    resmgr_connect_funcs_t connect_funcs;
    resmgr_io_funcs_t io_funcs;
    int id;

    dpp = dispatch_create();
    if (dpp == NULL) {
        perror("dispatch_create");
        return EXIT_FAILURE;
    }

    memset(&rattr, 0, sizeof rattr);
    rattr.nparts_max = 1;
    rattr.msg_max_size = 2048;

    /* Start from the iofunc defaults, then take over read, devctl and the OCB
     * close callout. */
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs,
                     _RESMGR_IO_NFUNCS, &io_funcs);
    iofunc_attr_init(&g_attr, S_IFCHR | 0666, NULL, NULL);
    io_funcs.read = pulse_io_read;
    io_funcs.devctl = pulse_io_devctl;
    io_funcs.close_ocb = pulse_io_close_ocb;

    /* Phase 2b: one extended OCB per connection. The mount callouts are the
     * documented way to replace iofunc_ocb_calloc()/iofunc_ocb_free(), and they
     * must be supplied as a matched pair. */
    memset(&g_ocb_funcs, 0, sizeof g_ocb_funcs);
    g_ocb_funcs.nfuncs = _IOFUNC_NFUNCS;
    g_ocb_funcs.ocb_calloc = pulse_ocb_calloc;
    g_ocb_funcs.ocb_free = pulse_ocb_free;

    memset(&g_mount, 0, sizeof g_mount);
    g_mount.funcs = &g_ocb_funcs;
    g_attr.mount = &g_mount;

    id = resmgr_attach(dpp, &rattr, PULSE_DEV_PATH, _FTYPE_ANY, 0,
                       &connect_funcs, &io_funcs, &g_attr);
    if (id == -1) {
        perror("resmgr_attach(" PULSE_DEV_PATH ")");
        dispatch_destroy(dpp);
        return EXIT_FAILURE;
    }

    ctp = dispatch_context_alloc(dpp);
    if (ctp == NULL) {
        perror("dispatch_context_alloc");
        resmgr_detach(dpp, id, 0);
        dispatch_destroy(dpp);
        return EXIT_FAILURE;
    }

    printf("pulsed: %s attached (pid %d, clock %llu Hz)\n",
           PULSE_DEV_PATH, (int)getpid(),
           (unsigned long long)g_srv.cycles_per_sec);
    /* --once is a namespace check, and --self-test never gets here: neither may
     * bind a port, so a verification run cannot collide with a live daemon.
     * Started before the summary is printed so the startup banner and
     * `cat /dev/pulse` agree about whether the cockpit is listening. */
    if (http_enabled && !once) {
        if (pulse_http_start(http_port) == 0) {
            printf("pulsed: cockpit  http://127.0.0.1:%d/   "
                   "(SSE /api/events, JSON /api/snapshot, POST /api/stress)\n",
                   g_http_port);
            fflush(stdout);
        } else {
            fprintf(stderr, "pulsed: cockpit disabled (port %d unavailable); "
                            "%s is still served\n", http_port, PULSE_DEV_PATH);
        }
    }

    pulse_print_snapshot();

    if (once) {
        /* Verification mode: the namespace entry is live while we hold it, so
         * another shell can `ls -l /dev/pulse` during this window. No message
         * loop runs, so no client can be served - that is deliberate. */
        printf("pulsed: holding the namespace entry for 1 s (ls -l %s), then exiting\n",
               PULSE_DEV_PATH);
        fflush(stdout);
        sleep(1);

        if (resmgr_detach(dpp, id, 0) == -1) {
            perror("resmgr_detach");
        }
        dispatch_destroy(dpp);
        printf("pulsed: detached, exiting\n");
        return EXIT_SUCCESS;
    }

    printf("pulsed: serving; press Ctrl-C to stop, `cat %s` to read the summary\n",
           PULSE_DEV_PATH);
    fflush(stdout);

    for (;;) {
        ctp = dispatch_block(ctp);
        if (ctp == NULL) {
            perror("dispatch_block");
            resmgr_detach(dpp, id, 0);
            dispatch_destroy(dpp);
            return EXIT_FAILURE;
        }
        dispatch_handler(ctp);
    }
}

/* --------------------------------------------------------------------------
 * --self-test: everything that can be proven without a second process
 * ------------------------------------------------------------------------ */

static int pulse_check_proc(void)
{
    pulse_census_t census;

    pulse_census_refresh(&census, 1);

    if (!census.valid) {
        printf("  /proc     : FAILED (cannot open /proc)\n");
        return 1;
    }

    printf("  /proc     : %u processes, %u threads (fifo %u, rr %u, other %u, max prio %u)\n",
           (unsigned)census.counts.processes, (unsigned)census.counts.threads,
           (unsigned)census.counts.threads_fifo, (unsigned)census.counts.threads_rr,
           (unsigned)census.counts.threads_other,
           (unsigned)census.counts.highest_priority);

    if (census.top_count > 0u) {
        printf("  top thread: %s pid %d tid %d prio %u (%s)\n",
               census.top[0].name, (int)census.top[0].pid, (int)census.top[0].tid,
               (unsigned)census.top[0].real_priority,
               pulse_sched_name(census.top[0].policy));
    }

    if (census.counts.processes == 0u || census.counts.threads == 0u) {
        printf("  /proc     : FAILED (process manager returned nothing)\n");
        return 1;
    }
    return 0;
}

static int pulse_check_clock(void)
{
    uint64_t t0 = pulse_now_cycles();
    uint64_t elapsed;
    uint64_t ns;

    delay(50); /* QNX millisecond delay */

    elapsed = pulse_now_cycles() - t0;
    ns = pulse_cycles_to_ns(elapsed, g_srv.cycles_per_sec);

    printf("  clock     : delay(50) took %llu cycles = %llu ns\n",
           (unsigned long long)elapsed, (unsigned long long)ns);

    /* Wide tolerance: this runs under QEMU and only proves the conversion is
     * in the right ballpark, not that the timer is precise. */
    if (ns < 40000000u || ns > 500000000u) {
        printf("  clock     : FAILED (expected 40-500 ms)\n");
        return 1;
    }
    return 0;
}

static int pulse_check_pulse(void)
{
    struct sigevent ev;
    struct _pulse pulse;
    int chid;
    int coid;
    int failures = 0;

    chid = ChannelCreate(0);
    if (chid == -1) {
        perror("ChannelCreate");
        return 1;
    }

    coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    if (coid == -1) {
        perror("ConnectAttach");
        ChannelDestroy(chid);
        return 1;
    }

    memset(&ev, 0, sizeof ev);
    SIGEV_PULSE_INIT(&ev, coid, SIGEV_PULSE_PRIO_INHERIT, PULSE_SELFTEST_CODE, 42);

    if (MsgDeliverEvent(0, &ev) == -1) {
        perror("MsgDeliverEvent");
        failures++;
    } else {
        memset(&pulse, 0, sizeof pulse);
        if (MsgReceivePulse(chid, &pulse, sizeof pulse, NULL) == -1) {
            perror("MsgReceivePulse");
            failures++;
        } else if (pulse.code != PULSE_SELFTEST_CODE || pulse.value.sival_int != 42) {
            printf("  pulse     : FAILED (code %d value %d)\n",
                   (int)pulse.code, (int)pulse.value.sival_int);
            failures++;
        } else {
            printf("  pulse     : code %d value %d (ok)\n",
                   (int)pulse.code, (int)pulse.value.sival_int);
        }
    }

    ConnectDetach(coid);
    ChannelDestroy(chid);
    return failures;
}

/* Phase 2b accounting. A connection that streamed telemetry and then vanished
 * without a clean exit must be booked as a crash against its pid; a client that
 * said goodbye itself, and a reader that never submitted anything, must not.
 * This drives the same pulse_note_disconnect() the close_ocb callout uses - the
 * kernel disconnect itself needs a second process, which --self-test has not. */
static int pulse_check_coiddeath(void)
{
    pulse_client_ocb_t dead;
    uint64_t crashes = g_srv.client_crash;
    uint64_t exits = g_srv.event_count[PULSE_EVT_CLIENT_EXIT];
    uint64_t total = g_srv.events_total;

    memset(&dead, 0, sizeof dead);
    dead.pid = getpid();
    dead.scoid = 1;
    dead.events = 3u;

    pulse_note_disconnect(&dead, "coiddeath-selftest");
    if (g_srv.client_crash != crashes + 1u
        || g_srv.event_count[PULSE_EVT_CLIENT_EXIT] != exits + 1u
        || g_srv.events_total != total + 1u
        || g_srv.last_crash_pid != getpid()) {
        printf("  coiddeath : FAILED (a vanished telemetry client was not attributed)\n");
        return 1;
    }

    dead.clean_exit = 1;
    pulse_note_disconnect(&dead, "coiddeath-selftest");
    if (g_srv.client_crash != crashes + 1u) {
        printf("  coiddeath : FAILED (a clean exit was attributed as a crash)\n");
        return 1;
    }

    dead.clean_exit = 0;
    dead.events = 0u;
    pulse_note_disconnect(&dead, "coiddeath-selftest");
    if (g_srv.client_crash != crashes + 1u) {
        printf("  coiddeath : FAILED (a read-only reader was attributed)\n");
        return 1;
    }

    printf("  coiddeath : pid %d attributed; clean exit and read-only reader ignored\n",
           (int)getpid());
    return 0;
}

static int pulse_self_test(void)
{
    pulse_event_t ev;
    int failures = 0;

    printf("pulsed --self-test (protocol v%u, event %u B, summary %u B)\n",
           (unsigned)PULSE_PROTOCOL_VERSION,
           (unsigned)sizeof(pulse_event_t), (unsigned)sizeof(pulse_summary_t));

    failures += pulse_check_proc();
    failures += pulse_check_clock();
    failures += pulse_check_pulse();

    /* The accounting path a real client drives through DCMD_PULSE_EMIT. */
    memset(&ev, 0, sizeof ev);
    ev.timestamp_cycles = pulse_now_cycles();
    ev.latency_ns = 1234u;
    ev.pid = getpid();
    ev.tid = (int32_t)pthread_self();
    ev.priority = 10;
    ev.policy = PULSE_POLICY_OTHER;
    ev.event_type = (uint16_t)PULSE_EVT_IPC_LATENCY;
    strncpy(ev.label, "selftest", sizeof ev.label - 1u);

    if (pulse_accept_event(&ev, sizeof ev, NULL) != EOK) {
        printf("  accounting: FAILED (event rejected)\n");
        failures++;
    } else {
        printf("  accounting: %llu event(s), latency min %llu ns, max %llu ns\n",
               (unsigned long long)g_srv.events_total,
               (unsigned long long)g_srv.latency.min_ns,
               (unsigned long long)g_srv.latency.max_ns);
    }

    failures += pulse_check_coiddeath();

    printf("\nRESULT: %s\n",
           failures == 0 ? "OK -- /proc, ClockCycles and pulse paths work"
                         : "FAILED -- see the lines marked FAILED");
    return failures == 0;
}

/* --------------------------------------------------------------------------
 * Entry point
 * ------------------------------------------------------------------------ */

static void pulse_usage(void)
{
    printf("usage: pulsed [--port N | --no-http] [--once | --self-test] [-v|--help]\n"
           "\n"
           "  (no flags)   attach %s, serve until killed, and start the cockpit\n"
           "  --port N     HTTP/SSE cockpit port (default %d, 0.0.0.0)\n"
           "  --no-http    attach %s only; bind no socket\n"
           "  --once       attach, print the namespace + /proc snapshot, exit\n"
           "  --self-test  no attach: /proc, clock and pulse checks, exit 0/1\n"
           "  -v           log every accepted event to stderr\n"
           "\n"
           "  Endpoints: GET /   GET /api/snapshot   GET /api/events   POST /api/stress\n",
           PULSE_DEV_PATH, PULSE_HTTP_DEFAULT_PORT, PULSE_DEV_PATH);
}

int main(int argc, char **argv)
{
    int once = 0;
    int self_test = 0;
    int http_enabled = 1;
    int port = PULSE_HTTP_DEFAULT_PORT;
    int i;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--once") == 0) {
            once = 1;
        } else if (strcmp(argv[i], "--self-test") == 0) {
            self_test = 1;
        } else if (strcmp(argv[i], "--no-http") == 0) {
            http_enabled = 0;
        } else if (strcmp(argv[i], "--port") == 0) {
            char *end = NULL;
            long value;

            if (i + 1 >= argc) {
                fprintf(stderr, "pulsed: --port needs a value\n");
                return 2;
            }
            i++;
            errno = 0;
            value = strtol(argv[i], &end, 10);
            if (errno != 0 || end == argv[i] || *end != '\0' || value < 1 || value > 65535) {
                fprintf(stderr, "pulsed: bad port: %s\n", argv[i]);
                return 2;
            }
            port = (int)value;
        } else if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--verbose") == 0) {
            g_verbose = 1;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            pulse_usage();
            return EXIT_SUCCESS;
        } else {
            fprintf(stderr, "pulsed: unknown argument: %s\n", argv[i]);
            pulse_usage();
            return 2;
        }
    }

    if (once && self_test) {
        fprintf(stderr, "pulsed: --once and --self-test are mutually exclusive\n");
        return 2;
    }

    memset(&g_srv, 0, sizeof g_srv);
    g_srv.cycles_per_sec = pulse_cycles_per_sec();
    g_srv.started_cycles = pulse_now_cycles();
    if (g_srv.cycles_per_sec == 0u) {
        fprintf(stderr, "pulsed: SYSPAGE_ENTRY(qtime)->cycles_per_sec is 0\n");
        return EXIT_FAILURE;
    }

    if (self_test) {
        return pulse_self_test() ? EXIT_SUCCESS : EXIT_FAILURE;
    }

    /* A browser that closes an SSE stream must never take the daemon down with
     * a SIGPIPE; send() then returns EPIPE and the worker thread exits. */
    signal(SIGPIPE, SIG_IGN);

    pulse_resolve_stress_path(argv[0]);

    return pulse_serve(once, http_enabled, port);
}
