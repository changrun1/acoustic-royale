"""
Prepares the game for an emulator on this PC:  python patch_apk.py   then install apk/cr_pc_9339.apk in the emulator

Points AstralRoyale's client (apk/astralroyale_1.9.2.apk, see README) at the server on this PC through its embedded Frida
config, removes lib/x86 so that the emulator loads the ARM library the config works with, and signs it with the debug key.
The phone app needs none of this, it adapts the game by itself.
"""
import argparse
import glob
import json
import os
import subprocess
import tempfile
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
SDK = os.environ.get("ANDROID_HOME") or os.path.join(os.environ.get("LOCALAPPDATA", ""), "Android", "Sdk")
SDK_BUILD_TOOLS = sorted(glob.glob(os.path.join(SDK, "build-tools", "*")))[-1]
ZIPALIGN = os.path.join(SDK_BUILD_TOOLS, "zipalign.exe")
APKSIGNER = os.path.join(SDK_BUILD_TOOLS, "apksigner.bat")
DEBUG_KEYSTORE = os.path.expanduser("~/.android/debug.keystore")


def ensure_keystore():
    if os.path.exists(DEBUG_KEYSTORE):
        return DEBUG_KEYSTORE
    os.makedirs(os.path.dirname(DEBUG_KEYSTORE), exist_ok=True)
    subprocess.run([
        "keytool", "-genkeypair", "-v",
        "-keystore", DEBUG_KEYSTORE,
        "-storepass", "android", "-alias", "androiddebugkey",
        "-keypass", "android", "-keyalg", "RSA", "-keysize", "2048",
        "-validity", "10000", "-dname", "CN=Android Debug,O=Android,C=US",
    ], check=True)
    return DEBUG_KEYSTORE


def patch_apk(src_apk: str, out_apk: str, host: str, port: int):
    ks = ensure_keystore()
    with tempfile.TemporaryDirectory() as td:
        raw_apk = os.path.join(td, "unsigned.apk")
        aligned_apk = os.path.join(td, "aligned.apk")

        new_cfg = json.dumps({
            "interaction": {
                "type": "script",
                "path": "libgg.script.so",
                "on_change": "reload",
                "parameters": {
                    "redirectHost": host,
                    "redirectPort": str(port),
                },
            }
        }, indent=2).encode("utf-8")

        with zipfile.ZipFile(src_apk, "r") as zin, zipfile.ZipFile(raw_apk, "w") as zout:
            for item in zin.infolist():
                name = item.filename
                # Skip old signature files
                if name.startswith("META-INF/") and (
                    name.endswith(".SF") or name.endswith(".RSA") or name.endswith(".DSA") or name.endswith(".MF")
                ):
                    continue
                # Strip x86 so LDPlayer loads armeabi-v7a where libgg.so lives!
                if name.startswith("lib/x86/"):
                    continue

                data = new_cfg if name == "lib/armeabi-v7a/libgg.config.so" else zin.read(name)

                # Preserve original compression (especially STORED for resources.arsc & .so)
                zi = zipfile.ZipInfo(name)
                zi.compress_type = item.compress_type
                zi.external_attr = item.external_attr
                zout.writestr(zi, data)

        subprocess.run([ZIPALIGN, "-f", "-p", "4", raw_apk, aligned_apk], check=True)
        subprocess.run([
            APKSIGNER, "sign",
            "--ks", ks, "--ks-pass", "pass:android",
            "--ks-key-alias", "androiddebugkey", "--key-pass", "pass:android",
            "--out", out_apk, aligned_apk,
        ], check=True)
        print(f"Patched & signed APK -> {out_apk} (target {host}:{port})")


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", default=os.path.join(HERE, "apk", "astralroyale_1.9.2.apk"))
    ap.add_argument("--host", default="172.16.1.2", help="this PC as the emulator sees it (default: LDPlayer 9)")
    ap.add_argument("--port", type=int, default=9339, help="9339 for P1, 9340 for P2")
    ap.add_argument("--out")
    args = ap.parse_args()
    patch_apk(args.src, args.out or os.path.join(HERE, "apk", f"cr_pc_{args.port}.apk"), args.host, args.port)
