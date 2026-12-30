#!/bin/sh
# 在 PC / WSL 上编译主机测试版 (模拟帧缓冲 + evdev 触摸输入)
set -eu
cd "$(dirname "$0")"
CC="${CC:-gcc}"
EXTRA_CFLAGS="${EXTRA_CFLAGS:-}"

# shellcheck disable=SC2086
$CC $EXTRA_CFLAGS -O2 -Wall -Wextra -std=gnu99 -DSH_HOST_TEST \
    smarthome.c canvas.c ui_fonts.c touch.c -o smarthome_host -lm
echo "build_host: ./smarthome_host"
