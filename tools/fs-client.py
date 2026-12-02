#!/usr/bin/env python3
"""Filesystem client over the SMP (mcumgr) serial-console transport.

Talks to two management groups:

  Custom group registered in src/management/fs-ops.c (group id 66 =
  MGMT_GROUP_ID_PERUSER + 2) -- doesn't exist anywhere else, since Zephyr's
  own fs_mgmt group has no directory listing, delete, or format:
    command 0 = ls      (op READ,  payload {"path", "start"})
    command 1 = rm      (op WRITE, payload {"path"})
    command 2 = format  (op WRITE, payload {"mount"})

  Zephyr's built-in fs_mgmt group (group id 8 = MGMT_GROUP_ID_FS), the same
  protocol `mcumgr fs upload/download` speaks -- reimplemented here so every
  file operation lives behind one tool with one output format:
    command 0 = file (op READ = download, op WRITE = upload)
                payload {"off", "name"[, "data", "len"]}

Only "/mcu" and "/carrier" are valid format targets; the firmware handler
rejects anything else.

Only dependency is pyserial (`pip install pyserial`).

Examples:
    ./fs-client.py --port /dev/ttyACM1 ls /carrier/lua_scripts
    ./fs-client.py --port /dev/ttyACM1 rm /carrier/lua_scripts/blinky.lua
    ./fs-client.py --port /dev/ttyACM1 format /carrier
    ./fs-client.py --port /dev/ttyACM1 upload blinky.lua /mcu/lua_scripts/blinky.lua
    ./fs-client.py --port /dev/ttyACM1 download /mcu/lua_scripts/blinky.lua blinky.lua
"""

import argparse
import sys
import json

import serial  # pyserial

from colibri_smp import (
    FS_OPS_MANAGEMENT_GROUP_ID,
    MGMT_OP_READ,
    MGMT_OP_WRITE,
    to_jsonable,
    transact,
)

# --- SMP constants -----------------------------------------------------------

FS_OPS_ID_LS = 0        # fs_ops_handlers[0].mh_read
FS_OPS_ID_RM = 1        # fs_ops_handlers[1].mh_write
FS_OPS_ID_FORMAT = 2    # fs_ops_handlers[2].mh_write

FS_MGMT_GROUP_ID = 8    # Zephyr built-in, MGMT_GROUP_ID_FS
FS_MGMT_ID_FILE = 0     # fs_mgmt_handlers[FS_MGMT_ID_FILE]: mh_read=download, mh_write=upload

# Bytes of file data per upload request. Conservative vs. CONFIG_MCUMGR_TRANSPORT_UART_MTU
# (256): SMP header (8) + CBOR "off"/"len"/"name" (path up to CONFIG_MCUMGR_GRP_FS_PATH_LEN
# = 64) + "data" key/length overhead leaves comfortable headroom. Download doesn't need an
# equivalent -- the device picks its own chunk size to fit the same buffer.
FS_UPLOAD_CHUNK_MAX = 96

VALID_MOUNTS = ("/mcu", "/carrier")


class DeviceError(Exception):
    """A device request returned a non-zero SMP rc."""

    def __init__(self, rc: int):
        super().__init__(f"device returned rc={rc}")
        self.rc = rc


def _transact_retry(ser: serial.Serial, op: int, group: int, cmd_id: int, payload: dict,
                     tries: int) -> dict:
    last_exc = None
    for _ in range(max(1, tries)):
        try:
            return transact(ser, op, group, cmd_id, payload)
        except TimeoutError as e:
            last_exc = e
    raise last_exc


def fs_ls(ser: serial.Serial, path: str, tries: int = 3) -> list:
    """List a directory, paging through the firmware's per-response entry cap."""
    entries = []
    start = 0
    while True:
        resp = _transact_retry(ser, MGMT_OP_READ, FS_OPS_MANAGEMENT_GROUP_ID, FS_OPS_ID_LS,
                               {"path": path, "start": start}, tries)
        rc = resp.get("rc", 0)
        if rc != 0:
            raise DeviceError(rc)
        page = resp.get("entries", [])
        entries.extend(page)
        if not resp.get("more", False):
            break
        start += len(page)
    return entries


def fs_rm(ser: serial.Serial, path: str, tries: int = 3) -> None:
    resp = _transact_retry(ser, MGMT_OP_WRITE, FS_OPS_MANAGEMENT_GROUP_ID, FS_OPS_ID_RM,
                           {"path": path}, tries)
    rc = resp.get("rc", 0)
    if rc != 0:
        raise DeviceError(rc)


def fs_format(ser: serial.Serial, mount: str, tries: int = 3) -> None:
    resp = _transact_retry(ser, MGMT_OP_WRITE, FS_OPS_MANAGEMENT_GROUP_ID, FS_OPS_ID_FORMAT,
                           {"mount": mount}, tries)
    rc = resp.get("rc", 0)
    if rc != 0:
        raise DeviceError(rc)


def fs_upload(ser: serial.Serial, remote_path: str, data: bytes, tries: int = 3,
              progress_cb=None) -> int:
    """Upload data to remote_path. Returns bytes written."""
    total = len(data)
    off = 0
    while True:
        chunk = data[off:off + FS_UPLOAD_CHUNK_MAX]
        payload = {"off": off, "name": remote_path, "data": chunk}
        if off == 0:
            payload["len"] = total
        resp = _transact_retry(ser, MGMT_OP_WRITE, FS_MGMT_GROUP_ID, FS_MGMT_ID_FILE,
                               payload, tries)
        rc = resp.get("rc", 0)
        if rc != 0:
            raise DeviceError(rc)
        new_off = resp.get("off")
        if new_off is None:
            raise ValueError("device response missing 'off'")
        off = new_off
        if progress_cb:
            progress_cb(off, total)
        if off >= total:
            break
    return off


def fs_download(ser: serial.Serial, remote_path: str, tries: int = 3, progress_cb=None) -> bytes:
    out = bytearray()
    off = 0
    total = None
    while total is None or off < total:
        resp = _transact_retry(ser, MGMT_OP_READ, FS_MGMT_GROUP_ID, FS_MGMT_ID_FILE,
                               {"off": off, "name": remote_path}, tries)
        rc = resp.get("rc", 0)
        if rc != 0:
            raise DeviceError(rc)
        if off == 0:
            total = resp.get("len")
            if total is None:
                raise ValueError("device did not report file length")
        chunk = resp.get("data", b"")
        if not chunk and off < total:
            raise ValueError("device returned no data before end of file")
        out += chunk
        off += len(chunk)
        if progress_cb:
            progress_cb(off, total)
    return bytes(out)


# --- output ------------------------------------------------------------------

def emit_json(result: dict) -> None:
    print(json.dumps(to_jsonable(result), separators=(",", ":")))


def emit_text(cmd: str, result: dict) -> None:
    if cmd == "ls":
        entries = result.get("entries", [])
        if not entries:
            print("(empty)")
            return
        for entry in entries:
            name = entry.get("name", "")
            if entry.get("dir"):
                print(f"{'<DIR>':>10}  {name}/")
            else:
                print(f"{entry.get('size', 0):>10}  {name}")
    elif cmd == "rm":
        print(f"removed {result['path']}")
    elif cmd == "format":
        print(f"formatted {result['mount']}")
    elif cmd == "upload":
        print(f"uploaded {result['bytes']} bytes: {result['local']} -> {result['path']}")
    else:  # download
        print(f"downloaded {result['bytes']} bytes: {result['path']} -> {result['local']}")


def _progress(fmt: str):
    """Return a progress callback that prints to stderr in text mode, or None."""
    if fmt != "text":
        return None

    def cb(off: int, total: int) -> None:
        print(f"\r{off}/{total} bytes", end="", file=sys.stderr, flush=True)

    return cb


# --- CLI ---------------------------------------------------------------------

def main() -> int:
    ap = argparse.ArgumentParser(description="File upload/download/listing/delete/format over SMP serial.")
    ap.add_argument("--port", help="serial port, e.g. /dev/ttyACM1", default="/dev/ttyACM1")
    ap.add_argument("--speed", type=int, default=115200, help="baud rate (default 115200)")
    ap.add_argument("--timeout", type=float, default=5.0, help="response timeout in seconds")
    ap.add_argument("--tries", type=int, default=3,
                     help="attempts per request before giving up (default 3)")
    ap.add_argument("--format", choices=("text", "json"), default="text",
                     help="console output format (default: text)")

    sub = ap.add_subparsers(dest="cmd", required=True)

    l = sub.add_parser("ls", help="list a directory")
    l.add_argument("path", help="directory path, e.g. /carrier/lua_scripts")

    r = sub.add_parser("rm", help="delete a file")
    r.add_argument("path", help="file path to delete")

    fp = sub.add_parser("format", help="reformat a mount point (destructive)")
    fp.add_argument("mount", choices=VALID_MOUNTS, help="mount point to wipe")
    fp.add_argument("--yes", action="store_true", help="skip the interactive confirmation prompt")

    u = sub.add_parser("upload", help="upload a local file to the device")
    u.add_argument("local", help="local file path")
    u.add_argument("remote", help="destination path on the device, e.g. /mcu/lua_scripts/blinky.lua")

    d = sub.add_parser("download", help="download a file from the device")
    d.add_argument("remote", help="source path on the device")
    d.add_argument("local", help="local file path to write")

    args = ap.parse_args()

    if args.cmd == "format" and not args.yes:
        reply = input(f"This will erase everything under {args.mount}. "
                       f"Type the mount path to confirm: ")
        if reply != args.mount:
            print("error: confirmation did not match, aborting", file=sys.stderr)
            return 1

    if args.cmd == "upload":
        try:
            with open(args.local, "rb") as f:
                data = f.read()
        except OSError as e:
            print(f"error: {e}", file=sys.stderr)
            return 1

    try:
        ser = serial.Serial(args.port, args.speed, timeout=args.timeout)
    except serial.SerialException as e:
        print(f"error: cannot open {args.port}: {e}", file=sys.stderr)
        return 1

    try:
        if args.cmd == "ls":
            entries = fs_ls(ser, args.path, tries=args.tries)
            result = {"rc": 0, "path": args.path, "entries": entries}
        elif args.cmd == "rm":
            fs_rm(ser, args.path, tries=args.tries)
            result = {"rc": 0, "path": args.path}
        elif args.cmd == "format":
            fs_format(ser, args.mount, tries=args.tries)
            result = {"rc": 0, "mount": args.mount}
        elif args.cmd == "upload":
            n = fs_upload(ser, args.remote, data, tries=args.tries, progress_cb=_progress(args.format))
            if args.format == "text":
                print(file=sys.stderr)
            result = {"rc": 0, "local": args.local, "path": args.remote, "bytes": n}
        else:  # download
            received = fs_download(ser, args.remote, tries=args.tries, progress_cb=_progress(args.format))
            if args.format == "text":
                print(file=sys.stderr)
            with open(args.local, "wb") as f:
                f.write(received)
            result = {"rc": 0, "path": args.remote, "local": args.local, "bytes": len(received)}
    except DeviceError as e:
        if args.format == "json":
            emit_json({"rc": e.rc})
        else:
            print(f"error: device returned rc={e.rc}", file=sys.stderr)
        return 2
    except (TimeoutError, ValueError, OSError) as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
    finally:
        ser.close()

    if args.format == "json":
        emit_json(result)
    else:
        emit_text(args.cmd, result)
    return 0


if __name__ == "__main__":
    sys.exit(main())
