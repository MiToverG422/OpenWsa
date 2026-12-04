#!/usr/bin/env python3
"""Prepare a copy of OpenWsa's ext4 vendor image for a GSI boot test."""

import argparse
from pathlib import Path, PurePosixPath
import shutil
import subprocess
import tempfile


FSTABS = ("/etc/fstab.1.windows", "/etc/fstab.2.windows")
VENDOR_INIT = "/etc/init/init.windows_x86_64.rc"
VENDOR_POLICY = "/etc/selinux/vendor_sepolicy.cil"
FRAMEWORK_OVERLAY = "OpenWsaFrameworkOverlay.apk"
GRAPHICS_TYPES = ("gskserver", "gskserver_exec", "windows-allocator-hal_tmpfs")
COMPANION_FEATURE = "/etc/permissions/android.software.companion_device_setup.xml"
HAL_LABELS = {"audio.primary.openwsa.so": "u:object_r:vendor_file:s0",
              "mapper.openwsa.so": "u:object_r:same_process_hal_file:s0"}
SCSI_PARTITION = {"0": "system", "1": "vendor", "4": "userdata", "5": "metadata", "6": "boot", "7": "misc"}


def gsi_fstab(text, enable_graphics):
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
        graphics_share = enable_graphics and source == "shared_mem" and mount_point == "/mnt/shared_mem"
        if mount_point in ("/product", "/system_ext") or (file_system == "virtiofs" and not graphics_share):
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


def gsi_graphics_policy(debugfs, image):
    version = fs_read(debugfs, image, "cat /etc/selinux/plat_sepolicy_vers.txt").strip()
    if version != "33.0":
        raise ValueError(f"Graphics mappings expect OpenWsa vendor policy 33.0, got {version!r}")
    public = fs_read(debugfs, image, "cat /etc/selinux/plat_pub_versioned.cil")
    policy = fs_read(debugfs, image, f"cat {VENDOR_POLICY}")
    mappings = []
    for policy_type in GRAPHICS_TYPES:
        versioned = f"{policy_type}_33_0"
        if f"(type {policy_type})" not in public or f"(typeattribute {versioned})" not in public:
            raise ValueError(f"Missing graphics policy declaration for {policy_type}")
        mappings.append(f"(typeattributeset {versioned} ({policy_type}))")
    return policy.rstrip() + "\n\n; OpenWsa graphics mappings normally provided by system_ext.\n" + "\n".join(mappings) + "\n"


def update_vendor(debugfs, image, scratch, enable_adb, enable_graphics, hal_dir):
    changes = {path: gsi_fstab(fs_read(debugfs, image, f"cat {path}"), enable_graphics) for path in FSTABS}
    changes[VENDOR_INIT] = gsi_vendor_init(fs_read(debugfs, image, f"cat {VENDOR_INIT}"), enable_adb)
    # Android 17's VirtualDeviceManager starts with the GSI defaults and needs the companion service.
    changes[COMPANION_FEATURE] = ('<permissions>\n'
                                  '    <feature name="android.software.companion_device_setup" />\n'
                                  '</permissions>\n')
    if enable_graphics:
        changes[VENDOR_POLICY] = gsi_graphics_policy(debugfs, image)
    if hal_dir:
        for abi, lib, elf_class, machine in (("x86", "lib", 1, 3), ("x86_64", "lib64", 2, 62)):
            for hal in HAL_LABELS:
                binary = (hal_dir / abi / hal).read_bytes()
                if binary[:6] != b"\x7fELF" + bytes((elf_class, 1)) or int.from_bytes(binary[18:20], "little") != machine:
                    raise ValueError(f"{hal} for {abi} has the wrong ELF architecture")
                changes[f"/{lib}/hw/{hal}"] = binary

    commands = []
    labels = {}
    for index, (path, contents) in enumerate(changes.items()):
        target = PurePosixPath(path)
        file_name = f"replacement-{index}"
        if isinstance(contents, bytes):
            (scratch / file_name).write_bytes(contents)
            labels[path] = HAL_LABELS[target.name]
        else:
            (scratch / file_name).write_text(contents, encoding="utf-8", newline="\n")
            labels[path] = "u:object_r:vendor_configs_file:s0"
        commands.append(f"cd {target.parent}")
        if f"/{target.name}/" in fs_read(debugfs, image, f"ls -p {target.parent}"):
            commands.append(f"rm {target.name}")
        commands.extend((f"write {file_name} {target.name}",
                         f"set_inode_field {path} uid 0", f"set_inode_field {path} gid 0",
                         f"set_inode_field {path} mode 0100644",
                         f"ea_set {path} security.selinux {labels[path]}"))
    # This overlay expects WSA-specific system_server classes. The GSI uses the AOSP defaults.
    commands.append(f"rm /overlay/{FRAMEWORK_OVERLAY}")
    command_file = scratch / "debugfs.commands"
    command_file.write_text("\n".join(commands) + "\n", encoding="ascii")
    subprocess.run([debugfs, "-w", "-f", command_file.name, image], cwd=scratch, check=True)

    for index, (path, contents) in enumerate(changes.items()):
        if isinstance(contents, bytes):
            name = f"verified-{index}"
            subprocess.run([debugfs, "-R", f"dump {path} {name}", image], cwd=scratch, check=True)
            actual = (scratch / name).read_bytes()
        else:
            actual = fs_read(debugfs, image, f"cat {path}")
        if actual != contents:
            raise OSError(f"Cannot verify vendor file {path}")
        if labels[path] not in fs_read(debugfs, image, f"ea_list {path}"):
            raise OSError(f"Cannot verify SELinux label on {path}")
    if FRAMEWORK_OVERLAY in fs_read(debugfs, image, "ls -p /overlay"):
        raise OSError("The Android 15 framework overlay is still installed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("vendor", type=Path, help="Original OpenWsa vendor partition in raw ext4 format")
    parser.add_argument("output", type=Path, help="Path for a new test-only raw vendor image")
    parser.add_argument("--debugfs", type=Path, required=True, help="Path to e2fsprogs debugfs")
    parser.add_argument("--enable-adb", action="store_true", help="Start the GSI ADB daemon during the boot action")
    parser.add_argument("--enable-graphics", action="store_true", help="Restore the OpenWsa graphics policy mappings")
    parser.add_argument("--hal-dir", type=Path, help="Replacement mapper and audio HALs in x86/ and x86_64/")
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
        update_vendor(args.debugfs.resolve(strict=True), image, scratch, args.enable_adb, args.enable_graphics,
                      args.hal_dir)
        output.hardlink_to(image)


if __name__ == "__main__":
    main()
