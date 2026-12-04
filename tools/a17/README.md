# Android 17 QPR2 guest bring-up

The AOSP source baseline is [`android-17.0.0_r2`](https://android.googlesource.com/platform/manifest/+/refs/tags/android-17.0.0_r2). The first Hyper-V trial used Google's x86_64 QPR2 GSI `CP41.260831.007.A3` (SDK 37.2, Beta) and a copy of the OpenWsa vendor partition. [Google GSI downloads](https://developer.android.com/topic/generic-system-image/releases#android-17-qpr2-gsis)

## Test guest layout

Pass `openwsa.gsi=1` to an initramfs built from `guest/init/openwsa_ramdisk_init.c`. The initramfs mounts the GSI from SCSI LUN 0 and uses the GSI's `/system/product` and `/system/system_ext` directories. Attach the adapted vendor image at LUN 1, a separate userdata disk at LUN 4, and a separate metadata disk at LUN 5. The existing boot and misc disks use LUNs 6 and 7.

Build the ramdisk init as a static Linux x86_64 executable, then pack it with `make_gsi_initrd.py`. Convert a copy of the reference vendor VHDX to raw ext4 before running `prepare_gsi_vendor.py`. This program writes a separate image and verifies the resulting fstab, init script, and SELinux file labels. For the ADB trial, the test userdata contained the host public key in `/data/misc/adb/adb_keys` and `persist.sys.usb.config=adb`. The latter keeps the stock USB init action from stopping `adbd` after it starts. The host forwarded the guest vsock port to a loopback TCP port.

## Hyper-V trial

The guest reached Android second-stage init with enforcing SELinux, mounted its data partition, and activated its APEX packages. The shipped OpenWsa 6.6.162 kernel lacks BTF. The Android 17 loader rejected `netd@funcs.o` with `btf_vmlinux is malformed` and `R1 type=mem_or_null expected=ctx`, then init requested `reboot,bpfloader-failed`.

The rebuilt 6.6.163 kernel uses `kernel/openwsa_android17.fragment` and the Android Common Kernel `android15-6.6-lts` commit `75935bb82f02`. The resulting `vmlinux` has a `.BTF` section, and the stock AOSP BPF loader exited with status 0 on Hyper-V. ADB reported SDK `37.2`, build `CP41.260831.007.A3`, and SELinux `Enforcing`. [Android Common Kernel source](https://android.googlesource.com/kernel/common/+/75935bb82f02aecb14e6ff43ac03116b7a6a4242) · [Android 17 kernel telemetry and BTF](https://source.android.com/docs/whatsnew/android-17-release#collect-kernel-telemetry-with-ebpf)

## Graphics smoke test

Prepare the test vendor image with `--enable-adb --enable-graphics --hal-dir $guestHals`. The graphics option preserves the `shared_mem` VirtioFS mount with DAX and restores the graphics policy mappings normally provided by OpenWsa's `system_ext`. Vendor preparation removes the OpenWsa framework overlay that names a WSA-specific display policy provider. It declares the companion device feature to start the service required by the GSI's VirtualDeviceManager.

Build `guest/hals/audio_primary_openwsa.c` as `audio.primary.openwsa.so` and `guest/hals/openwsa_mapper5.c` as `mapper.openwsa.so` in the `x86/` and `x86_64/` subdirectories of `$guestHals`. The test built the audio HAL with Android Clang targets `i686-linux-android33` and `x86_64-linux-android33`, and the mapper with the corresponding API 35 targets. Compile with `-ffreestanding -fPIC -shared -nostdlib` and link against the matching Bionic `libc.so` and `liblog.so`. Both libraries use the output filename as their ELF SONAME.

The Windows test host uses one Hyper-V VM and two external PCI devices, Virtio GPU and the graphics `shared_mem` share. It uses the lab VM ID for its Hyper-V socket listeners and renderer shared-memory names. The composition endpoint supplies one 960 × 540 test display. A second D3D11 device on the same adapter opens the shared textures and releases their keyed mutexes so gfxstream can reuse them. The audio endpoints discard output and return silent input.

Build the x64 graphics DLL from the repository root. The example uses Zig and the `hypervdevicevirtualization.h` header from the Windows SDK. Put just that header in the directory selected by `$sdkHeaders` for Zig to use with its MinGW headers. Set `$gfxRoot` to a folder under the lab root containing the OpenWsa copy of `gfxstream_backend.dll` and its companion `dxil.dll`, `libEGL.dll`, `libGLESv2.dll`, and `vulkan-1.dll`.

```powershell
zig c++ -target x86_64-windows-gnu -std=c++20 -O2 -shared -fms-extensions `
    -DUNICODE -D_UNICODE -DNOMINMAX -DWIN32_LEAN_AND_MEAN -I $sdkHeaders `
    -o (Join-Path $gfxRoot 'hcs_gpu.dll') tools/a17/hcs_gpu.cpp `
    src/Service/HdvDeviceHost.cpp src/Service/VirtioPciTransport.cpp `
    src/Service/VirtioFsEngine.cpp src/Client/VirtioGpuDevice.cpp src/Common/ClientLog.cpp `
    -ld3d11 -ldxgi -lole32 -ladvapi32 -luuid
```

In an elevated Windows terminal, set `$labRoot` and `$stage` to the independent workspace and its test VM subdirectory. Put copies of `kernel`, `initrd.img`, `system.vhdx`, `vendor.vhdx`, `userdata.vhdx`, `metadata.vhdx`, `boot.vhdx`, and `misc.vhdx` in `$stage`. The launcher uses Windows Python with Hyper-V socket support.

```powershell
python -B tools/a17/boot_hcs.py $stage --lab-root $labRoot `
    --gpu (Join-Path $gfxRoot 'hcs_gpu.dll') --adb --save-log
```

Run the verifier from a second terminal after `hcs-run.log` reports the loopback ADB address. The key must match the lab userdata image. The verifier starts a dedicated ADB server and keeps the test display awake during boot. It opens Settings, checks that the homepage rows loaded, captures `settings.png`, and verifies that `sys.boot_completed` is still `1`.

```powershell
python -B tools/a17/verify_gsi_boot.py $stage --key $labAdbKey
```

The Hyper-V smoke test reached the Settings homepage with SELinux enforcing on build `CP41.260831.007.A3` and kernel `6.6.163-openwsa+`. SurfaceFlinger reported the NVIDIA D3D11 renderer through ANGLE. The same isolated setup accepted a mouse click from a Windows scrcpy window and opened a Settings subpage.
