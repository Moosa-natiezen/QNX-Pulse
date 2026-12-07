# ---------------------------------------------------------------------------
# Minimal GNU Make build for QNX-Pulse (QNX SDP 8.0, x86_64).
#
# Linux / macOS / WSL (sh):
#   source scripts/verify-env.sh     # exports QNX_HOST / QNX_TARGET / PATH
#   make                             # -> build/hello_qnx   (QNX x86_64 ELF)
#                                       build/pulsed
#                                       build/pulse_stress
#   make package                     # -> build/payload.tar (guest /dev/hd1)
#   make clean
#
# Native Windows (QNX SDP 8.0 for Windows + GNU make.exe):
#   . .\scripts\win\verify-env.ps1   # PowerShell: sets QNX_HOST / QNX_TARGET
#   make                             # from cmd.exe or Git Bash, both work
#
# Override the variant with:  make QNX_ARCH=gcc_ntoaarch64
#
# BUILD-TIME HELPERS (Python 3, optional)
#   Two helpers run at build time, never on the target:
#     scripts/gen_ui_asset.py     web/index.html -> build/pulse_ui_asset.h
#     scripts/package_payload.py  build/payload.tar with explicit 0755 modes
#   No interpreter is assumed. `py -3`, `python3` and `python` are probed with a
#   trivial import, so the Microsoft Store stub at ...\WindowsApps\python3
#   ("Permission denied") is skipped instead of breaking the build. Override
#   with:  make PYTHON=/path/to/python3     (make PYTHON= forces the fallback)
#   With no working interpreter, build/pulse_ui_asset.h is written by a tiny
#   C99 helper (scripts/gen_ui_asset.c) compiled with the host C compiler
#   (gcc/cc/clang), so the build needs no python, od, wc, awk, cmp or dd at
#   all -- the /usr/bin/sh shipped with a Windows QNX toolchain lacks all of
#   them. On Windows without a compiler, a PowerShell fallback
#   (scripts/gen_ui_asset.ps1, using [IO.File]::ReadAllBytes) is used instead.
#   `make package` still degrades to plain `tar -cf` with a warning, so neither
#   goal fails on a Python-less host.
#
# WHICH SHELL RUNS THE RECIPES
# GNU make on Windows runs sh.exe when it finds one in PATH (Git for Windows
# ships /usr/bin/sh) and cmd.exe otherwise, whatever shell you typed `make` in.
# So every recipe below is selected from the shell make actually uses
# ($(SHELL)), never from $(OS) alone: `if not defined ...` is never handed to
# /usr/bin/sh, and `command -v` is never handed to cmd.exe.
#
# The QNX environment is validated with make's own ifndef/$(error), which needs
# no shell at all, so the diagnostic is identical in every shell.
# ---------------------------------------------------------------------------

QNX_ARCH   ?= gcc_ntox86_64
BUILD_DIR  ?= build
TARGET     ?= $(BUILD_DIR)/hello_qnx
APP        ?= $(BUILD_DIR)/pulsed
STRESS     ?= $(BUILD_DIR)/pulse_stress
PAYLOAD    ?= $(BUILD_DIR)/payload.tar
SRC        ?= src/hello_qnx.c
APP_SRC    ?= src/pulsed.c
STRESS_SRC ?= src/pulse_stress.c
PROTOCOL   ?= include/pulse_protocol.h

# The cockpit UI is embedded, never fetched: web/index.html is converted into a
# generated C header before pulsed is compiled (AGENTS.md 8.2). The header is
# build output, so it lives under build/ and is never committed.
UI_HTML    ?= web/index.html
UI_HEADER  ?= $(BUILD_DIR)/pulse_ui_asset.h
GEN_UI     ?= scripts/gen_ui_asset.py
PACKAGER   ?= scripts/package_payload.py

# Everything `make` builds and `make package` ships to the guest.
BINARIES := $(TARGET) $(APP) $(STRESS)

# Make predefines CC=cc, so only replace that default (never a user override).
ifeq ($(origin CC),default)
CC := qcc
endif

# -Iinclude lives in CPPFLAGS so that `make CFLAGS=...` cannot drop the
# project headers by accident.
CPPFLAGS ?= -Iinclude
CFLAGS   ?= -V$(QNX_ARCH) -g -O2 -Wall -Wextra -D_QNX_SOURCE
LDFLAGS  ?=
OBJDUMP  ?= ntox86_64-objdump

# pulsed serves the cockpit over BSD sockets; QNX keeps those in libsocket.
LDFLAGS_PULSED ?= -lsocket

# --- which shell will run the recipes ---------------------------------------
# /bin/sh, bash, dash, zsh, and Git for Windows' C:/.../usr/bin/sh.exe all end
# in something containing "sh"; cmd.exe does not.
ifneq (,$(findstring sh,$(notdir $(SHELL))))
POSIX_SH := 1
else
POSIX_SH := 0
endif

# --- Python for the build-time helpers (optional, probed) -------------------
# Never trust the first `python3` on PATH. On Windows the Microsoft Store alias
# (C:/Users/<user>/AppData/Local/Microsoft/WindowsApps/python3.exe) is a stub
# that dies with "Permission denied" yet still shadows a real interpreter that
# is installed later in PATH. So every candidate is probed with a cheap import
# and only one that actually runs is kept. `py -3` first: on Windows that is
# where Python really is registered. Override with: make PYTHON=/path/to/python3
ifeq ($(POSIX_SH),1)
PYTHON_PROBE_REDIRECT = >/dev/null 2>&1
else
PYTHON_PROBE_REDIRECT = >NUL 2>&1
endif

# $(call probe_python,<candidate>) expands to <candidate> when it runs Python 3.
define probe_python
$(shell $(1) -c "import sys" $(PYTHON_PROBE_REDIRECT) && echo $(1))
endef

# $(call probe_host_cc,<candidate>) expands to <candidate> when it runs.
define probe_host_cc
$(shell $(1) --version $(PYTHON_PROBE_REDIRECT) && echo $(1))
endef

ifeq ($(origin PYTHON),undefined)
PYTHON := $(strip $(call probe_python,py -3))
ifeq ($(PYTHON),)
PYTHON := $(strip $(call probe_python,python3))
endif
ifeq ($(PYTHON),)
PYTHON := $(strip $(call probe_python,python))
endif
endif

# --- Host C compiler for the C99 UI helper (optional, probed) ---------------
# Used when PYTHON is empty: scripts/gen_ui_asset.c is compiled on the host and
# run to emit build/pulse_ui_asset.h. No Unix CLI tools are needed for this.
# Probe gcc, then cc, then clang. Override with: make HOST_CC=/path/to/gcc
ifeq ($(origin HOST_CC),undefined)
HOST_CC := $(strip $(call probe_host_cc,gcc))
ifeq ($(HOST_CC),)
HOST_CC := $(strip $(call probe_host_cc,cc))
endif
ifeq ($(HOST_CC),)
HOST_CC := $(strip $(call probe_host_cc,clang))
endif
endif

# --- QNX environment gate (pure make syntax, no shell) ----------------------
# Checked at parse time for build goals only, so `make clean` still works on a
# machine without the SDK.
BUILD_GOALS := $(filter-out clean test,$(or $(MAKECMDGOALS),all))

ifneq (,$(BUILD_GOALS))
ifndef QNX_HOST
$(error QNX SDP 8.0 environment is not sourced - QNX_HOST is unset. Linux/WSL/macOS: source scripts/verify-env.sh | Windows: . ./scripts/win/verify-env.ps1)
endif
ifndef QNX_TARGET
$(error QNX SDP 8.0 environment is not sourced - QNX_TARGET is unset. Linux/WSL/macOS: source scripts/verify-env.sh | Windows: . ./scripts/win/verify-env.ps1)
endif
endif

# --- per-shell recipe fragments --------------------------------------------
ifeq ($(POSIX_SH),1)
MKDIR_BUILD  = mkdir -p "$(BUILD_DIR)"
REMOVE_BUILD = rm -rf "$(BUILD_DIR)"
CHECK_TOOL   = command -v $(CC) >/dev/null 2>&1 || { \
	  echo "error: '$(CC)' is not in PATH - QNX SDP 8.0 toolchain missing." >&2; \
	  echo "       run: source scripts/verify-env.sh   (Windows: . ./scripts/win/verify-env.ps1)" >&2; \
	  exit 1; }
SHOW_BINARY  = if command -v file >/dev/null 2>&1; then file "$(TARGET)"; \
	  else echo "[INFO] 'file' is not available - inspect with: $(OBJDUMP) -p \"$(TARGET)\""; fi
else
MKDIR_BUILD  = if not exist "$(BUILD_DIR)" mkdir "$(BUILD_DIR)"
REMOVE_BUILD = if exist "$(BUILD_DIR)" rmdir /s /q "$(BUILD_DIR)"
CHECK_TOOL   = where $(CC) >nul 2>&1 || (echo error: '$(CC)' is not in PATH - QNX SDP 8.0 toolchain missing. & echo        run: powershell -ExecutionPolicy Bypass -File scripts\win\verify-env.ps1 & exit /b 1)
SHOW_BINARY  = where file >nul 2>&1 && file "$(TARGET)" || echo [INFO] 'file' is not in PATH - inspect with: $(OBJDUMP) -p "$(TARGET)"
endif

.PHONY: all clean check-env verify package test
all: check-env $(BINARIES)

# $(info ...) prints without starting a shell, so the summary is byte-identical
# under /usr/bin/sh and cmd.exe.
check-env:
	$(info QNX_HOST   = $(QNX_HOST))
	$(info QNX_TARGET = $(QNX_TARGET))
	$(info CC         = $(CC))
	$(info PYTHON     = $(if $(strip $(PYTHON)),$(PYTHON),none - C99 helper fallback))
	$(info HOST_CC    = $(if $(strip $(HOST_CC)),$(HOST_CC),none))
	@$(CHECK_TOOL)

$(TARGET): $(SRC) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $< -o $@ $(LDFLAGS)
	@echo built: $@
	@$(SHOW_BINARY)

# Embed the cockpit UI before pulsed is compiled. Regenerated whenever the HTML
# or the generator changes; skipped if the bytes would be identical.
#
# With a working interpreter the Python helper writes the header. Without one,
# scripts/gen_ui_asset.c is compiled with $(HOST_CC) (gcc, cc or clang) and
# run to write the same bytes and the same length (as sizeof - 1), so `make`
# still produces a buildable pulsed. `make PYTHON=` forces this path; the
# resulting header differs only in its generated-by comment line.
#
# This needs no python, od, wc, awk, cmp or dd at all: the /usr/bin/sh shipped
# with a Windows QNX toolchain lacks every one of them. On a Windows host with
# no C compiler, scripts/gen_ui_asset.ps1 (PowerShell, [IO.File]::ReadAllBytes)
# is used instead. The length is C's sizeof(PULSE_UI_HTML) - 1u, so nothing
# counts bytes at build time. Each command stays on one physical line because
# make splits a recipe at newlines.
ifeq ($(strip $(PYTHON)),)
$(UI_HEADER): $(UI_HTML) scripts/gen_ui_asset.c scripts/gen_ui_asset.ps1 | $(BUILD_DIR)
	@set -e; \
	in="$(UI_HTML)"; out="$(UI_HEADER)"; \
	if [ ! -s "$$in" ]; then echo "error: cannot read $$in or it is empty" >&2; exit 1; fi; \
	if ! tr -d '\r' < "$$in" | grep -qi '<html' || ! tr -d '\r' < "$$in" | grep -qi '</html>'; then \
	  echo "error: $$in is not a complete HTML document" >&2; exit 1; \
	fi; \
	if [ -n "$(HOST_CC)" ]; then \
	  "$(HOST_CC)" -std=c99 -O2 -o "$$out.bin" scripts/gen_ui_asset.c && "$$out.bin" --input "$$in" --output "$$out"; \
	  rm -f "$$out.bin"; \
	elif [ "$(OS)" = "Windows_NT" ]; then \
	  powershell -NoProfile -ExecutionPolicy Bypass -File scripts/gen_ui_asset.ps1 -HtmlPath "$$in" -HeaderPath "$$out"; \
	else \
	  echo "error: no host C compiler (gcc/cc/clang) found and not on Windows_NT" >&2; exit 1; \
	fi
else
$(UI_HEADER): $(UI_HTML) $(GEN_UI) | $(BUILD_DIR)
	@$(PYTHON) "$(GEN_UI)" --input "$(UI_HTML)" --output "$(UI_HEADER)"
endif

# QNX-Pulse daemon: /dev/pulse resmgr + /proc inspector + embedded HTTP/SSE
# cockpit. -I$(BUILD_DIR) picks up the generated pulse_ui_asset.h; -lsocket is
# required for the QNX BSD socket calls in the HTTP thread.
$(APP): $(APP_SRC) $(PROTOCOL) $(UI_HEADER) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -I"$(BUILD_DIR)" $(CFLAGS) $< -o $@ $(LDFLAGS) $(LDFLAGS_PULSED)
	@echo built: $@

$(STRESS): $(STRESS_SRC) $(PROTOCOL) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $< -o $@ $(LDFLAGS)
	@echo built: $@

$(BUILD_DIR):
	@$(MKDIR_BUILD)

# Package the binaries as a tar so run-qemu.sh / run-qemu.ps1 can attach it as
# a second raw IDE disk (/dev/hd1 in the guest). The archive holds bare file
# names, so the guest can untar it straight into /data/home/root.
#
# Modes matter: `tar -cf` records whatever the host filesystem reports, and on
# Windows the cross-compiled binaries are not executable files at all, so a
# plain archive extracts as 0644 and the guest needs `chmod +x`. The Python
# helper writes every member with mode 0755 and re-reads the archive to prove
# it, so `tar -xf /dev/hd1` produces runnable binaries. If the interpreter is
# unavailable the recipe degrades to `tar -cf` and says so.
ifeq ($(POSIX_SH),1)
package: all
	@if [ -n "$(PYTHON)" ] && $(PYTHON) "$(PACKAGER)" --output "$(PAYLOAD)" --directory "$(BUILD_DIR)" \
	    --mode 755 $(notdir $(BINARIES)); then \
	  :; \
	else \
	  echo "[WARN] no working Python interpreter - falling back to plain tar -cf;" >&2; \
	  echo "[WARN] the guest may need 'chmod +x' after extraction." >&2; \
	  tar -cf "$(PAYLOAD)" -C "$(BUILD_DIR)" $(notdir $(BINARIES)) || exit 1; \
	fi
	@echo packaged: $(PAYLOAD) [$(notdir $(BINARIES))]
	@tar -tvf "$(PAYLOAD)"
else
package: all
	@$(PYTHON) "$(PACKAGER)" --output "$(PAYLOAD)" --directory "$(BUILD_DIR)" --mode 755 $(notdir $(BINARIES)) || (echo [WARN] no working Python interpreter - falling back to plain tar -cf & tar -cf "$(PAYLOAD)" -C "$(BUILD_DIR)" $(notdir $(BINARIES)))
	@echo packaged: $(PAYLOAD) [$(notdir $(BINARIES))]
	@tar -tvf "$(PAYLOAD)"
endif

# Re-check the produced binary really is a QNX Neutrino ELF.
ifeq ($(POSIX_SH),1)
verify: $(TARGET)
	@if command -v file >/dev/null 2>&1; then \
	  case "$$(file -b "$(TARGET)")" in \
	    *QNX*) echo "OK: $(TARGET) is a QNX Neutrino binary" ;; \
	    *) echo "error: $(TARGET) is not a QNX Neutrino binary" >&2; exit 1 ;; \
	  esac; \
	else \
	  echo "[INFO] 'file' is not available - check the ELF header with: $(OBJDUMP) -p \"$(TARGET)\"" >&2; \
	fi
else
verify: $(TARGET)
	@echo verify: cmd.exe has no 'case'; check the ELF header with $(OBJDUMP) -p "$(TARGET)"
	@$(SHOW_BINARY)
endif

clean:
	@$(REMOVE_BUILD)

# --- host-portable unit tests (no QNX toolchain) ---------------------------
# `make test` compiles tests/test_pulse_core.c with the *host* compiler and runs
# it. It needs no SDK, no qcc and no QNX headers: the test includes
# include/pulse_core.h, the QNX-free half of the wire format. GitHub Actions
# runs this exact target (.github/workflows/ci.yml), because a hosted runner
# cannot install QNX SDP 8.0 or activate its licence.
#
# This is a logic check and never QNX evidence (AGENTS.md section 3): it proves
# record validation, the latency arithmetic, ring indexing, JSON escaping and
# query parsing, not that the resource manager or ClockCycles() work on QNX.
# Those are covered only by docs/evidence/qnx-8.0.0-run.md.
#
# The recipe compiles on every invocation (test is .PHONY), so changing
# HOST_CC/TEST_CFLAGS -- e.g. to add -fsanitize=address -- really rebuilds.
TEST_BIN    ?= $(BUILD_DIR)/test_pulse_core
TEST_SRC    ?= tests/test_pulse_core.c
TEST_CFLAGS ?= -std=c11 -O2 -Wall -Wextra -Werror -Iinclude

ifeq ($(strip $(HOST_CC)),)
test:
	@echo "error: 'make test' needs a host C compiler (gcc/cc/clang); pass HOST_CC=/path/to/cc" >&2
	@exit 1
else
test: $(TEST_SRC) include/pulse_core.h | $(BUILD_DIR)
	$(HOST_CC) $(TEST_CFLAGS) $(TEST_SRC) -o $(TEST_BIN)
	@echo "running: $(TEST_BIN)"
ifeq ($(POSIX_SH),1)
	@./$(TEST_BIN)
else
	@$(TEST_BIN)
endif
endif
