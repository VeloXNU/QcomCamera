#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT_DIR="$(mktemp -d /tmp/qcom_camera_tests.XXXXXX)"
trap 'rm -rf "$OUT_DIR"' EXIT

echo "[1/4] Checking for forbidden identifiers..."
if grep -rnI --exclude-dir=.git --exclude-dir=out --exclude=test.sh -i "sheng" "$ROOT"; then
    echo "FAIL: forbidden identifier found in $ROOT"
    exit 1
fi

echo "[2/4] Validating camera models and sensor codegen..."
python3 "$ROOT/tools/camera_model.py" --model qvanise --ios 18 --cflags >/dev/null
python3 "$ROOT/tools/camera_model.py" --model qvanise --ios 27 --cflags >/dev/null
python3 "$ROOT/tools/camera_model.py" --model qvanise --generate-header "$ROOT/models/qvanise.h"
if [ -n "${VELO_FIRMWARE_DUMP_REPO:-}" ] || [ -d "$ROOT/vendor-dump" ]; then
    python3 "$ROOT/tools/gen-sensor-tables.py" >/dev/null
else
    echo "  (skipping gen-sensor-tables.py: set VELO_FIRMWARE_DUMP_REPO to regenerate from vendor dump)"
fi

CXX="${CXX:-c++}"
CC="${CC:-cc}"
SANITIZERS="-fsanitize=address,undefined -fno-omit-frame-pointer"
CFLAGS_COMMON="-O2 -g -Wall -Wextra -Werror $SANITIZERS -DQCAM_MODEL_HEADER=\"models/qvanise.h\" -I$ROOT/include -I$ROOT/core -I$ROOT/sensors -I$ROOT/sensors/ov13b10 -I$ROOT/sensors/ov20b40 -I$ROOT/platform/qcom -I$ROOT/platform/sm8650 -I$ROOT/models -I$ROOT"

echo "[3/4] Compiling shared C modules + host test suites..."
$CC $CFLAGS_COMMON -std=c11 -c "$ROOT/sensors/ov13b10/Ov13b10.c" -o "$OUT_DIR/Ov13b10.o"
$CC $CFLAGS_COMMON -std=c11 -c "$ROOT/sensors/ov20b40/Ov20b40.c" -o "$OUT_DIR/Ov20b40.o"
$CC $CFLAGS_COMMON -std=c11 -c "$ROOT/sensors/SensorRegistry.c" -o "$OUT_DIR/SensorRegistry.o"
$CC $CFLAGS_COMMON -std=c11 -c "$ROOT/platform/sm8650/Sm8650CsiphyV220.c" -o "$OUT_DIR/Sm8650CsiphyV220.o"
$CC $CFLAGS_COMMON -std=c11 -c "$ROOT/isp/SoftIspNeon.c" -o "$OUT_DIR/SoftIspNeon.o"

OBJS="$OUT_DIR/Ov13b10.o $OUT_DIR/Ov20b40.o $OUT_DIR/SensorRegistry.o $OUT_DIR/Sm8650CsiphyV220.o $OUT_DIR/SoftIspNeon.o"

for src in test_camera_core.cpp test_sensors.cpp test_soft_isp.cpp test_format_catalog.cpp test_abi_contract.cpp; do
    bin="$OUT_DIR/${src%.cpp}"
    $CXX $CFLAGS_COMMON -std=c++17 "$ROOT/tests/$src" $OBJS -lm -o "$bin"
done

echo "[4/4] Running ASan/UBSan tests..."
for bin in test_camera_core test_sensors test_soft_isp test_format_catalog test_abi_contract; do
    "$OUT_DIR/$bin"
done

echo "ALL QcomCamera host tests PASSED."
