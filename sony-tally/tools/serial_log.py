import serial
import sys
import time

PORT = "/dev/cu.usbmodem2101"
BAUD = 115200

with serial.Serial(PORT, BAUD, timeout=0.25) as device:
    print(f"Serial log open: {PORT} @ {BAUD}", flush=True)
    deadline = time.monotonic() + 180
    while time.monotonic() < deadline:
        line = device.readline()
        if line:
            print(line.decode("utf-8", errors="replace").rstrip(), flush=True)
