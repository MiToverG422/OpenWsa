# Android 17 QPR2 guest bring-up

The AOSP source baseline is [`android-17.0.0_r2`](https://android.googlesource.com/platform/manifest/+/refs/tags/android-17.0.0_r2). The first Hyper-V trial used Google's x86_64 QPR2 GSI `CP41.260831.007.A3` (SDK 37.2, Beta) and a copy of the OpenWsa vendor partition. [Google GSI downloads](https://developer.android.com/topic/generic-system-image/releases#android-17-qpr2-gsis)

## Test guest layout

Pass `openwsa.gsi=1` to an initramfs built from `guest/init/openwsa_ramdisk_init.c`. The initramfs mounts the GSI from SCSI LUN 0 and uses the GSI's `/system/product` and `/system/system_ext` directories. Attach the adapted vendor image at LUN 1, a separate userdata disk at LUN 4, and a separate metadata disk at LUN 5. The existing boot and misc disks use LUNs 6 and 7.

Build the ramdisk init as a static Linux x86_64 executable, then pack it with `make_gsi_initrd.py`. Convert a copy of the reference vendor VHDX to raw ext4 before running `prepare_gsi_vendor.py`. This program writes a separate image and verifies the resulting fstab, init script, and SELinux file labels. `--enable-adb` starts the daemon during Android's boot action on a test guest with the host public key provisioned in `/data/misc/adb/adb_keys`.

## Hyper-V trial

The guest reached Android second-stage init with enforcing SELinux, mounted its data partition, and activated its APEX packages. The Android 17 loader then rejected `netd@funcs.o`. The serial log reported `btf_vmlinux is malformed` and `R1 type=mem_or_null expected=ctx`, followed by `reboot,bpfloader-failed`. The shipped OpenWsa 6.6.162 kernel build lacks `CONFIG_DEBUG_INFO_BTF`.

Merge `kernel/openwsa_android17.fragment` after the existing OpenWsa kernel configuration when compiling the next trial kernel. Verify that `CONFIG_DEBUG_INFO_BTF=y` survives `olddefconfig` and that the running test kernel exposes `/sys/kernel/btf/vmlinux`. Retest the unmodified AOSP BPF loader and check `sys.boot_completed` over ADB. [Android 17 kernel telemetry and BTF](https://source.android.com/docs/whatsnew/android-17-release#collect-kernel-telemetry-with-ebpf)
