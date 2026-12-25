#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Copyright CurrentMakers
#
# Builds the tests for native_sim and runs them: on a simulated EEPROM, and
# with no EEPROM on the bus. Needs the workspace's venv (west). The optional
# argument is the build directory.
set -e
here=$(cd "$(dirname "$0")" && pwd)
build=${1:-$here/build}
cd "$here/../../.."
west build -p auto -b native_sim/native/64 -d "$build/eeprom" "$here"
west build -p auto -b native_sim/native/64 -d "$build/absent" "$here" -- \
	-DEXTRA_CONF_FILE=absent.conf -DDTC_OVERLAY_FILE=absent.overlay
"$build/eeprom/zephyr/zephyr.exe" -eeprom="$build/eeprom.bin" -eeprom_erase -eeprom_rm
"$build/absent/zephyr/zephyr.exe"
