#!/usr/bin/env python3
"""Query battery level of a COUGAR Revenger Pro 8K over its 2.4 GHz dongle.

Uses raw /dev/hidraw I/O (no third-party modules). See PROTOCOL.md.

    sudo python3 test_battery.py            # one-shot query
    sudo python3 test_battery.py --listen   # also dump unsolicited reports for 10 s
"""
import argparse
import glob
import os
import select
import sys
import time

VID, PID = 0x3554, 0xF517
REPORT_ID = 0x08
REPORT_LEN = 17          # report ID + 16 bytes
CMD_ONLINE = 0x03
CMD_BATTERY = 0x04


def checksum(buf):
    return (0x55 - sum(buf[:16])) & 0xFF


def build(cmd):
    buf = bytearray(REPORT_LEN)
    buf[0] = REPORT_ID
    buf[1] = cmd
    buf[16] = checksum(buf)
    return bytes(buf)


def hexs(b):
    return " ".join(f"{x:02x}" for x in b)


def find_hidraw():
    """Return /dev/hidrawN of the vendor interface (report ID 0x08, usage page 0xFF02)."""
    for dev in sorted(glob.glob("/sys/class/hidraw/hidraw*")):
        hid = os.path.realpath(os.path.join(dev, "device"))
        try:
            uevent = open(os.path.join(hid, "uevent")).read()
            rdesc = open(os.path.join(hid, "report_descriptor"), "rb").read()
        except OSError:
            continue
        if f"HID_ID=0003:{VID:08X}:{PID:08X}" not in uevent:
            continue
        # 06 02 ff = Usage Page 0xFF02, 85 08 = Report ID 8
        if b"\x06\x02\xff" in rdesc and b"\x85\x08" in rdesc:
            return "/dev/" + os.path.basename(dev)
    return None


def transact(fd, cmd, timeout=0.3, retries=3):
    req = build(cmd)
    for attempt in range(retries):
        print(f"  TX cmd 0x{cmd:02x}: {hexs(req)}")
        os.write(fd, req)
        deadline = time.monotonic() + timeout
        while (left := deadline - time.monotonic()) > 0:
            r, _, _ = select.select([fd], [], [], left)
            if not r:
                break
            resp = os.read(fd, 64)
            ok_len = len(resp) >= REPORT_LEN and resp[0] == REPORT_ID
            if ok_len and resp[1] == cmd and checksum(resp) == resp[16]:
                print(f"  RX         : {hexs(resp[:REPORT_LEN])}")
                return resp
            print(f"  (skip)     : {hexs(resp)}")
        print(f"  no valid reply (attempt {attempt + 1}/{retries})")
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dev", help="hidraw node (auto-detected if omitted)")
    ap.add_argument("--listen", action="store_true", help="dump unsolicited reports for 10 s")
    a = ap.parse_args()

    path = a.dev or find_hidraw()
    if not path:
        sys.exit("COUGAR 3554:f517 vendor interface not found")
    print(f"Using {path}")
    try:
        fd = os.open(path, os.O_RDWR)
    except PermissionError:
        sys.exit(f"Permission denied on {path}: run with sudo or install the udev rule")

    try:
        print("\n[Online query]")
        r = transact(fd, CMD_ONLINE)
        if r is not None:
            print(f"  mouse online: {'yes' if r[6] else 'NO'} (resp[6]=0x{r[6]:02x})")

        print("\n[Battery query]")
        r = transact(fd, CMD_BATTERY)
        if r is None:
            sys.exit("Battery query failed")
        pct, chg, mv = r[6], r[7], (r[8] << 8) | r[9]
        print(f"\n  Battery  : {pct} %")
        print(f"  Charging : {'yes' if chg else 'no'} (resp[7]=0x{chg:02x})")
        print(f"  u16[8:9] : {mv} (probably mV)")

        if a.listen:
            print("\n[Listening 10 s for unsolicited reports]")
            end = time.monotonic() + 10
            while (left := end - time.monotonic()) > 0:
                if select.select([fd], [], [], left)[0]:
                    print("  ", hexs(os.read(fd, 64)))
    finally:
        os.close(fd)


if __name__ == "__main__":
    main()
