# QcomCamera Validation Report

## 1. Layered Architecture Overview

- `core/`: Platform-independent camera session state machine, AE/AWB control, CCI protocol primitives, DMA ring management, and format catalog (`AeAwbControl.h`, `CameraRing.h`, `CameraSession.h`, `CciProtocol.h`, `FormatCatalog.h`).
- `sensors/`: Sensor register tables and registry (`SensorRegistry.c`, `ov13b10/Ov13b10.c`, `ov20b40/Ov20b40.c`).
- `platform/qcom/` & `platform/sm8650/` & `platform/sm8550/`: Qualcomm TLMM/CCI, SMMU, RPMh, CSIPHY v2.2.0 (`Sm8650CsiphyV220.c`), and SM8650 CAMSS / IFE / CSID platform driver (`Sm8650CameraPlatform.cpp`).
- `iokit/`: `IOService` & `IOUserClient` kernel entrypoints (`QcomCameraDriver.cpp`, `QcomCameraService.cpp`).
- `isp/`: Metal shader (`MetalIsp.metal` -> `QcomCamIsp.metallib`), `MetalIspPipeline.mm`, and 4-thread NEON Bayer10->NV12 ISP (`SoftIspNeon.c`).
- `adapters/`:
  - `xnu-11417/`: iPadOS 18 (`22G100`) kernel ABI, cryptex mount hook (`cam-services.inc`), and staging script.
  - `xnu-12377/`: iPadOS 27 (`24A446` / `24B156`) kernel ABI and staging/ADT helpers.
  - `apple-cmcapture/`: Userspace `libQCam.A.dylib` CMIO/FigCapture bridge (`QCamBridgeInit.mm`, `QCamDevice.mm`, `QCamIokitClient.mm`, `QCamPhotoEncoder.mm`, `QCamVideoPipeline.mm`).
- `models/`: Declarative board manifests (`qvanise.json`, generated `qvanise.h`).
- `tools/`: Dual-SDK build & prelink helpers (`mac-build.sh`, `build-camera.py`, `test.sh`).

## 2. Dual-SDK Build Verification

| Target | Build Command | Key Outputs Verified |
|---|---|---|
| iPadOS 18.6.2 (`22G100`) | `./tools/mac-build.sh 18 --link-kernel --with-peripherals .../22G100-with-audio` + `emit_prelink_11417.py` | `QcomCamera.o` (`76,864 B`), `QcomCamIsp.metallib` (`14,544 B`), `libQCam.A.dylib` (`265,824 B`, CDHash `200326be9e0c71a30ccb706c997f5371b2721cb4`), `kernel.macho` (`84,426,752 B`, `sha256: a860dc7c...`) |
| iPadOS 27 (`24A446`) | `./tools/mac-build.sh 27` | `QcomCamera.o` (`77,056 B`), `QcomCamIsp.metallib` (`14,560 B`), `libQCam.A.dylib` (`265,824 B`, CDHash `6ab533fad1f8b98a9c986c0d7439a09da65fe255`) |

## 3. Host Unit Tests & Code Hygiene Checks

- `cd QcomCamera && ./tools/test.sh`: **PASS**
  - `[1/4]` Forbidden identifier scan across repository: **PASS** (0 hits).
  - `[2/4]` `camera_model.py` (`--ios 18`, `--ios 27`) and `gen-sensor-tables.py`: **PASS**.
  - `[3/4]-[4/4]` ASan + UBSan host test suites (`test_camera_core`, `test_sensors`, `test_soft_isp`, `test_format_catalog`, `test_abi_contract`): **5/5 PASS**.
- `grep -c strcmp adapters/apple-cmcapture/QCamDevice.mm`: **0** (uses hashed/structured dispatch rather than ad-hoc string comparisons).

## 4. Combined-Image Stability Fix (`QcomBatteryService`)

- Binary search across combined runs isolated `thread already waiting on ... @waitq.c:1342` / `@kern_event.c:2540` to `QcomPeripherals/power/kernel/QcomBatteryService.cpp` (`IOWorkLoop` + `IOInterruptEventSource::interruptOccurred` called from `adspThread` + two `IOTimerEventSource`s touching `_thread_call_groups` alongside 1 Hz unsolicited PMIC GLINK notifications).
- Refactor applied in `QcomPeripherals/power/kernel/QcomBatteryService.cpp`:
  - Replaced `IOWorkLoop`, `IOInterruptEventSource`, `IOTimerEventSource`, and `IOSimpleLock` with a single `kernel_thread_start` worker using `IOLock` + `IOLockSleepDeadline`.
  - Added `battery->start(platform)` before `startBattery()`.
  - Disabled unsolicited 1 Hz PMIC GLINK notifications in favor of clean 30 s polling and rate-limited `IOPMPowerSource::updateStatus()` / `IOLog("QP_BATTERY ...")` on user-visible state changes or `>= 30 s` cadence (`notify clients` reduced from ~150+ to 11 over 207 s).
- `cd QcomPeripherals && bash tools/test.sh`: **PASS**.

## 5. End-to-End Real Hardware Verification (`qvanise`, Run `0x6ba6f999`)

- **Run Tag**: `0x6ba6f999` (`q-20261213204445-eb6e`)
- **Target / Build**: `qvanise` (`iPad16,5` / `SM8650`), `22G100` (`iPadOS 18.6.2`)
- **Boot Args**: `... nt01-wifi=1 -bt adsp=3 audio=5 cam=5` (compressed `plain=1044 wire=265`)
- **Watchdog Guard**: `WDT_BARK_MS=30000`, `WDT_BITE_MS=45000` (`verify-guard-split PASS`)
- **Stability**: `panic == false`, `CRASH_SIG=0`, `SIGTRAP=0`, `NT01_GPU_LIVE err=0`, uptime > 207 s across full Camera + Photos flow.

### Combined Subsystems Active Simultaneously

| Subsystem | Kernel / Userspace Evidence |
|---|---|
| Registry | `QP_REGISTRY`: `wifi=ready bt=ready audio=ready battery=ready thermal=ready sensor=ready backlight=ready` |
| Wi-Fi | `QW_SERVICE bin=5/0 xpc=5/0`, `QW_WIFI_STACK wifi-net: en0 address 192.0.2.226, packets in 7729 out 5335, refused 0` |
| Bluetooth | `QW_BT live st=2 svc=1 act=2/0/1/1 tx=248056 rx=14414 irq=1887` |
| Audio / Mic | `QP_AUDIO_HAL=5/0`, `QP_AUDIO ready st=60 status=0 mic=9 cap=7` |
| Battery | `QP_BATTERY pct=100 mv=4458..4500 ext=1 chg=1 full=1`; `home.png` top-right shows `100%` green charging icon + lightning bolt |
| Sensors & Thermal | `QP_SENSOR stream=mag/als/accel/gyro` active; `QP_THERMAL soc=sm8650` active |
| Dual Camera | `QCOM_CAM_MOUNT lib=5/0 bin=5/0`, `QCOM_CAM service ready slotBytes=17825792 rear=000056 front=5620` |

### Camera UI, Capture & Gallery Gates Verified

1. **No Green Screen on Launch**: `cam_open.png` renders cleanly with zero green startup frame.
2. **Rear 30/60 FPS Mode Switch**: `cam_video_60_ready.png` shows `[HD · 60]` pill and kernel log confirms `STREAM_START sensor=0 mode=1 2104x1560 fps=60.0`.
3. **Rear + Front Photo & Video Captures**: `ov13b10` Rear (`4208x3120` 30fps / `2104x1560` 60fps -> `4032x3024` JPEG & `1920x1080` Photo-JPEG `.MOV`) and `ov20b40` Front (`2592x1944` bright office ceiling preview in `cam_front_video_rec.png` and `cam_front_photo_after.png`) with audio PTS sync (`FCOORD_AUD_SYNC`).
4. **Fresh DCIM Media (`DCIM_SCAN` at `now=1797166036`, `total=58` in `/var/mobile/Media/DCIM/100APPLE`)**:

| File | Role | Size (Bytes) | `mtime` | Age at Scan | Header |
|---|---|---|---|---|---|
| `IMG_0047.JPG` | Rear Photo | `4,675,402` | `1797165986` | `50s` | `ffd8ffe0` |
| `IMG_0048.MOV` | Rear 30 fps Video + Audio | `9,281,933` | `1797165998` | `38s` | `00000014` (`~25.1 fps`) |
| `IMG_0049.MOV` | Rear 60 fps Video + Audio | `8,132,820` | `1797166010` | `26s` | `00000014` (`~25.5 fps`) |
| `IMG_0050.MOV` | Front Video + Audio | `30,874,140` | `1797166023` | `13s` | `00000014` (`~19.4 fps`) |
| `IMG_0051.JPG` | Front Photo | `2,738,157` | `1797166034` | `2s` | `ffd8ffe0` |

5. **Photos Gallery Timestamps & Playback**:
   - `home.png` top-left NTP-synced clock: `4:46 AM Sun Dec 13`.
   - `photos_review.png` (`IMG_0051.JPG`): status bar `4:47 AM Sun Dec 13` matches top-center **`Today 4:47 AM`**, filmstrip thumbnails visible.
   - `photos_prev_video.png` (`IMG_0050.MOV`): status bar `4:47 AM Sun Dec 13` matches top-center **`Today 4:46 AM`**, bright ceiling filmstrip thumbnails visible, and video actively playing (~60% scrubber, pause icon visible).
