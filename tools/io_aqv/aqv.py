#!/usr/bin/env python3
"""Set an io_aqv analog output voltage, over the SMP (mcumgr) serial console.

Publishes a COLIBRI_EVENT_TYPE_OUTPUT event to the given slot/channel (SMP
group 65, src/management/io-test.c) -- the same mechanism the manufacturing
calibration tool (calibrate.py --module io_aqv) uses to drive the DAC.
event.value carries the wanted voltage as a raw 32-bit float bit pattern
packed into the low 4 bytes of the event bus's int64_t value -- see
colibri-drivers/io_aqv/aqv.c's driver_event() for the receiving side.

Only dependency is pyserial (`pip install pyserial`).

Example:
    ./aqv.py --port /dev/ttyACM0 2 1 8.0
"""

from __future__ import annotations

import argparse
import pathlib
import struct
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent))

from calibrate_lib.firmware import Firmware

# COLIBRI_EVENT_TYPE_OUTPUT, from include/colibri-sdk/colibri-events.h
EVENT_TYPE_OUTPUT = 0x07


def volts_to_wire_value(volts: float) -> int:
    """Pack a float's raw 32-bit bit pattern into the event bus's int64_t
    value -- see the module docstring / aqv.c's driver_event() memcpy."""
    return struct.unpack("<I", struct.pack("<f", volts))[0]


def set_aqv_output(firmware: Firmware, slot: int, channel: int, volts: float) -> None:
    firmware.publish(slot, EVENT_TYPE_OUTPUT, channel, volts_to_wire_value(volts))


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", default="/dev/ttyACM1", help="serial port to the Colibri board, e.g. /dev/ttyACM0")
    ap.add_argument("--speed", type=int, default=115200, help="baud rate (default 115200)")
    ap.add_argument("slot", type=int, help="I/O slot number holding the io_aqv module")
    ap.add_argument("channel", type=int, choices=(1, 2), help="AQV output channel, 1 or 2")
    ap.add_argument("value", type=float, help="wanted output voltage")
    args = ap.parse_args()

    firmware = Firmware(args.port, args.speed)
    try:
        set_aqv_output(firmware, args.slot, args.channel, args.value)
    finally:
        firmware.close()

    print(f"slot {args.slot} channel {args.channel}: set to {args.value:g}V")
    return 0


if __name__ == "__main__":
    sys.exit(main())
