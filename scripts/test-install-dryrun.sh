#!/usr/bin/env bash
# Exercises scripts/install-reims-macos.sh end to end without a real VM/GPU:
# a mock reims-ctl records every command, sleeps briefly in `start`, and
# returns a real non-black PNG at the path passed after --output. Verifies
# arguments, nvbridge apply vs fallback, IPSW validation, non-black screenshot
# gate, serial log capture, and the timing report (download excluded for a
# local IPSW).
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
log="$tmp/calls.log"
fake="$tmp/reims-ctl"
WHITE_PNG='iVBORw0KGgoAAAANSUhEUgAAAEAAAAAkCAIAAAC2bqvFAAAAQklEQVR4nO3PMQ0AMAzAsPInvYLYYVWKESTzjhsd8KsBrQGtAa0BrQGtAa0BrQGtAa0BrQGtAa0BrQGtAa0BrQFtARjn5oeUyTgoAAAAAElFTkSuQmCC'
BLACK_PNG='iVBORw0KGgoAAAANSUhEUgAAAEAAAAAkCAIAAAC2bqvFAAAAHUlEQVR4nO3BAQEAAACCIP+vbkhAAQAAAAAAwJcBGyQAAc2p4KgAAAAASUVORK5CYII='
cat > "$fake" <<MK
#!/usr/bin/env bash
echo "\$*" >> "$log"
cmd="\${1:-}"
case "\$cmd" in
  --version) echo "reims-ctl 2026-12-27.3fb32b0 (mock)" ;;
  doctor) echo "ok mock doctor" ;;
  show) exit 1 ;;
  create) mkdir -p "$tmp/vm" ; echo "created" ;;
  set) echo "set applied" ;;
  __fetch-ambrosia) echo "ambrosia mock" ;;
  start) sleep 1; echo "mock started" ;;
  screenshot)
    shift 2
    out=""
    while [[ \$# -gt 0 ]]; do
      case "\$1" in
        --output) out="\${2:-}"; shift 2 ;;
        *) shift ;;
      esac
    done
    if [[ -z "\$out" ]]; then echo "mock screenshot: missing --output" >&2; exit 65; fi
    mkdir -p "\$(dirname "\$out")"
    if [[ "\${MOCK_BLACK:-0}" == "1" ]]; then
      printf '%s' '$BLACK_PNG' | base64 -d > "\$out"
    else
      printf '%s' '$WHITE_PNG' | base64 -d > "\$out"
    fi
    echo "saved \$out"
    ;;
  logs) echo "mock serial log" ;;
  delete) echo "deleted" ;;
  *) echo "mock: unknown \$*" >&2; exit 64 ;;
esac
MK
chmod +x "$fake"
# A minimal valid Apple IPSW-shaped zip so the local IPSW check passes.
python3 - "$tmp/local.ipsw" <<'PY'
import sys, zipfile
with zipfile.ZipFile(sys.argv[1], "w") as z:
    z.writestr("BuildManifest.plist", "<plist/>")
PY

# Phase 1: no nvbridge -> fallback CPU config; local IPSW; valid non-black frame.
WORK="$tmp/work" "$here/install-reims-macos.sh" \
  --reims-ctl "$fake" --ipsw "$tmp/local.ipsw" --vm test-vm \
  --cpus 4 --memory 8G --headless --skip-ambrosia --boot-wait 5 \
  --nvbridge "$tmp/no-nvbridge" | tee "$tmp/out.log"
expected_cpu="apple-m4"
[[ "$(uname -m)" == aarch64 || "$(uname -m)" == arm64 ]] && [[ -r /dev/kvm && -w /dev/kvm ]] && expected_cpu="host"
grep -q '^create test-vm --ipsw .*local.ipsw --cpus 4 --memory 8G --resolution 1920x1080 --graphics reims-vgpu$' "$log"
grep -q "^set test-vm --extra-args -cpu $expected_cpu$" "$log"
grep -q '^start test-vm --headless$' "$log"
grep -q 'within_20_minutes=yes' "$tmp/out.log"
grep -q 'ipsw_check=local_zip_ok' "$tmp/work/test-vm-install-report.txt"
grep -q 'screenshot_ok=1' "$tmp/work/test-vm-install-report.txt"
grep -q 'screenshot_nonblack_ratio=1.000000' "$tmp/work/test-vm-install-report.txt"
grep -q 'serial_log_ok=1' "$tmp/work/test-vm-install-report.txt"
test -s "$tmp/work/test-vm-first-frame.png"
test -s "$tmp/work/test-vm-serial.log"
test ! -e ./--output
test -s "$tmp/work/test-vm-install-report.txt"

# Phase 2: nvbridge apply succeeds; script must trust it and not overwrite the
# CPU config with the fallback. Also assert --output really received the path.
log2="$tmp/calls2.log"
nvlog="$tmp/nvbridge.log"
fake2="$tmp/reims2-ctl"
sed "s#$log#$log2#g" "$fake" > "$fake2"
chmod +x "$fake2"
fakenv="$tmp/fake-nvbridge"
cat > "$fakenv" <<NV
#!/usr/bin/env bash
echo "\$*" >> "$nvlog"
exit 0
NV
chmod +x "$fakenv"
WORK="$tmp/work2" "$here/install-reims-macos.sh" \
  --reims-ctl "$fake2" --ipsw "$tmp/local.ipsw" --vm test-vm2 \
  --cpus 2 --memory 8G --headless --skip-ambrosia --nvbridge "$fakenv" > "$tmp/out2.log"
grep -q "^apply test-vm2 --reims-ctl $fake2$" "$nvlog"
grep -q 'NVIDIA GPU selection applied via nvbridge' "$tmp/out2.log"
! grep -q '^set ' "$log2"
grep -q 'within_20_minutes=yes' "$tmp/out2.log"
test -s "$tmp/work2/test-vm2-first-frame.png"

# Phase 3: reused VM without --recreate must not claim within_20_minutes=yes.
fake3="$tmp/reims3-ctl"
sed -e "s#$log#$tmp/calls3.log#g" -e 's/^  show) exit 1 ;;/  show) echo "existing"; exit 0 ;;/' "$fake" > "$fake3"
chmod +x "$fake3"
WORK="$tmp/work3" "$here/install-reims-macos.sh" \
  --reims-ctl "$fake3" --ipsw "$tmp/local.ipsw" --vm test-vm3 \
  --cpus 2 --memory 8G --headless --skip-ambrosia --nvbridge "$tmp/no-nvbridge" > "$tmp/out3.log"
grep -q 'reused_vm=1' "$tmp/work3/test-vm3-install-report.txt"
grep -q 'within_20_minutes=no' "$tmp/work3/test-vm3-install-report.txt"

# Phase 4: a pure-black screenshot must fail validation and --enforce-20min.
fake4="$tmp/reims4-ctl"
sed "s#$log#$tmp/calls4.log#g" "$fake" > "$fake4"
chmod +x "$fake4"
set +e
WORK="$tmp/work4" MOCK_BLACK=1 "$here/install-reims-macos.sh" \
  --reims-ctl "$fake4" --ipsw "$tmp/local.ipsw" --vm test-vm4 \
  --cpus 2 --memory 8G --headless --skip-ambrosia --boot-wait 2 --enforce-20min \
  --nvbridge "$tmp/no-nvbridge" > "$tmp/out4.log" 2>&1
rc4=$?
set -e
[[ "$rc4" -eq 1 ]] || { echo "phase4 expected exit 1, got $rc4"; cat "$tmp/out4.log"; exit 1; }
grep -q 'screenshot_ok=0' "$tmp/work4/test-vm4-install-report.txt"
grep -q 'screenshot_nonblack_ratio=0.000000' "$tmp/work4/test-vm4-install-report.txt"
grep -q 'within_20_minutes=no' "$tmp/work4/test-vm4-install-report.txt"

# Phase 5: invalid local IPSW must be rejected before touching Reims.
echo "not a zip" > "$tmp/bad.ipsw"
set +e
WORK="$tmp/work5" "$here/install-reims-macos.sh" \
  --reims-ctl "$fake" --ipsw "$tmp/bad.ipsw" --vm test-vm5 \
  --skip-ambrosia --recreate > "$tmp/out5.log" 2>&1
rc5=$?
set -e
[[ "$rc5" -eq 2 ]] || { echo "phase5 expected exit 2, got $rc5"; cat "$tmp/out5.log"; exit 1; }
grep -q 'not a ZIP archive' "$tmp/out5.log"

# Phase 6: --require-hw-accel must refuse a TCG-only host (e.g. x86 runner).
if [[ "$(bash "$here/host-accel-check.sh" | sed -n 's/^accel_tier=//p')" != "hardware" ]]; then
  set +e
  WORK="$tmp/work6" "$here/install-reims-macos.sh" \
    --reims-ctl "$fake" --ipsw "$tmp/local.ipsw" --vm test-vm6 \
    --skip-ambrosia --require-hw-accel > "$tmp/out6.log" 2>&1
  rc6=$?
  set -e
  [[ "$rc6" -eq 2 ]] || { echo "phase6 expected exit 2, got $rc6"; cat "$tmp/out6.log"; exit 1; }
  grep -q 'hardware acceleration required' "$tmp/out6.log"
fi

# Phase 7: checker must accept the real-white PNG and reject black/truncated.
python3 "$here/check-screenshot.py" "$tmp/work/test-vm-first-frame.png" >/dev/null
printf '%s' "$BLACK_PNG" | base64 -d > "$tmp/black.png"
! python3 "$here/check-screenshot.py" "$tmp/black.png" >/dev/null 2>&1
printf 'not-a-png' > "$tmp/broken.png"
! python3 "$here/check-screenshot.py" "$tmp/broken.png" >/dev/null 2>&1

echo "DRYRUN_OK"
