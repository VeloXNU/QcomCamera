#!/usr/bin/env python3
"""Stage libQCam.A.dylib, QcomCamIsp.metallib, and entitlement-preserving cameracaptured into an iOS 27 sysroot."""
from __future__ import annotations

import argparse
import shutil
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--sysroot", type=Path, required=True, help="iPadOS 27 rootfs staging tree")
    ap.add_argument("--build-dir", type=Path, default=ROOT / "out/24A446")
    ap.add_argument("--pagesize", type=int, default=16384, help="codesign page size (16384 for iPadOS 27.2.1)")
    args = ap.parse_args()

    sysroot = args.sysroot.resolve()
    build = args.build_dir.resolve()
    dylib = build / "libQCam.A.dylib"
    metallib = build / "QcomCamIsp.metallib"
    for p in (dylib, metallib):
        if not p.is_file():
            raise SystemExit(f"Missing build artifact: {p}")

    dst_dylib = sysroot / "usr/lib/libQCam.A.dylib"
    dst_metallib = sysroot / "usr/lib/QcomCamIsp.metallib"
    dst_dylib.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(dylib, dst_dylib)
    shutil.copy2(metallib, dst_metallib)

    camd = sysroot / "usr/libexec/cameracaptured"
    if not camd.is_file():
        raise SystemExit(f"Missing cameracaptured in sysroot: {camd}")

    orig_ent = subprocess.run(
        ["codesign", "--display", "--entitlements", ":-", str(camd)],
        check=True,
        capture_output=True,
    ).stdout
    otool = subprocess.check_output(["otool", "-L", str(camd)], text=True)
    if "/usr/lib/libQCam.A.dylib" not in otool:
        old_dep = b"/usr/lib/libobjc.A.dylib\x00"
        new_dep = b"/usr/lib/libQCam.A.dylib\x00"
        assert len(old_dep) == len(new_dep) == 25
        raw = camd.read_bytes()
        if raw.count(old_dep) != 1:
            raise SystemExit(f"Expected 1 occurrence of {old_dep!r} in {camd}")
        camd.write_bytes(raw.replace(old_dep, new_dep, 1))
        camd.chmod(0o755)
    subprocess.run(
        [
            "codesign", "--force", "--sign", "-", "--pagesize", str(args.pagesize),
            "--preserve-metadata=identifier,entitlements,flags",
            str(camd),
        ],
        check=True,
    )
    subprocess.run(["codesign", "--verify", "--strict", str(camd)], check=True)
    new_ent = subprocess.run(
        ["codesign", "--display", "--entitlements", ":-", str(camd)],
        check=True,
        capture_output=True,
    ).stdout
    if new_ent != orig_ent:
        raise SystemExit("cameracaptured entitlements drifted!")

    print(f"staged iOS 27 camera runtime into {sysroot}")


if __name__ == "__main__":
    main()
