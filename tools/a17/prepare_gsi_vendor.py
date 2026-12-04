#!/usr/bin/env python3
"""Prepare a copy of OpenWsa's ext4 vendor image for a headless GSI boot test."""

import argparse
from pathlib import Path, PurePosixPath
import shutil
import subprocess
import tempfile


FSTABS = ("/etc/fstab.1.windows", "/etc/fstab.2.windows")
VENDOR_INIT = "/etc/init/init.windows_x86_64.rc"
SCSI_PARTITION = {"0": "system", "1": "vendor", "4": "userdata", "5": "metadata", "6": "boot", "7": "misc"}


def gsi_fstab(text):
    result = []
    saw_data = False
    for original in text.splitlines():
        fields = original.split()
        if not fields or original.lstrip().startswith("#"):
            result.append(original)
            continue
        if len(fields) < 5:
            raise ValueError(f"Malformed vendor fstab entry: {original}")
        source, mount_point, file_system = fields[:3]
        if mount_point in ("/product", "/system_ext") or file_system == "virtiofs":
            continue
        if source.startswith("SCSI=0:0:0:"):
            lun = source.rsplit(":", 1)[1]
            fields[0] = f"/dev/block/by-name/{SCSI_PARTITION[lun]}"
        if mount_point == "/misc":
            fields[0] = "/dev/block/by-name/misc"
        if mount_point == "/data":
            saw_data = True
        result.append("\t".join(fields))
    if not saw_data:
        raise ValueError("Vendor fstab has no userdata mount")
    return "\n".join(result) + "\n"


def gsi_vendor_init(text, enable_adb):
    old_fstab = "/system/etc/fstab.${ro.boot.fstab_suffix}"
    if old_fstab not in text:
        raise ValueError("Vendor init has no OpenWsa system-fstab directive")
    result = []
    for line in text.splitlines():
        if line.lstrip().startswith("mount ext4 /dev/block/sdf /metadata "):
            continue  # The ramdisk has already mounted metadata.
        result.append(line.replace(old_fstab, "/vendor/etc/fstab.${ro.boot.fstab_suffix}"))
    result.extend(("", "on property:sys.boot_completed=1", "    write /dev/kmsg OPENWSA_GSI_BOOT_COMPLETED"))
    if enable_adb:
        result.extend(("", "on boot", "    start adbd"))
    return "\n".join(result) + "\n"


def fs_read(debugfs, image, command):
    return subprocess.run([debugfs, "-R", command, image], check=True, capture_output=True,
                          encoding="utf-8").stdout


def update_vendor(debugfs, image, scratch, enable_adb):
    changes = {path: gsi_fstab(fs_read(debugfs, image, f"cat {path}")) for path in FSTABS}
    changes[VENDOR_INIT] = gsi_vendor_init(fs_read(debugfs, image, f"cat {VENDOR_INIT}"), enable_adb)
    commands = []
    for index, (path, contents) in enumerate(changes.items()):
        target = PurePosixPath(path)
        file_name = f"replacement-{index}"
        (scratch / file_name).write_text(contents, encoding="utf-8", newline="\n")
        commands.extend((f"cd {target.parent}", f"rm {target.name}", f"write {file_name} {target.name}",
                         f"set_inode_field {path} uid 0", f"set_inode_field {path} gid 0",
                         f"set_inode_field {path} mode 0100644",
                         f"ea_set {path} security.selinux u:object_r:vendor_configs_file:s0"))
    command_file = scratch / "debugfs.commands"
    command_file.write_text("\n".join(commands) + "\n", encoding="ascii")
    subprocess.run([debugfs, "-w", "-f", command_file.name, image], cwd=scratch, check=True)

    for path, contents in changes.items():
        if fs_read(debugfs, image, f"cat {path}") != contents:
            raise OSError(f"Cannot verify vendor configuration {path}")
        if "u:object_r:vendor_configs_file:s0" not in fs_read(debugfs, image, f"ea_list {path}"):
            raise OSError(f"Cannot verify SELinux label on {path}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("vendor", type=Path, help="Original OpenWsa vendor partition in raw ext4 format")
    parser.add_argument("output", type=Path, help="Path for a new test-only raw vendor image")
    parser.add_argument("--debugfs", type=Path, required=True, help="Path to e2fsprogs debugfs")
    parser.add_argument("--enable-adb", action="store_true", help="Start the GSI ADB daemon during the boot action")
    args = parser.parse_args()

    original = args.vendor.resolve(strict=True)
    output = args.output.resolve()
    if output.exists():
        parser.error(f"Output already exists: {output}")
    with original.open("rb") as stream:
        stream.seek(1080)
        if stream.read(2) != b"\x53\xef":
            parser.error("Vendor must be a raw ext4 image")

    with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
        scratch = Path(tmp)
        image = scratch / "vendor.raw"
        shutil.copyfile(original, image)
        update_vendor(args.debugfs.resolve(strict=True), image, scratch, args.enable_adb)
        output.hardlink_to(image)


if __name__ == "__main__":
    main()
