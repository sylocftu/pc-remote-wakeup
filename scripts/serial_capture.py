#!/usr/bin/env python3
"""Reset the ESP32-S3 and capture its serial output.

The S3's native USB port re-enumerates on every reset, so a plain
`pio device monitor` (or a single open of /dev/ttyACM0) loses everything
after the ROM banner. This resets the board over RTS, then keeps reopening
the port until the capture window ends or "Bot ready" appears.

Usage: serial_capture.py [--port /dev/ttyACM0] [--seconds 40] [--no-reset]
Needs pyserial (bundled with PlatformIO's penv; run it with
~/.platformio/penv/bin/python if the system python lacks it).
"""
import argparse
import sys
import time

try:
    import serial
except ImportError:
    sys.exit("pyserial missing: run with ~/.platformio/penv/bin/python")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default="/dev/ttyACM0")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--seconds", type=float, default=40)
    ap.add_argument("--no-reset", action="store_true")
    args = ap.parse_args()

    try:
        s = serial.Serial(args.port, args.baud, timeout=0.5)
    except serial.SerialException as e:
        sys.exit(f"cannot open {args.port}: {e}")
    if not args.no_reset:
        s.dtr = False
        s.rts = True
        time.sleep(0.1)
        s.rts = False

    # Keep reading on the same handle (the ROM banner arrives immediately);
    # if the port vanishes during re-enumeration, reopen and carry on.
    buf = b""
    end = time.time() + args.seconds
    while time.time() < end:
        try:
            if s is None:
                s = serial.Serial(args.port, args.baud, timeout=0.5)
            buf += s.read(512)
            if b"Bot ready" in buf:
                end = min(end, time.time() + 1)
        except (serial.SerialException, OSError):
            s = None
            time.sleep(0.3)

    out = buf.decode(errors="replace")
    print(out if out.strip() else "(no output captured)")
    if "entry 0x" in out and "Reset reason" not in out:
        print("\n[note] Only the ROM bootloader printed. The firmware's Serial "
              "goes to UART0, not this native-USB port; build with "
              "-DARDUINO_USB_CDC_ON_BOOT=1 or use the board's UART port to "
              "see app logs.", file=sys.stderr)


if __name__ == "__main__":
    main()
