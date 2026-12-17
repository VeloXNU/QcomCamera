#!/usr/bin/env python3
"""Parse declarative board model JSON (models/<name>.json) into compiler flags and metadata."""
from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path


def load_model(root: Path, name: str) -> dict:
    p = root / "models" / f"{name}.json"
    if not p.is_file():
        raise SystemExit(f"Missing camera model file: {p}")
    data = json.loads(p.read_text())
    for key in ("name", "soc", "apple_models", "sensors"):
        if key not in data:
            raise SystemExit(f"Model {p} missing required field {key!r}")
    if len(data["sensors"]) == 0:
        raise SystemExit(f"Model {p} has empty sensors list")
    return data


def cflags_for_model(data: dict, ios_ver: str) -> list[str]:
    soc = data["soc"].upper()
    apple_id = data["apple_models"].get(str(ios_ver), "J820AP").replace("AP", "")
    flags = [
        f"-DQCAM_MODEL_{data['name'].upper()}=1",
        f"-DQCAM_SOC_{soc}=1",
        f'-DQCAM_APPLE_MODEL_ID=\\"{apple_id}\\"',
    ]
    for s in data["sensors"]:
        flags.append(f"-DQCAM_SENSOR_{s['chip'].upper()}=1")
    return flags


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--model", default="qvanise")
    ap.add_argument("--ios", default="18")
    ap.add_argument("--cflags", action="store_true")
    args = ap.parse_args()
    root = Path(__file__).resolve().parents[1]
    data = load_model(root, args.model)
    if args.cflags:
        print(" ".join(cflags_for_model(data, args.ios)))
    else:
        print(json.dumps(data, indent=2))


if __name__ == "__main__":
    main()
