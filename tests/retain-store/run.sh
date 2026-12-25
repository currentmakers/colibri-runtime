#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Copyright CurrentMakers
#
# Builds the test for native_sim and runs it. Needs the workspace's venv
# (west). The optional argument is the build directory.
set -e
here=$(cd "$(dirname "$0")" && pwd)
build=${1:-$here/build}
cd "$here/../../.."
west build -p auto -b native_sim/native/64 -d "$build" "$here"
"$build/zephyr/zephyr.exe" -eeprom="$build/eeprom.bin" -eeprom_erase -eeprom_rm
