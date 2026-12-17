#!/usr/bin/env python3
"""Stage libQCam.A.dylib, QcomCamIsp.metallib, and signed cameracaptured into iOS 18 NGPUADD2 & trustcache."""
from __future__ import annotations

import argparse
import hashlib
import os
import plistlib
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
IPADOS18_ROOT = Path("/Volumes/data/nt01-ipados18")


def extract_cdhash(macho_path: Path) -> str:
    b = macho_path.read_bytes()
    ncmds, _ = struct.unpack_from("<II", b, 16)
    pos = 32
    sig_off = 0
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", b, pos)
        if cmd == 0x1d:
            sig_off, _ = struct.unpack_from("<II", b, pos + 8)
            break
        pos += cmdsize
    if not sig_off:
        raise RuntimeError(f"missing LC_CODE_SIGNATURE in {macho_path}")
    magic, _, count = struct.unpack_from(">III", b, sig_off)
    if magic != 0xfade0cc0:
        raise RuntimeError(f"bad SuperBlob magic 0x{magic:x} in {macho_path}")
    for i in range(count):
        _, off = struct.unpack_from(">II", b, sig_off + 12 + i * 8)
        smagic, slen = struct.unpack_from(">II", b, sig_off + off)
        if smagic == 0xfade0c02:
            cd = b[sig_off + off : sig_off + off + slen]
            return hashlib.sha256(cd).hexdigest()[:40]
    raise RuntimeError(f"missing CodeDirectory in {macho_path}")


def read_entitlements(path: Path) -> dict:
    res = subprocess.run(
        ["codesign", "--display", "--entitlements", ":-", str(path)],
        check=True,
        capture_output=True,
    )
    return plistlib.loads(res.stdout)


def verified_codesign_ident(path: Path) -> str:
    res = subprocess.run(
        ["codesign", "--display", "--verbose=4", str(path)],
        check=True,
        capture_output=True,
        text=True,
    )
    for line in res.stderr.splitlines():
        if line.startswith("Identifier="):
            return line.split("=", 1)[1].strip()
    raise RuntimeError(f"missing Identifier in codesign output for {path}")


def patch_cameracaptured(src_bin: Path, dst_bin: Path, dylib_install_path: str) -> None:
    dst_bin.parent.mkdir(parents=True, exist_ok=True)
    orig_ent = read_entitlements(src_bin)
    orig_ident = verified_codesign_ident(src_bin)

    old_dep = b"/usr/lib/libobjc.A.dylib\x00"
    new_dep = dylib_install_path.encode("ascii") + b"\x00"
    if len(old_dep) != len(new_dep) or len(old_dep) != 25:
        raise RuntimeError(f"dylib path length mismatch: {len(new_dep)} vs {len(old_dep)}")

    raw = src_bin.read_bytes()
    cnt = raw.count(old_dep)
    if cnt != 1:
        raise RuntimeError(f"Expected 1 occurrence of {old_dep!r} in {src_bin}, found {cnt}")
    dst_bin.write_bytes(raw.replace(old_dep, new_dep, 1))
    dst_bin.chmod(0o755)

    otool = subprocess.check_output(["otool", "-L", str(dst_bin)], text=True)
    if dylib_install_path not in otool:
        raise RuntimeError(f"Patched binary missing {dylib_install_path}:\n{otool}")

    new_ent = dict(orig_ent)
    new_ent["com.apple.videotoolbox.encode-in-process"] = True
    new_ent["com.apple.videotoolbox.decode-in-process"] = True

    with tempfile.NamedTemporaryFile(suffix=".plist", delete=False) as tf:
        ent_path = Path(tf.name)
        plistlib.dump(new_ent, tf)

    try:
        subprocess.run(
            [
                "codesign", "--force", "--sign", "-", "--pagesize", "4096",
                "--identifier", orig_ident,
                "--entitlements", str(ent_path),
                "--preserve-metadata=flags",
                str(dst_bin),
            ],
            check=True,
        )
    finally:
        if ent_path.exists():
            os.unlink(ent_path)

    subprocess.run(["codesign", "--verify", "--strict", str(dst_bin)], check=True)
    if read_entitlements(dst_bin) != new_ent or verified_codesign_ident(dst_bin) != orig_ident:
        raise RuntimeError("Patched cameracaptured entitlements or identifier drifted!")


def append_ngpuadd2(base_addon: Path, extra_entries: list[tuple[str, int, Path]], out_addon: Path) -> None:
    if base_addon.is_file():
        src = base_addon.read_bytes()
        magic, count, _, total = struct.unpack_from("<8sIIQ", src, 0)
        assert magic == b"NGPUADD2" and total == len(src)
        body = bytearray(src[24:])
    else:
        count = 0
        body = bytearray()

    for name, mode, p in extra_entries:
        enc = name.encode("utf-8") + b"\x00"
        raw = p.read_bytes()
        packed = zlib.compress(raw, 9)
        body += struct.pack("<IIQQ", len(enc), mode, len(raw), len(packed))
        body += enc + bytes(-len(enc) % 8)
        body += packed + bytes(-len(packed) % 8)
        count += 1

    blob = b"NGPUADD2" + struct.pack("<IIQ", count, 0, 24 + len(body)) + bytes(body)
    out_addon.parent.mkdir(parents=True, exist_ok=True)
    out_addon.write_bytes(blob)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--out-dir", type=Path, default=ROOT / "out/22G100")
    ap.add_argument("--src-cameracaptured", type=Path, default=Path("/tmp/mnt-22G100/usr/libexec/cameracaptured"))
    ap.add_argument("--base-addon", type=Path, default=IPADOS18_ROOT / "hw/phase3b/gpuaddon-22G100.bin")
    ap.add_argument("--base-trustcache", type=Path, default=IPADOS18_ROOT / "hw/phase3b/trustcache-22G100-m2a.bundle")
    ap.add_argument("--append-script", type=Path, default=Path("/Volumes/data/nt01-unixnu/UniXNU/scripts/trust-append-module.py"))
    args = ap.parse_args()

    out = args.out_dir.resolve()
    dylib = out / "libQCam.A.dylib"
    metallib = out / "QcomCamIsp.metallib"
    for p in (dylib, metallib, args.src_cameracaptured):
        if not p.is_file():
            raise SystemExit(f"Missing required staging input: {p}")

    staged_camd = out / "staged/cam-bin/cameracaptured"
    patch_cameracaptured(args.src_cameracaptured, staged_camd, "/usr/lib/libQCam.A.dylib")
    sentinel = out / "staged/cam-bin/.qcam_overlay"
    sentinel.write_text("qcom-camera-overlay\n")

    extra = [
        ("cam-lib/libQCam.A.dylib", 0o755, dylib),
        ("cam-lib/QcomCamIsp.metallib", 0o644, metallib),
        ("fw/QcomCamIsp.metallib", 0o644, metallib),
        ("cam-bin/cameracaptured", 0o755, staged_camd),
        ("cam-bin/.qcam_overlay", 0o644, sentinel),
    ]
    out_addon = out / "camera-gpuaddon-22G100.bin"
    append_ngpuadd2(args.base_addon, extra, out_addon)

    cd_dylib = extract_cdhash(dylib)
    cd_camd = extract_cdhash(staged_camd)
    if args.base_trustcache.is_file() and args.append_script.is_file():
        out_tc = out / "trustcache-22G100-cam.bundle"
        subprocess.run(
            [sys.executable, str(args.append_script), str(args.base_trustcache), str(out_tc), cd_dylib, cd_camd],
            check=True,
        )
        print(f"trustcache: {out_tc} (+ {cd_dylib}, {cd_camd})")
    else:
        print(f"cdhashes: libQCam.A.dylib={cd_dylib} cameracaptured={cd_camd}")
    print(f"addon: {out_addon} ({out_addon.stat().st_size} bytes)")


if __name__ == "__main__":
    main()
