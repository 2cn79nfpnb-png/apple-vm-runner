#!/usr/bin/env bash
# Automated Reims arm64 macOS installer for hosts that can run it.
#   * fetches the pinned Reims bundle (or uses --reims-dir / --bundle)
#   * probes NVIDIA Vulkan/CUDA via nvbridge and wires the GPU + apple-m4 CPU
#   * creates the VM from a local IPSW (or latest/version), starts it and
#     measures install wall time after the IPSW is available (download excluded)
# Supported fast hosts: Apple Silicon (HVF) or arm64 Linux with KVM, Linux 7.2+,
# /dev/kvm and /dev/udmabuf for the vGPU.  x86-64 Linux runs apple-m4 under TCG,
# which boots but cannot meet the 50% performance target.
set -euo pipefail

VM="${VM_NAME:-macos-m4}"
IPSW="latest"
CPUS="${CPUS:-$(nproc)}"
MEMORY="${MEMORY:-8G}"
RESOLUTION="${RESOLUTION:-1920x1080}"
WORK="${WORK:-$HOME/.cache/apple-vm-runner}"
REIMS_PKG_URL="${REIMS_PKG_URL:-https://github.com/steelbrain/reims-vgpu/releases/download/nightly-2026-12-27.3fb32b0/reims-vgpu-2026-12-27.3fb32b0-linux-x86_64.tar.gz}"
REIMS_TAR="${REIMS_TAR:-}"
REIMS_DIR="${REIMS_DIR:-}"
REIMS_CTL="${REIMS_CTL:-}"
NVRIDGE="${NVRIDGE:-}"
HEADLESS=1
RECREATE=0
ENFORCE_20MIN="${ENFORCE_20MIN:-0}"
SKIP_AMBROSIA=0
CPU_MODEL="${CPU_MODEL:-}"

usage() {
  cat <<'USAGE'
Usage: install-reims-macos.sh [options]
  --vm NAME            VM name (default: macos-m4)
  --ipsw PATH|latest|VERSION
                       local .ipsw file (download excluded from the timer) or Apple version
  --cpus N             vCPUs (default: nproc)
  --memory 8G          guest RAM
  --resolution WxH     display size (default: 1920x1080)
  --window             open a window (default: --headless)
  --reims-dir DIR      use an already extracted Reims bundle
  --reims-ctl PATH     use this reims-ctl
  --bundle TAR.GZ      use this local Reims .tar.gz
  --nvbridge PATH      nvbridge binary (default: repo dist/ or target/release/)
  --headless           start with --headless (default)
  --recreate           delete an existing VM with this name first (non-interactive)
  --enforce-20min      exit 1 if measured post-download install time > 1200 s
  --skip-ambrosia      do not pre-fetch Ambrosia firmware
USAGE
}
while [[ $# -gt 0 ]]; do
  case "$1" in
    --vm) VM="$2"; shift 2;;
    --ipsw) IPSW="$2"; shift 2;;
    --cpus) CPUS="$2"; shift 2;;
    --memory) MEMORY="$2"; shift 2;;
    --resolution) RESOLUTION="$2"; shift 2;;
    --window) HEADLESS=0; shift;;
    --headless) HEADLESS=1; shift;;
    --reims-dir) REIMS_DIR="$2"; shift 2;;
    --reims-ctl) REIMS_CTL="$2"; shift 2;;
    --bundle) REIMS_TAR="$2"; shift 2;;
    --nvbridge) NVRIDGE="$2"; shift 2;;
    --recreate) RECREATE=1; shift;;
    --enforce-20min) ENFORCE_20MIN=1; shift;;
    --skip-ambrosia) SKIP_AMBROSIA=1; shift;;
    -h|--help) usage; exit 0;;
    *) echo "unknown option: $1" >&2; usage >&2; exit 64;;
  esac
done

say() { printf '\n== %s ==\n' "$*"; }
host_summary() {
  uname -a
  [[ -r /etc/os-release ]] && . /etc/os-release && echo "distro: ${PRETTY_NAME:-unknown}"
  echo "kernel: $(uname -r)"
  echo "kvm: $([[ -e /dev/kvm ]] && echo yes || echo no)   udmabuf: $([[ -e /dev/udmabuf ]] && echo yes || echo no)"
  if command -v nvidia-smi >/dev/null 2>&1; then nvidia-smi --query-gpu=name,memory.total,driver_version --format=csv,noheader || true; fi
}

say "Host"
host_summary
if [[ "$(uname -s)" != Linux ]]; then
  echo "This script targets Linux hosts. On Apple Silicon macOS use Reims's own .dmg / app." >&2
  exit 1
fi
case "$(uname -m)" in
  aarch64|arm64) echo "arm64 host: KVM is the fast path for apple-m4";;
  x86_64) echo "WARNING: x86-64 host uses QEMU TCG for apple-m4; boot works but is far below 50% of native. GPU acceleration still goes through the host Vulkan/NVIDIA path.";;
  *) echo "unsupported host arch $(uname -m)" >&2; exit 1;;
esac
if [[ -e /dev/kvm && ! -r /dev/kvm || -e /dev/kvm && ! -w /dev/kvm ]]; then
  echo "WARNING: /dev/kvm is not readable/writable by $(id -un); add the user to the kvm group."
fi

mkdir -p "$WORK"
say "Reims bundle"
if [[ -z "$REIMS_CTL" ]]; then
  if [[ -z "$REIMS_DIR" ]]; then
    if [[ -n "$REIMS_TAR" ]]; then
      tar -xzf "$REIMS_TAR" -C "$WORK"
      REIMS_DIR="$(find "$WORK" -maxdepth 2 -type d -name 'reims-vgpu-*' | head -1)"
    else
      mkdir -p "$WORK/reims"
      if [[ ! -x "$WORK/reims"/reims-vgpu-*/bin/reims-ctl ]]; then
        echo "downloading $REIMS_PKG_URL"
        curl -fL --retry 3 -o "$WORK/reims/reims.tar.gz" "$REIMS_PKG_URL"
        tar -xzf "$WORK/reims/reims.tar.gz" -C "$WORK/reims"
      fi
      REIMS_DIR="$(find "$WORK/reims" -maxdepth 2 -type d -name 'reims-vgpu-*' | head -1)"
    fi
  fi
  REIMS_CTL="$REIMS_DIR/bin/reims-ctl"
fi
[[ -x "$REIMS_CTL" ]] || { echo "reims-ctl not found/executable: $REIMS_CTL" >&2; exit 1; }
export PATH="$(dirname "$REIMS_CTL"):$PATH"
"$REIMS_CTL" --version
DOCTOR_OK=1
if ! "$REIMS_CTL" doctor; then
  echo "WARNING: reims-ctl doctor reported a problem; continuing, but --enforce-20min will fail." >&2
  DOCTOR_OK=0
fi

if [[ -z "$CPU_MODEL" ]]; then
  case "$(uname -m)" in
    aarch64|arm64) CPU_MODEL=host ;;
    *) CPU_MODEL=apple-m4 ;;
  esac
fi
if [[ -z "$NVRIDGE" ]]; then
  script_dir="$(cd "$(dirname "$0")" && pwd)"
  for c in     "$script_dir/../dist/nvbridge"     "$script_dir/../dist/nvbridge-linux-x86_64-glibc235"     "$script_dir/../dist/nvbridge-linux-x86_64"     "$script_dir/nvbridge-linux-x86_64-glibc235"     "$script_dir/nvbridge-linux-x86_64"     "$script_dir/../nvbridge/target/release/nvbridge"; do
    if [[ -x "$c" ]]; then NVRIDGE="$c"; break; fi
  done
fi
if [[ -n "$NVRIDGE" && -x "$NVRIDGE" ]]; then
  say "NVIDIA bridge probe"
  "$NVRIDGE" probe || true
  "$NVRIDGE" cuda-bench || true
else
  echo "note: nvbridge not found; VM will use Reims auto GPU selection and -cpu $CPU_MODEL"
fi

if [[ "$RECREATE" == 1 ]]; then
  if "$REIMS_CTL" show "$VM" >/dev/null 2>&1; then
    say "Deleting existing VM $VM"
    "$REIMS_CTL" delete "$VM" --yes || "$REIMS_CTL" delete "$VM" || true
  fi
fi

# Start the clock only when the IPSW is already local, so download time is excluded.
IS_LOCAL_IPSW=0
if [[ -f "$IPSW" ]]; then IS_LOCAL_IPSW=1; fi
DOWNLOAD_NOTE=""
if [[ "$IS_LOCAL_IPSW" == 0 ]]; then
  DOWNLOAD_NOTE=" (includes Apple IPSW download; use --ipsw /path/to/file.ipsw to exclude it)"
  echo "IPSW is '$IPSW': Reims downloads it on create.$DOWNLOAD_NOTE"
fi

say "Prefetch Ambrosia firmware (outside the install timer)"
if [[ "$SKIP_AMBROSIA" == 0 ]]; then
  "$REIMS_CTL" __fetch-ambrosia || echo "WARNING: __fetch-ambrosia failed; continuing" >&2
fi

say "Create VM $VM (cpus=$CPUS memory=$MEMORY resolution=$RESOLUTION ipsw=$IPSW)"
REUSED=0
START_TS=$(date +%s)
if "$REIMS_CTL" show "$VM" >/dev/null 2>&1; then
  if [[ "$ENFORCE_20MIN" == 1 && "$RECREATE" != 1 ]]; then
    echo "ERROR: --enforce-20min requires a fresh VM; $VM already exists (pass --recreate)" >&2
    exit 2
  fi
  echo "VM $VM already exists; skipping create (use --recreate to rebuild)"
  REUSED=1
else
  "$REIMS_CTL" create "$VM" --ipsw "$IPSW" --cpus "$CPUS" --memory "$MEMORY" \
    --resolution "$RESOLUTION" --graphics reims-vgpu
fi

say "Wire Apple CPU ($CPU_MODEL) + discrete NVIDIA vGPU"
if [[ -n "$NVRIDGE" && -x "$NVRIDGE" ]] && "$NVRIDGE" apply "$VM" --reims-ctl "$REIMS_CTL"; then
  echo "NVIDIA GPU selection applied via nvbridge"
else
  echo "nvbridge apply did not select an NVIDIA GPU; setting $CPU_MODEL CPU only"
  "$REIMS_CTL" set "$VM" --extra-args "-cpu $CPU_MODEL"
fi

say "Start VM (first restore boot is awaited by reims-ctl)"
START_ARGS=(start "$VM")
[[ "$HEADLESS" == 1 ]] && START_ARGS+=(--headless)
"$REIMS_CTL" "${START_ARGS[@]}"
END_TS=$(date +%s)
ELAPSED=$((END_TS - START_TS))

SHOT="$WORK/${VM}-first-frame.png"
SCREENSHOT_OK=0
if "$REIMS_CTL" screenshot "$VM" --output "$SHOT" && [[ -s "$SHOT" ]]; then
  echo "first frame: $SHOT ($(stat -c %s "$SHOT" 2>/dev/null || echo '?') bytes)"
  SCREENSHOT_OK=1
else
  echo "WARNING: screenshot failed or produced no file; timing will not be marked as a valid install." >&2
fi
say "Timing"
if [[ "$IS_LOCAL_IPSW" == 1 ]]; then
  echo "install_time_seconds=$ELAPSED (download excluded: local IPSW)"
else
  echo "install_time_seconds=$ELAPSED (INCLUDES IPSW download)"
fi
if (( ELAPSED <= 1200 )) && [[ "$REUSED" == 0 && "$SCREENSHOT_OK" == 1 && "$DOCTOR_OK" == 1 ]]; then
  echo "within_20_minutes=yes"
  WITHIN="yes"
else
  reason="limit 1200 s"
  (( ELAPSED <= 1200 )) || reason="elapsed above 1200 s"
  [[ "$REUSED" == 0 ]] || reason="reused existing VM (pass --recreate)"
  [[ "$SCREENSHOT_OK" == 1 ]] || reason="screenshot failed"
  [[ "$DOCTOR_OK" == 1 ]] || reason="reims-ctl doctor failed"
  echo "within_20_minutes=no ($reason)"
  WITHIN="no"
  if [[ "$ENFORCE_20MIN" == 1 ]]; then exit 1; fi
fi
printf 'vm=%s\ncpu=%s\nelapsed_seconds=%s\nlocal_ipsw=%s\nreused_vm=%s\nscreenshot_ok=%s\ndoctor_ok=%s\nwithin_20_minutes=%s\n' \
  "$VM" "$CPU_MODEL" "$ELAPSED" "$IS_LOCAL_IPSW" "$REUSED" "$SCREENSHOT_OK" "$DOCTOR_OK" "$WITHIN" > "$WORK/${VM}-install-report.txt"
cat "$WORK/${VM}-install-report.txt"
