"""Double-buffered, native-resolution frames shared by one A17 host and its desktop viewer."""
import ctypes as c
import mmap
import struct
import threading

from guest_channels import fields, read_fields

WIDTH, HEIGHT = 960, 540
FRAME_BYTES = WIDTH * HEIGHT * 4
HEADER = 64
LENGTH = HEADER + FRAME_BYTES * 2
MAGIC = b"OWSADSP1"


def mapping_name(vm_id):
    return "Local\\OpenWsa-A17-display-" + str(vm_id)


class Layer(c.Structure):
    _fields_ = [(name, c.c_uint64) for name in ("texture", "fence", "value")] + [
        (name, c.c_int32) for name in ("left", "top", "right", "bottom")] + [
        (name, c.c_float) for name in ("sx", "sy", "ex", "ey")]


def layers_for_display(present):
    for tag, data in read_fields(present):
        if tag not in (2, 4) or not isinstance(data, (bytes, bytearray)):
            continue
        layer = fields(data)
        resource = fields(fields(layer.get(1, b"")).get(3, b""))
        if not resource.get(1):
            continue
        rect = fields(layer.get(3, b""))
        crop = fields(layer.get(4, b""))
        yield Layer(resource[1], resource.get(2, 0), resource.get(3, 0),
                    *(c.c_int32(rect.get(i, v)).value for i, v in zip(range(3, 7), (0, 0, WIDTH, HEIGHT))),
                    *(struct.unpack("<f", crop[i])[0] if i in crop else 0 for i in range(3, 7)))


class DesktopPublisher:
    def __init__(self, dll, vm_id):
        self.capture = dll.LabGpuCaptureFrame
        self.capture.argtypes = [c.POINTER(Layer), c.c_uint, c.c_void_p]
        self.capture.restype = c.c_int
        self.mapping = mmap.mmap(-1, LENGTH, tagname=mapping_name(vm_id))
        self.mapping[:8] = MAGIC
        self.buffer = c.addressof(c.c_char.from_buffer(self.mapping, HEADER))
        self.sequence = 0
        self.lock = threading.Lock()
        self.closed = False

    def present(self, payload):
        layers = list(layers_for_display(payload))
        if not layers:
            return
        with self.lock:
            if self.closed:
                return
            sequence = (self.sequence + 1) & 0xffffffff
            output = self.buffer + (sequence & 1) * FRAME_BYTES
            if self.capture((Layer * len(layers))(*layers), len(layers), output):
                self.sequence = sequence
                # Aligned 32-bit release on the x86_64 Windows lab host.
                struct.pack_into("<I", self.mapping, 8, sequence)

    def close(self):
        with self.lock:
            self.closed = True
            self.mapping[:8] = bytes(8)
            self.mapping.close()
