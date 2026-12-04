import argparse
import contextlib
import ctypes as c
from ctypes import wintypes as w
import json
import os
from pathlib import Path
import select
import socket
import socketserver
import sys
import threading
import time
import uuid

from guest_channels import RCM_SERVICE, receive, serve_rcm

PARTS = {0: "system", 1: "vendor", 4: "userdata", 5: "metadata", 6: "boot", 7: "misc"}
ADB_SERVICE = "000015b3-facb-11e6-bd58-64006a7986d3"
GPU_CLASS = "a6727475-2a07-4acc-9fa6-58347fdf7a37"
SHARED_MEM_CLASS = "872270e1-a899-4af6-b454-7193634435ad"
GSK_SERVICES = ("000057c5-facb-11e6-bd58-64006a7986d3", "000057c6-facb-11e6-bd58-64006a7986d3")


def bind(library, name, result, *parameters):
    function = getattr(library, name)
    function.restype = result
    function.argtypes = parameters
    return function


kernel32 = c.WinDLL("kernel32", use_last_error=True)
core = c.WinDLL("computecore", use_last_error=True)
advapi = c.WinDLL("advapi32", use_last_error=True)
pvoid = c.c_void_p
pstr = w.LPCWSTR
handle = w.HANDLE
local_free = bind(kernel32, "LocalFree", pvoid, pvoid)
close_handle = bind(kernel32, "CloseHandle", w.BOOL, handle)
connect_pipe = bind(kernel32, "ConnectNamedPipe", w.BOOL, handle, pvoid)
read_file = bind(kernel32, "ReadFile", w.BOOL, handle, pvoid, w.DWORD, c.POINTER(w.DWORD), pvoid)
create_pipe = bind(kernel32, "CreateNamedPipeW", handle, pstr, w.DWORD, w.DWORD, w.DWORD,
                   w.DWORD, w.DWORD, w.DWORD, pvoid)
to_descriptor = bind(advapi, "ConvertStringSecurityDescriptorToSecurityDescriptorW", w.BOOL,
                     pstr, w.DWORD, c.POINTER(pvoid), pvoid)

hcs_new_operation = bind(core, "HcsCreateOperation", handle, pvoid, pvoid)
hcs_close_operation = bind(core, "HcsCloseOperation", None, handle)
hcs_wait = bind(core, "HcsWaitForOperationResult", c.c_long, handle, w.DWORD, c.POINTER(pvoid))
hcs_grant = bind(core, "HcsGrantVmAccess", c.c_long, pstr, pstr)
hcs_revoke = bind(core, "HcsRevokeVmAccess", c.c_long, pstr, pstr)
hcs_create = bind(core, "HcsCreateComputeSystem", c.c_long, pstr, pstr, handle, pvoid, c.POINTER(handle))
hcs_start = bind(core, "HcsStartComputeSystem", c.c_long, handle, handle, pstr)
hcs_modify = bind(core, "HcsModifyComputeSystem", c.c_long, handle, handle, pstr, handle)
hcs_terminate = bind(core, "HcsTerminateComputeSystem", c.c_long, handle, handle, pstr)
hcs_close = bind(core, "HcsCloseComputeSystem", None, handle)


class SecurityAttributes(c.Structure):
    _fields_ = [("length", w.DWORD), ("descriptor", pvoid), ("inherit_handle", w.BOOL)]


def verify(result, action, detail=""):
    if result < 0:
        raise OSError(f"{action}: 0x{result & 0xFFFFFFFF:08X} {detail}".strip())


def perform(action, start):
    op = hcs_new_operation(None, None)
    if not op:
        raise OSError("Failed to create HCS operation")
    result_doc = pvoid()
    try:
        verify(start(op), action)
        result = hcs_wait(op, 25000, c.byref(result_doc))
        verify(result, action, c.wstring_at(result_doc) if result_doc else "")
    finally:
        if result_doc:
            local_free(result_doc)
        hcs_close_operation(op)


def open_console_pipe(name):
    descriptor = pvoid()
    if not to_descriptor("D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;AU)(A;;GA;;;S-1-5-83-0)",
                         1, c.byref(descriptor), None):
        raise c.WinError(c.get_last_error())
    try:
        security = SecurityAttributes(c.sizeof(SecurityAttributes), descriptor, False)
        pipe = create_pipe(name, 3, 8, 1, 65536, 65536, 0, c.byref(security))
        if pipe == pvoid(-1).value:
            raise c.WinError(c.get_last_error())
        return pipe
    finally:
        local_free(descriptor)


def read_console(pipe, log):
    with log.open("wb", buffering=0) as file:
        if not connect_pipe(pipe, None) and c.get_last_error() != 535:
            return
        print("Virtio serial pipe connected", flush=True)
        buffer = c.create_string_buffer(4096)
        count = w.DWORD()
        while read_file(pipe, buffer, len(buffer), c.byref(count), None) and count.value:
            file.write(buffer.raw[:count.value])


class AdbTunnel(socketserver.ThreadingTCPServer):
    daemon_threads = True


class HvSocketServer(socketserver.ThreadingTCPServer):
    address_family = socket.AF_HYPERV

    def __init__(self, address, request_handler):
        socketserver.BaseServer.__init__(self, address, request_handler)
        self.socket = socket.socket(self.address_family, self.socket_type, socket.HV_PROTOCOL_RAW)
        try:
            self.socket.bind(address)
            self.server_activate()
        except BaseException:
            self.server_close()
            raise


def start_hv_service(vm_id, service, handler):
    class Handler(socketserver.BaseRequestHandler):
        def handle(self):
            handler(self.request)

    server = HvSocketServer((vm_id, service), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server


class LabGpu:
    def __init__(self, path, stage, vm_id, direct_display):
        os.environ["WSA_PACKAGE_ROOT"] = str(path.parent)
        os.environ["TEMP"] = str(stage)
        os.environ["TMP"] = str(stage)
        dll = c.WinDLL(str(path))
        self.start = bind(dll, "LabGpuStart", c.c_long)
        self.attach = bind(dll, "LabGpuAttach", c.c_long, handle, pvoid, pstr, pvoid, pvoid)
        self.open_gsk = bind(dll, "LabGpuOpenGsk", c.c_int)
        self.process_gsk = bind(dll, "LabGpuProcessGsk", None, c.c_int, pvoid, w.DWORD)
        self.close_gsk = bind(dll, "LabGpuCloseGsk", None, c.c_int)
        self.release_texture = bind(dll, "LabGpuReleaseTexture", None, c.c_uint64)
        self.desktop = None
        if direct_display:
            from direct_frames import DesktopPublisher
            self.desktop = DesktopPublisher(dll, vm_id)
        self.stop = bind(dll, "LabGpuStop", None)
        self.stopping = threading.Event()
        self.shared_mem = stage / "shared_mem"
        self.shared_mem.mkdir(exist_ok=True)
        if self.shared_mem.resolve() != self.shared_mem:
            raise ValueError("The A17 shared_mem backing directory must not be linked")

    def connect(self, vm, vm_id):
        guid = c.create_string_buffer(uuid.UUID(vm_id).bytes_le)
        gpu_instance = c.create_string_buffer(16)
        fs_instance = c.create_string_buffer(16)
        verify(self.attach(vm, guid, str(self.shared_mem), gpu_instance, fs_instance), "Registering graphics devices with HDV")
        for name, class_id, instance in (("Virtio GPU", GPU_CLASS, gpu_instance),
                                         ("VirtioFS shared_mem", SHARED_MEM_CLASS, fs_instance)):
            instance_id = str(uuid.UUID(bytes_le=instance.raw))
            request = {"ResourcePath": f"VirtualMachine/Devices/FlexibleIov/{instance_id}",
                       "RequestType": "Add", "Settings": {"EmulatorId": class_id, "HostingModel": "External"}}
            perform(f"Attaching {name} Flexible I/O", lambda op: hcs_modify(vm, op, json.dumps(request), None))
            print(f"Attached {name} {instance_id} through public HDV", flush=True)

    def serve_gsk(self, request):
        channel = self.open_gsk()
        if channel < 0:
            return
        print(f"GSK connected to renderer channel {channel}", flush=True)
        request.settimeout(1)
        try:
            while not self.stopping.is_set():
                packet = receive(request, 48, self.stopping)
                buffer = (c.c_ubyte * len(packet)).from_buffer(packet)
                self.process_gsk(channel, buffer, len(packet))
                request.sendall(packet)
        except (EOFError, OSError):
            return
        finally:
            self.close_gsk(channel)

def start_adb_tunnel(vm_id):
    class TunnelHandler(socketserver.BaseRequestHandler):
        def handle(self):
            with socket.socket(socket.AF_HYPERV, socket.SOCK_STREAM, socket.HV_PROTOCOL_RAW) as guest:
                try:
                    guest.settimeout(2)
                    guest.connect((vm_id, ADB_SERVICE))
                    guest.settimeout(None)
                    opposite = {self.request: guest, guest: self.request}
                    while True:
                        ready, _, _ = select.select(tuple(opposite), (), ())
                        for source in ready:
                            data = source.recv(65536)
                            if not data:
                                return
                            opposite[source].sendall(data)
                except OSError:
                    return

    server = AdbTunnel(("127.0.0.1", 0), TunnelHandler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    print(f"ADB loopback {server.server_address[0]}:{server.server_address[1]}", flush=True)
    return server


def boot(stage, seconds, adb, gpu_path, direct_display=False, stop_event=None, network=False):
    kernel = stage / "kernel"
    initrd = stage / "initrd.img"
    disks = {lun: stage / f"{name}.vhdx" for lun, name in PARTS.items()}
    files = [kernel, initrd, *disks.values()]
    for path in files:
        if not path.is_file() or path.resolve() != path or path.stat().st_nlink != 1:
            raise ValueError(f"Expected a separate staging file: {path}")

    vm_id = str(uuid.uuid4())
    pipe_name = rf"\\.\pipe\{{{uuid.uuid4()}}}"
    attachments = {
        str(lun): {"Type": "VirtualDisk", "Path": str(disk), "ReadOnly": lun in (0, 1, 6),
                   "SupportCompressedVolumes": True, "AlwaysAllowSparseFiles": True}
        for lun, disk in disks.items()
    }
    config = {
        "SchemaVersion": {"Major": 2, "Minor": 3},
        "Owner": "OpenWsaA17Lab",
        "ShouldTerminateOnLastHandleClosed": True,
        "VirtualMachine": {
            "StopOnReset": True,
            "Chipset": {"UseUtc": True, "LinuxKernelDirect": {
                "KernelFilePath": str(kernel), "InitRdPath": str(initrd),
                "KernelCmdLine": r"initrd=\initrd.img openwsa.gsi=1 console=hvc0 earlyprintk=hvc0 loglevel=7 panic=-1 "
                                 "printk.devkmsg=on androidboot.hardware=windows_x86_64 androidboot.fstab_suffix=2.windows "
                                 "androidboot.lcd_density=160 androidboot.verifiedbootstate=orange",
            }},
            "ComputeTopology": {"Memory": {"SizeInMB": 4096, "AllowOvercommit": True,
                                            "BackingPageSize": "Small", "HostingProcessNameSuffix": "OpenWsaA17Lab"},
                                "Processor": {"Count": 4}},
            "Devices": {"Scsi": {"0": {"Attachments": attachments}}, "VirtioSerial": {
                "Ports": {"0": {"NamedPipe": pipe_name, "Name": "hvc0", "ConsoleSupport": True}},
            }, "Battery": {}},
        },
    }
    if adb:
        services = [ADB_SERVICE]
    else:
        services = []
    if gpu_path:
        services.extend(GSK_SERVICES)
        services.append(RCM_SERVICE)
        config["VirtualMachine"]["ComputeTopology"]["Memory"].update({
            "HighMmioBaseInMB": 16384, "HighMmioGapInMB": 16384,
        })
    if services:
        allowed = "D:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FA;;;AU)"
        config["VirtualMachine"]["Devices"]["HvSocket"] = {"HvSocketConfig": {
            "DefaultBindSecurityDescriptor": allowed, "DefaultConnectSecurityDescriptor": allowed,
            "ServiceTable": {service: {"BindSecurityDescriptor": allowed, "ConnectSecurityDescriptor": allowed}
                             for service in services},
        }}
    remove_endpoint = None
    grants = []
    vm = handle()
    created = False
    tunnel = None
    gpu = None
    listeners = []
    pipe = open_console_pipe(pipe_name)
    reader = threading.Thread(target=read_console, args=(pipe, stage / "console.log"), daemon=True)
    reader.start()
    try:
        if network:
            from preview_network import create_endpoint
            endpoint, remove_endpoint = create_endpoint(vm_id)
            config["VirtualMachine"]["Devices"]["NetworkAdapters"] = {
                endpoint: {"EndpointId": endpoint, "InstanceId": endpoint}}
        print(f"Creating isolated HCS VM {vm_id}", flush=True)
        for path in files:
            verify(hcs_grant(vm_id, str(path)), f"Granting VM access to {path.name}")
            grants.append(path)
        perform("HcsCreateComputeSystem", lambda op: hcs_create(vm_id, json.dumps(config), op, None, c.byref(vm)))
        created = True
        if gpu_path:
            gpu = LabGpu(gpu_path, stage, vm_id, direct_display)
            verify(gpu.start(), "Starting D3D11 and gfxstream")
            print("Started D3D11 and gfxstream", flush=True)
            for service in GSK_SERVICES:
                listeners.append(start_hv_service(vm_id, service, gpu.serve_gsk))
            listeners.append(start_hv_service(vm_id, RCM_SERVICE,
                             lambda request: serve_rcm(request, vm_id, gpu.stopping, gpu.release_texture, gpu.desktop)))
        perform("HcsStartComputeSystem", lambda op: hcs_start(vm, op, None))
        print(f"Started isolated HCS VM {vm_id}", flush=True)
        if gpu:
            gpu.connect(vm, vm_id)
        if adb:
            tunnel = start_adb_tunnel(vm_id)
        if stop_event:
            open_event = bind(kernel32, "OpenEventW", handle, w.DWORD, w.BOOL, pstr)
            wait = bind(kernel32, "WaitForSingleObject", w.DWORD, handle, w.DWORD)
            event = open_event(0x00100000, False, stop_event)
            if not event:
                raise c.WinError(c.get_last_error())
            try:
                wait(event, 0xffffffff)
            finally:
                close_handle(event)
        else:
            time.sleep(seconds)
    finally:
        if tunnel:
            tunnel.shutdown()
            tunnel.server_close()
        if vm:
            try:
                if created:
                    perform("HcsTerminateComputeSystem", lambda op: hcs_terminate(vm, op, None))
            except OSError as error:
                print(error, file=sys.stderr, flush=True)
        if gpu:
            gpu.stopping.set()
        for listener in listeners:
            listener.shutdown()
            listener.server_close()
        if gpu:
            if gpu.desktop:
                gpu.desktop.close()
            gpu.stop()
        if vm:
            hcs_close(vm)
        close_handle(pipe)
        try:
            if remove_endpoint:
                remove_endpoint()
        finally:
            for path in grants:
                hcs_revoke(vm_id, str(path))


def main():
    parser = argparse.ArgumentParser(description="Boot an isolated OpenWsa Android 17 GSI with Hyper-V")
    parser.add_argument("stage", type=Path)
    parser.add_argument("--lab-root", required=True, type=Path, help="Directory containing the disposable A17 staging files")
    parser.add_argument("--seconds", type=int, default=240, choices=range(1, 3601), metavar="1-3600")
    parser.add_argument("--adb", action="store_true")
    parser.add_argument("--gpu", type=Path, help="Use the isolated Virtio GPU/gfxstream host DLL")
    parser.add_argument("--save-log", action="store_true")
    parser.add_argument("--direct-display", action="store_true", help="Publish 120 Hz primary display frames for the native lab viewer")
    parser.add_argument("--stop-event", help="Wait for the preview launcher to close its window")
    parser.add_argument("--network", action="store_true", help="Attach a dedicated Default Switch endpoint")
    arguments = parser.parse_args()
    if arguments.direct_display and not (arguments.gpu and arguments.adb):
        parser.error("--direct-display requires --gpu and --adb")
    stage = arguments.stage.resolve(strict=True)
    lab = arguments.lab_root.resolve(strict=True)
    if not stage.is_relative_to(lab) or stage == lab:
        parser.error("Use a separate staging directory under the A17 workspace")
    gpu = arguments.gpu.resolve(strict=True) if arguments.gpu else None
    if gpu and not gpu.is_relative_to(lab):
        parser.error("Use a GPU DLL built in the A17 workspace")
    if arguments.save_log:
        with (stage / "hcs-run.log").open("w", encoding="utf-8") as log:
            with contextlib.redirect_stdout(log), contextlib.redirect_stderr(log):
                try:
                    boot(stage, arguments.seconds, arguments.adb, gpu, arguments.direct_display, arguments.stop_event, arguments.network)
                except (OSError, ValueError) as error:
                    print(error, flush=True)
                    return 1
                print("HCS trial finished", flush=True)
        return 0
    boot(stage, arguments.seconds, arguments.adb, gpu, arguments.direct_display, arguments.stop_event, arguments.network)
    return 0


if __name__ == "__main__":
    sys.exit(main())
