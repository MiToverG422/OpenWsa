"""Install the OpenWsa system_server extension into a new copy of the A17 GMS ext4 GSI.

Run on Linux (or in WSL) with e2fsprogs available. The input image is read-only.
"""
import argparse
import hashlib
import os
from pathlib import Path
import subprocess
import tempfile


CLASSPATH = "/system/etc/classpaths/systemserverclasspath.pb"
JAR = "/system/framework/openwsa-system_server.jar"
OVERLAY = "/system/system_ext/overlay/OpenWsaFrameworkA17.apk"
POLICY_DIR = "/system/system_ext/etc/selinux"
POLICY = f"{POLICY_DIR}/system_ext_sepolicy.cil"
CONTEXTS = f"{POLICY_DIR}/system_ext_service_contexts"
FILE_CONTEXTS = f"{POLICY_DIR}/system_ext_file_contexts"
DIGEST = f"{POLICY_DIR}/system_ext_sepolicy_and_mapping.sha256"
SERVICE = b"com.microsoft.windows.service.IWsaSystemServer"
SERVICE_TYPE = b"u:object_r:openwsa_window_bounds_service:s0"
PORT_CONTEXTS = (b"/dev/vport0p1 -c u:object_r:openwsa_host_port_device:s0\n"
                 b"/dev/vport0p2 -c u:object_r:openwsa_host_port_device:s0\n")
RULES = b"""
(type openwsa_window_bounds_service)
(roletype object_r openwsa_window_bounds_service)
(typeattributeset service_manager_type (openwsa_window_bounds_service))
(typeattributeset system_server_service (openwsa_window_bounds_service))
(type openwsa_host_port_device)
(roletype object_r openwsa_host_port_device)
(typeattributeset dev_type (openwsa_host_port_device))
(allow system_server openwsa_host_port_device (chr_file (open read write getattr)))
"""


def classpath_entry(path):
    # Classpaths.proto: repeated Jar jars = 1; Jar.path = 1; SYSTEMSERVERCLASSPATH = 2.
    name = path.encode("ascii")
    if len(name) + 4 >= 128:
        raise ValueError("Expected short protobuf path")
    return bytes((10, len(name) + 4, 10, len(name))) + name + b"\x10\x02"


def install(image, jar, overlay, scratch):
    image = Path(image).resolve()

    def debugfs(*args):
        subprocess.run(["debugfs", *args, image], cwd=scratch, check=True,
                       stdout=subprocess.DEVNULL)

    def read(path, attribute=False):
        destination = scratch / "readback"
        destination.unlink(missing_ok=True)
        command = f"ea_get -f readback {path} security.selinux" if attribute else f"dump {path} readback"
        debugfs("-R", command)
        return destination.read_bytes()

    classpath = read(CLASSPATH)
    if classpath_entry("/system/framework/services.jar") not in classpath or JAR.encode() in classpath:
        raise ValueError("Expected an unmodified system_server classpath")
    policy = read(POLICY)
    mapping = read(f"{POLICY_DIR}/mapping/202604.cil")
    if hashlib.sha256(policy + mapping).hexdigest().encode() != read(DIGEST).strip():
        raise ValueError("Unexpected A17 system_ext policy/mapping digest")
    contexts = read(CONTEXTS)
    file_contexts = read(FILE_CONTEXTS)
    if SERVICE in contexts or b"openwsa_window_bounds_service" in policy:
        raise ValueError("The OpenWsa window service already has a policy")
    new_policy = policy + RULES
    digest = hashlib.sha256(new_policy + mapping).hexdigest().encode() + b"\n"
    payloads = [
        (CLASSPATH, classpath + classpath_entry(JAR), CLASSPATH),
        (JAR, jar.read_bytes(), "/system/framework/services.jar"),
        (OVERLAY, overlay.read_bytes(), "/system/system_ext/overlay/gsi_overlay_framework.apk"),
        (POLICY, new_policy, POLICY),
        (CONTEXTS, contexts.rstrip() + b"\n" + SERVICE + b" " + SERVICE_TYPE + b"\n", CONTEXTS),
        (FILE_CONTEXTS, file_contexts.rstrip() + b"\n" + PORT_CONTEXTS, FILE_CONTEXTS),
        (DIGEST, digest, DIGEST),
    ]
    commands = []
    for index, (path, payload, reference) in enumerate(payloads):
        contents, label = f"file{index}", f"label{index}"
        (scratch / contents).write_bytes(payload)
        context = read(reference, attribute=True)
        if not context.startswith(b"u:object_r:"):
            raise ValueError(f"Missing SELinux file context on {reference}")
        (scratch / label).write_bytes(context)
        if reference == path:
            commands.append(f"rm {path}")
        commands.extend([f"write {contents} {path}", f"set_inode_field {path} uid 0",
                         f"set_inode_field {path} gid 0", f"set_inode_field {path} mode 0100644",
                         f"ea_set -f {label} {path} security.selinux"])
    (scratch / "commands").write_text("\n".join(commands) + "\n", encoding="ascii")
    debugfs("-w", "-f", "commands")
    for index, (path, payload, _) in enumerate(payloads):
        if read(path) != payload or read(path, attribute=True) != (scratch / f"label{index}").read_bytes():
            raise ValueError(f"Image verification failed at {path}")


def build(source, jar, overlay, output):
    if output.exists():
        raise FileExistsError(output)
    with tempfile.TemporaryDirectory(dir=output.resolve().parent) as name:
        scratch = Path(name)
        image = scratch / "system.raw"
        subprocess.run(["cp", "--sparse=always", "--reflink=auto", "--", source, image], check=True)
        # The release GSI deduplicates filesystem blocks. Unshare before replacing files.
        with image.open("ab") as raw:
            raw.truncate(raw.tell() + 768 * 1024**2)
        subprocess.run(["resize2fs", "-f", image], check=True)
        with (scratch / "unshare.log").open("w+") as log:
            result = subprocess.run(["e2fsck", "-fy", "-E", "unshare_blocks", image],
                                    stdout=log, stderr=subprocess.STDOUT)
            log.seek(0)
            if result.returncode not in (0, 1) or any("Delete file?" in line for line in log):
                raise RuntimeError("Could not unshare the GSI without losing files")
        install(image, jar, overlay, scratch)
        subprocess.run(["e2fsck", "-fn", image], check=True)
        os.link(image, output)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for argument in ("source", "jar", "overlay", "output"):
        parser.add_argument(argument, type=Path)
    args = parser.parse_args()
    build(args.source, args.jar, args.overlay, args.output)
