"""
Builds the phone app from source:  python build_phone.py [--install]

  1. modem/android_engine.cpp, android/crserver_main.cpp   -> native libraries (NDK)
  2. the server in ref_astral, published for Android       -> server bundle (.NET 9 SDK)
  3. the app in shell_apk/ZettaBridge                      -> apk/AcousticRoyale.apk (Gradle)

Run sources.py once before. ZettaBridge's translation layer needs an arm64 Linux machine to build (see its README), so unless
shell_apk/ZettaBridge/build/launcher has one already, it is taken from a released apk/AcousticRoyale.apk.

ANDROID_HOME and JAVA_HOME say where the Android SDK and a JDK 17+ are (default: where Android Studio puts them).
--install also installs the app over adb.
"""
import argparse
import glob
import hashlib
import json
import os
import shutil
import subprocess
import sys
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
SDK = os.environ.get("ANDROID_HOME") or os.path.join(os.environ.get("LOCALAPPDATA", ""), "Android", "Sdk")
JAVA_HOME = os.environ.get("JAVA_HOME") or r"C:\Program Files\Android\Android Studio\jbr"
LAUNCHER = os.path.join(HERE, "shell_apk", "ZettaBridge", "android", "launcher")
INPUTS = os.path.join(HERE, "shell_apk", "ZettaBridge", "build", "launcher")
LIBS = os.path.join(INPUTS, "jniLibs", "arm64-v8a")
OUT = os.path.join(HERE, "apk", "AcousticRoyale.apk")
EXE = ".exe" if os.name == "nt" else ""
DOTNET = "9.0.23"   # the runtime that has been tried on phones


def run(cmd, cwd=None, env=None):
    print("  >", " ".join(os.path.basename(c) if i == 0 else c for i, c in enumerate(cmd))[:150], flush=True)
    subprocess.run(cmd, cwd=cwd, env=env, check=True)


def translation_layer():
    if os.path.isfile(os.path.join(LIBS, "libzbridge.so")):
        return
    if not os.path.isfile(OUT):
        sys.exit(f"put a released AcousticRoyale.apk into {os.path.dirname(OUT)} first, or build ZettaBridge's bundle")
    with zipfile.ZipFile(OUT) as z:
        for n in z.namelist():
            to = os.path.join(LIBS, "libzbridge.so") if n == "lib/arm64-v8a/libzbridge.so" else os.path.join(INPUTS, *n.split("/")) if n.startswith(("assets/zb/", "assets/zb-")) else None
            if to:
                os.makedirs(os.path.dirname(to), exist_ok=True)
                with open(to, "wb") as f:
                    f.write(z.read(n))


def build_native():
    ndk = sorted(glob.glob(os.path.join(SDK, "ndk", "*")))
    if not ndk:
        sys.exit(f"no NDK in {SDK}: install one with Android Studio or set ANDROID_HOME")
    clang = [glob.glob(os.path.join(ndk[-1], "toolchains", "llvm", "prebuilt", "*", "bin", "clang++" + EXE))[0], "--target=aarch64-linux-android26", "-std=c++17",
             "-static-libstdc++", "-Wall", "-Wextra", "-Wl,-z,max-page-size=16384", "-s"]
    run(clang + ["-O3", "-ffast-math", "-fno-finite-math-only", "-mtune=cortex-a76", "-fPIC", "-shared",
                 "-o", os.path.join(LIBS, "libacoustic_modem.so"), "android_engine.cpp", "-laaudio", "-llog"], cwd=os.path.join(HERE, "modem"))
    # Really a program: Android only lets an app run files that were installed as libraries
    run(clang + ["-O2", "-fPIE", "-pie", "-o", os.path.join(LIBS, "libcrserver.so"), "crserver_main.cpp", "-ldl"], cwd=os.path.join(HERE, "android"))


def build_server():
    proj = os.path.join(HERE, "ref_astral", "ClashRoyale")
    pub = os.path.join(INPUTS, "server")
    shutil.rmtree(pub, ignore_errors=True)
    run(["dotnet", "publish", "-c", "Release", "-f", "net9.0", "-r", "linux-bionic-arm64", "--self-contained", f"-p:RuntimeFrameworkVersion={DOTNET}",
         "-p:InvariantGlobalization=true", "-p:DebugType=none", "-o", pub, "-v", "q", "-nologo", "-clp:ErrorsOnly"], cwd=proj)
    for so in glob.glob(os.path.join(pub, "*.so")):
        with open(so, "rb") as f:
            data = f.read()
        if so.endswith("libhostpolicy.so"):
            # snprintf(buf, 18, "0x%zx", pointer) cuts off the last digit of Android's tagged pointers: 18 -> 19
            bug, fix = (bytes.fromhex("42dc3091a0a301d1%s028052" % b) for b in ("41", "61"))
            assert data.count(bug) == 1, "another .NET version: is this bug still there?"
            data = data.replace(bug, fix)
        with open(os.path.join(LIBS, os.path.basename(so)), "wb") as f:
            f.write(data)
    bundle = os.path.join(INPUTS, "assets", "server", "server_bundle.zip")
    os.makedirs(os.path.dirname(bundle), exist_ok=True)
    with zipfile.ZipFile(bundle, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        def add(name, data):
            z.writestr(zipfile.ZipInfo(name), data, zipfile.ZIP_DEFLATED)   # no dates: the same code gives the same bundle
        for p in sorted(glob.glob(os.path.join(pub, "*"))):
            if os.path.isfile(p) and p.endswith((".dll", ".json", ".config")):
                with open(p, "rb") as f:
                    add(os.path.basename(p), f.read())
        # The app takes the game's tables from the player's game file. The version is what the client is told at login.
        add("GameAssets/fingerprint.json", json.dumps({"files": [], "sha": "", "version": "3.377.5"}))
    shutil.rmtree(pub)
    with open(bundle, "rb") as f, open(os.path.join(os.path.dirname(bundle), "version.txt"), "w") as v:
        v.write(hashlib.sha256(f.read()).hexdigest()[:16])   # the app unpacks the bundle again when this changes


def build_apk():
    shutil.rmtree(os.path.join(INPUTS, "assets", "game"), ignore_errors=True)   # older versions had the game inside
    apk = os.path.join(LAUNCHER, "app", "build", "outputs", "apk", "release", "app-release.apk")
    if os.path.exists(apk):
        os.remove(apk)   # otherwise Gradle patches it and leaves the old entries' space behind
    run([os.path.join(JAVA_HOME, "bin", "java" + EXE), "-classpath", os.path.join("gradle", "wrapper", "gradle-wrapper.jar"),
         "org.gradle.wrapper.GradleWrapperMain", "assembleRelease", "-q"], cwd=LAUNCHER, env=dict(os.environ, JAVA_HOME=JAVA_HOME, ANDROID_HOME=SDK))
    os.makedirs(os.path.dirname(OUT), exist_ok=True)
    shutil.copy2(apk, OUT)
    print(f"  {OUT} ({os.path.getsize(OUT) / 1e6:.0f} MB)")


def phone(cmd):
    """Runs a shell command on the phone and returns what it prints."""
    r = subprocess.run(["adb", "-d", "shell", cmd], capture_output=True, text=True, encoding="utf-8")
    return r.stdout.strip() if not r.returncode else sys.exit(f"phone: {(r.stderr or r.stdout).strip()}")


def install(apk):
    run(["adb", "-d", "install", "-r", apk])


if os.path.isfile(os.path.join(HERE, "phone_local.py")):   # not in the repository: another way to reach your own phone
    from phone_local import install, phone   # noqa: F811


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--install", action="store_true")
    args = ap.parse_args()
    for d in (LIBS, os.path.join(INPUTS, "assets")):
        os.makedirs(d, exist_ok=True)
    for name, step in (("translation layer", translation_layer), ("native", build_native), ("server", build_server), ("app", build_apk)):
        print(name)
        step()
    if args.install:
        print("install")
        install(OUT)


if __name__ == "__main__":
    sys.exit(main())
