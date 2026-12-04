#!/usr/bin/env python3
"""Pack the static OpenWsa ramdisk init into a bootable initramfs."""

import argparse
from pathlib import Path
import stat
import struct


MOUNT_POINTS = ("dev", "proc", "sys", "system", "vendor", "metadata", "data", "mnt")


def add_entry(archive, inode, name, mode, data=b""):
    name = name.encode("ascii") + b"\0"
    fields = (inode, mode, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(name), 0)
    archive.extend(b"070701" + "".join(f"{value:08x}" for value in fields).encode("ascii"))
    archive.extend(name)
    archive.extend(b"\0" * (-len(archive) % 4))
    archive.extend(data)
    archive.extend(b"\0" * (-len(archive) % 4))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("init", type=Path, help="Statically linked x86_64 Linux ELF executable")
    parser.add_argument("output", type=Path, help="Path for the new initramfs image")
    args = parser.parse_args()

    binary = args.init.read_bytes()
    if len(binary) < 64 or binary[:6] != b"\x7fELF\x02\x01" or struct.unpack_from("<H", binary, 18)[0] != 62:
        parser.error("init must be a little-endian x86_64 ELF executable")
    phoff = struct.unpack_from("<Q", binary, 32)[0]
    ph_size, ph_count = struct.unpack_from("<HH", binary, 54)
    if ph_size < 56 or phoff + ph_size * ph_count > len(binary):
        parser.error("init has an invalid ELF program header table")
    if any(struct.unpack_from("<I", binary, phoff + i * ph_size)[0] == 3 for i in range(ph_count)):
        parser.error("init must be linked statically")

    archive = bytearray()
    add_entry(archive, 1, "init", stat.S_IFREG | 0o755, binary)
    for inode, name in enumerate(MOUNT_POINTS, 2):
        add_entry(archive, inode, name, stat.S_IFDIR | 0o755)
    add_entry(archive, len(MOUNT_POINTS) + 2, "TRAILER!!!", 0)
    with args.output.open("xb") as output:
        output.write(archive)


if __name__ == "__main__":
    main()
