#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build QcomCamera-<ver>.vext using VeloLoop/tools/vext_pack.py."""
from __future__ import annotations

import argparse
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

WORKSPACE = Path(os.environ.get("VELO_WORKSPACE", Path(__file__).resolve().parents[2]))
DEFAULT_VEXT_PACK = WORKSPACE / "VeloLoop/tools/vext_pack.py"
DEFAULT_GPUADDON = WORKSPACE / "nt01-ipados18/build/veloboot-dsu18/velo3-work/new.gpuaddon.pre-sapd"
DEFAULT_OUT = WORKSPACE / "nt01-ipados18/build/veloboot-dsu18/vext-out"


def extract_from_gpuaddon(gpuaddon: Path, root: Path) -> int:
    b = gpuaddon.read_bytes()
    magic, cnt, _, total = struct.unpack_from("<8sIIQ", b, 0)
    if magic != b"NGPUADD2" or total != len(b):
        raise ValueError("invalid NGPUADD2 header")
    at = 24
    copied = 0
    for _ in range(cnt):
        plen, mode, rsz, csz = struct.unpack_from("<IIQQ", b, at)
        at += 24
        name = b[at : at + plen - 1].decode("utf-8")
        at += (plen + 7) & ~7
        raw = zlib.decompress(b[at : at + csz])
        if len(raw) != rsz:
            raise ValueError(f"size mismatch: {name}")
        at += (csz + 7) & ~7
        if name.startswith("cam-lib/"):
            dst = root / "lib" / name[len("cam-lib/") :]
        elif name.startswith("cam-bin/"):
            dst = root / "bin" / name[len("cam-bin/") :]
        else:
            continue
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_bytes(raw)
        dst.chmod(mode)
        copied += 1
    return copied


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--lib-dir", type=Path, default=None, help="Built libQCam.A.dylib / metallib dir")
    ap.add_argument("--bin-dir", type=Path, default=None, help="Built cameracaptured dir")
    ap.add_argument("--from-gpuaddon", type=Path, default=DEFAULT_GPUADDON)
    ap.add_argument("--vext-pack", type=Path, default=DEFAULT_VEXT_PACK)
    ap.add_argument("--version", default="1.0.0")
    ap.add_argument("--min-ios", default="18.0")
    ap.add_argument("-o", "--out", type=Path, default=DEFAULT_OUT)
    args = ap.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)

    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        if args.lib_dir and args.bin_dir:
            shutil.copytree(args.lib_dir, root / "lib")
            shutil.copytree(args.bin_dir, root / "bin")
        else:
            cnt = extract_from_gpuaddon(args.from_gpuaddon, root)
            if cnt == 0:
                raise RuntimeError(f"no cam-lib/cam-bin entries in {args.from_gpuaddon}")

        (root / "manifest.ini").write_text(
            f"""[meta]
name = QcomCamera
version = {args.version}
priority = 30
min_ios = {args.min_ios}
max_ios = *
devices = *

[mount]
src = lib
dst = /usr/lib
probe_lower = /usr/lib/dyld
probe_upper = /usr/lib/libQCam.A.dylib

[mount]
src = bin
dst = /usr/libexec
probe_lower = /usr/libexec/launchd_cache_loader
probe_upper = /usr/libexec/.qcam_overlay
""",
            encoding="utf-8",
        )
        subprocess.run([sys.executable, str(args.vext_pack), "build", str(root), "-o", str(args.out)], check=True)


if __name__ == "__main__":
    main()
