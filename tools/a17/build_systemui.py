"""Build an unsigned Android 17 x86_64 platform SystemUI for an OpenWsa product build.

The private framework classpath is compile-only. Use a class jar built from
the target platform, or org.robolectric:android-all:17-robolectric-16653203
for the CP41 test image. The private resource table comes from the target's
framework-res.apk. Signing belongs to the product's platform build.
"""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
from zipfile import ZipFile


def run(*args):
    subprocess.run(args, check=True)


def build(args):
    repo = Path(__file__).resolve().parents[2]
    src = repo / "OpenWsaSystemUI"
    suffix = ".exe" if os.name == "nt" else ""
    aapt = args.build_tools / ("aapt2" + suffix)
    align = args.build_tools / ("zipalign" + suffix)
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        classes = work / "classes"
        classes.mkdir()
        run(aapt, "compile", "--dir", src / "res", "-o", work / "resources.zip")
        run(aapt, "link", "-I", args.framework_res, "--manifest", src / "AndroidManifest.xml",
            "--java", work / "gen", "-o", work / "base.apk", work / "resources.zip")
        sources = sorted((src / "com").rglob("*.java")) + sorted((work / "gen").rglob("*.java"))
        run("javac", "-J-Xmx384m", "--release", "11", "-encoding", "UTF-8",
            "-cp", args.framework_jar, "-d", classes, *sources)
        run("jar", "cf", work / "classes.jar", "-C", classes, ".")
        # D8 in Build Tools 37 still caps code generation at API 36.
        run("java", "-Xmx384m", "-cp", args.build_tools / "lib/d8.jar", "com.android.tools.r8.D8",
            "--release", "--min-api", "36", "--lib", args.android_jar,
            "--output", work / "dex.zip", work / "classes.jar")

        compiler = [args.clang] if args.clang else [args.zig, "cc", "-target", "x86_64-linux-android"]
        if args.clang:
            libs = ["-llog", "-lc"]
        else:
            libs = [args.android_libs / "libc.so", args.android_libs / "liblog.so"]
        run(*compiler, "-ffreestanding", "-nostdlib", "-fPIC", "-O2", "-shared", "-Wl,-z,now",
            "-Wl,-z,relro", "-Wl,-z,max-page-size=16384", "-Wl,--no-undefined",
            "-Wl,-soname,libopenwsa_vsock.so", repo / "guest/hals/openwsa_vsock_jni.c",
            *libs, "-o", work / "libopenwsa_vsock.so")
        with ZipFile(work / "dex.zip") as dex, ZipFile(work / "base.apk", "a") as apk:
            apk.writestr("classes.dex", dex.read("classes.dex"))
            apk.write(work / "libopenwsa_vsock.so", "lib/x86_64/libopenwsa_vsock.so")
        run(align, "-P", "16", "4", work / "base.apk", work / "unsigned.apk")
        run(align, "-c", "-P", "16", "4", work / "unsigned.apk")
        args.output.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(work / "unsigned.apk", args.output)


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--framework-jar", type=Path, required=True)
    p.add_argument("--framework-res", type=Path, required=True)
    p.add_argument("--android-jar", type=Path, required=True)
    p.add_argument("--build-tools", type=Path, required=True)
    compiler = p.add_mutually_exclusive_group(required=True)
    compiler.add_argument("--clang", type=Path, help="NDK x86_64-linux-android API-targeted clang driver")
    compiler.add_argument("--zig", type=Path)
    p.add_argument("--android-libs", type=Path, help="target x86_64 libc.so and liblog.so for Zig")
    p.add_argument("output", type=Path)
    args = p.parse_args()
    if args.zig and not args.android_libs:
        p.error("--zig requires --android-libs")
    build(args)
