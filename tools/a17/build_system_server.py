"""Compile the OpenWsa system_server extension against the Android 17 window-manager ABI."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile


def build(android_jar, d8, output):
    root = Path(__file__).resolve().parents[2] / "guest/framework/openwsa_system_server"
    with tempfile.TemporaryDirectory() as temp:
        work = Path(temp)
        stubs, classes = work / "stubs", work / "classes"
        stubs.mkdir()
        classes.mkdir()
        inputs = [p for p in (root / "stubs").rglob("*.java") if p.name != "DisplayPolicyStubs.java"]
        inputs.extend((root / "a17/stubs").rglob("*.java"))
        javac = ["javac", "--release", "11", "-encoding", "UTF-8"]
        subprocess.run([*javac, "-cp", android_jar, "-d", stubs, *inputs], check=True)
        inputs = [p for p in (root / "src").rglob("*.java") if p.name != "WsaDisplayAreaPolicyProvider.java"]
        inputs.extend((root / "a17/src").rglob("*.java"))
        inputs.append(root.parents[2] / "android" / "WsaBridge.java")
        input_sources = root.parents[2] / "OpenWsaSystemUI/com/android/systemui/openwsa"
        inputs.extend(input_sources / filename for filename in
                      ("OpenWsaInputHandler.java", "OpenWsaProto.java", "OpenWsaVsockChannel.java"))
        subprocess.run([*javac, "-cp", os.pathsep.join(map(str, [stubs, android_jar])),
                        "-d", classes, *inputs], check=True)
        jar = work / "service.jar"
        subprocess.run(["jar", "cf", jar, "-C", classes, "."], check=True)
        # Keep compile-only framework declarations out of the boot classpath.
        subprocess.run([d8, "--release", "--min-api", "35", "--lib", android_jar,
                        "--classpath", stubs, "--output", work / "openwsa-system_server.jar", jar], check=True)
        output.write_bytes((work / "openwsa-system_server.jar").read_bytes())


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--android-jar", required=True, type=Path)
    parser.add_argument("--d8", required=True, type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    build(args.android_jar, args.d8, args.output)
