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
REQUIRE_HW_ACCEL="${REQUIRE_HW_ACCEL:-0}"
SKIP_AMBROSIA=0
CPU_MODEL="${CPU_MODEL:-}"
BOOT_WAIT="${BOOT_WAIT:-120}"
SCREENSHOT_MIN_NONBLACK="${SCREENSHOT_MIN_NONBLACK:-0.001}"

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
  --require-hw-accel   exit 2 unless ARM64 KVM (Linux) / HVF (macOS) is usable
  --cpu-model NAME     force QEMU CPU model (default: host on usable arm64 KVM, else apple-m4)
  --boot-wait SECONDS  wait up to this long for a non-black screenshot (default: 120)
  --min-nonblack R     minimum non-black pixel ratio to accept screenshot (default: 0.001)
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
    --require-hw-accel) REQUIRE_HW_ACCEL=1; shift;;
    --cpu-model) CPU_MODEL="$2"; shift 2;;
    --boot-wait) BOOT_WAIT="$2"; shift 2;;
    --min-nonblack) SCREENSHOT_MIN_NONBLACK="$2"; shift 2;;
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
script_dir="$(cd "$(dirname "$0")" && pwd)"
ACCEL_CHECKER=""
for c in "$script_dir/host-accel-check.sh" "$script_dir/../scripts/host-accel-check.sh"; do
  if [[ -f "$c" ]]; then ACCEL_CHECKER="$c"; break; fi
done
SCREENSHOT_CHECKER=""
for c in "$script_dir/check-screenshot.py" "$script_dir/../scripts/check-screenshot.py"; do
  if [[ -f "$c" ]]; then SCREENSHOT_CHECKER="$c"; break; fi
done
ACCEL_TIER="tcg"
AUTO_CPU_MODEL="apple-m4"
case "$(uname -m)" in
  aarch64|arm64) echo "arm64 host: KVM is the fast path for apple-m4";;
  x86_64) echo "WARNING: x86-64 host uses QEMU TCG for apple-m4; boot works but is far below 50% of native. GPU acceleration still goes through the host Vulkan/NVIDIA path.";;
  *) echo "unsupported host arch $(uname -m)" >&2; exit 1;;
esac
if [[ -n "$ACCEL_CHECKER" ]]; then
  accel_args=()
  [[ "$REQUIRE_HW_ACCEL" == 1 ]] && accel_args+=(--require-hw)
  if ! accel_out="$(bash "$ACCEL_CHECKER" "${accel_args[@]}")"; then
    printf '%s\n' "$accel_out" >&2
    echo "ERROR: --require-hw-accel requested but this host has no usable ARM64 KVM/HVF." >&2
    exit 2
  fi
  printf '%s\n' "$accel_out" | sed 's/^/host_accel: /'
  ACCEL_TIER="$(printf '%s\n' "$accel_out" | sed -n 's/^accel_tier=//p' | head -1)"
  AUTO_CPU_MODEL="$(printf '%s\n' "$accel_out" | sed -n 's/^cpu_model=//p' | head -1)"
  [[ -n "$ACCEL_TIER" ]] || ACCEL_TIER="tcg"
  [[ -n "$AUTO_CPU_MODEL" ]] || AUTO_CPU_MODEL="apple-m4"
else
  echo "WARNING: host-accel-check.sh not found; using arch fallback" >&2
  if [[ "$(uname -m)" == "aarch64" || "$(uname -m)" == "arm64" ]]; then
    if [[ -r /dev/kvm && -w /dev/kvm ]]; then ACCEL_TIER="hardware"; AUTO_CPU_MODEL="host"; else AUTO_CPU_MODEL="apple-m4"; fi
  fi
fi
if [[ "$REQUIRE_HW_ACCEL" == 1 && "$ACCEL_TIER" != "hardware" ]]; then
  echo "ERROR: --require-hw-accel requested but accel_tier=$ACCEL_TIER" >&2
  exit 2
fi
if [[ -z "$SCREENSHOT_CHECKER" ]]; then
  echo "WARNING: check-screenshot.py not found; screenshot validation will fail closed" >&2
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
  CPU_MODEL="$AUTO_CPU_MODEL"
fi
if [[ -z "$NVRIDGE" ]]; then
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
IPSW_CHECK="remote_download"
if [[ -f "$IPSW" ]]; then
  IS_LOCAL_IPSW=1
  if [[ ! -s "$IPSW" ]]; then
    echo "ERROR: local IPSW is empty: $IPSW" >&2
    exit 2
  fi
  ipsw_sig="$(head -c 4 "$IPSW" | od -An -tx1 | tr -d ' \n')"
  if [[ "$ipsw_sig" != "504b0304" ]]; then
    echo "ERROR: local IPSW is not a ZIP archive (Apple IPSW must start with PK\\x03\\x04): $IPSW" >&2
    exit 2
  fi
  if command -v unzip >/dev/null 2>&1; then
    if ! unzip -l "$IPSW" 2>/dev/null | grep -q 'BuildManifest.plist'; then
      echo "ERROR: local IPSW lacks BuildManifest.plist (not an Apple firmware/OS restore image): $IPSW" >&2
      exit 2
    fi
  fi
  IPSW_CHECK="local_zip_ok"
fi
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

# Wait for a real, non-black frame.  This both proves the VM actually produced
# video output and keeps the install timer honest (boot wait is inside it).
SHOT="$WORK/${VM}-first-frame.png"
SCREENSHOT_OK=0
SCREENSHOT_RATIO="unknown"
SCREENSHOT_CHECK_OUT="checker_missing"
deadline=$(( $(date +%s) + BOOT_WAIT ))
while :; do
  if "$REIMS_CTL" screenshot "$VM" --output "$SHOT" >/dev/null 2>&1 && [[ -s "$SHOT" ]]; then
    if [[ -n "$SCREENSHOT_CHECKER" ]]; then
      if check_out="$(python3 "$SCREENSHOT_CHECKER" "$SHOT" --min-ratio "$SCREENSHOT_MIN_NONBLACK" 2>&1)"; then
        SCREENSHOT_OK=1
        SCREENSHOT_CHECK_OUT="$check_out"
        SCREENSHOT_RATIO="$(printf '%s\n' "$check_out" | sed -n 's/.*nonblack_ratio=\([^ ]*\).*/\1/p' | head -1)"
        echo "first frame: $SHOT ($(stat -c %s "$SHOT" 2>/dev/null || echo '?') bytes; $check_out)"
        break
      else
        SCREENSHOT_CHECK_OUT="$check_out"
        SCREENSHOT_RATIO="$(printf '%s\n' "$check_out" | sed -n 's/.*nonblack_ratio=\([^ ]*\).*/\1/p' | head -1)"
        [[ -n "$SCREENSHOT_RATIO" ]] || SCREENSHOT_RATIO="invalid"
        echo "frame not ready: $check_out"
      fi
    else
      SCREENSHOT_CHECK_OUT="checker_missing"
      echo "WARNING: screenshot checker missing; refusing to accept screenshot" >&2
      break
    fi
  else
    echo "frame not ready: screenshot command failed or produced no file"
  fi
  now=$(date +%s)
  if (( BOOT_WAIT == 0 || now >= deadline )); then break; fi
  sleep 2
done
END_TS=$(date +%s)
ELAPSED=$((END_TS - START_TS))
if [[ "$SCREENSHOT_OK" != 1 ]]; then
  echo "WARNING: no valid non-black screenshot within ${BOOT_WAIT}s; timing will not be marked as a valid install." >&2
fi

SERIAL_LOG="$WORK/${VM}-serial.log"
SERIAL_OK=0
if "$REIMS_CTL" logs "$VM" --serial -n 80 > "$SERIAL_LOG" 2>&1 && [[ -s "$SERIAL_LOG" ]]; then
  echo "serial log: $SERIAL_LOG ($(stat -c %s "$SERIAL_LOG" 2>/dev/null || echo '?') bytes)"
  SERIAL_OK=1
else
  echo "note: serial log unavailable (not required for boot timing)"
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
  [[ "$SCREENSHOT_OK" == 1 ]] || reason="screenshot failed or was blank/black"
  [[ "$DOCTOR_OK" == 1 ]] || reason="reims-ctl doctor failed"
  echo "within_20_minutes=no ($reason)"
  WITHIN="no"
fi
printf 'vm=%s\ncpu=%s\naccel_tier=%s\nelapsed_seconds=%s\nlocal_ipsw=%s\nipsw_check=%s\nreused_vm=%s\nboot_wait_seconds=%s\nscreenshot_ok=%s\nscreenshot_nonblack_ratio=%s\nserial_log_ok=%s\ndoctor_ok=%s\nwithin_20_minutes=%s\n' \
  "$VM" "$CPU_MODEL" "$ACCEL_TIER" "$ELAPSED" "$IS_LOCAL_IPSW" "$IPSW_CHECK" "$REUSED" "$BOOT_WAIT" "$SCREENSHOT_OK" "$SCREENSHOT_RATIO" "$SERIAL_OK" "$DOCTOR_OK" "$WITHIN" > "$WORK/${VM}-install-report.txt"
cat "$WORK/${VM}-install-report.txt"
if [[ "$WITHIN" != "yes" && "$ENFORCE_20MIN" == 1 ]]; then
  exit 1
fi
