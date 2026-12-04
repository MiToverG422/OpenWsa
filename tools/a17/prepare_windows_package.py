"""Generate side-by-side A17 Windows host build inputs from the same native OpenWsa sources."""
import argparse
from pathlib import Path
import re
import shutil
import uuid
from xml.etree import ElementTree

UUID_TEXT = re.compile(r"\b[0-9a-f]{8}-(?:[0-9a-f]{4}-){3}[0-9a-f]{12}\b", re.I)
HEX_FIELD = r"0x[0-9a-f]+"
GUID_INIT = re.compile(r"\{\s*(" + HEX_FIELD + r")\s*,\s*(" + HEX_FIELD + r")\s*,\s*(" +
                       HEX_FIELD + r")\s*,\s*\{\s*((?:" + HEX_FIELD + r"\s*,\s*){7}" +
                       HEX_FIELD + r")\s*\}\s*\}", re.I)
LITERAL = re.compile(r'"(?:[^"\\\n]|\\.)*"')
FAMILY = "OpenWsa.AndroidSubsystem.A17"
# Limit the replacement set to identifiers in the package manifest. Microsoft platform
# interfaces and Hyper-V guest device class IDs retain their original ABI.
def com_ids(manifest):
    ids = {uuid.UUID(match) for match in UUID_TEXT.findall(manifest)}
    return {guid: uuid.uuid5(uuid.NAMESPACE_URL, f"urn:openwsa:android17:com:{guid}") for guid in ids}


def replace_ids(text, ids):
    def textual(match):
        guid = uuid.UUID(match[0])
        return str(ids[guid]).upper() if guid in ids else match[0]

    def initializer(match):
        a, b, c = (int(match[i], 16) for i in (1, 2, 3))
        tail = bytes(int(v, 16) for v in re.findall(HEX_FIELD, match[4], re.I))
        value = uuid.UUID(bytes=a.to_bytes(4, "big") + b.to_bytes(2, "big") + c.to_bytes(2, "big") + tail)
        if value not in ids:
            return match[0]
        guid = ids[value]
        fields = ", ".join(f"0x{v:02x}" for v in guid.bytes[8:])
        return f"{{0x{guid.time_low:08x}, 0x{guid.time_mid:04x}, 0x{guid.time_hi_version:04x}, {{{fields}}}}}"

    return GUID_INIT.sub(initializer, UUID_TEXT.sub(textual, text))


def windows_literal(match):
    value = match[0]
    pairs = {
        "MicrosoftCorporationII.WindowsSubsystemForAndroid_8wekyb3d8bbwe": FAMILY + "_17vbp758a3vdj",
        "OpenWsa.AndroidSubsystem_": FAMILY + "_",
        r"Software\\Microsoft\\WSA": r"Software\\OpenWsa\\A17",
        r"D:\\WSABuilds\\WSA": r"C:\\Program Files\\OpenWsa-A17-Native",
        r"ProgramData\\OpenWsaService": r"ProgramData\\OpenWsaA17Service",
        r"Local\\OpenWsa": r"Local\\OpenWsaA17",
        r"Global\\OpenWsa": r"Global\\OpenWsaA17",
        r"pipe\\OpenWsa": r"pipe\\OpenWsaA17",
        "OpenWsa.App.": "OpenWsa.A17.App.", "OpenWsa.Task.": "OpenWsa.A17.Task.",
        "OpenWsaApps": "OpenWsaA17Apps", "OpenWsaDesktopWidget": "OpenWsaA17DesktopWidget",
        "OpenWsaHostMem": "OpenWsaA17HostMem",
        "OpenWsaFrame.bmp": "OpenWsaA17Frame.bmp", "OpenWsaLiveHost.bmp": "OpenWsaA17LiveHost.bmp",
        "OpenWsaDeviceHost.log": "OpenWsaA17DeviceHost.log",
        "OpenWsaClient.log": "OpenWsaA17Client.log",
        "openwsa_backend_probe.txt": "openwsa_a17_backend_probe.txt",
        "openwsa_diag.log": "openwsa_a17_diag.log",
        "openwsa_backend.log": "openwsa_a17_backend.log",
        "WSA_PACKAGE_ROOT": "OPENWSA_A17_PACKAGE_ROOT",
        "OpenWsaSettingsIpcHostWnd": "OpenWsaSettingsA17IpcHostWnd",
        "OpenWsaTaskWindowClass": "OpenWsaA17TaskWindowClass",
        "OpenWsaDesktopTileWndClass": "OpenWsaA17DesktopTileWndClass",
        "OpenWsaBootSplashWindowClass": "OpenWsaA17BootSplashWindowClass",
        "OpenWsaDisplayHostMsg": "OpenWsaA17DisplayHostMsg",
        "OpenWsaRecoveryLaunch": "OpenWsaA17RecoveryLaunch",
        "WsaClient.exe": "WsaClientA17.exe", "WsaService.exe": "WsaServiceA17.exe",
        "OpenWsaDeviceHost.exe": "OpenWsaDeviceHostA17.exe",
        "OpenWsaRecovery.exe": "OpenWsaRecoveryA17.exe",
        "vmmemWSA": "vmmemOpenWsaA17",
        "wsa://": "a17://", "WSA://": "A17://", "wsa-settings:": "a17-settings:",
        "127.0.0.1:58526": "127.0.0.1:58726",
    }
    for old, new in pairs.items():
        value = value.replace(old, new)
    return {'"WsaService"':'"WsaServiceA17"', '"OpenWsaService"':'"OpenWsaA17Service"',
            '"WSA"':'"OpenWsaA17"', '"OpenWSA"':'"OpenWsaA17"', '"OpenWsa"':'"OpenWsaA17"'}.get(value, value)


def specialize(path, text, ids):
    text = replace_ids(text, ids)
    lines = [line if line.lstrip().startswith("#include") else LITERAL.sub(windows_literal, line)
             for line in text.splitlines(keepends=True)]
    text = "".join(lines)
    if path.name == "HvSocketProxy.h":
        text = text.replace("kDefaultHostAdbPort = 58526", "kDefaultHostAdbPort = 58726")
        text = text.replace("kDefaultHostBridgePort = 58530", "kDefaultHostBridgePort = 58730")
    if path.name == "WsaBridgeClient.cpp":
        text = text.replace("kLocalTunnelPort = 58530", "kLocalTunnelPort = 58730")
    if path.name == "HvSocketProxy.cpp":
        text = text.replace("SO_REUSEADDR", "SO_EXCLUSIVEADDRUSE")
    if path.name == "HcnNetworkManager.cpp":
        text = text.replace(r'\"OpenWSA\"', r'\"OpenWsaA17\"').replace('L"OpenWSA-', 'L"OpenWsaA17-')
        text = text.replace("172.29.0.0/20", "172.30.240.0/24").replace("172.29.0.1", "172.30.240.1")
    if path.name in ("HcnNetworkManager.cpp", "HcsVmHost.cpp", "WsaBridgeClient.cpp", "VmHostSession.cpp"):
        text = "#define OPENWSA_A17_NATIVE 1\n" + text
    if path.name == "RecoveryNetServer.h":
        text = text.replace("= 5554", "= 5574").replace("= 58526", "= 58726")
    if path.name == "WsaProcess.cpp":
        text = text.replace('L"WsaClient"', 'L"WsaClientA17"')
    if path.name == "App.cpp":
        text = text.replace('window.Title(L"OpenWsaA17")', 'window.Title(L"OpenWsa · Android 17")')
    return text


def prepare(root, build):
    if build == root or root in build.parents:
        raise ValueError("Use a dedicated build directory outside the source checkout")
    build.mkdir(parents=True, exist_ok=True)
    marker = build / ".openwsa-a17-build"
    if not marker.exists() and any(build.iterdir()):
        raise ValueError("Build directory must be empty on first use")
    marker.touch()
    manifest = (root / "packaging/AppxManifest.OpenWsa.xml").read_text(encoding="utf-8-sig")
    ids = com_ids(manifest)
    app = replace_ids(manifest, ids).replace('Name="OpenWsa.AndroidSubsystem"', f'Name="{FAMILY}"')
    for a,b in [('WsaClient.exe','WsaClientA17.exe'),('WsaService.exe','WsaServiceA17.exe'),
                ('Name="WsaService"','Name="WsaServiceA17"'), ('Name="wsa','Name="a17'),
                ('DisplayName="OpenWsa"', 'DisplayName="OpenWsa Android 17"'),
                ('>OpenWsa</DisplayName>', '>OpenWsa Android 17</DisplayName>'),
                ('Android 15','Android 17'),('58526','58726')]:
        app=app.replace(a,b)
    ElementTree.fromstring(app)
    (build / "AppxManifest.xml").write_text(app,encoding="utf-8")
    for path in [root / "Directory.Build.props", root / "NuGet.config", *(root / "src").rglob("*")]:
        rel = path.relative_to(root)
        if not path.is_file() or {"bin","obj","packages","__pycache__"}.intersection(rel.parts):
            continue
        dest = build / rel
        dest.parent.mkdir(parents=True, exist_ok=True)
        if path.suffix.lower() in (".cpp",".h",".idl",".ps1",".rc"):
            data = path.read_bytes()
            encoding = "utf-8-sig" if data.startswith(b"\xef\xbb\xbf") else "utf-8"
            if path.suffix == ".ps1":
                output = replace_ids(data.decode(encoding), ids).encode(encoding)
            else:
                output = specialize(path, data.decode(encoding), ids).encode(encoding)
        else:
            output = path.read_bytes()
        if not dest.exists() or dest.read_bytes() != output:
            dest.write_bytes(output)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    args = parser.parse_args()
    prepare(Path(__file__).resolve().parents[2], args.build.resolve())
