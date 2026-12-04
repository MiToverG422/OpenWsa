"""Check the running A17 OpenWsa guest and its native bridge from the Windows session."""
import argparse
import json
import os
from pathlib import Path
import shutil
import socket
import subprocess
import time


SERIAL = "127.0.0.1:58726"


def bridge(command):
    with socket.create_connection(("127.0.0.1", 58730), timeout=15) as conn:
        conn.sendall(command.encode("ascii") + b"\n")
        with conn.makefile("rb") as reader:
            line = reader.readline(8 * 1024 * 1024)
        if not line.endswith(b"\n"):
            raise RuntimeError(f"Incomplete native bridge reply to {command}")
        return line.decode("utf-8").strip()


def check_windows(tasks):
    import ctypes
    from ctypes import wintypes
    if os.name != "nt":
        raise RuntimeError("Windows is required to inspect native task windows")
    packages = ("com.android.settings", "com.google.android.documentsui")
    targets = {t["packageName"]: t for t in tasks if t["visible"] and t["packageName"] in packages}
    if len(targets) != len(packages) or len({t["displayId"] for t in targets.values() if t["displayId"] > 0}) != 2:
        raise RuntimeError("Settings and Files must each have a visible task on a dedicated Android display")
    user32 = ctypes.WinDLL("user32")
    dwm = ctypes.WinDLL("dwmapi")
    titles = {}
    callback = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)

    @callback
    def visit(hwnd, _):
        handle = wintypes.HWND(hwnd)
        name = ctypes.create_unicode_buffer(256)
        user32.GetClassNameW(handle, name, len(name))
        if name.value == "OpenWsaA17TaskWindowClass" and user32.IsWindowVisible(handle) and not user32.IsIconic(handle):
            cloaked = wintypes.DWORD()
            if dwm.DwmGetWindowAttribute(handle, 14, ctypes.byref(cloaked), ctypes.sizeof(cloaked)) == 0 and not cloaked.value:
                user32.GetWindowTextW(handle, name, len(name))
                titles.setdefault(name.value, []).append(hwnd)
        return True

    if not user32.EnumWindows(visit, 0):
        raise ctypes.WinError()
    for package in packages:
        task = targets[package]
        matches = titles.get(task["title"], [])
        if len(matches) != 1:
            raise RuntimeError(f"Expected one visible native window for {task['title']}, found {len(matches)}")
        print(f"{package}: task {task['taskId']}, display {task['displayId']}, HWND 0x{matches[0]:x}")


def verify(adb, port, key, seconds, windows):
    env = os.environ.copy()
    env.pop("ADB_SERVER_SOCKET", None)
    env["ADB_VENDOR_KEYS"] = str(key)
    env["ANDROID_USER_HOME"] = str(key.parent)

    def run(*args, timeout=15):
        result = subprocess.run([adb, "-P", str(port), *args], env=env, capture_output=True,
                                encoding="utf-8", errors="replace", timeout=timeout)
        if result.returncode:
            raise RuntimeError((result.stderr or result.stdout).strip())
        return result.stdout.strip()

    def shell(*args):
        return run("-s", SERIAL, "shell", *args)

    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        try:
            run("connect", SERIAL, timeout=5)
            if shell("getprop", "sys.boot_completed") == "1":
                break
        except (RuntimeError, subprocess.TimeoutExpired):
            pass
        time.sleep(2)
    else:
        raise RuntimeError(f"{SERIAL} did not report sys.boot_completed=1 in {seconds}s")

    release = shell("getprop", "ro.system.build.version.release")
    print(f"Android {release}, {shell('getprop', 'ro.build.id')}, Linux {shell('uname', '-r')}", flush=True)
    if release != "17" or shell("getenforce") != "Enforcing":
        raise RuntimeError("Expected the enforcing Android 17 guest")
    for pkg in ("com.google.android.gms", "com.android.vending", "com.topjohnwu.magisk"):
        path = shell("pm", "path", pkg)
        if not path.startswith("package:"):
            raise RuntimeError(f"Missing {pkg}")
        print(f"{pkg} installed", flush=True)
    daemon = shell("pidof", "magiskd")
    if not daemon:
        raise RuntimeError("Magisk daemon is unavailable")
    pid = shell("pidof", "system_server")
    if not pid or bridge("PING") != "PONG":
        raise RuntimeError("OpenWsa system_server bridge is unavailable")

    def rows(command, prefix):
        line = bridge(command)
        if not line.startswith(prefix):
            raise RuntimeError(f"{command} returned {line[:120]}")
        return json.loads(line[len(prefix):])

    apps = rows("APPS NOICON", "APPS_JSON ")
    if "com.android.settings" not in {row["pkg"] for row in apps}:
        raise RuntimeError("Guest application list does not contain Settings")
    tasks = rows("TASKS", "TASKS ")
    print(f"{len(apps)} launcher apps; native task snapshot: {tasks}", flush=True)
    if windows:
        check_windows(tasks)
    if shell("pidof", "system_server") != pid or shell("getprop", "sys.boot_completed") != "1":
        raise RuntimeError("The guest restarted during verification")
    print(f"sys.boot_completed=1, system_server={pid}, magiskd={daemon}, SELinux Enforcing")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--key", type=Path, required=True, help="Dedicated A17 lab ADB key")
    parser.add_argument("--seconds", type=int, default=240)
    parser.add_argument("--windows", action="store_true", help="Check that Settings and Files each have a visible Windows task window")
    args = parser.parse_args()
    adb_path = shutil.which("adb")
    if not adb_path:
        parser.error("adb must be on PATH")
    # Use a separate ADB server so attached phones and the A15 session stay independent.
    with socket.socket() as reserve:
        reserve.bind(("127.0.0.1", 0))
        private_port = reserve.getsockname()[1]
    try:
        verify(adb_path, private_port, args.key.resolve(strict=True), args.seconds, args.windows)
    finally:
        subprocess.run([adb_path, "-P", str(private_port), "kill-server"], capture_output=True, timeout=6)
