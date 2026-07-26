#!/usr/bin/env python3
"""Send one diagnostic command to the Sony tally board over USB serial."""

import argparse
import serial
import time

parser = argparse.ArgumentParser()
parser.add_argument("command", choices=["REC", "AF", "PHOTO", "C1", "MODE"])
parser.add_argument("--port", default="/dev/cu.usbmodem2101")
args = parser.parse_args()

with serial.Serial(args.port, 115200, timeout=1) as device:
    time.sleep(0.2)
    device.write((args.command + "\n").encode("ascii"))
    device.flush()
    time.sleep(0.4)
    response = device.read_all().decode("utf-8", errors="replace")
    print(f"Sent {args.command} to {args.port}")
    if response:
        print(response, end="")
