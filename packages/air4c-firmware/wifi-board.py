"""Write BOOX's Wi-Fi calibration (bdwlan.bin) as an ath10k board-2.bin."""
import struct
import sys

NAME = b"bus=snoc,qmi-board-id=ff,qmi-chip-id=150,variant=Onyx_NoteAir4C"
CHINA, WORLD = 0x809C, 0x006C


def ie(kind, data):
    return struct.pack("<II", kind, len(data)) + data + bytes(-len(data) % 4)


board = bytearray(open(sys.argv[1], "rb").read())
checksum, region = (struct.unpack_from("<H", board, at)[0] for at in (10, 20))
assert region == CHINA
# "World" lets the access point's country decide which channels are allowed.
struct.pack_into("<H", board, 10, checksum ^ CHINA ^ WORLD)
struct.pack_into("<H", board, 20, WORLD)
magic = b"QCA-ATH10K-BOARD\0".ljust(20, b"\0")
sys.stdout.buffer.write(magic + ie(0, ie(0, NAME) + ie(1, board)))
