#!/usr/bin/env python3
"""macapp-pack: turn a macOS .app or .dmg into a one-file launcher.

The launcher is a small native PE/ELF template with a raw payload archive
appended to it.  The payload holds:
  * manifest.json   - static analysis result (architectures, frameworks, ...)
  * macapp.conf     - key=value config read by launcher.c
  * payload/...     - a zip of the .app bundle, or the original .dmg

On a host with Reims vGPU installed (reims-ctl), the launcher creates an
arm64 (Apple Silicon macOS) VM, sends the payload into the guest and starts
it.  Without Reims, `--dry-run` still demonstrates extraction and the plan.

Only Python's standard library is used, so this runs on Windows and Linux.
"""

from __future__ import annotations

import argparse
import hashlib
import io
import json
import os
import plistlib
import re
import stat
import struct
import sys
import zipfile
from pathlib import Path

SCHEMA = "macapp-pack/1"
ARCHIVE_MAGIC = b"MACA1\x00\x00\x00"
FOOTER_MAGIC = b"MACAPPF1"

CPU_TYPES = {
    0x0100000C: "arm64",
    0x0200000C: "arm64_32",
    0x01000007: "x86_64",
    0x00000007: "i386",
    0x0000000C: "arm",
}

DYLIB_LOAD_COMMANDS = {
    0xC: "LC_LOAD_DYLIB",
    0x80000018: "LC_LOAD_WEAK_DYLIB",
    0x8000001F: "LC_REEXPORT_DYLIB",
    0x80000023: "LC_LOAD_UPWARD_DYLIB",
    0x20: "LC_LAZY_LOAD_DYLIB",
}

LC_BUILD_VERSION = 0x32
LC_VERSION_MIN_MACOSX = 0x24
LC_CODE_SIGNATURE = 0x1D

PRIVATE_FRAMEWORK_RE = re.compile(
    rb"/System/Library/PrivateFrameworks/([A-Za-z0-9_+.-]+)\.framework"
)
OBJC_CLASS_RE = re.compile(rb"_OBJC_CLASS_\$_([A-Za-z0-9_]+)")


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def decode_version(value: int) -> str:
    major = (value >> 16) & 0xFFFF
    minor = (value >> 8) & 0xFF
    patch = value & 0xFF
    return f"{major}.{minor}.{patch}" if patch else f"{major}.{minor}"


def slugify(name: str) -> str:
    slug = re.sub(r"[^a-z0-9]+", "-", name.lower()).strip("-")
    if not slug:
        slug = "macapp-" + hashlib.sha1(name.encode("utf-8", "replace")).hexdigest()[:6]
    return slug[:40].strip("-") or "macapp"


def _read_cstr(blob: bytes, start: int, limit: int) -> str:
    end = blob.find(b"\x00", start, limit)
    if end < 0:
        end = limit
    return blob[start:end].decode("utf-8", "replace")


def _parse_thin_macho(data: bytes) -> dict:
    info = {
        "architectures": [],
        "dylibs": [],
        "min_macos": None,
        "has_code_signature": False,
    }
    if len(data) < 28:
        return info
    magic = data[:4]
    if magic == b"\xcf\xfa\xed\xfe":
        endian = "<"
        header_size = 32
    elif magic == b"\xfe\xed\xfa\xcf":
        endian = ">"
        header_size = 32
    elif magic == b"\xce\xfa\xed\xfe":
        endian = "<"
        header_size = 28
    elif magic == b"\xfe\xed\xfa\xce":
        endian = ">"
        header_size = 28
    else:
        return info
    if len(data) < header_size:
        return info
    cputype, _cpusubtype, _filetype, ncmds, sizeofcmds = struct.unpack_from(
        endian + "IIIII", data, 4
    )
    arch = CPU_TYPES.get(cputype & 0xFFFFFFFF, f"cpu-{cputype:#x}")
    info["architectures"].append(arch)
    offset = header_size
    end = min(len(data), header_size + sizeofcmds)
    for _ in range(min(ncmds, 4096)):
        if offset + 8 > end:
            break
        cmd, cmdsize = struct.unpack_from(endian + "II", data, offset)
        if cmdsize < 8 or offset + cmdsize > len(data):
            break
        if cmd in DYLIB_LOAD_COMMANDS and cmdsize >= 24:
            name_off = struct.unpack_from(endian + "I", data, offset + 8)[0]
            if 0 < name_off < cmdsize:
                name = _read_cstr(data, offset + name_off, offset + cmdsize)
                if name:
                    info["dylibs"].append(name)
        elif cmd == LC_BUILD_VERSION and cmdsize >= 16:
            platform, minos = struct.unpack_from(endian + "II", data, offset + 8)
            if platform == 1:  # PLATFORM_MACOS
                info["min_macos"] = decode_version(minos)
        elif cmd == LC_VERSION_MIN_MACOSX and cmdsize >= 16:
            (version,) = struct.unpack_from(endian + "I", data, offset + 8)
            info["min_macos"] = decode_version(version)
        elif cmd == LC_CODE_SIGNATURE:
            info["has_code_signature"] = True
        offset += cmdsize
    return info


def parse_macho_file(path: Path) -> dict:
    """Parse a thin or fat Mach-O file. Never raises on malformed input."""
    result = {
        "architectures": [],
        "dylibs": [],
        "min_macos": None,
        "has_code_signature": False,
        "parse_error": None,
    }
    try:
        data = path.read_bytes()
    except OSError as exc:
        result["parse_error"] = str(exc)
        return result
    if len(data) < 8:
        result["parse_error"] = "too short for Mach-O"
        return result
    magic = data[:4]
    slices = []
    try:
        if magic in (b"\xca\xfe\xba\xbe", b"\xbe\xba\xfe\xca"):
            endian = ">" if magic == b"\xca\xfe\xba\xbe" else "<"
            (nfat,) = struct.unpack_from(endian + "I", data, 4)
            if nfat > 64:
                raise ValueError(f"unreasonable fat arch count {nfat}")
            for i in range(nfat):
                off = 8 + i * 20
                if off + 20 > len(data):
                    break
                cputype, _sub, slice_off, slice_size, _align = struct.unpack_from(
                    endian + "IIIII", data, off
                )
                slices.append((cputype, slice_off, slice_size))
        else:
            slices.append((None, 0, len(data)))
    except (struct.error, ValueError) as exc:
        result["parse_error"] = str(exc)
        return result

    for cputype_hint, off, size in slices:
        chunk = data[off : off + size]
        parsed = _parse_thin_macho(chunk)
        if not parsed["architectures"] and cputype_hint is not None:
            parsed["architectures"] = [
                CPU_TYPES.get(cputype_hint & 0xFFFFFFFF, f"cpu-{cputype_hint:#x}")
            ]
        for arch in parsed["architectures"]:
            if arch not in result["architectures"]:
                result["architectures"].append(arch)
        for lib in parsed["dylibs"]:
            if lib not in result["dylibs"]:
                result["dylibs"].append(lib)
        if parsed["min_macos"]:
            if result["min_macos"] is None or parsed["min_macos"] > result["min_macos"]:
                # String compare is fine for the simple x.y[.z] versions here.
                result["min_macos"] = parsed["min_macos"]
        result["has_code_signature"] = (
            result["has_code_signature"] or parsed["has_code_signature"]
        )
    return result


def is_macho(path: Path) -> bool:
    try:
        with path.open("rb") as f:
            head = f.read(4)
    except OSError:
        return False
    return head in (
        b"\xcf\xfa\xed\xfe",
        b"\xfe\xed\xfa\xcf",
        b"\xce\xfa\xed\xfe",
        b"\xfe\xed\xfa\xce",
        b"\xca\xfe\xba\xbe",
        b"\xbe\xba\xfe\xca",
    )


def framework_name_from_path(lib: str) -> str:
    m = re.search(r"/([^/]+)\.framework(?:/|$)", lib)
    if m:
        return m.group(1)
    m = re.search(r"/lib([^/]+)\.dylib$", lib)
    if m:
        return "lib" + m.group(1)
    return Path(lib).name


def scan_binary(blob: bytes) -> dict:
    private = {
        m.group(1).decode("utf-8", "replace")
        for m in PRIVATE_FRAMEWORK_RE.finditer(blob)
    }
    classes = sorted(
        {m.group(1).decode("utf-8", "replace") for m in OBJC_CLASS_RE.finditer(blob)}
    )
    dynamic = [
        marker
        for marker in ("NSClassFromString", "dlsym", "dlopen", "NSSelectorFromString")
        if marker.encode() in blob
    ]
    return {
        "private_frameworks": sorted(private),
        "objc_classes_sample": classes[:40],
        "dynamic_loading_markers": dynamic,
    }


def find_app_bundle(path: Path) -> Path | None:
    if path.is_dir() and path.suffix.lower() == ".app":
        return path
    if path.is_dir():
        apps = sorted(p for p in path.iterdir() if p.is_dir() and p.suffix.lower() == ".app")
        if len(apps) == 1:
            return apps[0]
    return None


def analyze_app(app_dir: Path) -> dict:
    info_path = app_dir / "Contents" / "Info.plist"
    info = {}
    warnings = []
    if info_path.is_file():
        try:
            with info_path.open("rb") as f:
                info = plistlib.load(f)
        except Exception as exc:  # plist can be binary or XML
            warnings.append(f"Info.plist could not be parsed: {exc}")
    else:
        warnings.append("Contents/Info.plist is missing")

    name = str(
        info.get("CFBundleDisplayName")
        or info.get("CFBundleName")
        or app_dir.stem
    ).strip()
    executable = str(info.get("CFBundleExecutable") or "").strip()
    bundle_id = str(info.get("CFBundleIdentifier") or "").strip()
    version = str(
        info.get("CFBundleShortVersionString") or info.get("CFBundleVersion") or ""
    ).strip()
    min_os = str(
        info.get("LSMinimumSystemVersion")
        or info.get("MinimumSystemVersion")
        or ""
    ).strip()

    files = []
    symlinks = []
    macho_files = []
    for root, dirs, filenames in os.walk(app_dir, followlinks=False):
        dirs.sort()
        filenames.sort()
        root_path = Path(root)
        for d in list(dirs):
            p = root_path / d
            if p.is_symlink():
                rel = p.relative_to(app_dir).as_posix()
                symlinks.append({"path": rel, "target": os.readlink(p)})
                dirs.remove(d)
        for fn in filenames:
            p = root_path / fn
            rel = p.relative_to(app_dir).as_posix()
            if p.is_symlink():
                symlinks.append({"path": rel, "target": os.readlink(p)})
                continue
            try:
                st = p.stat()
            except OSError as exc:
                warnings.append(f"cannot stat {rel}: {exc}")
                continue
            entry = {"path": rel, "size": st.st_size}
            if st.st_size <= 32 * 1024 * 1024:
                entry["sha256"] = sha256_file(p)
            files.append(entry)
            if p.suffix == ".dylib" or rel.startswith("Contents/MacOS/") or is_macho(p):
                if is_macho(p):
                    macho_files.append((rel, p))

    architectures: list[str] = []
    dylibs: list[str] = []
    min_macos = min_os
    has_sig = (app_dir / "Contents" / "_CodeSignature" / "CodeResources").exists()
    private_frameworks: set[str] = set()
    objc_classes: set[str] = set()
    dynamic_markers: set[str] = set()
    parse_errors = []
    scanned = 0
    for rel, p in macho_files:
        try:
            size = p.stat().st_size
        except OSError:
            continue
        # Scan main executable and embedded code; skip huge files > 256 MiB.
        if size > 256 * 1024 * 1024:
            parsed = {"architectures": [], "dylibs": [], "min_macos": None}
        else:
            parsed = parse_macho_file(p)
            scanned += 1
            if parsed.get("parse_error"):
                parse_errors.append(f"{rel}: {parsed['parse_error']}")
        for arch in parsed.get("architectures", []):
            if arch not in architectures:
                architectures.append(arch)
        for lib in parsed.get("dylibs", []):
            if lib not in dylibs:
                dylibs.append(lib)
        if parsed.get("min_macos"):
            min_macos = min_macos or parsed["min_macos"]
        has_sig = has_sig or bool(parsed.get("has_code_signature"))
        if size <= 256 * 1024 * 1024:
            try:
                scan = scan_binary(p.read_bytes())
            except OSError:
                scan = {}
            private_frameworks.update(scan.get("private_frameworks", []))
            objc_classes.update(scan.get("objc_classes_sample", []))
            dynamic_markers.update(scan.get("dynamic_loading_markers", []))

    if not executable:
        candidates = list((app_dir / "Contents" / "MacOS").glob("*")) if (app_dir / "Contents" / "MacOS").is_dir() else []
        if candidates:
            executable = candidates[0].name
        else:
            warnings.append("bundle executable could not be determined")
    elif not (app_dir / "Contents" / "MacOS" / executable).exists():
        warnings.append(f"executable Contents/MacOS/{executable} not found")

    frameworks = sorted({framework_name_from_path(lib) for lib in dylibs if lib})
    uses_metal = any(
        fw in ("Metal", "MetalKit", "MetalPerformanceShaders", "MetalFX")
        for fw in frameworks
    ) or any("Metal" in lib for lib in dylibs)
    uses_appkit = any(fw in ("AppKit", "SwiftUI") for fw in frameworks)

    if not architectures:
        warnings.append("no Mach-O architecture detected")
    elif "arm64" not in architectures:
        warnings.append(
            "no arm64 slice: Apple Silicon macOS guest cannot run this bundle without Rosetta"
        )
    if private_frameworks:
        warnings.append(
            "binary references private frameworks: " + ", ".join(sorted(private_frameworks))
        )
    if dynamic_markers:
        warnings.append(
            "dynamic symbol lookup found; static API coverage may be incomplete"
        )
    if uses_metal:
        warnings.append(
            "Metal is used; GPU support depends on the host Vulkan/Reims runtime"
        )
    if not has_sig:
        warnings.append("no code signature detected; macOS Gatekeeper may require quarantine removal")

    return {
        "name": name,
        "slug": slugify(name),
        "bundle_id": bundle_id,
        "version": version,
        "executable": executable,
        "min_macos": min_macos or "",
        "architectures": architectures,
        "supports_apple_silicon": "arm64" in architectures,
        "frameworks": frameworks,
        "dylibs": sorted(set(dylibs))[:200],
        "private_frameworks": sorted(private_frameworks),
        "uses_metal": uses_metal,
        "uses_appkit": uses_appkit,
        "dynamic_loading_markers": sorted(dynamic_markers),
        "objc_classes_sample": sorted(objc_classes)[:40],
        "has_code_signature": has_sig,
        "macho_files_scanned": scanned,
        "files": files,
        "symlinks": symlinks,
        "warnings": warnings,
        "parse_errors": parse_errors,
    }


def analyze_input(path: Path) -> dict:
    if not path.exists():
        raise SystemExit(f"input not found: {path}")
    app_dir = find_app_bundle(path)
    if app_dir is not None:
        info = analyze_app(app_dir)
        info.update(
            {
                "schema": SCHEMA,
                "input_type": "app",
                "source": str(path),
                "bundle_dir": app_dir.name,
                "analyzed": True,
            }
        )
        return info
    if path.is_file() and path.suffix.lower() == ".dmg":
        name = path.stem
        return {
            "schema": SCHEMA,
            "name": name,
            "slug": slugify(name),
            "bundle_id": "",
            "version": "",
            "executable": "",
            "min_macos": "",
            "architectures": [],
            "supports_apple_silicon": None,
            "frameworks": [],
            "dylibs": [],
            "private_frameworks": [],
            "uses_metal": None,
            "uses_appkit": None,
            "dynamic_loading_markers": [],
            "objc_classes_sample": [],
            "has_code_signature": False,
            "files": [],
            "symlinks": [],
            "warnings": [
                "DMG packaged as-is: Mach-O/private-framework inspection runs inside the macOS guest or after extracting with 7z/hdiutil"
            ],
            "parse_errors": [],
            "schema": SCHEMA,
            "input_type": "dmg",
            "source": str(path),
            "bundle_dir": "",
            "analyzed": False,
            "dmg_size": path.stat().st_size,
            "dmg_sha256": sha256_file(path),
        }
    raise SystemExit(
        "input must be a .app bundle (or a folder containing one) or a .dmg file"
    )


def sh_single_quote(s: str) -> str:
    return "'" + s.replace("'", "'\\''") + "'"


def installer_file_name(display_name: str) -> str:
    """A safe macOS filename for the Install helper command."""
    out = []
    for ch in display_name:
        if ch in '/\\:*?"<>|' or ord(ch) < 32:
            out.append("_")
        else:
            out.append(ch)
    clean = "".join(out).strip(" .") or "App"
    return f"Install {clean[:80]}.command"


def make_installer_command(bundle_dir: str, display_name: str) -> bytes:
    """A macOS .command helper placed beside the .app inside the payload zip."""
    app_q = sh_single_quote(bundle_dir)
    dest_q = sh_single_quote(bundle_dir)
    text = f"""#!/bin/bash
# Installs the bundled app into /Applications (or $MACAPP_TARGET_DIR) and opens it.
# Set MACAPP_NO_OPEN=1 to skip opening; used by tests.
set -e
cd "$(dirname "$0")"
APP={app_q}
DEST_DIR="${{MACAPP_TARGET_DIR:-/Applications}}"
TARGET="$DEST_DIR/"{dest_q}
if [ ! -d "$APP" ]; then
  echo "Missing $APP next to this script." >&2
  exit 1
fi
if [ ! -d "$DEST_DIR" ]; then
  mkdir -p "$DEST_DIR" || {{
    echo "Cannot create $DEST_DIR (try running with sudo or set MACAPP_TARGET_DIR)." >&2
    exit 1
  }}
fi
xattr -dr com.apple.quarantine "$APP" 2>/dev/null || true
rm -rf "$TARGET"
cp -R "$APP" "$TARGET"
if [ "${{MACAPP_NO_OPEN:-0}}" != "1" ]; then
  open "$TARGET"
fi
"""
    return text.encode("utf-8")


def zip_app_bundle(app_dir: Path, bundle_dir: str, display_name: str) -> bytes:
    """Create a zip that macOS Archive Utility can expand into <bundle_dir>."""
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
        install_name = installer_file_name(display_name)
        zi = zipfile.ZipInfo(install_name)
        zi.create_system = 3
        zi.external_attr = (stat.S_IFREG | 0o755) << 16
        zf.writestr(zi, make_installer_command(bundle_dir, display_name))
        for root, dirs, files in os.walk(app_dir, followlinks=False):
            dirs.sort()
            files.sort()
            root_path = Path(root)
            rel_root = root_path.relative_to(app_dir.parent)
            # Directories (including symlinked dirs) are recorded explicitly.
            for d in list(dirs):
                p = root_path / d
                rel = (rel_root / d).as_posix() + "/"
                if p.is_symlink():
                    zi = zipfile.ZipInfo(rel.rstrip("/"))
                    zi.create_system = 3
                    zi.external_attr = (stat.S_IFLNK | 0o777) << 16
                    zf.writestr(zi, os.readlink(p))
                    dirs.remove(d)
                else:
                    zi = zipfile.ZipInfo(rel)
                    zi.create_system = 3
                    zi.external_attr = (stat.S_IFDIR | 0o755) << 16 | 0x10
                    zf.writestr(zi, b"")
            for fn in files:
                p = root_path / fn
                rel = (rel_root / fn).as_posix()
                if p.is_symlink():
                    zi = zipfile.ZipInfo(rel)
                    zi.create_system = 3
                    zi.external_attr = (stat.S_IFLNK | 0o777) << 16
                    zf.writestr(zi, os.readlink(p))
                else:
                    zf.write(p, rel)
    return buf.getvalue()


def build_payload_archive(entries: list[tuple[str, str, bytes]]) -> bytes:
    """Raw archive: magic, count, then (kind, path_len, data_len, path, data)."""
    out = bytearray()
    out += ARCHIVE_MAGIC
    out += struct.pack("<I", len(entries))
    for kind, path, data in entries:
        path_b = path.encode("utf-8")
        out += struct.pack("<BIQ", ord(kind), len(path_b), len(data))
        out += path_b
        out += data
        if len(out) > 0xFFFFFFFFFFFFFFFF:
            raise SystemExit("payload too large")
    return bytes(out)


def make_readme(manifest: dict, payload_rel: str) -> bytes:
    text = f"""MacApp package: {manifest['name']}
Bundle: {manifest.get('bundle_id') or '(dmg, not statically inspected)'}
VM: macapp-{manifest['slug']} (arm64 Apple Silicon macOS guest via Reims vGPU)

This file is a self-extracting launcher.
  --dry-run    extract the payload, print the plan, do not start a VM
  --where      print the extraction directory
  --print-plan print the same plan as --dry-run
  (no option)  create the Reims VM if missing (first run), or send {payload_rel}
               to the running VM's read-only "Files" disc (later runs)

One-time setup:
  1. Install Reims vGPU (reims-ctl):
     Windows: irm https://raw.githubusercontent.com/steelbrain/reims-vgpu/master/scripts/get.ps1 | iex
     Linux:   curl -fsSL https://raw.githubusercontent.com/steelbrain/reims-vgpu/master/scripts/get.sh | sh
  2. Run this launcher once. It creates VM macapp-{manifest['slug']} and downloads the
     macOS IPSW via reims-ctl (about 25 GB, once per machine).
  3. Start the VM with: reims-ctl start macapp-{manifest['slug']}
     Finish macOS Setup Assistant (create a user, skip Apple ID if you like).
  4. While the VM is running, run this launcher again. It sends {payload_rel} to
     Finder > Files (/Volumes/Files). Unzip it, then double-click "Install {manifest['name']}.command"
     to copy the app to /Applications and open it. A .dmg payload is sent as-is.
     The helper honours MACAPP_TARGET_DIR (default /Applications) and MACAPP_NO_OPEN=1.

For an .app payload the zip contains the bundle and the Install .command helper.
Gatekeeper: the helper removes com.apple.quarantine from the copied bundle.
Set MACAPP_IPSW to pick a macOS version or a local IPSW path.  An Apple Silicon
guest on an x86-64 host runs under QEMU TCG; expect slow CPU emulation.
"""
    return text.encode("utf-8")


def pack(input_path: Path, launcher_path: Path, output_path: Path, name: str | None, ipsw: str) -> dict:
    manifest = analyze_input(input_path)
    if name:
        manifest["name"] = name
        manifest["slug"] = slugify(name)
    manifest["payload_kind"] = "dmg" if manifest["input_type"] == "dmg" else "app-zip"
    manifest["payload_file"] = f"payload/{manifest['slug']}.dmg" if manifest["input_type"] == "dmg" else f"payload/{manifest['slug']}.zip"
    manifest["vm_name"] = "macapp-" + manifest["slug"]
    manifest["ipsw"] = ipsw
    manifest["launcher"] = {
        "platform": "windows" if output_path.suffix.lower() == ".exe" else "linux",
        "template_size": launcher_path.stat().st_size,
    }

    entries: list[tuple[str, str, bytes]] = []
    if manifest["input_type"] == "dmg":
        entries.append(("F", manifest["payload_file"], input_path.read_bytes()))
    else:
        app_dir = find_app_bundle(input_path)
        assert app_dir is not None
        bundle_dir = app_dir.name
        if name and name != manifest["name"]:
            # Keep the on-disk bundle directory name; Finder shows the bundle name.
            pass
        entries.append(
            ("F", manifest["payload_file"], zip_app_bundle(app_dir, bundle_dir, manifest["name"]))
        )
        manifest["bundle_dir"] = bundle_dir
        manifest["installer_command"] = installer_file_name(manifest["name"])

    conf = "\n".join(
        [
            f"name={manifest['name']}",
            f"slug={manifest['slug']}",
            f"vm_name={manifest['vm_name']}",
            f"bundle_id={manifest.get('bundle_id', '')}",
            f"payload={manifest['payload_file']}",
            f"installer={manifest.get('installer_command', '')}",
            f"ipsw={ipsw}",
            f"input_type={manifest['input_type']}",
            "",
        ]
    ).encode("utf-8")
    entries.insert(0, ("F", "macapp.conf", conf))
    entries.insert(0, ("F", "manifest.json", (json.dumps(manifest, ensure_ascii=False, indent=2) + "\n").encode("utf-8")))
    entries.insert(0, ("F", "README.txt", make_readme(manifest, manifest["payload_file"])))

    payload = build_payload_archive(entries)
    output_path.parent.mkdir(parents=True, exist_ok=True)
    launcher_bytes = launcher_path.read_bytes()
    with output_path.open("wb") as f:
        f.write(launcher_bytes)
        f.write(payload)
        f.write(struct.pack("<Q", len(payload)))
        f.write(FOOTER_MAGIC)
    try:
        mode = output_path.stat().st_mode
        output_path.chmod(mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
    except OSError:
        pass
    manifest["package"] = {
        "output": str(output_path),
        "size": output_path.stat().st_size,
        "payload_size": len(payload),
        "payload_sha256": sha256_bytes(payload),
    }
    return manifest


def cmd_analyze(args: argparse.Namespace) -> int:
    manifest = analyze_input(Path(args.input))
    text = json.dumps(manifest, ensure_ascii=False, indent=2)
    if args.out:
        Path(args.out).write_text(text + "\n", encoding="utf-8")
    print(text)
    return 0


def cmd_pack(args: argparse.Namespace) -> int:
    output = Path(args.output)
    manifest = pack(
        Path(args.input),
        Path(args.launcher),
        output,
        args.name or None,
        args.ipsw or "latest",
    )
    print(
        json.dumps(
            {
                "ok": True,
                "output": str(output),
                "size": output.stat().st_size,
                "name": manifest["name"],
                "slug": manifest["slug"],
                "vm_name": manifest["vm_name"],
                "architectures": manifest.get("architectures", []),
                "private_frameworks": manifest.get("private_frameworks", []),
                "uses_metal": manifest.get("uses_metal"),
                "warnings": manifest.get("warnings", []),
            },
            ensure_ascii=False,
            indent=2,
        )
    )
    return 0


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(description="Package a macOS .app/.dmg into a one-file launcher")
    sub = p.add_subparsers(dest="command", required=True)

    a = sub.add_parser("analyze", help="statically inspect a .app/.dmg")
    a.add_argument("input")
    a.add_argument("--out", help="write manifest JSON to this file")
    a.set_defaults(func=cmd_analyze)

    k = sub.add_parser("pack", help="build a self-extracting launcher")
    k.add_argument("input", help=".app bundle, folder with one .app, or .dmg")
    k.add_argument("--launcher", required=True, help="launcher template (PE or ELF)")
    k.add_argument("--output", required=True, help="output file, e.g. Hello.exe or Hello")
    k.add_argument("--name", help="override display name")
    k.add_argument("--ipsw", default="latest", help="IPSW version or path passed to reims-ctl (default latest)")
    k.set_defaults(func=cmd_pack)
    return p


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())