#!/usr/bin/env bash
# Exercises scripts/install-reims-macos.sh end to end without a real VM/GPU:
# a mock reims-ctl records every command, sleeps briefly in `start`, and
# returns a real file at the path passed after --output. Verifies arguments,
# both the nvbridge apply path and the no-nvbridge CPU fallback, and the timing
# report (download excluded when --ipsw is a local file).
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
log="$tmp/calls.log"
fake="$tmp/reims-ctl"
cat > "$fake" <<SH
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
    printf '\\211PNG\\r\\n\\032\\nMOCK' > "\$out"
    echo "saved \$out"
    ;;
  delete) echo "deleted" ;;
  *) echo "mock: unknown \$*" >&2; exit 64 ;;
esac
SH
chmod +x "$fake"
touch "$tmp/local.ipsw"
WORK="$tmp/work" "$here/install-reims-macos.sh" \
  --reims-ctl "$fake" --ipsw "$tmp/local.ipsw" --vm test-vm \
  --cpus 4 --memory 8G --headless --skip-ambrosia \
  --nvbridge "$tmp/no-nvbridge" | tee "$tmp/out.log"
expected_cpu="apple-m4"
[[ "$(uname -m)" == aarch64 || "$(uname -m)" == arm64 ]] && expected_cpu="host"
grep -q '^create test-vm --ipsw .*local.ipsw --cpus 4 --memory 8G --resolution 1920x1080 --graphics reims-vgpu$' "$log"
grep -q "^set test-vm --extra-args -cpu $expected_cpu$" "$log"
grep -q '^start test-vm --headless$' "$log"
grep -q 'within_20_minutes=yes' "$tmp/out.log"
grep -q 'screenshot_ok=1' "$tmp/work/test-vm-install-report.txt"
test -s "$tmp/work/test-vm-first-frame.png"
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
cat > "$fakenv" <<SH
#!/usr/bin/env bash
echo "\$*" >> "$nvlog"
exit 0
SH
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

echo "DRYRUN_OK"
