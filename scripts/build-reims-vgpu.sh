#!/usr/bin/env bash
# Builds the macOS runtime's programs on a Linux host: steelbrain/reims-vgpu (reims-ctl and a QEMU
# with the reims-graphics-pci device, on KVM) with WSM's patches. The Linux counterpart of
# build-reims-vgpu.ps1; packaging/patches/QEMU-SOURCES.txt says what each patch does.
#
#   scripts/build-reims-vgpu.sh [--root DIR] [--yes] [--interactive] [--clean | --clean-only]
#
#   --root DIR     the WSM folder. Default, as WSM itself looks: $WSM_ROOT, the folder chosen in
#                  Setup (~/.config/wsm/root.txt), this checkout, else ~/.local/share/wsm. An
#                  installed WSM package uses ~/.local/share/wsm: give that one for it.
#   --yes          don't ask before downloading
#   --interactive  let upstream's install-ctl.sh ask its own questions. They can use sudo: missing
#                  system packages, the kvm group, a udev rule. Without this they are answered "no".
#   --clean        remove the build folders afterwards (several GB); sources and toolchains stay
#   --clean-only   only do that
#
# Running it again goes on where it stopped: sources that are there aren't fetched again, and a
# patch that is applied stays as it is. It never downloads macOS.
set -euo pipefail

REIMS_URL=https://github.com/steelbrain/reims-vgpu.git
REIMS_COMMIT=6f5b0c81a8ef8debab47c51e31020919720f5bc6
QEMU_COMMIT=992d4da2a182769e482793351482644d0195db60   # the vendor/qemu of that commit
M2V_URL=https://github.com/steelbrain/metal2vulkan.git
M2V_COMMIT=4e796a7104f0a6ae378fbc751e30360b06e184e1    # the metal2vulkan it pins

say() { printf '==> %s\n' "$*"; }
die() { printf 'error: %s\n' "$*" >&2; exit 1; }

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ROOT='' YES=0 INTERACTIVE=0 CLEAN=0 BUILD=1
while [[ $# -gt 0 ]]; do
  case "$1" in
    --root) [[ -n ${2:-} ]] || die "--root needs a folder"; ROOT="$2"; shift ;;
    --yes|-y) YES=1 ;;
    --interactive) INTERACTIVE=1 ;;
    --clean) CLEAN=1 ;;
    --clean-only) CLEAN=1 BUILD=0 ;;
    -h|--help) sed -n '2,/^set -/{/^set -/d;s/^# \{0,1\}//;p}' "${BASH_SOURCE[0]}"; exit 0 ;;
    *) die "unknown option $1 (see --help)" ;;
  esac
  shift
done

if [[ -z $ROOT ]]; then
  CHOSEN="${XDG_CONFIG_HOME:-$HOME/.config}/wsm/root.txt"
  if [[ -n ${WSM_ROOT:-} ]]; then ROOT="$WSM_ROOT"
  elif [[ -s $CHOSEN ]]; then IFS= read -r ROOT <"$CHOSEN" || true
  elif [[ -d $HERE/src/wsm-manager ]]; then ROOT="$HERE"
  else ROOT="${XDG_DATA_HOME:-$HOME/.local/share}/wsm"
  fi
fi
[[ $ROOT == /* && $ROOT != / ]] || die "the WSM folder must be a full path, not \"$ROOT\""

REIMS="$ROOT/upstream/reims-vgpu"
M2V="$ROOT/upstream/metal2vulkan-wsm"   # where reims-vgpu-use-patched-metal2vulkan.patch looks for it
PATCHES="$HERE/packaging/patches"

clean() {
  local d
  for d in "$REIMS/target" "$ROOT/cache/reims-ctl"; do
    [[ -d $d ]] || continue
    say "Removing $d ($(du -sh "$d" 2>/dev/null | cut -f1))"
    rm -rf -- "$d"
  done
}
if [[ $BUILD == 0 ]]; then clean; exit 0; fi

[[ $(uname -s) == Linux && $(uname -m) == x86_64 ]] || die "this script is for x86-64 Linux"
command -v git >/dev/null || die "git is not installed"
[[ -d $PATCHES ]] || die "$PATCHES is missing: run this script from a WSM source checkout"

at_commit() { [[ -e $1/.git && $(git -C "$1" rev-parse HEAD 2>/dev/null) == "$2" ]]; }

MISSING=()
at_commit "$REIMS" "$REIMS_COMMIT" || MISSING+=("reims-vgpu's sources")
at_commit "$REIMS/vendor/qemu" "$QEMU_COMMIT" || MISSING+=("its QEMU's sources")
at_commit "$M2V" "$M2V_COMMIT" || MISSING+=("metal2vulkan's sources")
say "WSM folder: $ROOT"
if [[ ${#MISSING[@]} -gt 0 ]]; then
  say "To download from github.com/steelbrain (about 630 MB for all three): $(IFS=,; echo "${MISSING[*]}")"
else
  say "All sources are here already."
fi
cat <<EOF
    The build then fetches what is missing of: Rust crates (crates.io), and the Rust toolchain
    reims-vgpu pins (through rustup, about 2 GB on disk). It takes several GB more while it builds,
    which --clean removes; what stays is about 1 GB. No part of macOS is downloaded.
EOF
mkdir -p "$ROOT"
printf '    Free space in the WSM folder: %s\n' "$(df -h --output=avail "$ROOT" | tail -n1 | tr -d ' ')"
if [[ $YES == 0 ]]; then
  [[ -t 0 ]] || die "nobody to ask here: run this in a terminal, or with --yes"
  read -r -p "Go on? [y/N] " answer
  [[ $answer == [yY]* ]] || exit 1
fi

# One commit without its history. A folder of another commit isn't touched: it may hold work.
fetch() {   # DIR URL COMMIT
  at_commit "$1" "$3" && return 0
  if [[ -e $1/.git ]] && git -C "$1" rev-parse -q --verify HEAD >/dev/null; then
    die "$1 is at another commit than ${3:0:9}: move it away, then run this again"
  fi
  say "Fetching $2 at ${3:0:9}"
  mkdir -p "$1"
  git -C "$1" init -q
  git -C "$1" fetch --depth 1 "$2" "$3"
  git -C "$1" checkout -q --detach FETCH_HEAD
}
fetch "$REIMS" "$REIMS_URL" "$REIMS_COMMIT"
fetch "$M2V" "$M2V_URL" "$M2V_COMMIT"
if [[ ! -f $REIMS/vendor/qemu/configure ]]; then
  say "Fetching QEMU at ${QEMU_COMMIT:0:9}"
  git -C "$REIMS" submodule update --init --depth 1 vendor/qemu
fi
at_commit "$REIMS/vendor/qemu" "$QEMU_COMMIT" || die "$REIMS/vendor/qemu is not at ${QEMU_COMMIT:0:9}"

apply() {   # DIR PATCH
  if git -C "$1" apply --reverse --check "$PATCHES/$2" 2>/dev/null; then say "$2 is applied"; return 0; fi
  git -C "$1" apply --check "$PATCHES/$2" || die "$2 doesn't fit $1: an older version of it may be applied. Undo the changes there, then run this again"
  git -C "$1" apply "$PATCHES/$2"
  say "Applied $2"
}
# Not qemu-whpx-wsm.patch: it changes only the Windows hypervisor's code.
apply "$M2V" metal2vulkan-vk-incomplete.patch
apply "$REIMS" reims-vgpu-use-patched-metal2vulkan.patch
apply "$REIMS" reims-vgpu-headless-mode.patch
apply "$REIMS" reims-ctl-wsm.patch
apply "$REIMS" reims-vgpu-window-linux-desktop.patch   # Ctrl+Alt+G, touchpad pinch
apply "$REIMS/vendor/qemu" qemu-vnc-and-display-latency.patch
apply "$REIMS/vendor/qemu" qemu-usb-kbd-1ms.patch

export XDG_DATA_HOME="$ROOT/runtime" XDG_CACHE_HOME="$ROOT/cache" CARGO_INSTALL_ROOT="$ROOT/cache/cargo"
unset CARGO_TARGET_DIR
mkdir -p "$XDG_DATA_HOME" "$XDG_CACHE_HOME" "$CARGO_INSTALL_ROOT"
say "Building (about 20 minutes on 6 cores)"
cd "$REIMS"
if [[ $INTERACTIVE == 1 ]]; then
  nice -n 10 scripts/install-ctl.sh
else
  nice -n 10 scripts/install-ctl.sh </dev/null ||
    die "reims-vgpu's install-ctl.sh stopped. When it names missing packages, install them, or run this again with --interactive to let it do that with sudo"
fi

for f in "$CARGO_INSTALL_ROOT/bin/reims-ctl" "$XDG_DATA_HOME/reims-ctl/qemu/current/bin/qemu-system-x86_64"; do
  [[ -x $f ]] || die "the build ended without $f"
done
[[ $CLEAN == 0 ]] || clean
say "Done: $CARGO_INSTALL_ROOT/bin/reims-ctl and $XDG_DATA_HOME/reims-ctl/qemu/current"
