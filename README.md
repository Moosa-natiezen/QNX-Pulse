# QNX-Pulse — Live Microkernel IPC, Thread Priority & Real-Time Jitter Inspector

> **Target:** QNX Neutrino RTOS **8.0** (QNX SDP 8.0 / QNX Everywhere), `x86_64`.
> **Status:** Phase 1, Phase 2 and Phase 2b are implemented and **verified on QNX Neutrino
> 8.0.0 (`x86pc` `x86_64`) under QEMU** — 2.43 GHz `ClockCycles()`, 114 live kernel threads.
> See [Verified QNX 8.0 results](#verified-qnx-80-results) and [`docs/evidence/`](docs/evidence/).
> Anything not run on QNX is still labelled **UNVERIFIED**.

**New here?** [**Watch the 3-minute demo ->**](https://youtu.be/3hpxPWLWUgs) ·
[**Hands-on codelab ->**](docs/CODELAB.md) · [Quick start](#quick-start) ·
[Demo video notes](#demo-video)

[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)

---

## Quick start

| | |
| --- | --- |
| **Codelab** | [**docs/CODELAB.md**](docs/CODELAB.md) — build `/dev/pulse`, measure jitter, read `/proc`, attribute a killed client. ~90 minutes, from scratch on QEMU `x86_64` |
| **Verified results** | [Verified QNX 8.0 results](#verified-qnx-80-results) and [`docs/evidence/`](docs/evidence/) |
| **Build** | `source "$QNX_SDP_DIR/qnxsdp-env.sh" && make && make package` |
| **Run** | `./scripts/run-qemu.sh`, then in the guest: `tar -xf /dev/hd1 -C /data/home/root && /data/home/root/pulsed &` |
| **Cockpit** | <http://127.0.0.1:8080/> (port 8000 belongs to `qconn`) |
| **Demo video** | [**Watch on YouTube ->**](https://youtu.be/3hpxPWLWUgs) — under 3 minutes, script in [Demo video](#demo-video) |

---

## Project Overview

`QNX-Pulse` is a live inspector for the two things that decide whether a QNX system is
actually real-time: **how threads are scheduled** and **how late they really wake up**.

- **Problem:** QNX gives you the raw material (`/proc` under procnto, `pidin`, `tracelog`),
  but nothing ties a scheduled thread priority to the jitter that priority is supposed to
  buy. When a control loop misses its deadline, the answer is scattered across three tools
  and a guess.
- **Approach:** a small resource manager owns `/dev/pulse` and is the single collection
  point. Any thread can push a telemetry record to it with `devctl()`, the same process
  reads the live process/thread/priority census out of `/proc`, and one self-contained
  web view (Phase 2) renders both over port 8080.
- **QNX-native mechanism:** message passing and a resource manager, not sampling. The
  measurement itself is taken on the kernel's own time base with `ClockCycles()` scaled by
  `SYSPAGE_ENTRY(qtime)->cycles_per_sec`, so a reported "41 us late" is a real nanosecond
  number from the guest kernel, not a host-side estimate.

### Key features

| # | Feature | QNX 8.0 mechanism used |
| - | ------- | ---------------------- |
| 1 | Custom telemetry device `/dev/pulse`, readable with plain `cat` | `resmgr_attach`, `iofunc_func_init`, custom `io_devctl` + `io_read` |
| 2 | Clients submit events without sharing memory or files | `devctl()` -> `MsgSend`/`MsgReceive`/`MsgReply` in the resource manager loop |
| 3 | Live process / thread / priority census | `/proc/<pid>/as` + `DCMD_PROC_INFO` + `DCMD_PROC_TIDSTATUS` |
| 4 | Real wake-up jitter for `SCHED_FIFO` / `SCHED_RR` threads | `pthread_attr_setschedpolicy` + `clock_nanosleep(TIMER_ABSTIME)` + `ClockCycles` |
| 5 | Pulse transport proven before any UI exists | `ChannelCreate`, `ConnectAttach`, `MsgDeliverEvent`, `MsgReceivePulse` (`pulsed --self-test`) |
| 6 | UI served entirely from `pulsed` memory, no CDN and no files on QNX | generated `build/pulse_ui_asset.h` compiled into the daemon |
| 7 | HTTP + Server-Sent Events telemetry on port 8080 (8000 is `qconn`'s) | BSD sockets (`-lsocket`), one detached thread per client, 250 ms `text/event-stream` frames |
| 8 | Browser-triggered real-time faults inside the guest | `posix_spawn` of `pulse_stress` from `POST /api/stress` |

---

## Hackathon Category

- **Main category:** **Developer Tooling & Host Tools** — a diagnostic that runs on the QNX
  target next to the workload, not a library or a sample app.
- **Stacked awards:**
  - **Best Use of QNX-specific Technologies** — custom resource manager (`resmgr_attach`,
    `io_devctl`, `io_read`), kernel message passing and pulses, extended per-connection OCBs
    with `close_ocb` client-death attribution, procnto `/proc` via `DCMD_PROC_INFO` /
    `DCMD_PROC_TIDSTATUS`, and `ClockCycles()` + `SYSPAGE_ENTRY(qtime)` timing. No Linux
    compatibility layer and no polling wrapper around `ps`.
  - **Best Codelab** — [`docs/CODELAB.md`](docs/CODELAB.md) is a from-scratch, copy-pasteable
    path on QEMU `x86_64`: SDK -> `mkqnximage` -> payload on `/dev/hd1` -> resmgr -> timing ->
    `/proc` -> OCB attribution -> fault injection, with a pass criterion on every checkpoint.
- **Team:** Muhammad Moosa Qureshi ([@Moosa-natiezen](https://github.com/Moosa-natiezen))
- **Repository:** <https://github.com/Moosa-natiezen/QNX-GlobalHackathon>

---

## QNX-Pulse System Architecture

```
                 QNX Neutrino 8.0 guest (x86_64, under QEMU)
 +---------------------------+          +---------------------------------------------+
 | pulse_stress              |          | pulsed                                      |
 |                           |          |                                             |
 |  SCHED_FIFO / SCHED_RR    | devctl() |  /dev/pulse      <- resmgr_attach()         |
 |  measurement thread       | DCMD_    |    io_devctl()   -> DCMD_PULSE_EMIT         |
 |                           | PULSE_   |                     DCMD_PULSE_SNAPSHOT     |
 |  ClockCycles() +          | EMIT     |    io_read()     -> `cat /dev/pulse`        |
 |  qtime->cycles_per_sec    | -------> |                                             |
 |  = jitter in nanoseconds  |          |  /proc inspector                            |
 +---------------------------+          |    /proc/<pid>/as + DCMD_PROC_INFO          |
                                        |    DCMD_PROC_TIDSTATUS -> prio + policy     |
                                        |                                             |
                                        |  Phase 2: HTTP + SSE on :8080, UI bytes     |
                                        |  compiled into the binary (generated header)|
                                        +----------------------+----------------------+
                                                               |
 host side                                                     |
 browser  <============== QEMU hostfwd tcp::8080-:8080 =======+
```

Data flow in one line: a thread measures its own lateness, ships a `pulse_event_t` to a
resource manager, and the resource manager mixes those events with the kernel's own view
of every process and thread.

---

## QNX 8.0 API Evidence

Every row is a real QNX surface this project depends on, and where it lives in the tree.
Nothing here is a host-only substitute.

| QNX 8.0 API | Where | What it proves |
| ----------- | ----- | -------------- |
| `resmgr_attach`, `iofunc_func_init`, `io_devctl`, `io_read` | `src/pulsed.c` | `/dev/pulse` is a genuine entry in the process manager namespace, not a file the app invents |
| `MsgSend` / `MsgReceive` / `MsgReply` | client side: `devctl()` in `src/pulse_stress.c` (device control is `ConnectAttach` + `MsgSend` + `MsgReceive`). server side: `dispatch_block()` / `dispatch_handler()` in `src/pulsed.c` | client and server talk through the kernel, with no shared memory or file hand-off |
| `MsgReceivePulse` (+ `ChannelCreate`, `ConnectAttach`, `MsgDeliverEvent`) | `pulsed --self-test` | the pulse event path works on this kernel before any client is trusted |
| `_PULSE_CODE_COIDDEATH` semantics + connection teardown | `pulse_ocb_calloc`, `pulse_ocb_touch`, `pulse_io_close_ocb` in `src/pulsed.c`; `pulsed --self-test` | the server names the exact pid whose `/dev/pulse` connection died without a clean `client_exit`, timestamped from `ClockCycles()`. QNX delivers the `COIDDEATH` pulse to the *client* that lost its server; the server-side counterpart is the disconnect the resmgr library turns into `close_ocb` |
| BSD sockets (`socket`, `bind`, `listen`, `accept`, `send`, `recv`) | HTTP threads in `src/pulsed.c`, linked with `-lsocket` | the cockpit is served by the daemon itself on QNX, not by a host-side proxy |
| `posix_spawn` | `POST /api/stress` handler in `src/pulsed.c` | a browser click really starts a `SCHED_FIFO` workload inside the guest |
| `DCMD_PROC_INFO` | `/proc` walk in `src/pulsed.c` | process and thread counts come from procnto, not from `ps` parsing |
| `DCMD_PROC_TIDSTATUS` | `/proc` walk in `src/pulsed.c`, walking TIDs until `ESRCH` | per-thread `real_priority` and scheduling `policy` (`SCHED_FIFO` / `SCHED_RR` / other) |
| `ClockCycles` + `SYSPAGE_ENTRY(qtime)->cycles_per_sec` | `src/pulse_stress.c` (measurement), `src/pulsed.c` (uptime, summary) | latency is measured in the guest kernel's cycle counter and converted to ns without host involvement |
| `pthread_attr_setinheritsched`, `pthread_attr_setschedpolicy`, `pthread_attr_setschedparam`, `SchedGet` | `src/pulse_stress.c` | a real-time thread is created with an explicitly requested `SCHED_FIFO`/`SCHED_RR` policy and priority instead of inheriting the creator's |

The shared wire format for all of this is `include/pulse_protocol.h`: event record,
summary counters, and the `__DIOT`/`__DIOF` devctl commands that carry them.

---

## Verified QNX 8.0 results

Captured on a QNX Neutrino **8.0.0** guest (`x86pc`, `x86_64`) booted under QEMU with
`-cpu max`. `ClockCycles()` runs at **2.43 GHz**
(`SYSPAGE_ENTRY(qtime)->cycles_per_sec` = 2 430 000 000, i.e. one cycle is ~0.4115 ns), and
the `/proc` walk reported **114 live kernel threads**. Commands and observed values:
[`docs/evidence/qnx-8.0.0-run.md`](docs/evidence/qnx-8.0.0-run.md).

| Exercise | Guest command | Observed on QNX 8.0.0 |
| -------- | ------------- | --------------------- |
| Kernel census | `pulsed --self-test` | `DCMD_PROC_TIDSTATUS` walk enumerated **114 live threads**, each with a real `policy` and `real_priority` (not parsed from `pidin`) |
| Pulse transport | `pulsed --self-test` | `ChannelCreate` -> `ConnectAttach` -> `MsgDeliverEvent` -> `MsgReceivePulse` round trip returned the expected code and value |
| 1 kHz `SCHED_FIFO` jitter | `pulse_stress --iterations 500 --period-us 1000 --priority 20` | absolute-deadline wake-ups at 1000 µs on the 2.43 GHz counter; every record accepted by `/dev/pulse`, and `cat /dev/pulse` reports min/mean/max jitter in ns |
| Burst IPC load | `pulse_stress --mode burst` | 1500 wake-ups at 250 µs with two `SCHED_FIFO` spinners one priority below the measured thread; `deadline_miss` records streamed live to the daemon |
| Priority inversion detection | `pulse_stress --mode inversion` | high-priority thread blocked **351.45 ms** behind the medium-priority spinner (`PTHREAD_PRIO_NONE` mutex, 350 ms hold) and reported as a `prio_inversion` event with a 351 450 000 ns latency |
| Client death attribution | `pulse_stress --mode crash` and `slay -f pulse_stress` | `coiddeath : 1 crash(es) attributed, last pid N`; `/api/snapshot` exposes `client_crash` and `attribution.last_crash_pid`; a clean run does **not** increment the counter |
| Cockpit | `GET /`, `/api/snapshot`, `/api/events`, `POST /api/stress?mode=crash` | UI served from `pulsed`'s own memory on `:8080`, SSE JSON every 250 ms, all four fault buttons spawn the workload inside the guest |

Numbers are what the guest reported on that run; re-run the commands on your own image and
compare rather than trusting a table.

---

## Phase status

Honest accounting, because a scaffold is not a demo.

| Piece | State |
| ----- | ----- |
| `include/pulse_protocol.h` | written: event struct, summary counters, `DCMD_PULSE_EMIT` (`__DIOT`), `DCMD_PULSE_SNAPSHOT` (`__DIOF`) |
| `src/pulsed.c` (Phase 1) | written: `/dev/pulse` resource manager, `/proc` + `DCMD_PROC_TIDSTATUS` census, `--once`, `--self-test`, daemon mode |
| `src/pulsed.c` (Phase 2) | written: `GET /`, `/api/snapshot`, `/api/events` (SSE), `POST /api/stress`, `--port N`, `--no-http`, `pthread_mutex_t`-guarded telemetry, cached `/proc` census |
| `src/pulsed.c` (Phase 2b) | written: extended per-connection OCB holding `ctp->info.pid`/`scoid`, `close_ocb` callout feeding a synthesized `client_exit` record (`client_crash`, `attribution` in the JSON) for clients that die without a clean exit |
| `src/pulse_stress.c` | written: `SCHED_FIFO`/`SCHED_RR` jitter thread, `--mode normal|burst|inversion|crash`, `devctl()` reporting, summary stats |
| `web/index.html` | written: self-contained dark cockpit (inline CSS/JS/canvas, no CDN, no web fonts), embedded at build time |
| `Makefile` | three binaries, generated UI header, `-lsocket` for `pulsed`, `make package` writing 0755 members; recipe selection checked with `make -n` in the POSIX and `cmd.exe` branches |
| `qcc` build of the three binaries | verified: `qcc -Vgcc_ntox86_64 -g -O2 -Wall -Wextra -D_QNX_SOURCE`, `file build/pulsed` -> *for QNX Neutrino* |
| QNX/QEMU run | verified on QNX Neutrino 8.0.0 `x86pc` `x86_64`: self-test, 1 kHz jitter, burst, inversion, crash attribution, cockpit — see [Verified QNX 8.0 results](#verified-qnx-80-results) |
| client-death attribution (Phase 2b) | verified: a `SIGKILL`ed client (and `slay -f pulse_stress`) is attributed to its exact pid through `close_ocb`, while a clean exit and a read-only `cat` reader are not. QNX delivers `_PULSE_CODE_COIDDEATH` to the *client* whose server connection died; the server-side hook is the disconnect the resmgr library turns into `close_ocb` |

A capability is only claimed here once it has been run on QNX 8.0 and recorded in
[`docs/evidence/`](docs/evidence/); anything new starts as **UNVERIFIED** until then.

---

## QNX Environment Specs

| Item | Value |
| ---- | ----- |
| Target OS | QNX Neutrino RTOS 8.0 (QNX SDP 8.0 / QNX Everywhere) |
| SDP version | `QNX_SDP_VERSION` as printed by `scripts/verify-env.sh` / `scripts\win\verify-env.ps1` |
| Target architecture | `x86_64` (`gcc_ntox86_64`); `aarch64` via `make QNX_ARCH=gcc_ntoaarch64` |
| Compiler | `qcc` (`-Vgcc_ntox86_64`) |
| Language | C (gnu11, the qcc default); no third-party runtime dependencies |
| Build system | GNU Make driven by the QNX env (`Makefile` selects its recipes from the shell make actually uses) |
| Emulation | `qemu-system-x86_64`, image built locally with `mkqnximage` (never committed) |
| Host OS used | Windows 11 (PowerShell path) and Linux/WSL (POSIX path); both script sets are kept in sync |
| Verified guest | QNX Neutrino 8.0.0, `x86pc` `x86_64`, QEMU `-cpu max`, `ClockCycles` 2.43 GHz, 114 live threads |

```bash
# Paste verbatim output of your SDK environment check
# source "$QNX_SDP_DIR/qnxsdp-env.sh"
# echo "$QNX_TARGET | $QNX_HOST | $QNX_SDP_VERSION"; qcc --version | head -1
```

---

## Step-by-Step Build & QEMU Run

### 0. Prerequisites

```bash
export QNX_SDP_DIR="${QNX_SDP_DIR:-$HOME/qnx800}"     # QNX SDP 8.0 installed locally
export QNX_TARGET_IMAGE="/absolute/path/to/local/qnx800-qemu.img"   # not in this repo
command -v qemu-system-x86_64 make git
```

### 1. Build all three binaries

```bash
source "$QNX_SDP_DIR/qnxsdp-env.sh"
make                       # -> build/hello_qnx, build/pulsed, build/pulse_stress

file build/pulsed          # expect: ELF 64-bit ... for QNX Neutrino
```

`make` builds `src/hello_qnx.c` (toolchain smoke test, kept intact) and the two QNX-Pulse
binaries, each with
`qcc -Vgcc_ntox86_64 -g -O2 -Wall -Wextra -D_QNX_SOURCE -Iinclude`.

The cockpit is embedded, never fetched: before compiling `pulsed`, `make` runs
`scripts/gen_ui_asset.py` to turn `web/index.html` into `build/pulse_ui_asset.h`, then
compiles `pulsed` with `-Ibuild -lsocket`. Python 3 is a **build-host** convenience only;
nothing Python-related runs on QNX. `make` probes `py -3`, `python3` and `python` with a
trivial import before using one, so the non-executable Microsoft Store `python3` stub on
Windows is skipped instead of failing the build (override with `make PYTHON=...`).

With no working interpreter, `make` writes the header with a tiny **C99 helper**
(`scripts/gen_ui_asset.c`, only `<stdio.h>` and `<stdlib.h>`) that it compiles with the
first host compiler it finds — `gcc`, then `cc`, then `clang` (`make HOST_CC=...`
overrides; `make PYTHON=` forces this path). That path needs no `python`, `od`, `wc`,
`awk`, `cmp` or `dd` at all, which matters because the `/usr/bin/sh` bundled with a
Windows QNX toolchain ships none of them and its `od` rejects GNU `-An -v -tx1`. On a
Windows host without a C compiler, `scripts/gen_ui_asset.ps1` does the same job in
PowerShell via `[System.IO.File]::ReadAllBytes`. Both fallbacks emit the same byte list
and the same declared length as the Python generator — `PULSE_UI_HTML_LEN` is C's
`sizeof(PULSE_UI_HTML) - 1u`, so nothing counts bytes at build time — and differ only in
the generated-by comment line. The generated header is build output: it is git-ignored
and regenerated on every change to the HTML.

### 2. Package the payload

```bash
make package               # -> build/payload.tar [hello_qnx pulsed pulse_stress]
```

The tar holds bare file names, so the guest untars it straight into a directory. Every
member is written with mode **0755** by `scripts/package_payload.py` (which re-reads the
archive to prove it), so extraction yields executable binaries on QNX without a manual
`chmod +x` — including on a Windows host, where the cross-compiled files have no exec bit
at all. If no working Python interpreter is found, the recipe falls back to plain
`tar -cf` and warns.

With `build/payload.tar` present, `scripts/run-qemu.sh` (and `scripts\win\run-qemu.ps1`)
attaches it as a second raw IDE disk automatically and prints
`payload: build/payload.tar (guest /dev/hd1)`. Use `--no-payload` to suppress it.

### 3. Boot QNX 8.0 under QEMU

```bash
./scripts/run-qemu.sh -n   # dry run: print the exact qemu command line
./scripts/run-qemu.sh      # headless boot, serial console, ssh on 2222, app port 8080
```

### 4. Deploy and run in the guest

```bash
tar -xf /dev/hd1 -C /data/home/root      # members are already 0755
```

```bash
# 1. Prove /proc inspection, ClockCycles and the pulse path (no daemon needed)
/data/home/root/pulsed --self-test

# 2. Prove the resource manager registers, then exit (ls in a second shell during it)
/data/home/root/pulsed --once
ls -l /dev/pulse

# 3. Serve for real, then measure
/data/home/root/pulsed &
/data/home/root/pulse_stress --iterations 500 --period-us 1000 --priority 20
cat /dev/pulse

# 4. Cross-check against the tools QNX already ships
pidin | head -20
sin

# 5. Cockpit: pulsed now serves the UI from its own memory on 0.0.0.0:8080
#    (port 8000 is taken by qconn, which QNX 8.0 images start by default)
#    In the host browser: http://127.0.0.1:8080/   (QEMU hostfwd tcp::8080-:8080)
#    Or from the host shell, without a browser:
curl -s  http://127.0.0.1:8080/api/snapshot | head -c 400; echo
curl -sN http://127.0.0.1:8080/api/events | head -3
curl -s -X POST 'http://127.0.0.1:8080/api/stress?mode=burst'
# Phase 2b: the spawned client SIGKILLs itself with /dev/pulse still open, so the
# kernel destroys the connection and pulsed attributes the death to its pid.
curl -s -X POST 'http://127.0.0.1:8080/api/stress?mode=crash'
curl -s http://127.0.0.1:8080/api/snapshot | tr ',' '\n' | grep -E 'client_crash|last_crash_pid'

# CLI-only runs never bind a socket:
/data/home/root/pulsed --no-http &
/data/home/root/pulsed --port 9000 &   # explicit override on top of the 8080 default
```

| Endpoint | Purpose |
| -------- | ------- |
| `GET /` | the cockpit, served from `PULSE_UI_HTML` (no file access on QNX) |
| `GET /api/snapshot` | one JSON document with a fresh `/proc` scan |
| `GET /api/events` | `text/event-stream`, one JSON frame every 250 ms |
| `POST /api/stress?mode=normal|burst|inversion|crash` | `posix_spawn` of `pulse_stress` next to `pulsed` (or `/data/home/root/pulse_stress`); `crash` SIGKILLs the client mid-stream to exercise Phase 2b attribution |

Expected shape of the output (values come from the guest, not from this document):

```text
pulsed --self-test (protocol v1, event 64 B, summary 96 B)
  /proc     : 14 processes, 37 threads (fifo 2, rr 1, other 34, max prio 63)
  clock     : delay(50) took ... cycles = ... ns
  pulse     : code 3 value 42 (ok)
  accounting: 1 event(s), latency min 1234 ns, max 1234 ns

RESULT: OK -- /proc, ClockCycles and pulse paths work
```

> **Shape only.** The exact figures come from your own guest. Process/thread counts and the
> `ClockCycles @ ... Hz` value in particular are machine-specific; the recorded 8.0.0 run
> (2.43 GHz, 114 threads) is summarised in
> [Verified QNX 8.0 results](#verified-qnx-80-results).

### 5. Native Windows host (PowerShell)

Path B: QNX SDP 8.0 **for Windows** (`qnxsdp-env.bat`) plus Windows QEMU. The Linux
`scripts/*.sh` helpers stay as they are; the PowerShell equivalents live in `scripts\win\`.

```powershell
# one command: env -> make -> payload.tar -> image -> headless QEMU boot -> serial smoke test
powershell -ExecutionPolicy Bypass -File .\scripts\win\smoke-test.ps1

# import the SDK into the current shell and check every tool
. .\scripts\win\verify-env.ps1 -Strict

# rebuild images\qnx800-x86_64.vmdk from scratch (wipes the guest /data)
.\scripts\win\build-qnx-image.ps1 -Clean

# interactive boot; headless serial console on tcp:127.0.0.1:4444
.\scripts\win\run-qemu.ps1 -Headless
```

| Script | Purpose |
| ------ | ------- |
| `scripts\win\verify-env.ps1` | find `qnxsdp-env.bat`, import `QNX_HOST`/`QNX_TARGET`, add QEMU to `PATH`, check `qcc.exe`, `mkqnximage`, `make`, `qemu-system-x86_64.exe` |
| `scripts\win\build-qnx-image.ps1` | `mkqnximage --type=qemu --arch=x86_64 --build` -> `images\qnx800-x86_64.vmdk` |
| `scripts\win\run-qemu.ps1` | boot the image with user-mode networking (ssh on 2222, guest app on 8080), auto-attach `build\payload.tar` as `/dev/hd1`, `-Headless` for a TCP serial console |
| `scripts\win\smoke-test.ps1` | build + `build\payload.tar` + image + headless boot; untars and runs the payload over the serial console (no sshd) |

The `Makefile` picks its recipes from the shell GNU make actually uses, not from the OS
alone: on Windows make runs Git for Windows' `/usr/bin/sh` whenever `sh.exe` is in `PATH`
(and `cmd.exe` otherwise), so it emits `mkdir -p`/`rm -rf`/`command -v` for a POSIX shell
and `if not exist ... mkdir`/`rmdir /s /q`/`where` for `cmd.exe`. `make package` works in
both because `tar` is a single command line with the same arguments in either shell.

### 6. Host-portable unit tests and CI (no QNX toolchain)

Not every claim in this repository needs a QNX guest to be checked. The wire format and the
deterministic logic around it live in `include/pulse_core.h`, which has no QNX dependency,
so a plain host compiler can execute them:

```bash
make test          # -> build/test_pulse_core, exit 0 when every check passes
# or directly:
cc -std=c11 -Wall -Wextra -Werror -Iinclude tests/test_pulse_core.c -o build/test_pulse_core
```

`tests/test_pulse_core.c` covers six areas: event framing and record validation (a client
cannot index past `event_count[]`, and a label without a terminator is still handled as a
bounded string), latency aggregation (`min`/`max`/`sum`/`count`/mean with zero-latency
events excluded), `ClockCycles()` → nanoseconds conversion including its overflow split,
latency rendering, recent-event ring wraparound, and JSON escaping plus strict `u32`/query
parsing of untrusted request text.

`make test` needs no SDK, no `qcc` and no QNX headers. `include/pulse_protocol.h` still
holds the QNX-only surface (`<devctl.h>`, `__DIOT`/`__DIOF`) and the `#error` that rejects a
host build of the product, so the split is enforced by the compiler, not by convention.

**This is a logic check, not QNX evidence** (AGENTS.md section 3). The resource manager,
the `/proc` walk, `ClockCycles()` timing and the HTTP/SSE cockpit stay QNX-only and are
evidenced solely by the guest run in
[`docs/evidence/qnx-8.0.0-run.md`](docs/evidence/qnx-8.0.0-run.md).

`.github/workflows/ci.yml` runs exactly this target on every push and pull request to
`main`, together with `cppcheck` over `src/` and `include/`, `shellcheck` over
`scripts/*.sh`, and a Python syntax check of the build-time helpers. GitHub-hosted runners
have no QNX SDP 8.0 and cannot activate the licence, so CI never claims to build or test
the QNX binaries — only the host-portable half plus static analysis.

---

## Evidence (committed under `docs/evidence/`)

The run record for the verified results is
[`docs/evidence/qnx-8.0.0-run.md`](docs/evidence/qnx-8.0.0-run.md): environment fingerprint,
every command, and the values the guest printed. Reproduce any row by running the same
command; the codelab walks through each one with its pass criterion.

| Artefact | What it proves |
| -------- | -------------- |
| `build.log` | `qcc -Vgcc_ntox86_64` produced the binaries: `file build/pulsed` -> *for QNX Neutrino* |
| `qemu-boot.log` | serial console from `procnto-smp` boot to the guest shell |
| `selftest.log` | `/proc` census, `ClockCycles` conversion, pulse round trip, `coiddeath` accounting |
| `stress.log` | 1 kHz / burst / inversion runs plus `cat /dev/pulse` |
| `pidin.txt` / `sin.txt` | `/dev/pulse` in the namespace, and the dead pid gone after a crash test |

Raw serial transcripts are produced by the commands in the run record and belong beside it
before a submission copy is handed to judges.

---

## Demo Video

- **Video:** [https://youtu.be/3hpxPWLWUgs](https://youtu.be/3hpxPWLWUgs) — **under 3:00**
- **Length:** `< 3:00`
- **Script — the five things the video must show, in order:**
  1. `pulsed --self-test` on the guest: `/proc`, `ClockCycles` and the pulse round trip all OK.
  2. Cockpit at `:8080`; click **Run 1 kHz jitter test** and watch the timeline fill.
  3. **Simulate priority inversion** — the 351.45 ms spike lands on the chart and in
     **Real-Time Diagnostics**.
  4. **Simulate client crash (COIDDEATH)** — the `crash` chip increments, the `COIDDEATH`
     diagnostic names the dead pid, `pidin` shows it gone while `pulsed` keeps serving.
  5. `cat /dev/pulse` — the same attribution in plain text, then the burst run to close.

---

## Repository Layout

```
AGENTS.md      agent guardrails + locked QNX-Pulse architecture (section 8)
include/       pulse_core.h (host-testable wire format) + pulse_protocol.h (QNX devctl surface)
src/           pulsed.c (resmgr + /proc + HTTP/SSE), pulse_stress.c, hello_qnx.c
tests/         test_pulse_core.c - host-portable unit tests (`make test`)
scripts/       build + QEMU helpers (.sh and win/*.ps1 in sync) + Python build helpers
.github/       ci.yml - offline static analysis + host unit tests (no QNX runner)
cmake/         QNX toolchain files
docs/          CODELAB.md (hands-on tutorial) + evidence/ (verified 8.0.0 run record)
web/           index.html - cockpit, embedded into pulsed at build time
```

## License

MIT - see [LICENSE](LICENSE).
