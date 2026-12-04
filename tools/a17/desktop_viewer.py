"""Display the A17 primary screen without an Android video encoder."""
import ctypes as c
from ctypes import wintypes as w
import mmap
import struct
import subprocess
import threading
import time
import tkinter as tk
import zlib

from direct_frames import WIDTH, HEIGHT, FRAME_BYTES, HEADER, LENGTH, MAGIC, mapping_name


class AndroidInput:
    """Keep one shell and coalesce pointer motion while the previous event is in flight."""
    def __init__(self, command):
        self.process = subprocess.Popen([*command, "shell", "-T"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                        stderr=subprocess.DEVNULL, creationflags=subprocess.CREATE_NO_WINDOW)
        self.condition = threading.Condition()
        self.events = []
        self.closed = False
        self.worker = threading.Thread(target=self.dispatch, daemon=True)
        self.worker.start()

    def send(self, command, move=False):
        with self.condition:
            if self.closed:
                return
            if move and self.events and self.events[-1][1]:
                self.events[-1] = (command, True)
            else:
                self.events.append((command, move))
            self.condition.notify()

    def dispatch(self):
        try:
            while True:
                with self.condition:
                    self.condition.wait_for(lambda: self.events or self.closed)
                    if self.closed:
                        return
                    command, _ = self.events.pop(0)
                self.process.stdin.write(("cmd input " + command + " >/dev/null; echo OK\n").encode("ascii"))
                self.process.stdin.flush()
                if not self.process.stdout.readline():
                    return
        except (ValueError, OSError):
            return

    def close(self):
        with self.condition:
            self.closed = True
            self.condition.notify_all()
        self.process.terminate()
        self.process.wait()
        self.worker.join(timeout=2)
        self.process.stdin.close()
        self.process.stdout.close()


def show_desktop(vm_id, kernel, command, frame_log=None):
    user = c.windll.user32
    user.GetDC.argtypes = [w.HWND]
    user.GetDC.restype = w.HDC
    user.ReleaseDC.argtypes = [w.HWND, w.HDC]
    draw = c.windll.gdi32.SetDIBitsToDevice
    draw.argtypes = [w.HDC, c.c_int, c.c_int, w.DWORD, w.DWORD, c.c_int, c.c_int,
                     w.UINT, w.UINT, c.c_void_p, c.c_void_p, w.UINT]
    # One Android pixel per client pixel even on a scaled Windows desktop.
    user.SetProcessDPIAware()
    with mmap.mmap(-1, LENGTH, tagname=mapping_name(vm_id), access=mmap.ACCESS_READ) as frames:
        if frames[:8] != MAGIC:
            raise RuntimeError("Start this A17 test VM with --direct-display and the updated GPU DLL")
        window = tk.Tk()
        window.title(f"OpenWsa A17 Settings ({kernel}, direct display)")
        window.resizable(False, False)
        surface = tk.Canvas(window, width=WIDTH, height=HEIGHT, highlightthickness=0, bg="black")
        surface.pack()
        window.update_idletasks()
        hwnd = surface.winfo_id()
        info = struct.pack("<IiiHHIIiiII", 40, WIDTH, -HEIGHT, 1, 32, 0, FRAME_BYTES, 0, 0, 0, 0)
        controls = AndroidInput(command)
        last = 0
        dragging = False
        repaint = True
        log = frame_log.open("w", encoding="ascii", buffering=1) if frame_log else None

        def paint():
            nonlocal last, repaint
            if controls.process.poll() is not None or frames[:8] != MAGIC:
                window.destroy()
                return
            sequence, = struct.unpack_from("<I", frames, 8)
            if sequence and (sequence != last or repaint):
                start = HEADER + (sequence & 1) * FRAME_BYTES
                pixels = frames[start:start + FRAME_BYTES]
                if struct.unpack_from("<I", frames, 8)[0] == sequence:
                    dc = user.GetDC(hwnd)
                    try:
                        drawn = draw(dc, 0, 0, WIDTH, HEIGHT, 0, 0, 0, HEIGHT, pixels, info, 0)
                    finally:
                        user.ReleaseDC(hwnd, dc)
                    if drawn:
                        if not last:
                            print(f"Presented the first {WIDTH}x{HEIGHT} primary display frame.", flush=True)
                        if log and last != sequence:
                            log.write(f"{sequence}\t{time.perf_counter():.6f}\t{zlib.crc32(pixels)}\n")
                        last, repaint = sequence, False
            window.after(2, paint)

        def expose(_):
            nonlocal repaint
            repaint = True

        def touch(event, action):
            nonlocal dragging
            if action == "DOWN":
                dragging = True
            elif not dragging:
                return
            x, y = max(0, min(WIDTH-1, event.x)), max(0, min(HEIGHT-1, event.y))
            controls.send(f"touchscreen motionevent {action} {x} {y}", move=action == "MOVE")
            if action == "UP":
                dragging = False

        surface.bind("<Expose>", expose)
        surface.bind("<ButtonPress-1>", lambda e: touch(e, "DOWN"))
        surface.bind("<B1-Motion>", lambda e: touch(e, "MOVE"))
        surface.bind("<ButtonRelease-1>", lambda e: touch(e, "UP"))
        surface.bind("<MouseWheel>", lambda e: controls.send(f"mouse scroll {e.x} {e.y} --axis VSCROLL,{e.delta/120:g}"))
        for key in ("Escape", "BackSpace"):
            window.bind(f"<{key}>", lambda _: controls.send("keyevent BACK"))
        c.windll.winmm.timeBeginPeriod(1)
        try:
            paint()
            window.mainloop()
        finally:
            c.windll.winmm.timeEndPeriod(1)
            controls.close()
            if log:
                log.close()
