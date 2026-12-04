"""Launch one isolated A17 preview from the adjacent OpenWsa package."""
import ctypes as c
from ctypes import wintypes as w
import json
import re
from pathlib import Path
import subprocess
import sys
import time
import uuid


def main():
    tools = Path(__file__).resolve().parent
    config = json.loads((tools / "preview.json").read_text(encoding="utf-8-sig"))
    stage = Path(config["stage"]).resolve(strict=True)
    lab = stage.parent
    runtime = Path(sys.executable).with_name("python.exe")
    native = tools.parents[1] / "WsaClient" / "WsaClient.exe"
    gpu = Path(config["gpu"]).resolve(strict=True)
    key = Path(config["key"]).resolve(strict=True)
    apk = Path(config["magisk_apk"]).resolve(strict=True)
    if not gpu.is_relative_to(lab) or not native.is_file():
        raise ValueError("Missing preview client or isolated GPU runtime")
    k = c.WinDLL("kernel32", use_last_error=True)
    k.CreateMutexW.argtypes = [c.c_void_p,w.BOOL,w.LPCWSTR]
    k.CreateMutexW.restype = w.HANDLE
    k.CloseHandle.argtypes = [w.HANDLE]
    k.CreateEventW.argtypes = [c.c_void_p,w.BOOL,w.BOOL,w.LPCWSTR]
    k.CreateEventW.restype = w.HANDLE
    k.SetEvent.argtypes = [w.HANDLE]
    k.WaitForSingleObject.argtypes = [w.HANDLE,w.DWORD]
    mutex = k.CreateMutexW(None,False,"Local\\OpenWsaA17PreviewLaunch")
    if not mutex:
        raise c.WinError(c.get_last_error())
    if c.get_last_error() == 183:
        c.windll.user32.FindWindowW.argtypes = [w.LPCWSTR, w.LPCWSTR]
        c.windll.user32.FindWindowW.restype = w.HWND
        c.windll.user32.ShowWindow.argtypes = [w.HWND, c.c_int]
        c.windll.user32.SetForegroundWindow.argtypes = [w.HWND]
        window = c.windll.user32.FindWindowW("OpenWsaA17PreviewWindow", None)
        if window:
            c.windll.user32.ShowWindow(window,9)
            c.windll.user32.SetForegroundWindow(window)
        k.CloseHandle(mutex)
        return
    event_name = "Local\\OpenWsaA17Stop-" + str(uuid.uuid4())
    event = k.CreateEventW(None,True,False,event_name)
    if not event:
        k.CloseHandle(mutex)
        raise c.WinError(c.get_last_error())
    host = None
    try:
        # The previous log can describe a terminated VM. Only accept the new host's log.
        log = stage / "hcs-run.log"
        vm = re.compile(r"^Creating isolated HCS VM ([0-9a-f-]{36})$", re.MULTILINE)
        previous = vm.findall(log.read_text(errors="replace")) if log.exists() else []
        class ShellInfo(c.Structure):
            _fields_ = [("cbSize",w.DWORD),("fMask",w.ULONG),("hwnd",w.HWND),
                        ("verb",w.LPCWSTR),("file",w.LPCWSTR),("params",w.LPCWSTR),
                        ("directory",w.LPCWSTR),("show",c.c_int),("instance",w.HINSTANCE),
                        ("idList",c.c_void_p),("className",w.LPCWSTR),("key",w.HKEY),
                        ("hotKey",w.DWORD),("icon",w.HANDLE),("process",w.HANDLE)]
        args = ["-B",str(tools/"boot_hcs.py"),str(stage),"--lab-root",str(lab),"--gpu",str(gpu),
                "--adb","--save-log","--direct-display","--network","--stop-event",event_name]
        info = ShellInfo()
        info.cbSize, info.fMask, info.show = c.sizeof(info), 0x40, 0
        info.verb, info.file, info.params = "runas", str(runtime), subprocess.list2cmdline(args)
        if not c.windll.shell32.ShellExecuteExW(c.byref(info)):
            raise c.WinError()
        host = info.process
        for _ in range(240):
            if k.WaitForSingleObject(host,0)==0:
                raise RuntimeError("The A17 host exited during startup. See hcs-run.log")
            current = log.read_text(errors="replace") if log.exists() else ""
            if vm.findall(current) and vm.findall(current) != previous and "ADB loopback " in current:
                break
            time.sleep(.25)
        else:
            raise RuntimeError("The A17 host did not publish its ADB endpoint")
        args = [str(runtime),"-B",str(tools/"verify_gsi_boot.py"),str(stage),"--key",str(key),
                "--seconds","180","--native-client",str(native),"--magisk-apk",str(apk)]
        with (stage/"client-verification.log").open("wb") as output:
            result = subprocess.run(args,stdout=output,stderr=subprocess.STDOUT,creationflags=subprocess.CREATE_NO_WINDOW)
        if result.returncode:
            raise RuntimeError(f"A17 verification failed. See {stage / 'client-verification.log'}")
    finally:
        k.SetEvent(event)
        if host:
            k.WaitForSingleObject(host,45000)
            k.CloseHandle(host)
        k.CloseHandle(event)
        k.CloseHandle(mutex)


if __name__ == "__main__":
    try:
        main()
    except Exception as error:
        c.windll.user32.MessageBoxW(None,str(error),"OpenWsa A17 preview",0x10)
        raise
