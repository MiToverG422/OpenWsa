"""Attach an A17 NIC to Windows' existing DHCP-enabled Hyper-V Default Switch."""
import ctypes as c
from ctypes import wintypes as w
import json
import uuid

DEFAULT_SWITCH = uuid.UUID("c08cb7b8-9b3c-408e-8e30-5e16a3aeb444")


def create_endpoint(vm_id):
    api = c.WinDLL("computenetwork")
    free = c.windll.ole32.CoTaskMemFree
    free.argtypes = [c.c_void_p]
    buffer = c.POINTER(c.c_void_p)

    def call(name, types, *args):
        proc = getattr(api, name)
        proc.argtypes = [*types, buffer]
        proc.restype = c.c_long
        error = c.c_void_p()
        hr = proc(*args, c.byref(error))
        try:
            if hr < 0:
                detail = c.wstring_at(error) if error else ""
                raise OSError(f"{name} failed 0x{hr & 0xffffffff:08X}: {detail}")
        finally:
            free(error)

    # HCN's REFGUID arguments are pointers on Windows.
    network = c.c_void_p()
    net_id = c.create_string_buffer(DEFAULT_SWITCH.bytes_le)
    call("HcnOpenNetwork", [c.c_void_p, buffer], net_id, c.byref(network))
    ep_id = uuid.uuid4()
    ep_key = c.create_string_buffer(ep_id.bytes_le)
    endpoint = c.c_void_p()
    try:
        settings = {"Name": "OpenWsa-A17-" + vm_id, "HostComputeNetwork": str(DEFAULT_SWITCH), "SchemaVersion": {"Major": 2, "Minor": 0}}
        call("HcnCreateEndpoint", [c.c_void_p,c.c_void_p,w.LPCWSTR,buffer], network, ep_key,
             json.dumps(settings), c.byref(endpoint))
    finally:
        api.HcnCloseNetwork.argtypes = [c.c_void_p]
        api.HcnCloseNetwork(network)
    api.HcnCloseEndpoint.argtypes = [c.c_void_p]
    api.HcnCloseEndpoint(endpoint)

    def remove():
        call("HcnDeleteEndpoint", [c.c_void_p], ep_key)

    return str(ep_id), remove
