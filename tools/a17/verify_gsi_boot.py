#!/usr/bin/env python3
"""Verify the isolated GSI over its loopback ADB tunnel."""

import argparse
import json
import os
from pathlib import Path
import re
import shutil
import socket
import subprocess
import time
import xml.etree.ElementTree as xml


ADDRESS = re.compile(r"^ADB loopback (127\.0\.0\.1:[0-9]+)$", re.MULTILINE)
SETTINGS = re.compile(
    r"^[ \t]*(?:topResumedActivity|mResumedActivity|ResumedActivity|Resumed)\b[^\r\n]* com\.android\.settings/[^\r\n]*",
    re.MULTILINE,
)


def verify(adb, serial, stage, seconds):
    deadline = time.monotonic() + seconds
    last_report = ""
    device = ("-s", serial)
    stay_awake = False

    try:
        while time.monotonic() < deadline:
            if adb(*device, "get-state").strip() == "device":
                if not stay_awake:
                    result = adb(*device, "shell", "cmd battery set ac 1 && svc power stayon true && "
                                 "settings put system screen_off_timeout 600000 && echo ready", timeout=8)
                    stay_awake = result.strip() == "ready"
                complete = adb(*device, "shell", "getprop", "sys.boot_completed").strip()
                if complete == "1" and stay_awake:
                    print("sys.boot_completed=1", flush=True)
                    break
                report = "ADB connected. Waiting for Android boot to complete."
            else:
                report = adb("connect", serial).strip()
            if report != last_report:
                print(report, flush=True)
                last_report = report
            time.sleep(2)
        else:
            raise RuntimeError("Timed out waiting for sys.boot_completed=1")

        adb(*device, "shell", "locksettings set-disabled true; input keyevent KEYCODE_WAKEUP; wm dismiss-keyguard",
            timeout=12)
        power = adb(*device, "shell", "dumpsys power | grep 'mWakefulness=Awake'", timeout=5)
        if "mWakefulness=Awake" not in power:
            raise RuntimeError("The A17 virtual display did not wake")
        print(power.strip(), flush=True)
        launch = adb(*device, "shell", "am", "start", "-W", "-a", "android.settings.SETTINGS", timeout=25)
        print(launch, end="", flush=True)
        if not re.search(r"^Status: ok\s*$", launch, re.MULTILINE):
            raise RuntimeError("Android Settings failed to launch")
        for _ in range(15):
            activities = adb(*device, "shell", "dumpsys", "activity", "activities", timeout=5)
            resumed = SETTINGS.search(activities)
            focus = adb(*device, "shell", "dumpsys window | grep mCurrentFocus", timeout=5)
            if resumed and "com.android.settings/" in focus:
                break
            time.sleep(1)
        else:
            raise RuntimeError("Android Settings did not reach the foreground")
        print(resumed[0].strip(), flush=True)
        print(focus.strip(), flush=True)
        # Wait for the settings rows to populate after the activity's splash window.
        hierarchy_path = "/data/local/tmp/openwsa-settings.xml"
        for _ in range(3):
            adb(*device, "shell", "uiautomator", "dump", hierarchy_path, timeout=10)
            hierarchy = adb(*device, "exec-out", "cat", hierarchy_path, timeout=5)
            try:
                nodes = xml.fromstring(hierarchy).iter("node")
                titles = [node.get("text") for node in nodes if node.get("package") == "com.android.settings"
                          and node.get("resource-id") == "android:id/title" and node.get("text")]
            except xml.ParseError:
                titles = []
            if len(titles) >= 3:
                print("Settings rows: " + ", ".join(titles[:5]), flush=True)
                break
            time.sleep(1)
        else:
            raise RuntimeError("Android Settings rows did not populate")
        compositor = adb(*device, "shell", "pidof", "surfaceflinger").strip()
        if not compositor.isdecimal():
            raise RuntimeError("SurfaceFlinger is unavailable")
        screenshot = adb(*device, "exec-out", "screencap", "-p", timeout=12, binary=True)
        if not screenshot.startswith(b"\x89PNG\r\n\x1a\n"):
            raise RuntimeError("Android did not return a PNG screenshot")
        display = adb(*device, "shell", "dumpsys", "SurfaceFlinger", timeout=12)
        if (not display or display == "(timed out)" or "DEAD_OBJECT" in display
                or adb(*device, "shell", "pidof", "surfaceflinger").strip() != compositor):
            raise RuntimeError("SurfaceFlinger failed the graphics diagnostic")
        if adb(*device, "shell", "getprop", "sys.boot_completed").strip() != "1":
            raise RuntimeError("Android restarted during Settings verification")
        (stage / "settings.png").write_bytes(screenshot)
        print(f"SurfaceFlinger PID {compositor} remained active after capture and diagnostics.", flush=True)
        print("Confirmed sys.boot_completed=1 after opening Settings.", flush=True)
        kernel = adb(*device, "shell", "uname", "-r").strip()
        print(f"Guest kernel {kernel}", flush=True)
        print(adb(*device, "shell", "getprop ro.build.version.sdk_full; getprop ro.build.id; getenforce").strip(),
              flush=True)
        print(adb(*device, "shell", "ls /dev/dri/renderD*").strip(), flush=True)
        renderer = re.search(r"^GLES: .*", display, flags=re.MULTILINE)
        if renderer:
            print(renderer[0], flush=True)
        return kernel
    finally:
        contents = adb(*device, "logcat", "-b", "all", "-d", timeout=12)
        (stage / "adb-logcat.txt").write_text(contents, encoding="utf-8")


def show_settings(adb, serial, stage, scrcpy, env, kernel):
    # The legacy vendor OMX service cannot load this test guest's graphics mapper.
    for name, value in (("debug.stagefright.c2inputsurface", "-1"), ("debug.hwui.renderer", "skiavk")):
        result = adb("-s", serial, "shell", f"setprop {name} {value} && getprop {name}")
        if result.strip() != value:
            raise RuntimeError(f"Could not set {name} in the lab guest: {result.strip()}")

    title = f"OpenWsa A17 Settings ({kernel})"
    log = stage / "scrcpy.log"
    command = [str(scrcpy), "-s", serial, "--no-audio", "--no-clipboard-autosync",
               "--hwdec=disabled", "--new-display=960x540/160", "--no-downsize-on-error",
               "--start-app=+com.android.settings",
               "--window-width=960", "--window-height=540",
               "--max-fps=60", "--video-bit-rate=4M", f"--window-title={title}"]
    with log.open("wb") as output:
        window = subprocess.Popen(command, cwd=scrcpy.parent, env=env, stdout=output,
                                  stderr=subprocess.STDOUT,
                                  creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        try:
            deadline = time.monotonic() + 30
            while time.monotonic() < deadline and window.poll() is None:
                messages = log.read_text(encoding="utf-8", errors="replace")
                frame = re.search(r"^INFO: Texture: (\d+x\d+)\b", messages, re.MULTILINE)
                display = re.search(r"New display: [^\n]*\(id=(\d+)\)", messages)
                if frame and frame[1] != "960x540":
                    raise RuntimeError(f"Expected native 960x540 Settings video, received {frame[1]}")
                if frame and display:
                    activities = adb("-s", serial, "shell", "dumpsys", "activity", "activities")
                    sections = re.split(r"^Display #(\d+) [^\n]*$", activities, flags=re.MULTILINE)
                    by_display = dict(zip(sections[1::2], sections[2::2]))
                    if re.search(r"^\s*topResumedActivity=[^\n]* com\.android\.settings/",
                                 by_display.get(display[1], ""), re.MULTILINE):
                        graphics = adb("-s", serial, "shell", "dumpsys", "gfxinfo", "com.android.settings")
                        if "Pipeline=Skia (Vulkan)" not in graphics:
                            time.sleep(0.25)
                            continue
                        if adb("-s", serial, "shell", "getprop", "sys.boot_completed").strip() != "1":
                            raise RuntimeError("The guest lost boot completion while opening its Settings window")
                        print(f"{title} decoded a {frame[1]} frame with Settings resumed on display "
                              f"{display[1]} using Skia Vulkan. sys.boot_completed=1", flush=True)
                        break
                time.sleep(0.25)
            else:
                raise RuntimeError(f"Could not verify the Settings window on its virtual display. See {log}")
            code = window.wait()
            if code:
                raise RuntimeError(f"scrcpy exited with status {code}. See {log}")
        finally:
            if window.poll() is None:
                window.terminate()
                window.wait(timeout=5)


def show_primary_settings(adb, command, serial, stage, kernel, frame_log, native_client=None):
    from desktop_viewer import show_desktop
    from uuid import UUID

    log = (stage / "hcs-run.log").read_text(encoding="utf-8")
    guest = re.search(r"^Creating isolated HCS VM ([0-9a-f-]+)$", log, re.MULTILINE)
    if not guest:
        raise RuntimeError("Could not identify the current HCS display")
    device = ("-s", serial, "shell")
    adb(*device, "setprop debug.hwui.renderer skiavk; settings put system peak_refresh_rate 120; "
                 "settings put system min_refresh_rate 120; am force-stop com.android.settings")
    launch = adb(*device, "am start -W -a android.settings.SETTINGS", timeout=25)
    if "Status: ok" not in launch:
        raise RuntimeError("Could not resume Settings on the primary display")
    for _ in range(20):
        graphics = adb(*device, "dumpsys gfxinfo com.android.settings")
        if "Pipeline=Skia (Vulkan)" in graphics and SETTINGS.search(adb(*device, "dumpsys activity activities")):
            break
        time.sleep(0.25)
    else:
        raise RuntimeError("Could not verify the Settings Vulkan renderer")
    if adb(*device, "getprop sys.boot_completed").strip() != "1":
        raise RuntimeError("Android restarted while opening the direct display")
    print(f"Settings is resumed with Skia Vulkan on {kernel}. sys.boot_completed=1", flush=True)
    if native_client:
        from native_viewer import show_native
        show_native(native_client, UUID(guest[1]), command)
    else:
        show_desktop(UUID(guest[1]), kernel, command, frame_log)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("stage", type=Path, help="A17 lab staging directory")
    parser.add_argument("--key", type=Path, required=True, help="Private ADB key for the A17 lab only")
    parser.add_argument("--seconds", type=int, default=120)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--direct-display", action="store_true", help="Open the native 120 Hz A17 lab display")
    parser.add_argument("--frame-log", type=Path, help="Log native window frame times and pixel checksums")
    mode.add_argument("--native-client", type=Path, help="Display the A17 guest in this preview build of WsaClient.exe")
    parser.add_argument("--magisk-apk", type=Path, help="Provision and verify the Magisk and GMS test profile")
    mode.add_argument("--scrcpy", type=Path, help="Show Settings using this scrcpy executable")
    args = parser.parse_args()
    if args.frame_log and not args.direct_display:
        parser.error("--frame-log requires --direct-display")
    scrcpy = args.scrcpy.resolve(strict=True) if args.scrcpy else None

    log = args.stage / "hcs-run.log"
    match = ADDRESS.search(log.read_text(encoding="utf-8"))
    if not match:
        parser.error("The lab has not opened an ADB tunnel")
    executable = shutil.which("adb")
    if not executable:
        parser.error("Android platform-tools adb is required on PATH")
    env = os.environ.copy()
    env.pop("ADB_SERVER_SOCKET", None)
    env["ADB_VENDOR_KEYS"] = str(args.key.resolve(strict=True))
    env["ANDROID_USER_HOME"] = str(args.key.resolve().parent)
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as reserve:
        reserve.bind(("127.0.0.1", 0))
        port = str(reserve.getsockname()[1])

    def adb(*command, timeout=5, binary=False):
        try:
            result = subprocess.run([executable, "-P", port, *command], capture_output=True,
                                    env=env, timeout=timeout)
            if binary:
                return result.stdout
            return (result.stdout + result.stderr).decode("utf-8", errors="replace").replace("\r\n", "\n")
        except subprocess.TimeoutExpired:
            return b"" if binary else "(timed out)"

    serial = match[1]
    try:
        kernel = verify(adb, serial, args.stage, args.seconds)
        if args.magisk_apk:
            device = ("-s", serial)
            if not adb(*device, "shell", "pm path com.topjohnwu.magisk").startswith("package:"):
                result = adb(*device, "install", "-r", str(args.magisk_apk.resolve(strict=True)), timeout=90)
                if "Success" not in result:
                    raise RuntimeError(f"Magisk app install failed: {result}")
            for package in ("com.google.android.gms", "com.android.vending", "com.topjohnwu.magisk"):
                result = adb(*device, "shell", "pm", "path", package).strip()
                if not result.startswith("package:"):
                    raise RuntimeError(f"Missing package {package}")
                print(f"{package} installed", flush=True)
            daemon = adb(*device, "shell", "pidof magiskd").strip()
            version = adb(*device, "shell", "/debug_ramdisk/magisk -v").strip()
            if not daemon.isdecimal() or "MAGISK" not in version:
                raise RuntimeError(f"Magisk daemon check failed: {daemon} {version}")
            print(f"Magisk daemon PID {daemon}, version {version}", flush=True)
        if args.direct_display or args.native_client:
            if args.native_client:
                session = args.stage / "client-session.json"
                tmp = session.with_suffix(".tmp")
                tmp.write_text(json.dumps(dict(serial=serial, port=port)), encoding="ascii")
                tmp.replace(session)
            show_primary_settings(adb, [executable, "-P", port, "-s", serial], serial, args.stage, kernel,
                                  args.frame_log, args.native_client)
        if scrcpy:
            mirror_env = {**env, "ADB": executable, "ADB_SERVER_SOCKET": f"tcp:localhost:{port}"}
            show_settings(adb, serial, args.stage, scrcpy, mirror_env, kernel)
    finally:
        if args.native_client:
            (args.stage / "client-session.json").unlink(missing_ok=True)
            console = args.stage / "console.log"
            offset = console.stat().st_size if console.exists() else 0
            adb("-s", serial, "shell", "sync; reboot -p", timeout=8)
            for _ in range(30):
                if console.exists():
                    with console.open("rb") as stream:
                        stream.seek(offset)
                        if b"powerctl_shutdown_time_ms" in stream.read():
                            break
                time.sleep(.5)
        adb("disconnect", serial)
        adb("kill-server")


if __name__ == "__main__":
    main()
