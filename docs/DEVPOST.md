# QNX-Pulse — Devpost submission

> Copy-paste companion for the Devpost project page. Every number in this document was
> observed inside a QNX Neutrino **8.0.0** (`x86pc` `x86_64`) guest under QEMU and is
> recorded, with the commands that produced it, in
> [`docs/evidence/qnx-8.0.0-run.md`](evidence/qnx-8.0.0-run.md). Anything not run on QNX is
> labelled **UNVERIFIED** rather than written up as working.

---

## Submission fields

| Field | Value to paste |
| ----- | -------------- |
| **Project name** | QNX-Pulse |
| **Tagline** (max ~120 chars) | Live microkernel IPC, thread priority and real-time jitter inspector for QNX Neutrino 8.0 — a resource manager, not a sampler. |
| **Category** | **Developer Tooling & Host Tools** |
| **Stacked awards** | Best Use of QNX-specific Technologies · Best Codelab |
| **Built with** | `C (gnu11)`, `QNX Neutrino RTOS 8.0`, `qcc -Vgcc_ntox86_64`, `QNX SDP 8.0`, `resmgr`, `procnto`, `/proc`, `ClockCycles`, `devctl`, `SSE`, `QEMU`, `GNU Make`, `Python 3 (build host only)` |
| **Try it** | <https://github.com/Moosa-natiezen/QNX-GlobalHackathon> |
| **Codelab** | <https://github.com/Moosa-natiezen/QNX-GlobalHackathon/blob/main/docs/CODELAB.md> |
| **Video** | `<https://youtu.be/VIDEO_ID>` — under 3 minutes (script below) |
| **Team** | Muhammad Moosa Qureshi ([@Moosa-natiezen](https://github.com/Moosa-natiezen)) |

---

## Elevator pitch

**QNX-Pulse makes real-time behaviour on QNX Neutrino observable, attributable and
reproducible.**

A small resource manager owns `/dev/pulse`. Any thread that cares about its own deadline
pushes a telemetry record into it with `devctl()`, the same process reads the kernel's live
process/thread/priority census out of `/proc`, and one self-contained cockpit renders both
over Server-Sent Events. When a control loop misses its deadline you no longer guess between
three tools — you see the scheduling policy, the priority, the nanosecond lateness and the
identity of the client that died, on one screen, inside the guest.

Everything runs on the target. There is no host-side agent, no `ps` parsing, no Linux
compatibility layer.

---

## The problem

QNX Neutrino gives you excellent raw material for real-time diagnosis — `procnto` exposes
`/proc`, `pidin` and `sin` show you the truth, `tracelog` records the kernel's own trace
buffer, and `ClockCycles()` reads a free-running cycle counter. What it does not give you is
a **single view that connects a scheduling decision to the lateness it caused**.

So the actual debugging loop looks like this:

1. A control thread misses a deadline. You only know that it was late.
2. You reach for `pidin` to check thread priorities — but `pidin` shows you a snapshot of
   *now*, not of the moment the deadline was missed, and it shows you priority, not lateness.
3. You reach for `tracelog`, which has the kernel events but needs a trace parser and a
   timeline to interpret, and tells you nothing about which client crashed.
4. You instrument the workload by hand, with `printf` and a stopwatch — which changes the
   timing you were trying to measure.
5. When the thread that was reporting all of this dies, you get silence, and silence is
   indistinguishable from "everything is fine".

The two things that decide whether a QNX system is actually real-time are **how threads are
scheduled** and **how late they really wake up**. QNX provides both facts. Nothing in the box
ties them together, continuously, from inside the guest, and nothing attributes a telemetry
gap to the death of the client that was supposed to fill it.

That gap is what QNX-Pulse closes.

---

## What it does

| Capability | What you see |
| ---------- | ------------ |
| **Custom telemetry device** | `/dev/pulse` is a real node in the process manager namespace — `ls -l /dev/pulse` shows a character device while `pulsed` is running, and it disappears when it exits, because the namespace entry belongs to the process. |
| **Read it with plain `cat`** | `cat /dev/pulse` prints protocol version, record sizes, the live census, and min/mean/max latency in nanoseconds. No special client needed. |
| **Zero-copy-free IPC ingestion** | Clients submit records with `devctl(fd, DCMD_PULSE_EMIT, …)`; the resource manager receives them in its dispatch loop. No shared memory, no files, no polling. |
| **Live kernel census** | Every 250 ms the daemon re-reads `/proc` with `DCMD_PROC_INFO` and walks each process's thread IDs with `DCMD_PROC_TIDSTATUS`, collecting each thread's real priority and scheduling policy (`SCHED_FIFO` / `SCHED_RR` / other). |
| **Real wake-up jitter** | `pulse_stress` runs a `SCHED_FIFO` thread against absolute deadlines (`clock_nanosleep(TIMER_ABSTIME)`) and measures its own lateness with `ClockCycles()`, scaled by `SYSPAGE_ENTRY(qtime)->cycles_per_sec`. |
| **Fault injection from the browser** | `POST /api/stress?mode=normal\|burst\|inversion\|crash` spawns the workload inside the guest with `posix_spawn`, so a click in the cockpit produces real kernel scheduling, not a canned animation. |
| **Client-death attribution** | When a client holding `/dev/pulse` dies without a clean exit, the resource manager names the exact pid that vanished, in `cat /dev/pulse` and in `/api/snapshot`. |
| **Self-contained cockpit** | `web/index.html` is compiled into the `pulsed` binary as a generated C header at build time. There is no CDN, no web font, no file access on QNX — the daemon serves the entire UI out of its own memory. |

---

## Architecture & QNX 8.0 primitives

```
                 QNX Neutrino 8.0 guest (x86_64, under QEMU)
 +---------------------------+          +---------------------------------------------+
 | pulse_stress              |          | pulsed                                      |
 |                           |          |                                             |
 |  SCHED_FIFO measurement   | devctl() |  /dev/pulse      <- resmgr_attach()         |
 |  ClockCycles() +          | DCMD_    |    io_devctl()   -> DCMD_PULSE_EMIT         |
 |  qtime->cycles_per_sec    | PULSE_   |    io_read()     -> `cat /dev/pulse`        |
 |  = jitter in nanoseconds  | EMIT     |                                             |
 +---------------------------+ -------> |  /proc inspector                            |
                                        |    /proc/<pid>/as + DCMD_PROC_INFO          |
                                        |    DCMD_PROC_TIDSTATUS -> prio + policy     |
                                        |                                             |
                                        |  HTTP + SSE on :8080                        |
                                        |  UI bytes compiled into the binary          |
                                        +----------------------+----------------------+
                                                               |
 host                                                          |
 browser  <============== QEMU hostfwd tcp::8080-:8080 =======+
```

### 1. `resmgr_attach()` on `/dev/pulse` — the collection point

`pulsed` creates a dispatch context and attaches a resource manager at `/dev/pulse`, then
installs an I/O function table with `iofunc_func_init()` and overrides two handlers:

- `io_devctl()` — accepts `DCMD_PULSE_EMIT` (`__DIOT`) records from any client, and answers
  `DCMD_PULSE_SNAPSHOT` (`__DIOF`) for a synchronous snapshot.
- `io_read()` — serializes the accumulated state as the plain-text report that `cat` shows.

The wire format lives in exactly one place, `include/pulse_protocol.h`: the
`pulse_event_t` record, the summary counters, and the two `devctl` command constants. Neither
binary duplicates a struct or a command number.

This is the difference between *a diagnostic* and *a diagnostic that installs itself into the
system*. Because `/dev/pulse` is a namespace entry, any process on the box — including one
written in another language, or a shell script — can feed it, and `cat` works without knowing
anything about the protocol.

A boot-time self-check (`pulsed --self-test`) proves the transport before any client is
trusted: `ChannelCreate` → `ConnectAttach` → `MsgDeliverEvent` → `MsgReceivePulse` with an
expected code and value.

### 2. `DCMD_PROC_INFO` / `DCMD_PROC_TIDSTATUS` — the kernel's own view

The census path opens `/proc/<pid>/as` for every live process and asks procnto directly:

- `devctl(fd, DCMD_PROC_INFO, …)` gives the process-level record — pid, parent, thread count.
- `devctl(fd, DCMD_PROC_TIDSTATUS, …)` is then called for thread IDs `0, 1, 2, …` until it
  returns `ESRCH`, giving each thread's `real_priority` and its scheduling `policy`.

Those `policy` values are normalised into `PULSE_POLICY_FIFO` / `PULSE_POLICY_RR` /
`PULSE_POLICY_OTHER` in the shared header, so the record stays well defined even though raw
`SCHED_*` constants are an implementation detail.

The important property: **these numbers come from the kernel, not from parsing `pidin`
output.** The tool is a peer of `pidin`, not a wrapper around it. On the verified run the walk
enumerated **114 live kernel threads**, each with a real priority and policy.

The walk is cached behind a 250 ms minimum gap (`PULSE_CENSUS_MIN_MS`), which is precisely
the SSE tick — so a browser refresh storm cannot turn into a `/proc` storm on a real-time
system. A `/api/snapshot` request asks for `force_scan=1` and pays for a fresh walk; the event
stream reuses the cache.

### 3. `ClockCycles()` + `SYSPAGE_ENTRY(qtime)` — nanoseconds, not estimates

Latency is measured on the kernel's own time base:

```c
uint64_t cycles_per_sec = (uint64_t)SYSPAGE_ENTRY(qtime)->cycles_per_sec;
/* wake-up: compare ClockCycles() against the absolute deadline in cycles */
uint64_t late_cycles = now_cycles - deadline_cycles;
uint64_t late_ns     = (late_cycles * 1000000000ull) / cycles_per_sec;
```

Two decisions matter here.

**`ClockCycles()` is a register read, not a syscall.** The measurement does not perturb the
jitter it measures — the usual reason hand-rolled `printf` timing is useless on an RTOS.

**The time base comes from the system page.** `cycles_per_sec` is what this kernel on this
board actually runs at, so the tool converts cycles to nanoseconds without assuming a CPU
frequency. On the verified guest it reported **2 430 000 000 Hz** — one cycle is ~0.4115 ns,
and a 1 kHz period is exactly 2 430 000 cycles.

Deadlines are absolute (`clock_nanosleep(TIMER_ABSTIME)`) and accumulated in cycles, so
per-iteration rounding cannot drift the schedule: iteration *n* is always due at
`start + n × period`, never at "the last wake-up plus a period".

### 4. 250 ms SSE telemetry — one tick, two purposes

`GET /api/events` returns `text/event-stream`. A detached thread per connected browser sends
one JSON frame every **250 ms** (`PULSE_SSE_INTERVAL_MS`), containing the summary counters and
the cached `/proc` census. The same 250 ms constant gates the census cache, so streaming a
cockpit costs the real-time system **one** `/proc` walk per tick, not one per client.

`GET /api/snapshot` returns the same document synchronously for `curl` and for tests, and
`POST /api/stress?mode=…` uses `posix_spawn` to start `pulse_stress` beside `pulsed`.

The UI itself never touches the filesystem on QNX: `make` runs `scripts/gen_ui_asset.py` to
convert `web/index.html` into `build/pulse_ui_asset.h` (`const unsigned char[]` plus length),
and `pulsed` is compiled with that header included. One generated header carries all the CSS
and JS because everything is inline. The result is a cockpit with no CDN dependency, no web
font, no remote image and no runtime file read — it works on an image that has no repository
on disk at all.

Port **8080**, deliberately: QNX 8.0 images start `qconn` on **8000** by default, and a demo
that dies on a port collision is a demo that fails in front of a judge.

### 5. `io_close_ocb()` + `SIGKILL` — attributing the client that died

This is the part most telemetry tools get wrong, and the part this project documents
carefully.

**First, the correction.** QNX delivers `_PULSE_CODE_COIDDEATH` to the **client** whose
*server* connection died — it is how a client learns that the service it was talking to has
gone away. It is *not* a notification to the server that a client died. A server-side
implementation that waits for `_PULSE_CODE_COIDDEATH` will wait forever.

**What actually happens on the server side:** when a client process dies, the kernel tears
down its connection, and the resource-manager library runs `io_close_dup()` →
`io_close_ocb()` → `ocb_free()` for the open control block. That callout is the hook, and it
runs with `ctp->rcvid == 0` because there is no client left to reply to.

`pulsed` uses it by keeping a per-connection extended OCB:

- `iofunc_mount_t.funcs` supplies `ocb_calloc` / `ocb_free`, so the OCB is the project's own
  type and can hold state.
- On first touch, the OCB records `ctp->info.pid` and `ctp->info.scoid` — who this connection
  belongs to.
- `io_funcs.close_ocb` inspects the OCB: if the client had sent telemetry but never sent
  `PULSE_EVT_CLIENT_EXIT`, the connection ended badly. `pulsed` synthesises a `client_exit`
  record carrying the dead pid, timestamps it from `ClockCycles()`, and increments
  `client_crash`.

The distinction is the whole design:

| Client behaviour | `events` | `clean_exit` | Verdict |
| ---------------- | -------- | ------------ | ------- |
| Ran and exited normally | > 0 | set | clean — nothing counted |
| `SIGKILL`ed / `slay`ed mid-run | > 0 | unset | **crash, attributed to its pid** |
| `cat /dev/pulse` (read-only reader) | 0 | unset | ignored — a reader is not a reporter |

That last row matters: a `cat` that gets Ctrl-C'd must never be reported as a crash, or the
counter becomes noise and the diagnostic becomes untrustworthy.

The payoff is visible in both interfaces: `cat /dev/pulse` prints
`coiddeath : 1 crash(es) attributed, last pid <n>`, and `/api/snapshot` exposes
`"client_crash"` and `"attribution":{"last_crash_pid":<n>}` for the cockpit. Meanwhile
`pulsed` keeps serving — the point is that the **observer survives the observed**.

---

## Verified QNX 8.0.0 metrics

Captured on a QNX Neutrino **8.0.0** guest (`x86pc`, `x86_64`) booted under
`qemu-system-x86_64 -cpu max`, binaries built with `qcc -Vgcc_ntox86_64`. Full fingerprint,
commands and per-exercise observations:
[`docs/evidence/qnx-8.0.0-run.md`](evidence/qnx-8.0.0-run.md).

**Environment:** `cycles_per_sec` = **2 430 000 000** (2.43 GHz, 0.4115 ns/cycle) ·
**114** live kernel threads enumerated by the `/proc` walk · 2 vCPU, 2048 MB.

### A. Telemetry polling & SSE cadence

| Metric | Value | Where it comes from |
| ------ | ----- | ------------------- |
| SSE event-stream cadence | **250 ms** per JSON frame | `PULSE_SSE_INTERVAL_MS`, `GET /api/events` |
| `/proc` census cadence | **250 ms** minimum gap (cached walk) | `PULSE_CENSUS_MIN_MS` |
| Cost per streaming client per tick | **0** extra `/proc` walks | all clients read the same cache |
| Synchronous snapshot | fresh forced `/proc` walk | `GET /api/snapshot` (`force_scan=1`) |
| Census coverage | **114 threads**, each with real priority + policy | `DCMD_PROC_INFO` + `DCMD_PROC_TIDSTATUS` |
| Transport | embedded HTTP/SSE on `:8080`, UI served from daemon memory | `PULSE_UI_HTML` generated header |
| Port note | **8000 is `qconn`** on stock QNX 8.0 images — 8080 avoids the collision | verified on the guest |

### B. Nanosecond wake-up jitter & blocking latency (`ClockCycles()`)

| Metric | Value | Notes |
| ------ | ----- | ----- |
| Time base | `SYSPAGE_ENTRY(qtime)->cycles_per_sec` = **2 430 000 000 Hz** | read from the guest system page, not assumed |
| Resolution | **0.4115 ns** per cycle | register read — no syscall in the measurement path |
| 1 kHz period in cycles | **2 430 000** | absolute deadlines, no accumulated drift |
| Jitter reported as | `min` / `mean` / `max` in **ns** | printed by `cat /dev/pulse` after scaling |
| 1 kHz `SCHED_FIFO` run | 500 absolute-deadline wake-ups at 1000 µs, priority 20 | every record accepted by `/dev/pulse` |
| Scheduling confirmed | `fifo prio 20 requested, running prio 20` | the requested policy really applied |
| **Priority inversion capture** | high-priority thread blocked **351.45 ms** | reported as `prio_inversion`, **351 450 000 ns** latency |
| Inversion cause | `PTHREAD_PRIO_NONE` mutex, 350 ms hold, medium spinner preempts the holder | no inheritance ⇒ the wait is the full hold plus wake-up overhead |
| Verdict printed | `INVERSION OBSERVED` | the tool states its conclusion, not just a number |

The `351.45 ms` figure is the centrepiece of the project. It is not a simulation: a
low-priority thread holds a mutex that has **no priority inheritance**, a medium-priority
spinner preempts the holder, and the high-priority thread waiting for that lock is stalled for
the entire hold. Change the mutex protocol to `PTHREAD_PRIO_INHERIT` and the holder inherits
priority 30, the spinner can no longer preempt it, and the spike collapses. That is the
demonstration: **the tool measures the property that the design decision controls.**

### C. `pulse_stress` workload & fault counts

| Scenario | Workload | Samples | Observed |
| -------- | -------- | ------- | -------- |
| `normal` | 1 kHz `SCHED_FIFO` measurement thread | **200** samples at 1000 µs (default) | latency records streamed to `/dev/pulse`; min/mean/max in ns |
| `burst` | 250 µs period with 2 `SCHED_FIFO` spinners one priority below the measured thread | **1,500** samples (default) | `deadline_miss` records streamed live while the cores were loaded |
| `inversion` | 3 threads + `PTHREAD_PRIO_NONE` mutex, 350 ms hold | 1 blocking event | **351.45 ms** latency → `prio_inversion`, verdict `INVERSION OBSERVED` |
| `crash` | heartbeat + real latency samples, then `raise(SIGKILL)` with `/dev/pulse` still open | a few, then death | shell reports **rc 137**; `coiddeath : 1 crash(es) attributed, last pid N` |
| `crash` via `slay -f pulse_stress` | same, killed externally | n/a | identical attribution, with the `slay`ed pid |
| Read-only reader | `cat /dev/pulse` interrupted | **0** events | correctly **not** counted as a crash |
| Clean run | `normal` to completion | 200 | `client_crash` does **not** increment (`PULSE_EVT_CLIENT_EXIT`) |

Counters after a crash test: `"client_crash":1`, `"attribution":{"last_crash_pid":<n>}`, and
`pidin | grep <n>` returns no rows — the process really is gone while `pulsed` keeps serving
and the SSE stream keeps ticking.

> **Honesty note for judges.** Latency digits are per-run and per-guest: the measured `min` /
> `mean` / `max` jitter values vary with the host, the emulator and the load. What is stable is
> the *mechanism* — absolute deadlines, a kernel cycle counter scaled by the system page, and
> a mutex without inheritance producing a multi-hundred-millisecond stall. Re-run the commands
> in the evidence record and compare behaviour and magnitude, not identical digits. Absolute
> figures from QEMU are not a claim about bare-metal hardware.

---

## How this maps to the judging criteria

### Technological Implementation

- **Real QNX surface, verified against SDK headers.** `resmgr_attach`, `iofunc_func_init`,
  `io_devctl`, `io_read`, `dispatch_create`, `dispatch_block`/`dispatch_handler`,
  `ChannelCreate`/`ConnectAttach`/`MsgDeliverEvent`/`MsgReceivePulse`, `DCMD_PROC_INFO`,
  `DCMD_PROC_TIDSTATUS`, `ClockCycles`, `SYSPAGE_ENTRY(qtime)`, BSD sockets with `-lsocket`,
  `posix_spawn`, `pthread_attr_setinheritsched`/`setschedpolicy`/`setschedparam`, `SchedGet`.
- **No Linux compatibility layer.** No `epoll`, no `signalfd`, no `/proc/self/exe` semantics,
  no `systemd`, no `ps` output parsing. Every path is a QNX-native equivalent.
- **The 250 ms design is deliberate, not incidental.** The SSE interval and the census cache
  share one constant, so adding viewers cannot multiply the load the observer places on the
  real-time system it is observing. An inspector that perturbs the thing it inspects is a bad
  inspector.
- **The hard case was solved, not avoided.** Client-death attribution required understanding
  that `_PULSE_CODE_COIDDEATH` points the wrong way for a server, then implementing the
  extended-OCB + `close_ocb` path and proving three distinct outcomes (clean / crash / reader).
- **Builds and runs, on the real target.** `qcc -Vgcc_ntox86_64 -D_QNX_SOURCE`,
  `file build/pulsed` → *for QNX Neutrino*, deployed to the guest through `/dev/hd1`, executed,
  and observed. Zero third-party runtime dependencies.

### Design

- **One screen answers the question.** The cockpit puts the kernel census, the priority
  distribution, the latency timeline and the attribution diagnostics side by side, because in
  the real debugging loop those facts are one question. `pidin` and `tracelog` each hold half
  of it.
- **The fault buttons are the design thesis.** `normal` / `burst` / `inversion` / `crash` are
  not menu items — each one spawns a real workload inside the guest with real kernel
  scheduling. A judge can cause a priority inversion in one click and watch the spike land on
  the timeline.
- **Plain text as a first-class interface.** `cat /dev/pulse` is a supported way to read the
  whole state: version, record sizes, census, latency statistics, attribution. Debuggable from
  a serial console with no browser anywhere.
- **The UI cannot be broken by the network.** It is embedded at build time: no CDN, no web
  font, no remote image, no runtime file access. It works on an image with no repository on
  disk, and it has nothing to time out on.
- **One wire format, one place.** `include/pulse_protocol.h` owns the record, the counters and
  the `devctl` commands; duplicating a struct between client and server is forbidden by the
  repo's own rules.
- **Failure states are designed.** A read-only `cat` is not a crash. A clean exit does not
  increment `client_crash`. A census walk is rate-limited. These are the decisions that make a
  diagnostic trustworthy rather than merely busy.

### Potential Impact

- **The workflow it replaces is the slow part of embedded development.** "Why did my control
  loop miss?" currently means correlating `pidin`, `sin`, `tracelog` and hand instrumentation
  across separate runs. QNX-Pulse produces one correlated, timestamped, attributable record,
  continuously, on the target.
- **Priority inversion is a class of bug, not a demo.** The `351.45 ms` capture is the general
  case: no inheritance on a mutex plus a middle-priority spinner equals unbounded stall. Any
  QNX team writing multi-threaded control code has this failure mode. Here it is reproducible
  on demand and measurable in nanoseconds.
- **Client death is normally invisible.** A telemetry source that dies silently looks exactly
  like a healthy system with no events. Naming the dead pid, from the kernel's own teardown
  path, closes a whole category of "the numbers stopped and nobody noticed".
- **It runs where the product runs.** Not a host-side profiler over a debug link, not a
  simulation: the same binary you ship next to your workload is the one producing the numbers,
  with zero runtime dependencies to justify.
- **Directly reusable beyond the demo.** `/dev/pulse` is a namespace entry, so any process can
  report into it — an existing shell script, a firmware service, a test harness. The pattern
  (custom device + `/proc` census + `ClockCycles` jitter + OCB attribution) transfers to any
  QNX telemetry problem.
- **It lowers the cost of learning the platform.** The Best Codelab entry turns this into a
  from-scratch path for the next developer, so the impact is not limited to one team.

### Innovation & AI Creativity

- **The inversion is engineered, then explained.** A deliberate three-thread scenario with a
  `PTHREAD_PRIO_NONE` mutex, a 350 ms hold and a medium-priority spinner does not merely
  produce a big number — it produces the number that the absence of priority inheritance
  *predicts*. The tool states a verdict (`INVERSION OBSERVED`) and the documentation states what
  changes it.
- **The `COIDDEATH` misconception is corrected in the implementation.** The obvious design —
  wait for `_PULSE_CODE_COIDDEATH` on the server — silently does nothing, because QNX sends that
  pulse the other way. Recognising that, and hooking the kernel's actual teardown through
  `io_close_ocb`, is the non-obvious engineering in this project, and it is documented rather
  than hidden.
- **The observer survives the observed.** Killing the client mid-stream leaves the daemon
  serving, the SSE tick uninterrupted and the attribution in place. That property — the
  diagnostic outliving the failure — is what makes it usable in an incident.
- **A 250 ms budget, enforced in two places.** Streaming and `/proc` polling share one
  constant, so "add another viewer" cannot become "quadruple the kernel walk rate". Restraint as
  a feature.
- **No host round trip.** Measurement, aggregation, rendering and fault injection all happen
  inside the guest; the browser is a window, not a participant. The timing you see is the
  timing the kernel produced.
- **About the tooling itself.** The implementation, the evidence record and the 1,000-line
  codelab were produced with AI coding assistance, but every claim in this submission is tied
  to a command run inside a real QNX 8.0.0 guest and recorded in
  [`docs/evidence/`](evidence/). Anything that was not verified is labelled **UNVERIFIED** —
  the guardrails in `AGENTS.md` require exactly that distinction, which is what keeps an
  AI-assisted build honest.

---

## Challenges we ran into

- **`_PULSE_CODE_COIDDEATH` points the wrong way.** The first instinct — a server waiting for
  the client-death pulse — produces a tool that never fires. Resolving it meant reading QNX
  8.0's client-termination documentation and moving the hook to `io_close_ocb`, then proving
  that a clean exit and an interrupted `cat` are *not* crashes.
- **Getting the extended OCB into place.** `resmgr_io_funcs_t` has no `ocb_calloc`; the
  allocation pair lives in `iofunc_mount_t.funcs` as an `iofunc_funcs_t` with
  `nfuncs = _IOFUNC_NFUNCS`. Wiring the mount, the OCB type and `close_ocb` together so the
  connection's pid survived to teardown was the fiddly part.
- **Include order that fails loudly.** `iofunc_ocb_t` is unknown unless `<sys/iofunc.h>`
  precedes `<sys/dispatch.h>`, and the failure mode is a cascade of missing
  `read`/`devctl` members rather than an obvious message. Now documented in the codelab.
- **8000 is not free.** QNX 8.0 images start `qconn` on port 8000, so the "obvious" port for a
  web cockpit is already taken on the target. Moving to 8080 avoids a demo that fails in front
  of an audience.
- **Deploying to a guest with no repository.** Zero-SSH delivery: `make package` writes a
  `payload.tar` with **0755** members (a Windows host has no exec bit on cross-compiled
  files), attached as `/dev/hd1`, extracted with `tar -xf /dev/hd1 -C /data/home/root` — no
  `chmod` needed.
- **Building the UI header without a POSIX toolbox.** The `sh` bundled with a Windows QNX
  toolchain ships no `od`, `awk`, `wc` or `cmp`, and its `od` rejects GNU flags. So there are
  three generators emitting byte-identical output: Python, a tiny C99 helper, and a PowerShell
  fallback. `PULSE_UI_HTML_LEN` is `sizeof(PULSE_UI_HTML) - 1`, so nothing counts bytes at
  build time.
- **Making absolute deadlines actually absolute.** Accumulating sleeps drifts. The fix is to
  compute every deadline as `start + n × period` in cycles and use `TIMER_ABSTIME`, so the
  1 kHz number means what it says.

---

## What we learned

- A resource manager is the right shape for a collector. `/dev/pulse` gives you a stable
  namespace name, a kernel-mediated transport and a `cat`-readable text interface for free —
  and installing into the namespace is what makes the tool part of the system rather than a
  program someone remembers to run.
- The kernel already knows. `/proc` plus `DCMD_PROC_TIDSTATUS` answers "what is really
  scheduled, at what priority" without parsing `pidin` output, and it is the same source
  `pidin` uses.
- `ClockCycles()` is only meaningful when scaled by the system page. Assuming 2.4 GHz would
  have been right by luck on this guest and wrong on the next board.
- Attribution is harder than measurement, and more valuable. A number with no identity is a
  number you cannot act on.
- Rate-limiting is a feature. One 250 ms constant shared by streaming and polling is what keeps
  an observer from becoming the workload.

---

## What's next

Explicitly **not** claimed as done — these are the next steps, listed so the boundary of what
was verified is clear:

- **`tracelog`-correlated deep dive** — **UNVERIFIED.** Correlating an inversion event with the
  kernel trace buffer for a per-event cause, rather than a priority-distribution diagnosis.
- **aarch64 target run** — **UNVERIFIED.** The `Makefile` supports
  `make QNX_ARCH=gcc_ntoaarch64`, but the verified run is `x86_64` only.
- **Bare-metal latency baseline** — **UNVERIFIED.** Absolute numbers from an emulated guest are
  not a hardware claim; a bare-metal baseline would let the tool report hardware-specific
  jitter budgets.
- **Histogram export** — **UNVERIFIED.** Emitting latency distributions for offline analysis
  alongside the current min/mean/max.

---

## Demo video (under 3 minutes)

1. **`pulsed --self-test`** on the guest — `/proc`, `ClockCycles` and the pulse round trip all
   report OK, and the census enumerates the live threads.
2. **Cockpit at `:8080`** — click *Run 1 kHz jitter test* and watch the latency timeline fill
   from the live event stream.
3. **Simulate priority inversion** — the **351.45 ms** spike lands on the chart and in
   *Real-Time Diagnostics*, with `PTHREAD_PRIO_NONE` named as the cause.
4. **Simulate client crash (COIDDEATH)** — the crash chip increments, the diagnostic names the
   dead pid, `pidin` shows it gone, and `pulsed` keeps serving.
5. **`cat /dev/pulse`** — the same attribution in plain text, then a burst run to close.

---

## Links

| | |
| --- | --- |
| Repository | <https://github.com/Moosa-natiezen/QNX-GlobalHackathon> |
| Hands-on codelab | [`docs/CODELAB.md`](CODELAB.md) |
| Evidence record | [`docs/evidence/qnx-8.0.0-run.md`](evidence/qnx-8.0.0-run.md) |
| README (results, quick start, API evidence) | [`README.md`](../README.md) |
| License | MIT — [`LICENSE`](../LICENSE) |

---

## Before you hit submit

- [ ] Replace `<https://youtu.be/VIDEO_ID>` above and in
      [`README.md`](../README.md#demo-video) with the real video URL (under 3 minutes).
- [ ] Attach the raw transcripts — `build.log`, `qemu-boot.log`, `selftest.log`, `stress.log`,
      `pidin.txt`, `sin.txt` — beside [`docs/evidence/qnx-8.0.0-run.md`](evidence/qnx-8.0.0-run.md).
- [ ] Confirm the repository is public and the *About* section still points at the codelab.
- [ ] Re-read any claim you edited: if it was not run on QNX 8.0, it must say **UNVERIFIED**.
