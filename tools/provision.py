#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright CurrentMakers
"""Provision a Colibri for Hakkas over MCUmgr (USB CDC, the MCU module's USB-C).

Does what a fresh MCU module needs before the Hakkas editor can be used
(decided 2026-12-03, hakkas docs/plan.md: nothing is provisioned over the
network):

  frontend   uploads Hakkas' device build of the editor (hakkas/frontend,
             `npm run build:device`: gzipped files) to /mcu/web, and deletes
             files there that the build does not have (old hashed assets).
  users      puts users into /carrier/config/users.json: an existing users
             file (--users), or new users made here with Hakkas' own
             `hakkas user add` (--add-user NAME:ROLE), which asks for each
             password on this terminal and stores only salted SCRAM keys. With
             --add-user the device's users file is read first and the new
             users are added to it.

Examples:
    ./provision.py --build frontend                  # build the editor, upload it
    ./provision.py frontend users --add-user niclas:admin
    ./provision.py users --users site-users.json
    ./provision.py --dry-run frontend                # what would change

The port is the Zephyr CDC ACM device (USB VID 0x2fe3) if there is exactly
one; else give --port. Needs pyserial, and for --add-user a POSIX build of
hakkas (hakkas/build/debug/hakkas by default; --hakkas).
"""

import argparse
import importlib.util
import json
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

import serial  # pyserial
from serial.tools import list_ports

HERE = Path(__file__).resolve().parent
WORKSPACE = HERE.parents[1]
HAKKAS = WORKSPACE / "hakkas"
DEFAULT_FRONTEND = HAKKAS / "frontend" / "dist-device"
DEFAULT_HAKKAS_BIN = HAKKAS / "build" / "debug" / "hakkas"

WEB_DIR = "/mcu/web"
USERS_FILE = "/carrier/config/users.json"
ROLES = ("admin", "programmer", "operator", "viewer")
PATH_MAX = 63          # CONFIG_MCUMGR_GRP_FS_PATH_LEN (64) with its terminator
ZEPHYR_USB_VID = 0x2FE3

# fs-client.py holds the MCUmgr file operations; its name is not importable as is.
_spec = importlib.util.spec_from_file_location("fs_client", HERE / "fs-client.py")
fs = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(fs)


def fail(message: str) -> None:
    print(f"error: {message}", file=sys.stderr)
    sys.exit(1)


def find_port() -> str:
    ports = [p.device for p in list_ports.comports() if p.vid == ZEPHYR_USB_VID]
    if len(ports) == 1:
        return ports[0]
    if not ports:
        fail("no Colibri on USB (a CDC ACM device with VID 0x2fe3): connect the MCU module's "
             "USB-C, or give --port")
    fail(f"several Colibris on USB ({', '.join(ports)}): give --port")


# ---- The frontend ------------------------------------------------------------

def build_frontend() -> None:
    print("building the editor (npm run build:device in hakkas/frontend)")
    if shutil.which("npm") is None:
        fail("npm not found")
    r = subprocess.run(["npm", "run", "build:device"], cwd=HAKKAS / "frontend")
    if r.returncode != 0:
        fail("the frontend build failed")


def local_files(root: Path) -> dict:
    """remote path -> local file, for every file under root."""
    if not (root / "index.html.gz").is_file():
        fail(f"{root} is not a device build of the editor (no index.html.gz): "
             "run with --build, or `npm run build:device` in hakkas/frontend")
    files = {}
    for path in sorted(root.rglob("*")):
        if path.is_file():
            remote = WEB_DIR + "/" + path.relative_to(root).as_posix()
            if len(remote) > PATH_MAX:
                fail(f"{remote}: longer than the device takes ({PATH_MAX} characters)")
            files[remote] = path
    return files


def remote_files(ser, directory: str, tries: int) -> dict:
    """remote path -> size, for every file under directory (none if it is missing)."""
    out = {}
    try:
        entries = fs.fs_ls(ser, directory, tries=tries)
    except fs.DeviceError:
        return out
    for e in entries:
        path = directory + "/" + e["name"]
        if e.get("dir"):
            out.update(remote_files(ser, path, tries))
        else:
            out[path] = e.get("size", 0)
    return out


def provision_frontend(ser, root: Path, tries: int, dry_run: bool) -> None:
    files = local_files(root)
    there = remote_files(ser, WEB_DIR, tries)
    stale = sorted(set(there) - set(files))
    total = sum(p.stat().st_size for p in files.values())
    print(f"editor: {len(files)} files, {total // 1024} KiB to {WEB_DIR}; "
          f"{len(stale)} old files to delete")
    if dry_run:
        for remote in files:
            print(f"  upload {remote}")
        for remote in stale:
            print(f"  delete {remote}")
        return
    done = 0
    for remote, path in files.items():
        data = path.read_bytes()

        def progress(off, size, start=done):
            print(f"\r  {(start + off) * 100 // total:3d}%  {remote}".ljust(78), end="", flush=True)

        fs.fs_upload(ser, remote, data, tries=tries, progress_cb=progress)
        done += len(data)
    print()
    for remote in stale:
        fs.fs_rm(ser, remote, tries=tries)
        print(f"  deleted {remote}")
    # Check: every file there, with its size.
    there = remote_files(ser, WEB_DIR, tries)
    wrong = [r for r, p in files.items() if there.get(r) != p.stat().st_size]
    if wrong:
        fail(f"after the upload these differ on the device: {', '.join(wrong)}")
    print("editor: uploaded and checked")


# ---- Users ---------------------------------------------------------------------

def check_users_file(text: str, what: str) -> list:
    try:
        users = json.loads(text) if text.strip() else []
    except ValueError as e:
        fail(f"{what} is not JSON: {e}")
    if not isinstance(users, list) or not all(isinstance(u, dict) and "user" in u for u in users):
        fail(f"{what} is not a Hakkas users file (a JSON array of user records)")
    return users


def add_users(ser, hakkas: Path, new: list, tries: int) -> bytes:
    """The device's users file with the new users added by `hakkas user add`."""
    if not hakkas.is_file():
        fail(f"{hakkas}: no POSIX build of hakkas (cmake --build --preset debug in hakkas/, or --hakkas)")
    try:
        current = fs.fs_download(ser, USERS_FILE, tries=tries)
    except fs.DeviceError:
        current = b""
    users = check_users_file(current.decode("utf-8", "replace"), f"the device's {USERS_FILE}")
    if users:
        print(f"users on the device: {', '.join(u['user'] for u in users)}")
    with tempfile.TemporaryDirectory(prefix="colibri-users-") as confdir:
        path = Path(confdir) / "users.json"
        if current.strip():
            path.write_bytes(current)
        for name, role in new:
            print(f"user {name} ({role}): the password is asked for twice")
            r = subprocess.run([str(hakkas), "--confdir", confdir, "--warn", "user", "add", name,
                                "--role", role])
            if r.returncode != 0:
                fail(f"hakkas user add {name} failed (exit {r.returncode})")
        return path.read_bytes()


def provision_users(ser, args) -> None:
    if args.users:
        data = Path(args.users).read_bytes()
        users = check_users_file(data.decode("utf-8", "replace"), args.users)
    else:
        if args.dry_run:
            print(f"users: would add {', '.join(n for n, _ in args.add_user)} to {USERS_FILE}")
            return
        data = add_users(ser, Path(args.hakkas), args.add_user, args.tries)
        users = check_users_file(data.decode(), "the new users file")
    names = ", ".join(u["user"] for u in users)
    if args.dry_run:
        print(f"users: would write {USERS_FILE} with {names}")
        return
    fs.fs_upload(ser, USERS_FILE, data, tries=args.tries)
    if fs.fs_download(ser, USERS_FILE, tries=args.tries) != data:
        fail(f"{USERS_FILE} reads back differently")
    print(f"users: {USERS_FILE} written ({names}); in effect at the next login")


def user_role(text: str):
    name, sep, role = text.partition(":")
    if not sep or not name or role not in ROLES:
        raise argparse.ArgumentTypeError(f"expected NAME:ROLE, ROLE one of {', '.join(ROLES)}")
    return name, role


def main() -> int:
    ap = argparse.ArgumentParser(description="Provision a Colibri for Hakkas over MCUmgr (USB).")
    ap.add_argument("what", nargs="+", choices=("frontend", "users"), help="what to provision")
    ap.add_argument("--port", help="serial port (default: the one Colibri on USB)")
    ap.add_argument("--tries", type=int, default=3, help="attempts per request (default 3)")
    ap.add_argument("--timeout", type=float, default=5.0, help="response timeout in seconds")
    ap.add_argument("--dry-run", action="store_true", help="say what would change, change nothing")
    ap.add_argument("--build", action="store_true", help="frontend: run npm run build:device first")
    ap.add_argument("--frontend", default=str(DEFAULT_FRONTEND),
                    help="frontend: the device build to upload (default hakkas/frontend/dist-device)")
    users = ap.add_mutually_exclusive_group()
    users.add_argument("--users", help="users: upload this users file as it is")
    users.add_argument("--add-user", action="append", type=user_role, metavar="NAME:ROLE",
                       help="users: add a user to the device's users (repeatable)")
    ap.add_argument("--hakkas", default=str(DEFAULT_HAKKAS_BIN),
                    help="users: the POSIX hakkas binary (default hakkas/build/debug/hakkas)")
    args = ap.parse_args()

    if "users" in args.what and not (args.users or args.add_user):
        ap.error("users: give --users FILE or --add-user NAME:ROLE")
    if "frontend" in args.what and args.build:
        build_frontend()
    if "frontend" in args.what:
        local_files(Path(args.frontend))    # check the build before connecting

    port = args.port or find_port()
    try:
        ser = serial.Serial(port, 115200, timeout=args.timeout)
    except serial.SerialException as e:
        fail(f"cannot open {port}: {e}")
    print(f"Colibri on {port}")
    try:
        if "frontend" in args.what:
            provision_frontend(ser, Path(args.frontend), args.tries, args.dry_run)
        if "users" in args.what:
            provision_users(ser, args)
    except fs.DeviceError as e:
        fail(f"the device refused a request (rc={e.rc})")
    except (TimeoutError, ValueError, OSError) as e:
        fail(str(e))
    finally:
        ser.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
