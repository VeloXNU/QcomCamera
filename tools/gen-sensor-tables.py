#!/usr/bin/env python3
"""Generate clean layered CMOS sensor and CSIPHY v2.2.0 register tables from verified QTI V3.6.2 modules and camera.ko."""
from __future__ import annotations

import argparse
import os
from pathlib import Path
import struct
import subprocess

DEFAULT_DUMP_REPO = os.environ.get("VELO_FIRMWARE_DUMP_REPO", "./vendor-dump")


def git_show(repo: str, path: str) -> bytes:
    return subprocess.check_output(["git", "-C", repo, "show", f"HEAD:{path}"])


def parse_v362_module(data: bytes) -> dict:
    if not data.startswith(b"QTI Chromatix Header") or b"Parameter Parser V3.6." not in data[:0x60]:
        raise ValueError("Unsupported sensor module header")
    n_entries = struct.unpack_from("<I", data, 0xA4)[0]
    entries = [struct.unpack_from("<3I", data, 0xA8 + 12 * i) for i in range(n_entries)]
    sym_off, sym_sz = entries[0][1], entries[0][2]
    pool_off, _ = entries[1][1], entries[1][2]

    syms: dict[int, tuple[str, int, int]] = {}
    order: list[int] = []
    at = sym_off
    stride = 60
    while at + stride <= sym_off + sym_sz:
        sid = struct.unpack_from("<I", data, at)[0]
        name = data[at + 4 : at + 40].split(b"\0")[0].decode("latin1", "replace")
        _, _, off, sz, _ = struct.unpack_from("<5i", data, at + 40)
        syms[sid] = (name, off, sz)
        order.append(sid)
        at += stride

    def val(sid: int) -> bytes:
        _, off, sz = syms[sid]
        return data[pool_off + off : pool_off + off + sz]

    def words(sid: int) -> tuple[int, ...]:
        v = val(sid)
        return struct.unpack(f"<{len(v) // 4}I", v)

    def decode_reg_table(sid: int) -> list[tuple[int, int, int, int, int]]:
        raw = val(sid)
        if len(raw) % 40 != 0:
            raise ValueError(f"regSetting sid={sid} size {len(raw)} not multiple of 40")
        out = []
        ws = struct.unpack(f"<{len(raw) // 4}I", raw)
        for k in range(0, len(ws), 10):
            _, _, addr, dcnt, dat_s, ab, db, op, _, dly_s = ws[k : k + 10]
            if op != 0 or dcnt != 1:
                raise ValueError(f"Unsupported reg op={op} dcnt={dcnt} in sid={sid}")
            dat = words(dat_s)[0]
            dly = words(dly_s)[0] if (dly_s in syms and syms[dly_s][2] >= 4) else 0
            out.append((addr, dat, ab, db, dly))
        return out

    sensor_name = ""
    for s in order:
        if syms[s][0] == "sensorName" and syms[s][2] > 0:
            sensor_name = val(s).split(b"\0")[0].decode("latin1")
            break

    sd = words(1)
    slave_addr = sd[11]
    addr_bytes = sd[12]
    data_bytes = sd[13]
    id_addr = sd[14]
    chip_id = sd[15]
    black_level = sd[127]

    pwr_sids = [s for s in order if syms[s][0] == "powerSetting" and syms[s][2] >= 12][:2]
    power_up: list[tuple[int, int, int]] = []
    power_down: list[tuple[int, int, int]] = []
    for dst, ps in ((power_up, pwr_sids[0]), (power_down, pwr_sids[1])):
        pw = words(ps)
        for k in range(0, len(pw), 3):
            dst.append((pw[k], pw[k + 1], pw[k + 2]))

    res_sid = next(s for s in order if syms[s][0] == "resolutionData")
    res_raw = val(res_sid)
    modes = []
    for m in range(len(res_raw) // 300):
        w = struct.unpack_from("<75I", res_raw, m * 300)
        fps_d = struct.unpack_from("<d", res_raw, m * 300 + 18 * 4)[0]
        sc = words(w[8])
        width, height, bpp = sc[5], sc[6], sc[7]
        modes.append({
            "cfa": w[0],
            "width": width,
            "height": height,
            "bpp": bpp,
            "line_length_pclk": w[11],
            "frame_length_lines": w[12],
            "output_pclk": w[15],
            "fps_milli": int(round(fps_d * 1000.0)),
            "lanes": w[22],
            "is_cphy": 1 if w[23] == 2 else 0,
            "settle": w[25],
            "regs": decode_reg_table(w[30]),
        })

    r2g_idx = next(i for i, s in enumerate(order) if syms[s][0] == "regToRealGain")
    ctrl_tables = []
    for i in range(r2g_idx + 1, min(len(order), r2g_idx + 25)):
        s = order[i]
        if syms[s][0] == "regSetting" and syms[s][2] > 0:
            ctrl_tables.append(decode_reg_table(s))
        if len(ctrl_tables) == 4:
            break
    stream_on, stream_off, grp_on, grp_off = ctrl_tables

    init_sid = next(s for s in order if syms[s][0] == "initSettings")
    init_tab_sid = words(init_sid)[2]
    init_regs = decode_reg_table(init_tab_sid)

    return {
        "name": sensor_name,
        "slave": slave_addr,
        "addr_bytes": addr_bytes,
        "data_bytes": data_bytes,
        "id_addr": id_addr,
        "chip_id": chip_id,
        "black_level": black_level,
        "power_up": power_up,
        "power_down": power_down,
        "init": init_regs,
        "stream_on": stream_on,
        "stream_off": stream_off,
        "grp_on": grp_on,
        "grp_off": grp_off,
        "modes": modes,
    }


def parse_csiphy_v220(ko_data: bytes) -> list[tuple[int, int, int, int]]:
    e_shoff = struct.unpack_from("<Q", ko_data, 40)[0]
    e_shentsize, e_shnum, _ = struct.unpack_from("<HHH", ko_data, 58)
    shdrs = [struct.unpack_from("<IIQQQQIIQQ", ko_data, e_shoff + i * e_shentsize) for i in range(e_shnum)]
    symtab_idx = next(i for i in range(e_shnum) if shdrs[i][1] == 2)
    strtab_idx = shdrs[symtab_idx][6]
    sym_off, sym_sz, sym_ent = shdrs[symtab_idx][4], shdrs[symtab_idx][5], shdrs[symtab_idx][9]
    str_off = shdrs[strtab_idx][4]
    for off in range(sym_off, sym_off + sym_sz, sym_ent):
        st_name, _, _, st_shndx, st_value, st_size = struct.unpack_from("<IBBHQQ", ko_data, off)
        nm = ko_data[str_off + st_name : ko_data.find(b"\0", str_off + st_name)].decode()
        if nm == "csiphy_2ph_v2_2_0_reg":
            foff = shdrs[st_shndx][4] + st_value
            out = []
            for k in range(st_size // 16):
                r, v, d, t = struct.unpack_from("<4I", ko_data, foff + 16 * k)
                if r == 0 and v == 0 and d == 0 and t == 0:
                    break
                out.append((r, v, d, t))
            return out
    raise ValueError("csiphy_2ph_v2_2_0_reg not found in camera.ko")


def format_regs(name: str, regs: list[tuple[int, int, int, int, int]]) -> str:
    lines = [f"static const QCAM_CONST_SEC QcomCamReg {name}[{len(regs)}] = {{"]
    for addr, val, ab, db, dly in regs:
        if ab != 2 or db != 1 or val > 0xFF or dly > 0xFF:
            raise ValueError(f"Unexpected reg in {name}: addr={addr:#x} val={val} ab={ab} db={db} dly={dly}")
        lines.append(f"    {{0x{addr:04x}u, 0x{val:02x}u, {dly}u}},")
    lines.append("};")
    return "\n".join(lines)


def format_pwr(name: str, steps: list[tuple[int, int, int]]) -> str:
    lines = [f"static const QCAM_CONST_SEC QcomCamPowerStep {name}[{len(steps)}] = {{"]
    for seq, val, ms in steps:
        lines.append(f"    {{{seq}u, {val}u, {ms}u}},")
    lines.append("};")
    return "\n".join(lines)


def emit_sensor(
    out_dir: Path,
    sym: str,
    header_name: str,
    source_name: str,
    guard: str,
    prefix: str,
    spec: dict,
    sensor_idx: int,
    cci: int,
    csi: int,
    mclk: int,
    g_mclk: int,
    g_rst: int,
    g_vana: int,
    g_sda: int,
    g_scl: int,
    exp_20bit: int,
    id_mask: int,
) -> None:
    out_dir.mkdir(parents=True, exist_ok=True)
    hdr = f"""/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Auto-generated by tools/gen-sensor-tables.py. Do not edit manually. */
#ifndef {guard}
#define {guard}

#include "QcomCameraSensor.h"

#ifdef __cplusplus
extern "C" {{
#endif

extern const QcomCamSensorSpec {sym};

#ifdef __cplusplus
}}
#endif

#endif /* {guard} */
"""
    parts = [
        "/* SPDX-License-Identifier: BSD-2-Clause-Patent */",
        "/* Auto-generated by tools/gen-sensor-tables.py. Do not edit manually. */",
        f'#include "{header_name}"',
        "",
        format_pwr(f"{prefix}PwrUp", spec["power_up"]),
        format_pwr(f"{prefix}PwrDn", spec["power_down"]),
        format_regs(f"{prefix}Init", spec["init"]),
        format_regs(f"{prefix}StreamOn", spec["stream_on"]),
        format_regs(f"{prefix}StreamOff", spec["stream_off"]),
        format_regs(f"{prefix}GrpOn", spec["grp_on"]),
        format_regs(f"{prefix}GrpOff", spec["grp_off"]),
    ]
    for idx, m in enumerate(spec["modes"]):
        parts.append(format_regs(f"{prefix}Mode{idx}", m["regs"]))
    parts.append(f"static const QcomCamMode {prefix}Modes[{len(spec['modes'])}] = {{")
    for idx, m in enumerate(spec["modes"]):
        parts.append(
            f"    {{{m['width']}u, {m['height']}u, {m['bpp']}u, {m['line_length_pclk']}u, "
            f"{m['frame_length_lines']}u, {m['output_pclk']}u, {m['fps_milli']}u, "
            f"{m['lanes']}u, {m['settle']}u, {m['cfa']}u, {prefix}Mode{idx}, {len(m['regs'])}u}},"
        )
    parts.append("};")
    parts.append("")
    parts.append(f"const QcomCamSensorSpec {sym} = {{")
    parts.append(
        f'    "{spec["name"]}", {sensor_idx}u, 0x{spec["slave"]:02x}u, {cci}u, {csi}u, {mclk}u, '
        f"{g_mclk}u, {g_rst}u, {g_vana}u, {g_sda}u, {g_scl}u, "
        f'{spec["addr_bytes"]}u, {spec["data_bytes"]}u, {exp_20bit}u, 0x{spec["id_addr"]:04x}u, '
        f'0x{spec["chip_id"]:04x}u, 0x{id_mask:08x}u, {spec["black_level"]}u, '
        f"256u, 3968u, 0x380eu, 0x380fu, 0x3500u, 0x3501u, 0x3502u, 0x3508u, 0x3509u, "
        f'{prefix}PwrUp, {len(spec["power_up"])}u, {prefix}PwrDn, {len(spec["power_down"])}u, '
        f'{prefix}Init, {len(spec["init"])}u, {prefix}StreamOn, {len(spec["stream_on"])}u, '
        f'{prefix}StreamOff, {len(spec["stream_off"])}u, {prefix}GrpOn, {len(spec["grp_on"])}u, '
        f'{prefix}GrpOff, {len(spec["grp_off"])}u, {prefix}Modes, {len(spec["modes"])}u,'
    )
    parts.append("};")
    parts.append("")
    (out_dir / header_name).write_text(hdr)
    (out_dir / source_name).write_text("\n".join(parts))


def emit_csiphy(out_dir: Path, csiphy: list[tuple[int, int, int, int]]) -> None:
    out_dir.mkdir(parents=True, exist_ok=True)
    hdr = """/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Auto-generated by tools/gen-sensor-tables.py. Do not edit manually. */
#ifndef QCOM_SM8650_CSIPHY_V220_H
#define QCOM_SM8650_CSIPHY_V220_H

#include "QcomCameraPlatform.h"

#ifdef __cplusplus
extern "C" {
#endif

extern const QcomCsiphyReg gQcomCsiphy2PhV220[];
extern const uint32_t gQcomCsiphy2PhV220Count;

#ifdef __cplusplus
}
#endif

#endif /* QCOM_SM8650_CSIPHY_V220_H */
"""
    lines = [
        "/* SPDX-License-Identifier: BSD-2-Clause-Patent */",
        "/* Auto-generated by tools/gen-sensor-tables.py. Do not edit manually. */",
        '#include "Sm8650CsiphyV220.h"',
        "",
        f"const QCAM_CONST_SEC QcomCsiphyReg gQcomCsiphy2PhV220[{len(csiphy)}] = {{",
    ]
    for r, v, d, _ in csiphy:
        lines.append(f"    {{0x{r:04x}u, 0x{v:02x}u, {min(d, 255)}u}},")
    lines.append("};")
    lines.append(f"const QCAM_CONST_SEC uint32_t gQcomCsiphy2PhV220Count = {len(csiphy)}u;")
    lines.append("")
    (out_dir / "Sm8650CsiphyV220.h").write_text(hdr)
    (out_dir / "Sm8650CsiphyV220.c").write_text("\n".join(lines))


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--dump-repo", default=DEFAULT_DUMP_REPO)
    ap.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[1])
    args = ap.parse_args()

    ov13 = parse_v362_module(git_show(args.dump_repo, "vendor/lib64/camera/com.zte.sensormodule.zte_ov13b10_qvanise.bin"))
    ov20 = parse_v362_module(git_show(args.dump_repo, "vendor/lib64/camera/com.zte.sensormodule.zte_ov20b40_qvanise.bin"))
    csiphy = parse_csiphy_v220(git_show(args.dump_repo, "vendor_dlkm/lib/modules/camera.ko"))

    emit_sensor(
        args.root / "sensors/ov13b10",
        "gQcomSensorOv13b10",
        "Ov13b10.h",
        "Ov13b10.c",
        "QCOM_CAMERA_SENSOR_OV13B10_H",
        "kOv13b10",
        ov13,
        0, 1, 3, 1, 101, 15, 10, 115, 116,
        exp_20bit=0,
        id_mask=0xFFFF00FF,
    )
    emit_sensor(
        args.root / "sensors/ov20b40",
        "gQcomSensorOv20b40",
        "Ov20b40.h",
        "Ov20b40.c",
        "QCOM_CAMERA_SENSOR_OV20B40_H",
        "kOv20b40",
        ov20,
        1, 0, 1, 4, 104, 7, 58, 113, 114,
        exp_20bit=1,
        id_mask=0x0000FFFF,
    )
    emit_csiphy(args.root / "platform/sm8650", csiphy)
    print(
        f"Generated OV13B10 ({len(ov13['modes'])} modes), OV20B40 ({len(ov20['modes'])} modes), CSIPHY v2.2.0 ({len(csiphy)} regs)"
    )


if __name__ == "__main__":
    main()
