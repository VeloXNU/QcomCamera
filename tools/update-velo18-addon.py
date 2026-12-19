#!/usr/bin/env python3
"""Update velo3-work/new.gpuaddon (NGPUADD2) and new.trustcache with QcomCamera outputs."""
from __future__ import annotations

import argparse
import os
import hashlib
import struct
import uuid
import zlib
from pathlib import Path

DEFAULT_OUT_DIR = Path(os.environ.get("QCAM_OUT_DIR", "./out/22G100"))
DEFAULT_WORK_DIR = Path(os.environ.get("QCAM_WORK_DIR", "./velo3-work"))


def extract_cdhash(macho_path: Path) -> str:
    b = macho_path.read_bytes()
    ncmds, _ = struct.unpack_from("<II", b, 16)
    pos = 32
    sig_off = 0
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", b, pos)
        if cmd == 0x1D:
            sig_off, _ = struct.unpack_from("<II", b, pos + 8)
            break
        pos += cmdsize
    if not sig_off:
        raise RuntimeError(f"missing LC_CODE_SIGNATURE in {macho_path}")
    magic, _, count = struct.unpack_from(">III", b, sig_off)
    if magic != 0xFADE0CC0:
        raise RuntimeError(f"bad SuperBlob magic 0x{magic:x} in {macho_path}")
    for i in range(count):
        _, off = struct.unpack_from(">II", b, sig_off + 12 + i * 8)
        smagic, slen = struct.unpack_from(">II", b, sig_off + off)
        if smagic == 0xFADE0C02:
            cd = b[sig_off + off : sig_off + off + slen]
            return hashlib.sha256(cd).hexdigest()[:40]
    raise RuntimeError(f"missing CodeDirectory in {macho_path}")


def parse_ngpuadd2(blob: bytes) -> list[tuple[str, int, bytes]]:
    magic, count, _, total = struct.unpack_from("<8sIIQ", blob, 0)
    if magic != b"NGPUADD2" or total != len(blob):
        raise ValueError(f"Invalid NGPUADD2 header: magic={magic!r} total={total} len={len(blob)}")
    at = 24
    entries: list[tuple[str, int, bytes]] = []
    for _ in range(count):
        plen, mode, raw_sz, csz = struct.unpack_from("<IIQQ", blob, at)
        at += 24
        name = blob[at : at + plen - 1].decode("utf-8")
        at += (plen + 7) & ~7
        raw = zlib.decompress(blob[at : at + csz])
        at += (csz + 7) & ~7
        if len(raw) != raw_sz:
            raise ValueError(f"Size mismatch for {name}: {len(raw)} != {raw_sz}")
        entries.append((name, mode, raw))
    if at != len(blob):
        raise ValueError(f"Trailing bytes in NGPUADD2: {at} != {len(blob)}")
    return entries


def pack_ngpuadd2(entries: list[tuple[str, int, bytes]]) -> bytes:
    body = bytearray()
    for name, mode, data in entries:
        enc = name.encode("utf-8") + b"\x00"
        packed = zlib.compress(data, 9)
        body += struct.pack("<IIQQ", len(enc), mode, len(data), len(packed))
        body += enc + bytes(-len(enc) % 8)
        body += packed + bytes(-len(packed) % 8)
    blob = b"NGPUADD2" + struct.pack("<IIQ", len(entries), 0, 24 + len(body)) + bytes(body)
    assert parse_ngpuadd2(blob) == entries
    return blob


def append_trustcache_hashes(tc_path: Path, cdhashes: list[str]) -> tuple[int, int]:
    data = tc_path.read_bytes()
    count = struct.unpack_from("<I", data, 0)[0]
    starts = list(struct.unpack_from(f"<{count}I", data, 4)) + [len(data)]
    modules = [data[starts[i] : starts[i + 1]] for i in range(count)]

    existing: set[bytes] = set()
    for mod in modules:
        ver, _, nent = struct.unpack_from("<I16sI", mod, 0)
        stride = {0: 20, 1: 22, 2: 24}[ver]
        for i in range(nent):
            existing.add(mod[24 + i * stride : 44 + i * stride])

    new_hashes = sorted({bytes.fromhex(h) for h in cdhashes} - existing)
    if new_hashes:
        ident = uuid.uuid5(
            uuid.NAMESPACE_URL, "org.unixnu.qcam:" + "".join(h.hex() for h in new_hashes)
        ).bytes
        mod_bytes = struct.pack("<I16sI", 2, ident, len(new_hashes)) + b"".join(
            h + bytes([2, 0, 0, 0]) for h in new_hashes
        )
        modules.append(mod_bytes)

    cursor = 4 + 4 * len(modules)
    offsets = []
    for mod in modules:
        offsets.append(cursor)
        cursor += len(mod)
    out = struct.pack(f"<{len(modules) + 1}I", len(modules), *offsets) + b"".join(modules)
    tc_path.write_bytes(out)
    return len(modules), len(new_hashes)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--out-dir", type=Path, default=DEFAULT_OUT_DIR)
    ap.add_argument("--work-dir", type=Path, default=DEFAULT_WORK_DIR)
    args = ap.parse_args()

    dylib = args.out_dir / "libQCam.A.dylib"
    metallib = args.out_dir / "QcomCamIsp.metallib"
    for p in (dylib, metallib):
        if not p.is_file():
            raise SystemExit(f"Missing {p}")

    addon_path = args.work_dir / "new.gpuaddon"
    tc_path = args.work_dir / "new.trustcache"
    for p in (addon_path, tc_path):
        if not p.is_file():
            raise SystemExit(f"Missing {p}")

    replacements = {
        "cam-lib/libQCam.A.dylib": (0o755, dylib.read_bytes()),
        "cam-lib/QcomCamIsp.metallib": (0o644, metallib.read_bytes()),
        "fw/QcomCamIsp.metallib": (0o644, metallib.read_bytes()),
    }
    entries = parse_ngpuadd2(addon_path.read_bytes())
    seen: set[str] = set()
    updated: list[tuple[str, int, bytes]] = []
    for name, mode, data in entries:
        if name in replacements:
            new_mode, new_data = replacements[name]
            updated.append((name, new_mode, new_data))
            seen.add(name)
        else:
            updated.append((name, mode, data))
    for name, (new_mode, new_data) in replacements.items():
        if name not in seen:
            updated.append((name, new_mode, new_data))

    out_blob = pack_ngpuadd2(updated)
    addon_path.write_bytes(out_blob)

    cdhash = extract_cdhash(dylib)
    mod_count, added = append_trustcache_hashes(tc_path, [cdhash])
    print(
        f"Updated {addon_path}: entries={len(updated)} size={len(out_blob)} "
        f"cdhash={cdhash} trust_mods={mod_count} added_hashes={added}"
    )


if __name__ == "__main__":
    main()
