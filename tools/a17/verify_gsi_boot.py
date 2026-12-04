#!/usr/bin/env python3
"""Verify the isolated GSI over its loopback ADB tunnel."""

import argparse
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
        print("Guest kernel " + adb(*device, "shell", "uname", "-r").strip(), flush=True)
        print(adb(*device, "shell", "getprop ro.build.version.sdk_full; getprop ro.build.id; getenforce").strip(),
              flush=True)
        print(adb(*device, "shell", "ls /dev/dri/renderD*").strip(), flush=True)
        renderer = re.search(r"^GLES: .*", display, flags=re.MULTILINE)
        if renderer:
            print(renderer[0], flush=True)
    finally:
        contents = adb(*device, "logcat", "-b", "all", "-d", timeout=12)
        (stage / "adb-logcat.txt").write_text(contents, encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("stage", type=Path, help="A17 lab staging directory")
    parser.add_argument("--key", type=Path, required=True, help="Private ADB key for the A17 lab only")
    parser.add_argument("--seconds", type=int, default=120)
    args = parser.parse_args()

    log = args.stage / "hcs-run.log"
    match = ADDRESS.search(log.read_text(encoding="utf-8"))
    if not match:
        parser.error("The lab has not opened an ADB tunnel")
    executable = shutil.which("adb")
    if not executable:
        parser.error("Android platform-tools adb is required on PATH")
    env = os.environ.copy()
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
        verify(adb, serial, args.stage, args.seconds)
    finally:
        adb("disconnect", serial)
        adb("kill-server")


if __name__ == "__main__":
    main()
