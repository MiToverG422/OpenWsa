# Android 17 QPR2 guest bring-up

The AOSP source baseline is [`android-17.0.0_r2`](https://android.googlesource.com/platform/manifest/+/refs/tags/android-17.0.0_r2). The first Hyper-V trial used Google's x86_64 QPR2 GSI `CP41.260831.007.A3` (SDK 37.2, Beta) and a copy of the OpenWsa vendor partition. [Google GSI downloads](https://developer.android.com/topic/generic-system-image/releases#android-17-qpr2-gsis)

## Test guest layout

Pass `openwsa.gsi=1` to an initramfs built from `guest/init/openwsa_ramdisk_init.c`. The initramfs mounts the GSI from SCSI LUN 0 and uses the GSI's `/system/product` and `/system/system_ext` directories. Attach the adapted vendor image at LUN 1, a separate userdata disk at LUN 4, and a separate metadata disk at LUN 5. The existing boot and misc disks use LUNs 6 and 7.

Build the ramdisk init as a static Linux x86_64 executable, then pack it with `make_gsi_initrd.py`. Convert a copy of the reference vendor VHDX to raw ext4 before running `prepare_gsi_vendor.py`. This program writes a separate image and verifies the resulting fstab, init script, and SELinux file labels. For the ADB trial, the test userdata contained the host public key in `/data/misc/adb/adb_keys` and `persist.sys.usb.config=adb`. The latter keeps the stock USB init action from stopping `adbd` after it starts. The host forwarded the guest vsock port to a loopback TCP port.

## Hyper-V trial

The guest reached Android second-stage init with enforcing SELinux, mounted its data partition, and activated its APEX packages. The shipped OpenWsa 6.6.162 kernel lacks BTF. The Android 17 loader rejected `netd@funcs.o` with `btf_vmlinux is malformed` and `R1 type=mem_or_null expected=ctx`, then init requested `reboot,bpfloader-failed`.

The rebuilt 6.6.163 kernel uses `kernel/openwsa_android17.fragment` and the Android Common Kernel `android15-6.6-lts` commit `75935bb82f02`. The resulting `vmlinux` has a `.BTF` section, and the stock AOSP BPF loader exited with status 0 on Hyper-V. ADB reported SDK `37.2`, build `CP41.260831.007.A3`, and SELinux `Enforcing`. [Android Common Kernel source](https://android.googlesource.com/kernel/common/+/75935bb82f02aecb14e6ff43ac03116b7a6a4242) · [Android 17 kernel telemetry and BTF](https://source.android.com/docs/whatsnew/android-17-release#collect-kernel-telemetry-with-ebpf)

The headless trial still lacks the OpenWsa graphics transport. `SurfaceFlinger` exits with `EGL_NOT_INITIALIZED` and `no suitable EGLConfig found`. The guest policy also denies init access to `openwsa-gsk-service`. The next boot test needs the Virtio GPU/gfxstream devices and compatible guest graphics policy before `sys.boot_completed` can be verified.
