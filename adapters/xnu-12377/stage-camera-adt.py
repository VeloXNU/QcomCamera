#!/usr/bin/env python3
"""Remove com.apple.cameracaptured from ADT disable-jobs and ensure cam=5 for QcomCamera."""
from __future__ import annotations

import argparse
from pathlib import Path


def patch_boot_args(raw: str, cam_mode: str = "5") -> str:
    tokens = raw.split()
    out = []
    saw_cam = False
    for tok in tokens:
        if tok.startswith("disable-jobs="):
            jobs = [j for j in tok.split("=", 1)[1].split(",") if j and j != "com.apple.cameracaptured"]
            if jobs:
                out.append("disable-jobs=" + ",".join(jobs))
        elif tok.startswith("cam="):
            out.append(f"cam={cam_mode}")
            saw_cam = True
        else:
            out.append(tok)
    if not saw_cam:
        out.append(f"cam={cam_mode}")
    return " ".join(out)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--boot-args-file", type=Path, required=True)
    ap.add_argument("--cam", default="5")
    args = ap.parse_args()

    orig = args.boot_args_file.read_text().strip()
    updated = patch_boot_args(orig, args.cam)
    args.boot_args_file.write_text(updated + "\n")
    print(f"updated boot-args: {updated}")


if __name__ == "__main__":
    main()
