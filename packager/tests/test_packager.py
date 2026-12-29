#!/usr/bin/env python3
"""End-to-end tests for macapp-pack and its native launcher.

Run:
  python3 packager/tests/test_packager.py --launcher build/macapp-launcher
On Windows:
  python packager\\tests\\test_packager.py --launcher build\\macapp-launcher.exe
"""

from __future__ import annotations

import argparse
import json
import os
import plistlib
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
PACKAGER_DIR = HERE.parent
sys.path.insert(0, str(PACKAGER_DIR))
import macapp_pack  # noqa: E402

LAUNCHER: Path | None = None
ARTIFACTS: Path | None = None
IS_WINDOWS = os.name == "nt"


def _pad8(b: bytes) -> bytes:
    return b + b"\x00" * ((8 - len(b) % 8) % 8)


def dylib_command(path: str) -> bytes:
    name = path.encode() + b"\x00"
    size = 24 + len(name)
    pad = (8 - size % 8) % 8
    size += pad
    raw = struct.pack("<IIIIII", 0xC, size, 24, 0, 0x10000, 0x10000) + name + b"\x00" * pad
    assert len(raw) == size
    return raw


def build_version_command(major: int = 14, minor: int = 0) -> bytes:
    minos = (major << 16) | (minor << 8)
    return struct.pack("<IIIIII", 0x32, 24, 1, minos, 0, 0)


def make_thin_macho(arch: str, dylibs: list[str], min_major: int = 14) -> bytes:
    cputype = 0x0100000C if arch == "arm64" else 0x01000007
    cmds = [dylib_command(d) for d in dylibs]
    cmds.append(build_version_command(min_major))
    blob = b"".join(cmds)
    header = struct.pack(
        "<IiiIIIII", 0xFEEDFACF, cputype, 0, 2, len(cmds), len(blob), 0, 0
    )
    strings = (
        b"\x00_OBJC_CLASS_$_NSSecretThing\x00"
        b"/System/Library/PrivateFrameworks/SecretKit.framework/SecretKit\x00"
        b"NSClassFromString\x00MTLCreateSystemDefaultDevice\x00"
    )
    return header + blob + strings


def make_fat_macho(slices: list[bytes]) -> bytes:
    # 64-bit fat header is simpler; use FAT_MAGIC (32-bit arch entries).
    out = bytearray()
    out += struct.pack(">II", 0xCAFEBABE, len(slices))
    offset = 8 + 20 * len(slices)
    offset = (offset + 7) & ~7
    for s in slices:
        # Peek arch from slice header cputype.
        cputype = struct.unpack_from("<i", s, 4)[0]
        out += struct.pack(">IIIII", cputype & 0xFFFFFFFF, 0, offset, len(s), 3)
        offset += len(s)
    while len(out) < 8 + 20 * len(slices) + 4:
        out += b"\x00"
    # Recompute with actual padded base.
    base = 8 + 20 * len(slices)
    base = (base + 7) & ~7
    out = bytearray(struct.pack(">II", 0xCAFEBABE, len(slices)))
    offset = base
    for s in slices:
        cputype = struct.unpack_from("<i", s, 4)[0]
        out += struct.pack(">IIIII", cputype & 0xFFFFFFFF, 0, offset, len(s), 3)
        offset += len(s)
    while len(out) < base:
        out += b"\x00"
    for s in slices:
        out += s
    return bytes(out)


def make_app(parent: Path, name: str = "Hello", arch_blob: bytes | None = None) -> Path:
    app = parent / f"{name}.app"
    (app / "Contents" / "MacOS").mkdir(parents=True)
    (app / "Contents" / "Resources").mkdir(parents=True)
    info = {
        "CFBundleName": name,
        "CFBundleDisplayName": name,
        "CFBundleIdentifier": f"com.example.{name.lower()}",
        "CFBundleExecutable": name,
        "CFBundleShortVersionString": "1.2.3",
        "CFBundlePackageType": "APPL",
        "LSMinimumSystemVersion": "14.0",
    }
    with (app / "Contents" / "Info.plist").open("wb") as f:
        plistlib.dump(info, f)
    if arch_blob is None:
        arch_blob = make_thin_macho(
            "arm64",
            [
                "/System/Library/Frameworks/AppKit.framework/AppKit",
                "/System/Library/Frameworks/Metal.framework/Metal",
                "/usr/lib/libSystem.B.dylib",
            ],
        )
    (app / "Contents" / "MacOS" / name).write_bytes(arch_blob)
    (app / "Contents" / "Resources" / "readme.txt").write_text("hello\n", encoding="utf-8")
    return app


def run(cmd, **kw):
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, **kw)


class AnalyzerTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="macapp-test-"))

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_arm64_app_analysis(self):
        app = make_app(self.tmp)
        m = macapp_pack.analyze_app(app)
        self.assertEqual(m["name"], "Hello")
        self.assertEqual(m["bundle_id"], "com.example.hello")
        self.assertEqual(m["architectures"], ["arm64"])
        self.assertTrue(m["supports_apple_silicon"])
        self.assertTrue(m["uses_metal"])
        self.assertTrue(m["uses_appkit"])
        self.assertIn("AppKit", m["frameworks"])
        self.assertIn("SecretKit", m["private_frameworks"])
        self.assertIn("NSClassFromString", m["dynamic_loading_markers"])
        self.assertEqual(m["min_macos"], "14.0")
        self.assertFalse(m["has_code_signature"])
        self.assertTrue(any("private frameworks" in w for w in m["warnings"]))
        self.assertTrue(any("Metal" in w for w in m["warnings"]))
        self.assertTrue(any("code signature" in w for w in m["warnings"]))

    def test_fat_universal_analysis(self):
        arm = make_thin_macho("arm64", ["/System/Library/Frameworks/AppKit.framework/AppKit"])
        x86 = make_thin_macho("x86_64", ["/System/Library/Frameworks/AppKit.framework/AppKit"])
        app = make_app(self.tmp, "Universal", make_fat_macho([x86, arm]))
        m = macapp_pack.analyze_app(app)
        self.assertEqual(sorted(m["architectures"]), ["arm64", "x86_64"])
        self.assertTrue(m["supports_apple_silicon"])
        self.assertFalse(any("no arm64 slice" in w for w in m["warnings"]))

    def test_x86_only_warns(self):
        x86 = make_thin_macho("x86_64", ["/System/Library/Frameworks/AppKit.framework/AppKit"])
        app = make_app(self.tmp, "IntelOnly", x86)
        m = macapp_pack.analyze_app(app)
        self.assertEqual(m["architectures"], ["x86_64"])
        self.assertFalse(m["supports_apple_silicon"])
        self.assertTrue(any("no arm64 slice" in w for w in m["warnings"]))

    def test_dmg_passthrough_manifest(self):
        dmg = self.tmp / "Demo.dmg"
        dmg.write_bytes(b"not a real dmg, payload passthrough test\n" * 10)
        m = macapp_pack.analyze_input(dmg)
        self.assertEqual(m["input_type"], "dmg")
        self.assertFalse(m["analyzed"])
        self.assertEqual(m["slug"], "demo")


class PackageTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if LAUNCHER is None:
            raise unittest.SkipTest("no --launcher supplied")

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="macapp-pkg-"))
        self.app = make_app(self.tmp)
        self.out_ext = ".exe" if IS_WINDOWS else ""
        env_home = self.tmp / "home"
        env_home.mkdir()
        self.env = os.environ.copy()
        self.env["HOME"] = str(env_home)
        self.env["XDG_DATA_HOME"] = str(env_home / ".local" / "share")
        self.env["LOCALAPPDATA"] = str(env_home / "AppData" / "Local")

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def pack(self, input_path: Path, name: str) -> Path:
        out = self.tmp / "artifacts" / f"{name}{self.out_ext}"
        res = run(
            [
                sys.executable,
                str(PACKAGER_DIR / "macapp_pack.py"),
                "pack",
                str(input_path),
                "--launcher",
                str(LAUNCHER),
                "--output",
                str(out),
            ]
        )
        if res.returncode != 0:
            raise AssertionError(f"pack failed:\n{res.stdout}")
        self.assertIn('"ok": true', res.stdout)
        return out

    def test_pack_app_and_dry_run(self):
        out = self.pack(self.app, "Hello")
        self.assertTrue(out.is_file())
        self.assertGreater(out.stat().st_size, LAUNCHER.stat().st_size + 100)
        res = run([str(out), "--dry-run"], env=self.env)
        self.assertEqual(res.returncode, 0, res.stdout)
        self.assertIn("MacApp package: Hello", res.stdout)
        self.assertIn("macapp-hello", res.stdout)
        self.assertIn("payload/hello.zip", res.stdout)
        self.assertIn("Real-mode flow:", res.stdout)
        self.assertIn("reims-ctl create macapp-hello --ipsw latest", res.stdout)

        where = run([str(out), "--where"], env=self.env)
        self.assertEqual(where.returncode, 0, where.stdout)
        extracted = Path(where.stdout.strip())
        self.assertTrue((extracted / "manifest.json").is_file())
        self.assertTrue((extracted / "macapp.conf").is_file())
        payload = extracted / "payload" / "hello.zip"
        self.assertTrue(payload.is_file())
        with zipfile.ZipFile(payload) as zf:
            names = zf.namelist()
            self.assertIn("Install Hello.command", names)
            self.assertIn("Hello.app/Contents/Info.plist", names)
            self.assertIn("Hello.app/Contents/MacOS/Hello", names)
            installer = zf.read("Install Hello.command").decode("utf-8")
            self.assertIn('DEST_DIR="${MACAPP_TARGET_DIR:-/Applications}"', installer)
            self.assertIn("TARGET=\"$DEST_DIR/\"'Hello.app'", installer)
            self.assertIn('open "$TARGET"', installer)
            self.assertIn("MACAPP_NO_OPEN", installer)
            info = zf.getinfo("Install Hello.command")
            self.assertTrue((info.external_attr >> 16) & 0o111)
        manifest = json.loads((extracted / "manifest.json").read_text(encoding="utf-8"))
        self.assertEqual(manifest["schema"], "macapp-pack/1")
        self.assertEqual(manifest["vm_name"], "macapp-hello")

        if ARTIFACTS is not None:
            ARTIFACTS.mkdir(parents=True, exist_ok=True)
            shutil.copy2(out, ARTIFACTS / out.name)
            shutil.copy2(extracted / "manifest.json", ARTIFACTS / "manifest.json")
        if not IS_WINDOWS:
            mock = self.tmp / "mock-reims-ctl"
            log = self.tmp / "reims.log"
            state = self.tmp / "state"
            vmdir = self.tmp / "vm"
            mock.write_text(
                "#!/bin/sh\n"
                f'echo "$@" >> "{log}"\n'
                f'STATE="{state}"\n'
                f'VMDIR="{vmdir}"\n'
                'if [ "$1" = "list" ]; then\n'
                '  s="$(cat "$STATE" 2>/dev/null || echo missing)"\n'
                '  if [ "$s" = "missing" ]; then printf \'[]\\n\'; exit 0; fi\n'
                '  if [ "$s" = "stopped" ]; then\n'
                '    printf \'[{"name":"macapp-hello","dir":"%s","state":"%s"}]\\n\' "$VMDIR" "$s"\n'
                '  else\n'
                '    printf \'[{"name":"macapp-hello","dir":"%s","state":"running"}]\\n\' "$VMDIR"\n'
                '  fi\n'
                '  exit 0\n'
                'fi\n'
                'if [ "$1" = "create" ]; then mkdir -p "$VMDIR"; echo stopped > "$STATE"; exit 0; fi\n'
                'if [ "$1" = "start" ]; then\n'
                '  mkdir -p "$VMDIR"; touch "$VMDIR/isc.pre-eacs" "$VMDIR/aux.pre-eacs";\n'
                '  echo running-firstboot > "$STATE"; sleep 1;\n'
                '  rm -f "$VMDIR/isc.pre-eacs" "$VMDIR/aux.pre-eacs"; echo running > "$STATE"; exit 0\n'
                'fi\n'
                'if [ "$1" = "send" ]; then [ "$(cat "$STATE")" = "running" ] && exit 0 || exit 1; fi\n'
                'exit 0\n',
                encoding="utf-8",
            )
            mock.chmod(mock.stat().st_mode | stat.S_IXUSR)
            self.env["MOCK_STATE"] = str(state)
            # First run: VM missing -> create -> background start -> wait first boot -> send.
            state.write_text("missing", encoding="utf-8")
            res2 = run([str(out), "--reims-ctl", str(mock), "--timeout", "15", "--poll", "1"],
                       env=self.env)
            self.assertEqual(res2.returncode, 0, res2.stdout)
            self.assertIn("payload delivered", res2.stdout)
            calls = log.read_text(encoding="utf-8")
            self.assertIn("create macapp-hello --ipsw latest", calls)
            self.assertIn("start macapp-hello", calls)
            self.assertIn("send macapp-hello", calls)
            self.assertIn("hello.zip", calls)
            # --no-start against a stopped VM must not start it or send.
            state.write_text("stopped", encoding="utf-8")
            log.write_text("", encoding="utf-8")
            res3 = run([str(out), "--reims-ctl", str(mock), "--no-start"], env=self.env)
            self.assertEqual(res3.returncode, 3, res3.stdout)
            calls = log.read_text(encoding="utf-8")
            self.assertNotIn("start macapp-hello", calls)
            self.assertNotIn("send macapp-hello", calls)
            # --ipsw and MACAPP_IPSW override.
            res4 = run([str(out), "--dry-run", "--ipsw", "26.2"], env=self.env)
            self.assertIn("--ipsw 26.2", res4.stdout)
            env2 = self.env.copy()
            env2["MACAPP_IPSW"] = "/tmp/custom.ipsw"
            res5 = run([str(out), "--dry-run"], env=env2)
            self.assertIn("--ipsw /tmp/custom.ipsw", res5.stdout)

    def test_pack_dmg_passthrough(self):
        dmg = self.tmp / "Demo.dmg"
        dmg.write_bytes(b"fake dmg payload\n" * 100)
        out = self.pack(dmg, "Demo")
        res = run([str(out), "--dry-run"], env=self.env)
        self.assertEqual(res.returncode, 0, res.stdout)
        self.assertIn("MacApp package: Demo", res.stdout)
        self.assertIn("payload/demo.dmg", res.stdout)
        where = Path(run([str(out), "--where"], env=self.env).stdout.strip())
        self.assertEqual((where / "payload" / "demo.dmg").read_bytes(), dmg.read_bytes())

    def test_unknown_arg_and_template(self):
        out = self.pack(self.app, "Hello")
        res = run([str(out), "--bogus"], env=self.env)
        self.assertEqual(res.returncode, 64)
        raw = run([str(LAUNCHER), "--dry-run"], env=self.env)
        self.assertNotEqual(raw.returncode, 0)
        self.assertIn("no embedded MacApp payload", raw.stdout)


def main() -> int:
    global LAUNCHER, ARTIFACTS
    ap = argparse.ArgumentParser()
    ap.add_argument("--launcher", required=True, help="compiled launcher template")
    ap.add_argument("--artifacts", help="copy built demo package here")
    ns, rest = ap.parse_known_args()
    LAUNCHER = Path(ns.launcher).resolve()
    if not LAUNCHER.is_file():
        print(f"launcher not found: {LAUNCHER}", file=sys.stderr)
        return 2
    if ns.artifacts:
        ARTIFACTS = Path(ns.artifacts).resolve()
    unittest.main(argv=[sys.argv[0]] + rest, verbosity=2)
    return 0


if __name__ == "__main__":
    sys.exit(main())