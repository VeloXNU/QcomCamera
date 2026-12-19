#!/usr/bin/env python3
"""Cross-compile QcomCamera.o, QcomCamIsp.metallib, libQCam.A.dylib, and optionally link 22G100 kernel."""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shlex
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import camera_model  # noqa: E402
import xnu as hw  # noqa: E402


def sdk(name: str) -> Path:
    return Path(
        subprocess.check_output(["xcrun", "--sdk", name, "--show-sdk-path"], text=True).strip()
    )


def strip_mod_init(obj: Path, sym: str) -> None:
    llvm_objcopy = "/opt/homebrew/opt/llvm/bin/llvm-objcopy"
    if not Path(llvm_objcopy).is_file():
        raise SystemExit(f"Missing {llvm_objcopy} on Mac")
    subprocess.run(
        [
            llvm_objcopy,
            "--remove-section=__DATA,__mod_init_func",
            f"--globalize-symbol={sym}",
            str(obj),
        ],
        check=True,
    )


def build_kernel_object(ios_ver: str, model_data: dict, model_flags: list[str], out: Path) -> Path:
    legacy = ios_ver == "18"
    soc = model_data["soc"].lower()
    if soc != "sm8650":
        raise SystemExit(f"Unsupported SoC {soc!r} (add platform/{soc} sources in build-camera.py)")
    objdir = (
        hw.OBJ_DIR
        if legacy
        else hw.KIMI_TREE / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
    )
    tree = hw.XNU_SRC if legacy else hw.KIMI_TREE / ".cache/xnu-work"
    records = {
        True: hw.load_cmd_json(objdir / "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"),
        False: hw.load_cmd_json(objdir / "bsd/DEVELOPMENT/kern_exec.o.json"),
    }
    inc = [
        "-I" + str(ROOT),
    ] + [
        "-I" + str(ROOT / p)
        for p in (
            "include",
            "core",
            "sensors",
            "sensors/ov13b10",
            "sensors/ov20b40",
            "platform/qcom",
            f"platform/{soc}",
            "models",
        )
    ] + ["-I" + str(tree / "osfmk")]

    # Convert shell-quoted -DQCAM_APPLE_MODEL_ID=\"J820\" into clean preprocessor defines.
    clean_flags = [f.replace('\\"', '"') for f in model_flags]

    sources = [
        "sensors/ov13b10/Ov13b10.c",
        "sensors/ov20b40/Ov20b40.c",
        "sensors/SensorRegistry.c",
        "platform/sm8650/Sm8650CsiphyV220.c",
        "platform/sm8650/Sm8650CameraPlatform.cpp",
        "iokit/QcomCameraService.cpp",
        "iokit/QcomCameraDriver.cpp",
        "adapters/xnu-11417/camera_abi_22g100.c" if legacy else "adapters/xnu-12377/camera_abi_24b156.c",
    ]
    objects: list[Path] = []
    for rel in sources:
        src = ROOT / rel
        obj = out / (src.stem + ".o")
        is_cpp = src.suffix == ".cpp"
        cmd = hw.build_compile_cmd(records[is_cpp], src, obj, inc, clean_flags)
        obj.unlink(missing_ok=True)
        r = subprocess.run(
            cmd,
            cwd=records[is_cpp]["directory"],
            env=dict(os.environ, SDKROOT=hw.SDKROOT_IOS),
            capture_output=True,
            text=True,
        )
        obj.with_suffix(".log").write_text(r.stdout + r.stderr)
        print(f"kernel-cc {src.name} -> rc={r.returncode}", flush=True)
        if r.returncode != 0:
            print(r.stderr[-1500:], file=sys.stderr)
            sys.exit(r.returncode)
        if src.stem == "QcomCameraService":
            strip_mod_init(obj, "__GLOBAL__sub_I_QcomCameraService.cpp")
        objects.append(obj)

    module = out / "QcomCamera.o"
    subprocess.run(
        ["xcrun", "ld", "-r", "-arch", "arm64e", *map(str, objects), "-o", str(module)],
        check=True,
    )
    undef = subprocess.check_output(["xcrun", "nm", "-u", "-j", str(module)], text=True).splitlines()
    for sym in ("__GLOBAL__sub_I_QcomCameraService.cpp", "_qcom_camera_probe", "_qcom_cam_uc_start"):
        if sym in undef:
            sys.exit(f"Missing internal export in QcomCamera.o: {sym}")
    print(f"OK kernel object: {module} ({module.stat().st_size} bytes)")
    if legacy:
        exec_obj = out / "QcomCamera.exec.o"
        subprocess.run(
            [
                "xcrun", "ld", "-r", "-arch", "arm64e",
                "-rename_section", "__TEXT", "__text", "__QCOM_EXEC", "__text",
                str(module), "-o", str(exec_obj),
            ],
            check=True,
        )
        print(f"OK kernel exec object: {exec_obj} ({exec_obj.stat().st_size} bytes)")
    return module


def build_metallib(ios_ver: str, out: Path) -> Path:
    air = out / "MetalIsp.air"
    metallib = out / "QcomCamIsp.metallib"
    min_flag = f"-mios-version-min={ios_ver}.0"
    subprocess.run(
        [
            "xcrun", "-sdk", "iphoneos", "metal", "-c",
            min_flag, "-O2",
            str(ROOT / "isp/MetalIsp.metal"),
            "-o", str(air),
        ],
        check=True,
    )
    subprocess.run(
        ["xcrun", "-sdk", "iphoneos", "metallib", str(air), "-o", str(metallib)],
        check=True,
    )
    print(f"OK metallib: {metallib} ({metallib.stat().st_size} bytes)")
    return metallib


def build_userspace_dylib(ios_ver: str, model_flags: list[str], out: Path) -> tuple[Path, str]:
    target = f"arm64e-apple-ios{ios_ver}.0"
    sysroot = str(sdk("iphoneos"))
    inc = [
        "-I" + str(ROOT),
        *("-I" + str(ROOT / p)
        for p in (
            "include",
            "core",
            "sensors",
            "sensors/ov13b10",
            "sensors/ov20b40",
            "isp",
            "models",
            "adapters/apple-cmcapture",
        ))
    ]
    clean_flags = [f.replace('\\"', '"') for f in model_flags]
    common = ["-target", target, "-isysroot", sysroot, "-O2", "-Wall", "-Wextra", *inc, *clean_flags]

    objs: list[Path] = []
    c_srcs = [
        "sensors/ov13b10/Ov13b10.c",
        "sensors/ov20b40/Ov20b40.c",
        "sensors/SensorRegistry.c",
        "isp/SoftIspNeon.c",
        "adapters/apple-cmcapture/QCamIokitClient.c",
        "adapters/apple-cmcapture/CmCaptureProfile.c",
        "adapters/apple-cmcapture/QCamDevice.c",
        "adapters/apple-cmcapture/QCamPhotoEncoder.c",
        "adapters/apple-cmcapture/QCamVideoPipeline.c",
    ]
    m_srcs = [
        "isp/MetalIspPipeline.m",
    ]
    for rel in c_srcs:
        src = ROOT / rel
        obj = out / ("u_" + src.stem + ".o")
        subprocess.run(
            ["xcrun", "clang", *common, "-std=gnu11", "-fblocks", "-c", str(src), "-o", str(obj)],
            check=True,
        )
        objs.append(obj)
    for rel in m_srcs:
        src = ROOT / rel
        obj = out / ("u_" + src.stem + ".o")
        subprocess.run(
            ["xcrun", "clang", *common, "-std=gnu11", "-fblocks", "-c", str(src), "-o", str(obj)],
            check=True,
        )
        objs.append(obj)

    dylib = out / "libQCam.A.dylib"
    subprocess.run(
        [
            "xcrun", "clang", "-target", target, "-isysroot", sysroot, "-dynamiclib",
            "-install_name", "/usr/lib/libQCam.A.dylib",
            "-Wl,-reexport-lobjc",
            *map(str, objs),
            "-framework", "CoreFoundation",
            "-framework", "CoreGraphics",
            "-framework", "CoreMedia",
            "-framework", "CoreVideo",
            "-framework", "Foundation",
            "-framework", "ImageIO",
            "-framework", "IOKit",
            "-framework", "IOSurface",
            "-framework", "Metal",
            "-framework", "VideoToolbox",
            "-o", str(dylib),
        ],
        check=True,
    )
    otool_lib = subprocess.check_output(["otool", "-L", str(dylib)], text=True)
    if "/usr/lib/libobjc.A.dylib" not in otool_lib:
        raise RuntimeError(f"libQCam.A.dylib missing libobjc reexport:\n{otool_lib}")
    subprocess.run(
        [
            "codesign", "--force", "--sign", "-", "--pagesize", "4096",
            "--identifier", "org.veloxnu.qcom.camera", str(dylib),
        ],
        check=True,
    )
    subprocess.run(["codesign", "--verify", "--strict", str(dylib)], check=True)
    detail = subprocess.run(
        ["codesign", "--display", "--verbose=4", str(dylib)],
        capture_output=True, text=True, check=True,
    ).stderr
    cdhash = re.search(r"^CDHash=([0-9a-f]{40})$", detail, re.M).group(1)
    (out / "trust.json").write_text(json.dumps({"cdhash": cdhash}, indent=2) + "\n")
    print(f"OK dylib: {dylib} ({dylib.stat().st_size} bytes) CDHash={cdhash}")
    return dylib, cdhash


def link_kernel_18(module: Path, out: Path, periph_dir: Path | None = None) -> None:
    exec_obj = out / "QcomCamera.exec.o"
    subprocess.run(
        [
            "xcrun", "ld", "-r", "-arch", "arm64e",
            "-rename_section", "__TEXT", "__text", "__QCOM_EXEC", "__text",
            str(module), "-o", str(exec_obj),
        ],
        check=True,
    )
    extra_objs = [exec_obj]
    rec = hw.load_cmd_json(hw.OBJ_DIR / "bsd/DEVELOPMENT/kern_exec.o.json")
    if periph_dir is not None:
        files = (periph_dir / "link.filelist").read_text().rstrip()
        source = (periph_dir / "kern_exec.c").read_text()
        old_ke = str(periph_dir / "kern_exec.o")
    else:
        files = (hw.RELINK / "relink.filelist").read_text().rstrip()
        source = Path(rec["file"]).read_text()
        old_ke = str(Path(rec["directory"]) / "kern_exec.o")

    snap_marker = "\tnative_cryptex_os_view(p, scratch);"
    assert source.count(snap_marker) == 1
    local_ke = out / "kern_exec.c"
    local_ke.write_text(
        source.replace(
            snap_marker,
            (ROOT / "adapters/xnu-11417/cam-services.inc").read_text() + snap_marker,
        )
    )
    ke_obj = out / "kern_exec.o"
    ke_cmd = hw.build_compile_cmd(rec, local_ke, ke_obj, ["-I" + str(Path(rec["file"]).parent)], [])
    subprocess.run(ke_cmd, cwd=rec["directory"], env=dict(os.environ, SDKROOT=hw.SDKROOT_IOS), check=True)
    assert files.count(old_ke) == 1
    files = files.replace(old_ke, str(ke_obj))

    flags = shlex.split((hw.OBJ_DIR / ".LDFLAGS").read_text().strip("\0\n "))
    flags = [
        f.replace("__TEXT_EXEC:", "__TEXT_EXEC:__QCOM_EXEC:")
        if f.startswith("-Wl,-segment_order,")
        else f
        for f in flags
    ]
    fl = out / "link.filelist"
    fl.write_text(files + "\n" + "".join(str(o) + "\n" for o in extra_objs))
    libs_json = ROOT.parent / "QcomPeripherals/adapters/xnu-11417/libs.json"
    libs = (
        json.loads(libs_json.read_text())
        if libs_json.is_file()
        else [p.stem for p in sorted(hw.DRV_BUILD.glob("*.a"))]
    )
    target = out / "mach.development.bcm2837.unstripped.noctf"
    cmd = (
        flags[:-1]
        + [
            "-filelist", str(fl),
            "lastkerneldataconst.o", "lastkernelconstructor.o", "nonlto.o", "version.o",
            "-o", str(target),
            flags[-1],
            f"-L{hw.ROOT}/.cache/fakeroot/usr/local/lib/kernel",
            "-lfirehose_kernel",
            "-Wl,-segprot,__QCOM_EXEC,r-x,r-x",
            "-Wl,-sectalign,__QCOM_EXEC,__text,0x1000",
            str(hw.ROOT / "build/corecrypto-2023/libcorecrypto_kernel_noasm-namespaced.a"),
            f"-Wl,-force_load,{hw.ROOT}/build/libpthread-kernel/libpthread_kernel.a",
        ]
        + [f"-Wl,-force_load,{hw.DRV_BUILD}/{n}.a" for n in libs]
    )
    with (out / "link.log").open("w") as log:
        rc = subprocess.call(cmd, cwd=hw.OBJ_DIR, stdout=log, stderr=subprocess.STDOUT)
    if rc != 0:
        print((out / "link.log").read_text()[-1600:], file=sys.stderr)
        sys.exit(rc)

    print(f"OK linked raw kernel: {target} ({target.stat().st_size} bytes)")
    prelink_script = hw.ROOT / "scripts/emit_prelink_11417.py"
    ref = hw.ROOT / "build/fileset-reference/mach.release.bcm2837.unstripped.noctf"
    if not prelink_script.is_file() or not (hw.HW_BUILD / "kernel.json").is_file():
        return
    d = json.loads((hw.HW_BUILD / "kernel.json").read_text())
    assert hashlib.sha256(ref.read_bytes()).hexdigest() == d["reference_sha256"]
    pre_cmd = [
        sys.executable,
        str(prelink_script),
        "--kernel", str(target),
        "--prelinked", d["kernelcache"],
        "--slide", d["collection_slide"],
        "--fileset-reference", str(ref),
        "--output", str(out / "kernel.macho"),
    ]
    for name in d["closure"]:
        pre_cmd += ["--root", name]
    for name, addr in d["early_security_init"].items():
        pre_cmd += ["--early-security-init", f"{name}={addr}"]
    if d["allow_missing"]:
        pre_cmd.append("--allow-missing")
    subprocess.run(pre_cmd, check=True)
    r = json.loads((out / "kernel.json").read_text())
    for k in ("missing", "stubbed", "closure", "early_security_init"):
        if r[k] != d[k]:
            sys.exit(f"Baseline mismatch in {k}")
    layout = r.get("statistics", {}).get("segment_layout", {})
    for seg in ("__TEXT", "__DATA_CONST", "__TEXT_EXEC", "__QCOM_EXEC", "__DATA"):
        if seg in layout and int(layout[seg]["size"], 0):
            print(f"prelink {seg}: {layout[seg]['new']} size={layout[seg]['size']}")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--ios", choices=("18", "27"), required=True)
    ap.add_argument("--model", default="qvanise")
    ap.add_argument("--link-kernel", action="store_true")
    ap.add_argument("--with-peripherals", type=Path, default=None)
    args = ap.parse_args()

    model_data = camera_model.load_model(ROOT, args.model)
    (ROOT / "models" / f"{args.model}.h").write_text(camera_model.generate_header(model_data))
    model_flags = camera_model.cflags_for_model(model_data, args.ios)
    out = ROOT / "out" / ("22G100" if args.ios == "18" else "24A446")
    out.mkdir(parents=True, exist_ok=True)

    module = build_kernel_object(args.ios, model_data, model_flags, out)
    build_metallib(args.ios, out)
    build_userspace_dylib(args.ios, model_flags, out)

    if args.link_kernel:
        if args.ios != "18":
            raise SystemExit("--link-kernel currently implemented for --ios 18; use kernel.o in iOS 27 tree")
        link_kernel_18(module, out, periph_dir=args.with_peripherals)


if __name__ == "__main__":
    main()
