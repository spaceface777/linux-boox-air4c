"""Wrap one device tree overlay in Android's DT table format."""
import struct
import sys

HEADER = 32
ENTRY = 32
overlay = open(sys.argv[1], "rb").read()
offset = HEADER + ENTRY
sys.stdout.buffer.write(
    struct.pack(">8I", 0xD7B7AB1E, offset + len(overlay), HEADER, ENTRY, 1, HEADER, 4096, 0)
    + struct.pack(">8I", len(overlay), offset, 0, 0, 0, 0, 0, 0)
    + overlay
)
