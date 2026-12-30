#!/bin/sh
# 交叉编译 GEC6818 (ARM 32-bit little-endian, 800x480) 可执行文件
#
#   smarthome        优化版: -O3，ARMv7 指令集 + VFPv4/NEON 调度（softfp ABI）
#                    在 Cortex-A53 上运行，需 Linux 内核支持 VFP/NEON（GEC6818 支持）
#   smarthome_compat 兼容版: 原 -O2 通用参数；如优化版在个别底板上无法运行可改用它
#
# 可用环境变量:
#   CC=...          指定交叉编译器（默认 arm-linux-gcc）
#   BUILD_COMPAT=0  只编译优化版（跳过兼容版）
#   EXTRA_CFLAGS=... 追加编译选项（如蓝色底板回退:
#                    EXTRA_CFLAGS="-DTOUCH_AUTO_RANGE=0 -DTOUCH_RAW_W=800 -DTOUCH_RAW_H=480"）
set -eu
cd "$(dirname "$0")"
CC="${CC:-arm-linux-gcc}"
EXTRA_CFLAGS="${EXTRA_CFLAGS:-}"

# shellcheck disable=SC2086
$CC $EXTRA_CFLAGS -O3 -mcpu=cortex-a15 -mtune=cortex-a53 -mfpu=neon-vfpv4 -mfloat-abi=softfp \
    -Wl,-s -Wall -Wextra -std=gnu99 \
    smarthome.c canvas.c ui_fonts.c touch.c -o smarthome -lm
echo "build_arm: ./smarthome ($(wc -c < smarthome) bytes, optimized ARMv7/VFPv4)"

if [ "${BUILD_COMPAT:-1}" != "0" ]; then
    # shellcheck disable=SC2086
    $CC $EXTRA_CFLAGS -O2 -Wl,-s -Wall -Wextra -std=gnu99 \
        smarthome.c canvas.c ui_fonts.c touch.c -o smarthome_compat -lm
    echo "build_arm: ./smarthome_compat ($(wc -c < smarthome_compat) bytes, fallback)"
fi
