#!/usr/bin/env python3
"""External XNU & iPhoneOS SDK locations and compile DB helpers for QcomCamera."""
from __future__ import annotations

import json
import os
from pathlib import Path


def location(name: str, default: str) -> Path:
    return Path(os.getenv("QCAM_" + name, os.getenv("QW_" + name, default)))


ROOT = location("IOS18_ROOT", "/Volumes/data/nt01-ipados18")
HW_BUILD = ROOT / "hw/build"
OBJ_DIR = location("IOS18_OBJ", HW_BUILD / "xnu-obj/DEVELOPMENT_ARM64_BCM2837")
XNU_SRC = location("IOS18_XNU", ROOT / "hw/xnu-11417-nt01")
DRV_BUILD = HW_BUILD / "drivers"
RELINK = HW_BUILD / "relink"

KIMI_STAGE = location(
    "SDK_STAGE",
    "/Volumes/data/nt01-kit/lanes/ipados-2721-audit/mac/build-inputs/smp8-telemetry-kimi/stage",
)
KIMI_TREE = location(
    "IOS27_TREE",
    str(KIMI_STAGE / "out/qvanise/ipados-27.0.1-24A446/qvanise/tree"),
)
SDKROOT_IOS = str(
    location(
        "SDKROOT",
        "/Applications/Xcode.app/Contents/Developer/Platforms/iPhoneOS.platform/Developer/SDKs/iPhoneOS.sdk",
    )
)


def load_cmd_json(path: Path) -> dict:
    return json.loads(path.read_text().strip().rstrip(","))


def build_compile_cmd(
    record: dict,
    src: Path,
    out: Path,
    includes: list[str],
    extra: list[str],
    opt: str = "-Oz",
) -> list[str]:
    args = record["arguments"]
    cmd = [args[0], *includes]
    i = 1
    replaced = False
    while i < len(args):
        val = args[i]
        if val == record["file"]:
            cmd.append(str(src))
            replaced = True
        elif val == "-o":
            cmd.extend(["-o", str(out)])
            i += 1
        elif val in ("-MF", "-MT", "-MQ", "-MJ", "-serialize-diagnostics"):
            i += 1
        elif val in ("-MD", "-MMD", "-MP"):
            pass
        elif val == "-Xclang" and i + 1 < len(args) and args[i + 1].startswith("-W"):
            i += 1
        elif val in ("-O2", "-O0", "-Os", "-Oz"):
            cmd.append(opt)
        elif not val.startswith("-W"):
            cmd.append(val)
        i += 1
    if not replaced:
        raise SystemExit(f"Compile DB record {record.get('file')} missing source path")
    cmd += [
        "-Wall",
        "-Wextra",
        "-Wno-unused-parameter",
        "-Wno-error",
        "-mgeneral-regs-only",
    ]
    if src.suffix != ".c":
        cmd += [
            "-Wno-c99-designator",
            "-Wno-reorder-init-list",
            "-Wno-deprecated-enum-enum-conversion",
            "-Wno-unnecessary-virtual-specifier",
        ]
    cmd += [*extra, "-MD", "-MF", str(out.with_suffix(".d"))]
    return cmd
