#!/usr/bin/env bash
# Exercises scripts/install-reims-macos.sh end to end without a real VM/GPU:
# a mock reims-ctl records every command, sleeps briefly in `start`, and
# returns a fake screenshot. Verifies arguments, nvbridge apply wiring path,
# and the timing report (download excluded when --ipsw is a local file).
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
    # --output is the next but one arg after name
    shift 2
    out="\$1"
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
grep -q '^create test-vm --ipsw .*local.ipsw --cpus 4 --memory 8G --resolution 1920x1080 --graphics reims-vgpu$' "$log"
grep -q '^set test-vm --extra-args -cpu apple-m4$' "$log"
grep -q '^start test-vm --headless$' "$log"
grep -q 'within_20_minutes=yes' "$tmp/out.log"
test -s "$tmp/work/test-vm-install-report.txt"
echo "DRYRUN_OK"
