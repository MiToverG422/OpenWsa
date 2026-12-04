"""Create the v3 Android boot payload consumed by the native OpenWsa bootloader."""
import argparse
from pathlib import Path
import struct


def build(kernel, ramdisk, output):
    page = 4096
    header = bytearray(page)
    # Android 17.0.0, 2026-09 security patch level for CP41.260831.007.A3.
    version = (17 << 25) | (26 << 4) | 9
    struct.pack_into("<8s9I", header, 0, b"ANDROID!", kernel.stat().st_size,
                     ramdisk.stat().st_size, version, 1580, 0, 0, 0, 0, 3)
    with output.open("xb") as image:
        image.write(header)
        for part in (kernel, ramdisk):
            image.write(part.read_bytes())
            image.write(bytes((-image.tell()) % page))
        if image.tell() < 64 * 1024**2:
            image.truncate(64 * 1024**2)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kernel", type=Path)
    parser.add_argument("ramdisk", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    build(args.kernel, args.ramdisk, args.output)
