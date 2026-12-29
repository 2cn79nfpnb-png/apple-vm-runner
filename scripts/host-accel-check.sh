#!/usr/bin/env bash
# Report which acceleration tier this host can actually offer for an arm64
# macOS VM.  Hardware tier requires ARM64 KVM on Linux or Hypervisor.framework
# (HVF) on macOS; x86-64 KVM cannot virtualize an ARM64 guest.  All other
# hosts fall back to QEMU TCG (compatibility mode, below 50% of native).
set -u

REQUIRE_HW=0
for arg in "$@"; do
  case "$arg" in
    --require-hw) REQUIRE_HW=1 ;;
    -h|--help)
      sed -n '1,12p' "$0"
      exit 0 ;;
    *) echo "unknown option: $arg" >&2; exit 64 ;;
  esac
done

os="$(uname -s)"
arch="$(uname -m)"
kvm="no"; udmabuf="no"; hv_support="n/a"
accel_tier="tcg"; cpu_model="apple-m4"; reason=""

case "$os" in
  Linux)
    case "$arch" in
      aarch64|arm64)
        [[ -e /dev/udmabuf ]] && udmabuf="yes"
        if [[ -e /dev/kvm && -r /dev/kvm && -w /dev/kvm ]]; then
          kvm="yes"; accel_tier="hardware"; cpu_model="host"
          reason="ARM64 KVM + host CPU"
        else
          kvm="no"; accel_tier="tcg"; cpu_model="apple-m4"
          reason="no usable /dev/kvm (ARM64 TCG fallback)"
        fi
        ;;
      x86_64|amd64)
        [[ -e /dev/udmabuf ]] && udmabuf="yes"
        [[ -e /dev/kvm ]] && kvm="present-but-unusable-for-arm64-guest"
        accel_tier="tcg"; cpu_model="apple-m4"
        reason="x86-64 host: KVM cannot virtualize an ARM64 guest; QEMU TCG"
        ;;
      *)
        accel_tier="unknown"; cpu_model="apple-m4"; reason="unsupported Linux arch $arch"
        ;;
    esac
    ;;
  Darwin)
    hv="$(sysctl -n kern.hv_support 2>/dev/null || echo 0)"
    hv_support="$hv"
    if [[ "$hv" == "1" ]]; then
      accel_tier="hardware"; cpu_model="host"; reason="Apple Silicon HVF"
    else
      accel_tier="tcg"; cpu_model="host"; reason="HVF unavailable (nested/VM); TCG only"
    fi
    ;;
  *)
    accel_tier="unknown"; reason="unsupported OS $os"
    ;;
esac

case "$accel_tier" in
  hardware) expected="hardware virtualization expected (near native)";;
  tcg) expected="compatibility only: x86/ARM TCG measured below 50% of native";;
  *) expected="unknown";;
esac

printf 'os=%s\narch=%s\nkvm=%s\nudmabuf=%s\nhv_support=%s\naccel_tier=%s\ncpu_model=%s\nreason=%s\nexpected=%s\n' \
  "$os" "$arch" "$kvm" "$udmabuf" "$hv_support" "$accel_tier" "$cpu_model" "$reason" "$expected"

if [[ "$REQUIRE_HW" == 1 && "$accel_tier" != "hardware" ]]; then
  echo "ERROR: hardware acceleration required, but this host is accel_tier=$accel_tier ($reason)" >&2
  exit 1
fi
