#!/usr/bin/env bash
# ---------------------------------------------------------------------------
# scripts/run-qemu.sh — boot the QNX Neutrino 8.0 target image under QEMU.
#
# User-mode networking is pre-configured so the guest is reachable without any
# host network setup:
#   ssh  -p 2222 root@localhost      (guest :22)
#   scp  -P 2222 build/hello_qnx root@localhost:/tmp/
#   http://localhost:8080/           (guest app port; 8000 is qconn's)
#
# build/payload.tar (make package) is attached as a second raw IDE disk, so an
# interactive session can refresh the binary without ssh:
#   tar -xf /dev/hd1 -C /data/home/root && chmod +x /data/home/root/hello_qnx
#
# Configuration (environment or flags):
#   QNX_IMAGE_PATH  QNX 8.0 target image (.img/.vmdk/.qcow2/.ifs) [auto-detected]
#   QNX_RAM         2048M
#   QNX_CPUS        2
#   QNX_QEMU_CPU    max   (-cpu model; qemu64 stalls QNX 8.0 before serial init)
#   HEADLESS        1  (0 = open a graphical window)
#   QNX_SSH_PORT    2222
#   QNX_APP_PORT    8080
#   QNX_PAYLOAD     build/payload.tar  (empty = attach no payload drive)
#   QNX_EXTRA_ARGS  extra arguments appended verbatim to the qemu command
#
#   -i|--image PATH   --ram SIZE   --cpus N   --cpu MODEL   --ssh-port P
#   --app-port P   --payload PATH | --no-payload
#   --gui | --headless | -n|--dry-run | -h|--help
#
# Exit codes: 0 ok | 2 bad usage | 3 target image missing | 4 QEMU missing
#             5 unsupported image format | 6 payload tar missing
# ---------------------------------------------------------------------------
set -o pipefail

QNX_IMAGE_PATH="${QNX_IMAGE_PATH:-}"
QNX_RAM="${QNX_RAM:-2048M}"
QNX_CPUS="${QNX_CPUS:-2}"
QNX_QEMU_CPU="${QNX_QEMU_CPU:-max}"
HEADLESS="${HEADLESS:-1}"
QNX_SSH_PORT="${QNX_SSH_PORT:-2222}"
QNX_APP_PORT="${QNX_APP_PORT:-8080}"
QNX_EXTRA_ARGS="${QNX_EXTRA_ARGS:-}"
QNX_PAYLOAD="${QNX_PAYLOAD:-}"
PAYLOAD_SET=0
DRY_RUN=0

die() { local code="$1"; shift; printf 'error: %s\n' "$*" >&2; exit "$code"; }

usage() { sed -n '3,31p' "$0" | sed 's/^# \{0,1\}//'; }

while [ $# -gt 0 ]; do
    case "$1" in
        -i|--image)     [ $# -ge 2 ] || die 2 "--image needs a path"; QNX_IMAGE_PATH="$2"; shift 2 ;;
        --ram)          [ $# -ge 2 ] || die 2 "--ram needs a size"; QNX_RAM="$2"; shift 2 ;;
        --cpus)         [ $# -ge 2 ] || die 2 "--cpus needs a count"; QNX_CPUS="$2"; shift 2 ;;
        --cpu)          [ $# -ge 2 ] || die 2 "--cpu needs a model"; QNX_QEMU_CPU="$2"; shift 2 ;;
        --ssh-port)     [ $# -ge 2 ] || die 2 "--ssh-port needs a port"; QNX_SSH_PORT="$2"; shift 2 ;;
        --app-port)     [ $# -ge 2 ] || die 2 "--app-port needs a port"; QNX_APP_PORT="$2"; shift 2 ;;
        --payload)      [ $# -ge 2 ] || die 2 "--payload needs a path"; QNX_PAYLOAD="$2"; PAYLOAD_SET=1; shift 2 ;;
        --no-payload)   QNX_PAYLOAD=""; PAYLOAD_SET=1; shift ;;
        --gui|--headful) HEADLESS=0; shift ;;
        --headless)     HEADLESS=1; shift ;;
        -n|--dry-run)   DRY_RUN=1; shift ;;
        -h|--help)      usage; exit 0 ;;
        *)              usage >&2; die 2 "unknown argument: $1" ;;
    esac
done

# --- locate the target image ----------------------------------------------
REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." 2>/dev/null && pwd)"

# --- payload drive ---------------------------------------------------------
# build/payload.tar ships hello_qnx to the guest on a second raw IDE disk. It is
# attached whenever it exists, so `make package` + a fresh run-qemu is enough to
# update the binary; --payload PATH / QNX_PAYLOAD point elsewhere and
# --no-payload (or QNX_PAYLOAD="") attach nothing.
PAYLOAD_DRIVE=""
if [ "$PAYLOAD_SET" -eq 0 ] && [ -z "$QNX_PAYLOAD" ]; then
    QNX_PAYLOAD="$REPO_ROOT/build/payload.tar"
fi
if [ -n "$QNX_PAYLOAD" ]; then
    if [ -f "$QNX_PAYLOAD" ]; then
        PAYLOAD_DRIVE="$(cd "$(dirname "$QNX_PAYLOAD")" && pwd)/$(basename "$QNX_PAYLOAD")"
    elif [ "$PAYLOAD_SET" -eq 1 ]; then
        die 6 "payload tar not found: $QNX_PAYLOAD"
    fi
fi

find_image() {
    [ -n "$QNX_IMAGE_PATH" ] && [ -f "$QNX_IMAGE_PATH" ] && { printf '%s\n' "$QNX_IMAGE_PATH"; return 0; }
    local root pat f
    # Repo-local images/ (written by scripts/build-qnx-image.sh) wins over an SDK copy.
    for root in "$REPO_ROOT/images" "${QNX_SDP_ROOT:-}" "$HOME/qnx800" /opt/qnx800 /usr/local/qnx800; do
        [ -n "$root" ] && [ -d "$root" ] || continue
        for pat in "$root/images" "$root"; do
            [ -d "$pat" ] || continue
            for f in "$pat"/*.img "$pat"/*.vmdk "$pat"/*.qcow2 "$pat"/*.ifs; do
                [ -f "$f" ] && { printf '%s\n' "$f"; return 0; }
            done
        done
    done
    return 1
}

MISSING_IMAGE=0
if [ -z "$QNX_IMAGE_PATH" ] && ! QNX_IMAGE_PATH="$(find_image)"; then
    MISSING_IMAGE=1
fi

# --- locate QEMU -----------------------------------------------------------
QEMU="$(command -v qemu-system-x86_64 2>/dev/null)"
if [ -z "$QEMU" ]; then
    if [ "$DRY_RUN" -eq 0 ]; then
        cat >&2 <<'EOF'
error: qemu-system-x86_64 not found in PATH.

  Debian/Ubuntu:  sudo apt install qemu-system-x86
  Fedora:         sudo dnf install qemu-system-x86
  macOS:          brew install qemu

Then re-run: ./scripts/run-qemu.sh --image "$QNX_IMAGE_PATH"
EOF
        exit 4
    fi
    QEMU="qemu-system-x86_64"
fi

# --- validate the image ----------------------------------------------------
if [ "$MISSING_IMAGE" -eq 1 ]; then
    if [ "$DRY_RUN" -eq 0 ]; then
        cat >&2 <<'EOF'
error: no QNX 8.0 target image found.

Set QNX_IMAGE_PATH to the QNX 8.0 Quick Start Target Image, for example:

  export QNX_IMAGE_PATH="$HOME/qnx800/images/qnx800-x86_64.img"
  ./scripts/run-qemu.sh

The image is distributed by QNX separately from the SDP (QNX Everywhere /
developer portal, "QNX 8.0 Quick Start Target Image"), or can be built from
the SDK's boot filesystem description ($QNX_SDP_ROOT/boot/fs/*.build) with
mkifs. Disk images are intentionally never committed to this repository.
EOF
        exit 3
    fi
    QNX_IMAGE_PATH="/path/to/qnx800-qemu.img"
fi

# --- build the command -----------------------------------------------------
args=(
    -name "qnx800"
    -m "$QNX_RAM"
    -smp "$QNX_CPUS"
    -cpu "$QNX_QEMU_CPU"
    -netdev "user,id=net0,hostfwd=tcp::${QNX_SSH_PORT}-:22,hostfwd=tcp::${QNX_APP_PORT}-:8080"
    -device "virtio-net-pci,netdev=net0"
)

if [ "$MISSING_IMAGE" -eq 0 ]; then
    case "$QNX_IMAGE_PATH" in
        *.vmdk)
            args+=(-drive "file=${QNX_IMAGE_PATH},format=vmdk,if=ide,index=0")
            ;;
        *.qcow2)
            args+=(-drive "file=${QNX_IMAGE_PATH},format=qcow2,if=virtio,index=0")
            ;;
        *.img|*.raw|*.hdd)
            args+=(-drive "file=${QNX_IMAGE_PATH},format=raw,if=ide,index=0")
            ;;
        *.iso)
            args+=(-drive "file=${QNX_IMAGE_PATH},format=raw,media=cdrom")
            ;;
        *.ifs)
            args+=(-kernel "$QNX_IMAGE_PATH")
            ;;
        *)
            die 5 "unsupported image format: $QNX_IMAGE_PATH (expected .img, .vmdk, .qcow2, .iso or .ifs)"
            ;;
    esac
else
    args+=(-drive "file=${QNX_IMAGE_PATH},format=raw,if=ide,index=0")
fi

# Second raw IDE disk: index=1 -> /dev/hd1 in the guest.
if [ -n "$PAYLOAD_DRIVE" ]; then
    args+=(-drive "file=${PAYLOAD_DRIVE},format=raw,if=ide,index=1")
fi

if [ "$HEADLESS" -eq 1 ]; then
    args+=(-nographic)
else
    args+=(-serial mon:stdio)
fi

# QNX 8.0 x86_64 needs -cpu max: with QEMU's legacy default (qemu64) the guest
# stalls right after "QNX v1.2d Boot Loader: qnx_sdp.ifs ...", before the serial
# console is initialized. The machine type is left at the QEMU default (q35).

if [ -n "$QNX_EXTRA_ARGS" ]; then
    # Deliberate word splitting: QNX_EXTRA_ARGS is a flag list, not a filename.
    # shellcheck disable=SC2206
    args+=($QNX_EXTRA_ARGS)
fi

if [ "$DRY_RUN" -eq 1 ]; then
    [ "$MISSING_IMAGE" -eq 1 ] && printf 'warning: no image found; showing the command with a placeholder path\n' >&2
    printf '%s' "$QEMU"
    printf ' %q' "${args[@]}"
    printf '\n'
    exit 0
fi

printf '== booting QNX 8.0 under QEMU ==\n'
printf '   image : %s\n' "$QNX_IMAGE_PATH"
printf '   ram   : %s   cpus: %s   cpu: %s   headless: %s\n' "$QNX_RAM" "$QNX_CPUS" "$QNX_QEMU_CPU" "$HEADLESS"
printf '   ssh   : ssh -p %s root@localhost\n' "$QNX_SSH_PORT"
printf '   app   : http://localhost:%s/\n' "$QNX_APP_PORT"
if [ -n "$PAYLOAD_DRIVE" ]; then
    printf '   payload: %s (guest /dev/hd1)\n' "${PAYLOAD_DRIVE#"$REPO_ROOT"/}"
fi
printf '   quit  : Ctrl-A then X\n\n'

exec "$QEMU" "${args[@]}"
