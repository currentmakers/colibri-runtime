#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Copyright CurrentMakers
#
# Builds and runs the PC tests of the Modbus remote I/O (src/modbus/), with
# AddressSanitizer and UBSan. test_remote_io runs the client against the
# RS485U co-processor's own protocol code from colibri-drivers.
set -e
cd "$(dirname "$0")"
W=../../..
C=$W/hakkas/third_party/cjson
F=$W/colibri-drivers/firmware/rs485u/src
OUT=${TMPDIR:-/tmp}/colibri-modbus-tests
mkdir -p "$OUT"
FLAGS="-std=c11 -Wall -Wextra -Werror -Wdouble-promotion -g -fsanitize=address,undefined -DCJSON_NESTING_LIMIT=32"
cc $FLAGS -I../../src/modbus -I$C test_site.c ../../src/modbus/site.c $C/cJSON.c -lm -o "$OUT/test_site"
cc $FLAGS -I../../src/modbus -I$C -I$F -I$W/colibri-drivers/include test_remote_io.c \
   ../../src/modbus/remote-io.c ../../src/modbus/site.c $C/cJSON.c $F/proto.c $F/scan.c -lm \
   -o "$OUT/test_remote_io"
"$OUT/test_site"
"$OUT/test_remote_io"
