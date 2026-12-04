"""Build the native OpenWsa A17 framework overlay with SDK build tools and a local signing key."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


def build(framework, tools, keystore, alias, output):
    if output.exists():
        raise FileExistsError(output)
    root = Path(__file__).resolve().parents[2] / "guest/overlays/a17-framework"
    aapt = tools / ("aapt2.exe" if os.name == "nt" else "aapt2")
    align = tools / ("zipalign.exe" if os.name == "nt" else "zipalign")
    signer = tools / ("apksigner.bat" if os.name == "nt" else "apksigner")
    with tempfile.TemporaryDirectory() as name:
        work = Path(name)
        subprocess.run([aapt, "compile", "--dir", root / "res", "-o", work / "res.zip"], check=True)
        subprocess.run([aapt, "link", "-I", framework, "--manifest", root / "AndroidManifest.xml",
                        "--min-sdk-version", "35", "--target-sdk-version", "37", "--auto-add-overlay",
                        "-o", work / "resources.apk", work / "res.zip"], check=True)
        subprocess.run([align, "4", work / "resources.apk", work / "aligned.apk"], check=True)
        subprocess.run([signer, "sign", "--ks", keystore, "--ks-key-alias", alias,
                        "--out", work / "overlay.apk", work / "aligned.apk"], check=True)
        subprocess.run([signer, "verify", work / "overlay.apk"], check=True)
        with (work / "overlay.apk").open("rb") as source, output.open("xb") as dest:
            shutil.copyfileobj(source, dest)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("framework", type=Path, help="framework-res.apk from the target GSI")
    parser.add_argument("tools", type=Path, help="SDK build-tools directory")
    parser.add_argument("keystore", type=Path)
    parser.add_argument("alias")
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    build(args.framework, args.tools, args.keystore, args.alias, args.output)
