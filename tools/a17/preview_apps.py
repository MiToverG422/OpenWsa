"""Query or launch apps on the A17 preview instance associated with this package."""
import argparse
import json
from pathlib import Path
import re
import subprocess
import sys

COMPONENT = re.compile(r"^[\w.]+/[\w.$]+$", re.ASCII)
NAMES = {"com.android.settings": "设置", "com.google.android.documentsui": "文件",
         "com.android.vending": "Google Play 商店", "com.topjohnwu.magisk": "Magisk",
         "com.android.calendar": "日历", "com.android.camera2": "相机", "com.android.deskclock": "时钟",
         "com.google.android.apps.docs": "Google 云端硬盘", "com.google.android.apps.messaging": "信息",
         "com.google.android.apps.photos": "Google 相册", "com.google.android.apps.youtube.music": "YouTube Music",
         "com.google.android.contacts": "通讯录", "com.google.android.dialer": "电话",
         "com.google.android.videos": "Google TV", "com.google.android.googlequicksearchbox": "Google",
         "com.android.chrome": "Chrome", "com.google.android.youtube": "YouTube",
         "com.google.android.gm": "Gmail", "com.google.android.apps.maps": "Google 地图"}


def query(component):
    config = json.loads(Path(__file__).with_name("preview.json").read_text(encoding="utf-8-sig"))
    stage = Path(config["stage"])
    log = (stage / "hcs-run.log").read_text(encoding="utf-8")
    match = re.search(r"^ADB loopback (127\.0\.0\.1:\d+)$", log, re.M)
    if not match:
        raise ValueError("No guest endpoint")
    serial = match[1]
    session = json.loads((stage / "client-session.json").read_text(encoding="ascii"))
    if session["serial"] != serial or not 0 < int(session["port"]) <= 65535:
        raise ValueError("Session expired")
    port = str(session["port"])

    def adb(*args, timeout=8):
        return subprocess.check_output(["adb", "-P", port, *args], timeout=timeout,
                                       stderr=subprocess.DEVNULL, encoding="utf-8", errors="replace")
    def shell(command):
        return adb("-s", serial, "shell", command, timeout=20).strip()

    if shell("getprop ro.build.version.release; getprop sys.boot_completed").split() != ["17", "1"]:
        raise ValueError("Guest is offline or starting")
    components = sorted({line.strip() for line in shell(
        "cmd package query-activities --components --user 0 -a android.intent.action.MAIN "
        "-c android.intent.category.LAUNCHER").splitlines() if COMPONENT.fullmatch(line.strip())})
    if component:
        if component not in components:
            raise ValueError("Activity unavailable")
        # Package manager output can contain a literal dollar sign in class names.
        if "Status: ok" not in shell("am start -W --user 0 -n '" + component + "'"):
            raise ValueError("App launch failed")
        return {}
    script = "\n".join("echo " + p + "; dumpsys package " + p +
                       " | grep -m1 'versionName='" for p in sorted({c.split('/')[0] for c in components}))
    versions = dict(re.findall(r"^([\w.]+)\r?\n\s*versionName=([^\r\n]+)", shell(script), re.M)) if script else {}
    apps = []
    for c in components:
        pkg = c.split("/")[0]
        apps.append(dict(name=NAMES.get(pkg, pkg), version=versions.get(pkg, ""), component=c))
    primary = ["设置", "文件", "Google Play 商店", "Magisk"]
    apps.sort(key=lambda a: (primary.index(a["name"]) if a["name"] in primary else len(primary), a["name"]))
    return dict(kernel=shell("uname -r"), apps=apps)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("component", nargs="?")
    args = parser.parse_args()
    try:
        print(json.dumps(query(args.component), ensure_ascii=True))
    except (OSError, ValueError, subprocess.SubprocessError):
        sys.exit(1)
