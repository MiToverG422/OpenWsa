"""Connect a native WsaClient preview window to the isolated guest's ADB input channel."""
import re
import subprocess
from desktop_viewer import AndroidInput

EVENT = re.compile(r"(DOWN|MOVE|UP|WHEEL|BACK|READY) (-?\d+) (-?\d+) (-?\d+)")


def show_native(client, vm_id, adb):
    controls = AndroidInput(adb)
    process = None
    ready = False
    try:
        process = subprocess.Popen([str(client), "--a17-display", str(vm_id)], stdout=subprocess.PIPE,
                                   text=True, encoding="ascii")
        for message in process.stdout:
            event = EVENT.fullmatch(message.strip())
            if not event:
                continue
            kind = event[1]
            x = max(0, min(959, int(event[2])))
            y = max(0, min(539, int(event[3])))
            if kind == "READY":
                ready = True
                print(f"WsaClient presented the 960x540 Android primary display (PID {process.pid}).", flush=True)
            elif kind == "BACK":
                controls.send("keyevent BACK")
            elif kind == "WHEEL":
                controls.send(f"mouse scroll {x} {y} --axis VSCROLL,{int(event[4])/120:g}")
            else:
                controls.send(f"touchscreen motionevent {kind} {x} {y}", move=kind == "MOVE")
        if process.wait() or not ready:
            raise RuntimeError(f"WsaClient display failed (exit {process.returncode}, presented={ready})")
    finally:
        controls.close()
        if process is not None:
            if process.poll() is None:
                process.terminate()
                process.wait()
            process.stdout.close()
