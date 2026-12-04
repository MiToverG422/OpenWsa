# Android 17 QPR2 guest bring-up

The AOSP source baseline is [`android-17.0.0_r2`](https://android.googlesource.com/platform/manifest/+/refs/tags/android-17.0.0_r2). The first Hyper-V trial used Google's x86_64 QPR2 GSI `CP41.260831.007.A3` (SDK 37.2, Beta) and a copy of the OpenWsa vendor partition. [Google GSI downloads](https://developer.android.com/topic/generic-system-image/releases#android-17-qpr2-gsis)

## Test guest layout

Pass `openwsa.gsi=1` to an initramfs built from `guest/init/openwsa_ramdisk_init.c`. The initramfs mounts the GSI from SCSI LUN 0 and uses the GSI's `/system/product` and `/system/system_ext` directories. Attach the adapted vendor image at LUN 1, a separate userdata disk at LUN 4, and a separate metadata disk at LUN 5. The existing boot and misc disks use LUNs 6 and 7.

Build the ramdisk init as a static Linux x86_64 executable, then pack it with `make_gsi_initrd.py`. Convert a copy of the reference vendor VHDX to raw ext4 before running `prepare_gsi_vendor.py`. This program writes a separate image and verifies the resulting fstab, init script, and SELinux file labels. For the ADB trial, the test userdata contained the host public key in `/data/misc/adb/adb_keys` and `persist.sys.usb.config=adb`. The latter keeps the stock USB init action from stopping `adbd` after it starts. The host forwarded the guest vsock port to a loopback TCP port.

## Hyper-V trial

The guest reached Android second-stage init with enforcing SELinux, mounted its data partition, and activated its APEX packages. The shipped OpenWsa 6.6.162 kernel lacks BTF. The Android 17 loader rejected `netd@funcs.o` with `btf_vmlinux is malformed` and `R1 type=mem_or_null expected=ctx`, then init requested `reboot,bpfloader-failed`.

The rebuilt 6.6.163 kernel uses `kernel/openwsa_android17.fragment` and the Android Common Kernel `android15-6.6-lts` commit `75935bb82f02`. The resulting `vmlinux` has a `.BTF` section, and the stock AOSP BPF loader exited with status 0 on Hyper-V. ADB reported SDK `37.2`, build `CP41.260831.007.A3`, and SELinux `Enforcing`. [Android Common Kernel source](https://android.googlesource.com/kernel/common/+/75935bb82f02aecb14e6ff43ac03116b7a6a4242) · [Android 17 kernel telemetry and BTF](https://source.android.com/docs/whatsnew/android-17-release#collect-kernel-telemetry-with-ebpf)

## Build the Android 17 Linux 6.18 kernel

The A17 test profile targets `android17-6.18-lts` at commit `841e14e620234600bd125d0a860a7a8039446620` (Linux 6.18.66). The x86_64 defconfig carries forward the OpenWsa Hyper-V storage and vsock drivers, Virtio GPU, VirtioFS with DAX, and Android BPF with BTF. The required drivers are built in. [Android Common Kernel source](https://android.googlesource.com/kernel/common/+/841e14e620234600bd125d0a860a7a8039446620)

The profile enables `F2FS_UNFAIR_RWSEM` for the ACK's F2FS read-lock hook and `CPUSETS_V1` so the GSI can mount its legacy cpuset controller. The ACK's Rust ashmem driver provides shared memory for the GSI and vendor. With module versioning enabled, Rust requires `GENDWARFKSYMS`. The legacy IPv4 and IPv6 iptables drivers are built in so the GSI's `netd` can install its firewall rules.

Build on Linux or WSL2 with Clang, LLD, LLVM, pahole, Rust with its matching library sources, bindgen 0.71.1 or newer, libclang, libdw development headers, and the usual kernel build dependencies. Make `rustc` and `bindgen` available on `PATH` and set `RUST_LIB_SRC` if your distribution installs the Rust library sources separately. Set `openwsa` to the absolute path of this checkout and `build` to a new absolute build directory. [Linux 6.18 Rust toolchain setup](https://docs.kernel.org/6.18/rust/quick-start.html)

The smoke-test kernel was built with Clang and LLD 18.1.3, Rust 1.91.1, bindgen 0.71.1, and pahole 1.25.

```sh
git init common
git -C common fetch --depth=1 https://android.googlesource.com/kernel/common \
    841e14e620234600bd125d0a860a7a8039446620
git -C common checkout --detach FETCH_HEAD
mkdir -p "$build"
cp "$openwsa/kernel/openwsa_android17_6_18_defconfig" "$build/.config"
make -C common O="$build" ARCH=x86_64 LLVM=1 rustavailable
make -C common O="$build" ARCH=x86_64 LLVM=1 olddefconfig
grep -Fx 'CONFIG_ASHMEM=y' "$build/.config" || exit 1
grep -Fx 'CONFIG_DEBUG_INFO_BTF=y' "$build/.config" || exit 1
make -C common O="$build" ARCH=x86_64 LLVM=1 LOCALVERSION= -j"$(nproc)" bzImage
llvm-readelf --sections "$build/vmlinux" | grep -E '[[:space:]]\.BTF[[:space:]]'
```

Copy `arch/x86/boot/bzImage` from the build directory to the test stage as `kernel`. The graphics smoke test uses that staged kernel with the same A17 images and ramdisk.

## Graphics smoke test

Prepare the test vendor image with `--enable-adb --enable-graphics --hal-dir $guestHals`. The graphics option preserves the `shared_mem` VirtioFS mount with DAX and restores the graphics policy mappings normally provided by OpenWsa's `system_ext`. Vendor preparation removes the OpenWsa framework overlay that names a WSA-specific display policy provider. It declares the companion device feature to start the service required by the GSI's VirtualDeviceManager.

Build `guest/hals/audio_primary_openwsa.c` as `audio.primary.openwsa.so` and `guest/hals/openwsa_mapper5.c` as `mapper.openwsa.so` in the `x86/` and `x86_64/` subdirectories of `$guestHals`. The test built the audio HAL with Android Clang targets `i686-linux-android33` and `x86_64-linux-android33`, and the mapper with the corresponding API 35 targets. Compile with `-O2 -ffreestanding -fPIC -shared -nostdlib` and link against the matching Bionic `libc.so` and `liblog.so`. Both libraries use the output filename as their ELF SONAME.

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

For an interactive Windows window, pass `--scrcpy $scrcpyExe` to the verifier and give the VM enough time to stay open by passing `--seconds 1800` to the launcher. The tested scrcpy version is 5.0.1.

```powershell
python -B tools/a17/verify_gsi_boot.py $stage --key $labAdbKey --scrcpy $scrcpyExe
```

For the high-refresh primary display, rebuild the GPU DLL and pass `--direct-display` to both the host and the verifier. The host offers Android one 960 × 540, 120 Hz display. The verifier opens a Windows window at the same pixel size, starts Settings with Skia Vulkan, and forwards clicks, dragging, wheel scrolling and Escape/Backspace to the lab guest. Both commands use the same test stage.

```powershell
# Elevated host
python -B tools/a17/boot_hcs.py $stage --lab-root $labRoot --seconds 3600 --adb --save-log --gpu (Join-Path $gfxRoot 'hcs_gpu.dll') --direct-display
# User desktop
python -B tools/a17/verify_gsi_boot.py $stage --key $labAdbKey --direct-display
```

The native window consumes the primary display's ordered gfxstream textures on the host GPU adapter. The host batches D3D11 staging copies, composites their cropped pixels, and publishes complete frames into a per-VM double buffer. This removes Android video encoding, ADB video transport, and Windows video decoding. The D3D11 readback and Windows presentation still take time. The optional verifier argument `--frame-log PATH` records window submissions, timestamps and pixel checksums for analysis. Consecutive identical checksums represent repeated content. Independent Windows Graphics Capture measurements can check what the desktop compositor actually shows. To repeat the scrolling test, alternate 300 ms swipes between (510, 420) and (510, 140) on the Settings homepage and the All apps list. Capture the native window at up to 240 fps with its cursor excluded, and count changes in a central 640 × 320 content region over elapsed time. A static page can legitimately produce very few changes.

The scrcpy path creates a separate Android display for Settings. This avoids the intermittent black frames observed when capturing the primary display while scrolling. It requests Vulkan for Android HWUI with `debug.hwui.renderer=skiavk` and restarts Settings so its renderer picks up the property. This property is scoped to the running lab guest and can also affect other apps launched during that boot. The Android display, video stream, and initial Windows client area all use 960 × 540 at the original Android density of 160 dpi. The capture limit matches the guest display's 60 Hz refresh period. The delivered frame rate depends on rendering and encoding time. The launcher disables encoder downsizing and checks the decoded texture dimensions.

The x86_64 mapper copies read-only RGB video encoder input from the shared graphics mapping into ordinary RAM using SSE4.1 streaming loads. This keeps repeated per-component reads during software color conversion off the MMIO mapping. Rebuild the mapper and prepare the graphics vendor image to use this path with an existing lab checkout.

The verifier sets `debug.stagefright.c2inputsurface=-1` to use the Codec2 input surface in the encoder client process. The stock GSI's OMX path calls a legacy vendor service that aborts while loading its graphics mapper. The verifier checks for a decoded frame and for Settings to resume on the display ID reported by scrcpy. Its dedicated ADB server stays active until the window closes.

The Hyper-V smoke test reached the Settings homepage on build `CP41.260831.007.A3` with both `6.6.163-openwsa+` and `6.18.66-openwsa`. On 6.18, a cold boot with fresh test userdata passed `NetBpfLoad`, left `netd` running, and reached `sys.boot_completed=1` with SELinux enforcing. SurfaceFlinger stayed active through the Settings screen capture and reported the NVIDIA D3D11 renderer through ANGLE. A mouse click in the Windows scrcpy window opened Network & internet. ADB confirmed `sys.boot_completed=1` again after returning to the Settings homepage.

An isolated 7.3.0 boot from Android common kernel commit `6e4bb38f326ca074c32891c4ee2413da4c39d851` used the 6.18 configuration migrated with `olddefconfig`. Build `CP41.260831.007.A3` reached Android init. Its Tethering APEX (372899999) reported `Unsupported kernel version (7030000)`. Although the loader chain later logged success, `netd1shot` could not open `/sys/fs/bpf/netd_shared/prog_netd_ingress_stats`, aborted, and triggered a reboot before boot completion. Use 6.18 for the interactive test with this GSI.

### Native OpenWsa integration on Android 17

The packaged Windows application uses the original OpenWsaSettings pages and WsaClient entry points. For an image with embedded product and system_ext, place an empty file named `openwsa-embedded-gsi` in the package's Tools directory. The native service then passes `openwsa.gsi=1` to the ramdisk and leaves SCSI LUNs 2 and 3 vacant. LUNs 4 through 7 retain their userdata, metadata, boot and misc roles. Run OpenWsaService.exe --test-config to verify both layouts.

Build the Android 17 window-management extension with JDK 11 or newer and Android SDK platform 37:

```powershell
python tools/a17/build_system_server.py --android-jar "$env:ANDROID_HOME/platforms/android-37.0/android.jar" --d8 "$env:ANDROID_HOME/build-tools/37.0.0/d8.bat" openwsa-system_server.jar
```

The GMS build keeps Google's SystemUI. An overlay loads OpenWsa's device-specific system service. The service observes app tasks, applies Windows launch bounds and handles display-specific input. The Windows package uses two HCS virtio serial ports for control and input, and retains the native RCM composition and gfxstream display path. The header for a control request or reply is a decimal request ID followed by a space. Unsolicited events use ID zero. Input uses the existing little-endian length-prefixed UserInput protocol. The separately buildable OpenWsaSystemUI APK targets platform builds signed by their owner.

Build the resource overlay with the target guest's framework resources and a local signing key. Prepare fresh copies of the system and graphics-enabled vendor partitions using Linux e2fsprogs. The system preparation needs an ext4 working filesystem with space to unshare blocks.

```text
python tools/a17/build_framework_overlay.py framework-res.apk SDK_BUILD_TOOLS KEYSTORE KEY_ALIAS overlay.apk
python tools/a17/prepare_native_system.py gms-system.img openwsa-system_server.jar overlay.apk system-native.raw
bash tools/a17/prepare_native_vendor.sh graphics-vendor.raw vendor-native.raw
python tools/a17/make_native_boot.py kernel openwsa-initrd.img boot-native.img
```

Convert the new raw system, vendor and boot images to dynamic VHDX. The native runtime directory needs these three VHDX files, separate userdata, metadata and misc disks, and a Tools directory containing the kernel, ramdisk and embedded-GSI marker. For the Magisk build, package the Magisk-patched ramdisk both in boot.vhdx and in Tools. For ADB testing the userdata seed must hold the lab's public key and `persist.sys.usb.config=adb`.

```powershell
tools/a17/build_windows_package.ps1 -BuildDirectory $build -ReferencePackage $reference -GuestDirectory $runtime -OutputDirectory $stage
# Run the installer from an elevated PowerShell
tools/a17/install_windows_package.ps1 -PackageDirectory $stage
explorer.exe 'shell:AppsFolder\OpenWsa.AndroidSubsystem.A17_17vbp758a3vdj!SettingsApp'
python tools/a17/verify_native_guest.py --key $labAdbKey
```

The verifier checks boot completion, the guest version, Google Play services, Play Store, the installed Magisk app and daemon, and live bridge replies. Install the Magisk manager APK in the test guest before running it. To verify the display path, open Settings and Files from the A17 homepage, check that each has its own Windows task window, and click inside each while observing the corresponding Android display. The GMS image, signing keys and runtime disks stay in the local test environment.
