# Changelog

## v0.3.0 — 2026-12-29

### macOS-only mainline
- Moved Stela VM-only UEFI out of the main flow into `extras/stela-vm-uefi/`; its workflow is now optional (`stela-vm-uefi-optional.yml`) and Stela assets are no longer shipped in default Release packages. Stela is an x86_64 UEFI bootloader for Stambha/Stela OS, not a macOS bootloader; macOS arm64 boots via Reims `vmapple` Apple firmware from the IPSW.
- Added `docs/architecture.md` and `docs/install.md` clarifications for the macOS boot chain and acceleration tiers.

### Acceleration tiers and portable build
- Added `scripts/host-accel-check.sh`: reports ARM64 KVM / Apple HVF / TCG tier, chooses `host` vs `apple-m4`, supports `--require-hw`.
- Installer uses the detected tier; arm64 without usable `/dev/kvm` now falls back to `apple-m4` TCG instead of failing with `-cpu host`.
- QEMU CI build switched from `-march=native` to portable `-march=x86-64-v3` and asserts the binary contains no AVX-512 (`zmm`) instructions.
- Added 2026-12-29 GitHub Runner probes to docs: `ubuntu-24.04-arm` has no `/dev/kvm` (same-ISA TCG geo mean 19.83%), `macos-26-arm64` has `kern.hv_support=0` (no nested HVF).

### Installer verification
- Local IPSW validation: must be a ZIP with `BuildManifest.plist`.
- Screenshot validation via `scripts/check-screenshot.py` (stdlib PNG decoder): rejects black/blank/corrupt frames and reports `screenshot_nonblack_ratio`.
- Waits for a real non-black frame (`--boot-wait`, default 120 s, inside the install timer), captures `reims-ctl logs --serial`, and writes `accel_tier`, `ipsw_check`, `boot_wait_seconds`, `screenshot_nonblack_ratio`, `serial_log_ok` into the install report.
- `--enforce-20min` now still writes the report before exiting non-zero.
- Dry-run suite expanded to 7 phases (valid/black PNG, invalid IPSW, hardware-accel refusal, serial log, reused VM) and passes locally/CI.

### Release
- v0.3.0 assets ship the portable QEMU binary, updated nvbridge, installer + checkers, benchmark artifacts and report; default release no longer includes Stela EFI/image.
