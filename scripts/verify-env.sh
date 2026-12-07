#!/usr/bin/env bash
# ---------------------------------------------------------------------------
# scripts/verify-env.sh — validate the QNX SDP 8.0 cross-build environment.
#
#   source scripts/verify-env.sh        # export QNX_HOST / QNX_TARGET / PATH
#   ./scripts/verify-env.sh             # validate only; the exit status reports
#   ./scripts/verify-env.sh --strict    # also fail when QEMU is missing
#
# Overrides:
#   QNX_SDP_ROOT    SDK install root that contains qnxsdp-env.sh (~/qnx800)
#   QNX_SDP_ENV     explicit path to qnxsdp-env.sh
#   QNX_IMAGE_PATH  QNX 8.0 QEMU target image (checked, reported, not required)
#
# Exit codes:
#   0  environment is ready
#   1  QNX SDP 8.0 not found
#   2  SDK found but the environment is incomplete
#   3  cross-compiler (qcc / ntox86_64-gcc) not usable
#   4  qemu-system-x86_64 missing (reported by --strict only)
# ---------------------------------------------------------------------------

_QE_SOURCED=0
[ "${BASH_SOURCE[0]}" != "$0" ] && _QE_SOURCED=1

_qe_ok()   { printf '  [ OK ]   %s\n' "$*"; }
_qe_info() { printf '  [INFO]   %s\n' "$*"; }
_qe_warn() { printf '  [WARN]   %s\n' "$*" >&2; }
_qe_fail() { printf '  [FAIL]   %s\n' "$*" >&2; }

_qe_usage() {
    sed -n '3,20p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

# Print the install/override instructions shown whenever the SDK is missing.
_qe_install_help() {
    cat >&2 <<'EOF'
           QNX SDP 8.0 is required but was not found on this machine.
           Install it from the QNX Everywhere / QNX developer portal so that the
           environment script exists at one of:

             ~/qnx800/qnxsdp-env.sh          <- default install location
             /opt/qnx800/qnxsdp-env.sh
             /usr/local/qnx800/qnxsdp-env.sh

           Installed somewhere else? Point QNX_SDP_ROOT at the directory that
           holds qnxsdp-env.sh (not the qnx800/ subdirectory):

             export QNX_SDP_ROOT=/path/to/sdk-root
             source scripts/verify-env.sh

           Then confirm the ready state with:
             ./scripts/verify-env.sh --strict
EOF
}

# Locate the SDK root: $QNX_SDP_ROOT, $QNX_SDP_ENV, then the standard paths.
_qe_find_sdk() {
    local candidates=() dir pat
    [ -n "${QNX_SDP_ENV:-}" ]  && candidates+=("$(cd "$(dirname "$QNX_SDP_ENV")" 2>/dev/null && pwd)")
    [ -n "${QNX_SDP_ROOT:-}" ] && candidates+=("$QNX_SDP_ROOT")
    [ -n "${QNX_SDP_DIR:-}" ]  && candidates+=("$QNX_SDP_DIR")
    candidates+=(
        "$HOME/qnx800" /opt/qnx800 /usr/local/qnx800 /usr/qnx800
        /opt/qnx/qnx800 /usr/local/qnx/qnx800
    )
    # WSL and Git Bash locations of a Windows-side install.
    for pat in /mnt/c/Users/*/qnx800 /c/Users/*/qnx800 /mnt/c/qnx800 /c/qnx800; do
        for dir in $pat; do
            [ -d "$dir" ] && candidates+=("$dir")
        done
    done

    for dir in "${candidates[@]}"; do
        [ -n "$dir" ] && [ -d "$dir" ] || continue
        if [ -f "$dir/qnxsdp-env.sh" ] || [ -f "$dir/qnxsdp-env.bat" ]; then
            printf '%s\n' "$dir"
            return 0
        fi
    done
    return 1
}

# Repository root, so images/ built by scripts/build-qnx-image.sh is found.
_qe_repo_root() {
    cd "$(dirname "${BASH_SOURCE[0]}")/.." 2>/dev/null && pwd
}

# Best-effort search for a bootable QNX 8.0 target image.
_qe_find_image() {
    local pat f
    if [ -n "${QNX_IMAGE_PATH:-}" ] && [ -f "${QNX_IMAGE_PATH}" ]; then
        printf '%s\n' "$QNX_IMAGE_PATH"
        return 0
    fi
    for pat in \
        "$(_qe_repo_root)/images" \
        "${QNX_SDP_ROOT:-}/images" "${1:-}/images" \
        "$HOME/qnx800/images" /opt/qnx800/images \
        "${1:-}" "$HOME/qnx800" /opt/qnx800
    do
        [ -n "$pat" ] && [ -d "$pat" ] || continue
        for f in "$pat"/*.img "$pat"/*.vmdk "$pat"/*.qcow2 "$pat"/*.ifs; do
            [ -f "$f" ] && { printf '%s\n' "$f"; return 0; }
        done
    done
    return 1
}

_qe_main() {
    local strict=0
    case "${1:-}" in
        --strict) strict=1 ;;
        -h|--help) _qe_usage; return 0 ;;
        "") ;;
        *) _qe_fail "unknown argument: $1"; return 2 ;;
    esac

    printf '== QNX SDP 8.0 environment check ==\n'

    local root
    if root="$(_qe_find_sdk)"; then
        _qe_ok "SDK root found: $root"
    else
        _qe_fail "QNX SDP 8.0 not found (searched \$QNX_SDP_ROOT, \$HOME/qnx800, /opt/qnx800, /usr/local/qnx800, WSL user homes)."
        _qe_install_help
        return 1
    fi

    local env_script="$root/qnxsdp-env.sh"
    if [ ! -f "$env_script" ]; then
        if [ -f "$root/qnxsdp-env.bat" ]; then
            _qe_fail "only qnxsdp-env.bat found in $root — that is a Windows SDK."
            printf '           Use a Linux/macOS QNX SDP 8.0 install (or WSL with the Linux SDK);\n' >&2
            printf '           this script sources qnxsdp-env.sh, which the .bat-only package lacks.\n' >&2
        else
            _qe_fail "no qnxsdp-env.sh under $root"
        fi
        return 2
    fi

    # Source in the current shell so the exports reach the caller when sourced.
    _qe_info "sourcing $env_script"
    # shellcheck disable=SC1090
    if ! . "$env_script"; then
        _qe_fail "sourcing $env_script failed (see output above)"
        return 2
    fi

    local rc=0
    if [ -n "${QNX_HOST:-}" ] && [ -d "${QNX_HOST:-}" ]; then
        _qe_ok "QNX_HOST=$QNX_HOST"
    else
        _qe_fail "QNX_HOST is ${QNX_HOST:-<unset>} (expected a directory set by qnxsdp-env.sh)"
        rc=2
    fi
    if [ -n "${QNX_TARGET:-}" ] && [ -d "${QNX_TARGET:-}" ]; then
        _qe_ok "QNX_TARGET=$QNX_TARGET"
    else
        _qe_fail "QNX_TARGET is ${QNX_TARGET:-<unset>} (expected a directory set by qnxsdp-env.sh)"
        rc=2
    fi
    if [ -n "${QNX_SDP_VERSION:-}" ]; then
        _qe_ok "QNX_SDP_VERSION=$QNX_SDP_VERSION"
        case "$QNX_SDP_VERSION" in
            8.*) ;;
            *) _qe_warn "this repository targets QNX 8.0; QNX_SDP_VERSION=$QNX_SDP_VERSION may not be QNX SDP 8.0" ;;
        esac
    else
        _qe_warn "QNX_SDP_VERSION is unset (harmless, but version 8.0 cannot be confirmed from the environment)"
    fi
    if [ -d "${QNX_TARGET:-/nonexistent}/x86_64" ]; then
        _qe_ok "x86_64 target libraries present: $QNX_TARGET/x86_64"
    else
        _qe_warn "no $QNX_TARGET/x86_64 directory — x86_64 support may be missing from this SDP install"
    fi

    # --- cross-compiler -----------------------------------------------------
    if command -v qcc >/dev/null 2>&1; then
        local variant
        variant="$(qcc -V 2>&1 | tail -n 1)"
        if qcc -V >/dev/null 2>&1; then
            _qe_ok "qcc: $(command -v qcc) [${variant:-?}]"
        else
            _qe_fail "qcc exists at $(command -v qcc) but 'qcc -V' failed"
            qcc -V 2>&1 | sed 's/^/           /' >&2
            rc=3
        fi
    else
        _qe_fail "qcc not in PATH — the SDK environment did not export QNX_HOST/usr/bin/qcc"
        rc=3
    fi

    if command -v ntox86_64-gcc >/dev/null 2>&1; then
        _qe_ok "ntox86_64-gcc: $(command -v ntox86_64-gcc) [$(ntox86_64-gcc -dumpversion 2>/dev/null)]"
    else
        _qe_fail "ntox86_64-gcc not in PATH"
        rc=3
    fi

    if [ "$rc" -eq 0 ] && command -v qcc >/dev/null 2>&1; then
        # Prove the variant resolves to the real x86_64 toolchain.
        local target
        target="$(qcc -Vgcc_ntox86_64 -print-prog-name=ld 2>/dev/null)"
        [ -n "$target" ] && _qe_ok "linker for -Vgcc_ntox86_64: $target"
    fi

    # --- build tools --------------------------------------------------------
    command -v make  >/dev/null 2>&1 && _qe_ok "make:  $(make --version 2>/dev/null | head -n 1)"
    if command -v cmake >/dev/null 2>&1; then
        _qe_ok "cmake: $(cmake --version 2>/dev/null | head -n 1)"
    else
        _qe_warn "cmake not in PATH — only the Makefile path is usable (install cmake >= 3.16)"
    fi

    # --- QEMU ---------------------------------------------------------------
    if command -v qemu-system-x86_64 >/dev/null 2>&1; then
        _qe_ok "qemu-system-x86_64: $(command -v qemu-system-x86_64) [$(qemu-system-x86_64 --version 2>/dev/null | head -n 1)]"
    elif [ "$strict" -eq 1 ]; then
        _qe_fail "qemu-system-x86_64 not in PATH (required by --strict)"
        printf '           Debian/Ubuntu: sudo apt install qemu-system-x86\n' >&2
        printf '           Fedora:        sudo dnf install qemu-system-x86\n' >&2
        printf '           macOS:         brew install qemu\n' >&2
        [ "$rc" -eq 0 ] && rc=4
    else
        _qe_warn "qemu-system-x86_64 not in PATH — scripts/run-qemu.sh needs it (sudo apt install qemu-system-x86)"
    fi

    # --- target image -------------------------------------------------------
    local image
    if image="$(_qe_find_image "$root")"; then
        _qe_ok "QNX target image: $image"
    else
        _qe_warn "no QNX 8.0 target image found — set QNX_IMAGE_PATH before running scripts/run-qemu.sh"
        printf '           (QNX 8.0 Quick Start Target Image, or build one from %s/boot/fs)\n' "$root" >&2
    fi

    if [ "$rc" -eq 0 ]; then
        printf '== READY: QNX SDP 8.0 cross-build environment verified ==\n'
        printf '   build with: cmake -S . -B build -DCMAKE_TOOLCHAIN_FILE=cmake/qnx-x86_64.cmake && cmake --build build\n'
        printf '           or: make\n'
        printf '   run with:   ./scripts/run-qemu.sh --image "%s"\n' "\$QNX_IMAGE_PATH"
    else
        printf '== NOT READY: see the [FAIL] lines above ==\n'
    fi

    # QNX_SDP_ROOT is remembered so later shells do not need to repeat the search.
    [ -n "${QNX_SDP_ROOT:-}" ] || export QNX_SDP_ROOT="$root"
    return "$rc"
}

_qe_main "$@"
