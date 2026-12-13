#!/bin/sh
# Off-target syntax check of the QNX-native code path (no QNX SDP needed).
#
# Compiles the __QNXNTO__ branch against minimal stub headers (qnx/stub/)
# whose signatures mirror the QNX 8.0 API. This catches syntax and type
# errors in the native IPC and I2C code before you have an SDP installed; it
# does NOT replace building with qcc on a real SDP.
set -e
cd "$(dirname "$0")/.."
make build/ui_html.h >/dev/null
cc -std=gnu11 -fsyntax-only -Wall -Wextra -Wno-unused-parameter \
    -D__QNXNTO__=1 -D_QNX_SOURCE \
    -Ibuild -Iqnx/stub -Isrc \
    src/pg_platform.c src/pg_core.c src/pg_sensor.c src/pg_supervisor.c src/pg_display.c src/pg_stress.c
echo "QNX-branch syntax check: passed (all 6 source files)"
