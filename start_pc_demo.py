"""
Starts everything the PC needs for a match. Ctrl+C stops it.

  python start_pc_demo.py                      PC (P1, emulator on :9339) against the phone app (P2)
  python start_pc_demo.py --mode sound-local   two emulators on this PC (:9339 and :9340), still through speaker and microphone
  python start_pc_demo.py --mode virtual-air   the same without sound

Everything is also written to logs/. After a match against the phone, `python check_match.py` compares both sides.
"""
import argparse
import os
import subprocess
import sys
import threading
import time
from datetime import datetime

HERE = os.path.dirname(os.path.abspath(__file__))
SERVER_DIR = os.path.join(HERE, "ref_astral", "ClashRoyale", "bin", "Release", "net8.0")
PORTS = {"p1": (9339, 19001, 19002), "p2": (9340, 19003, 19004)}   # game, server -> bridge, bridge -> server


def mute_emulators():
    adb = r"C:\LDPlayer\LDPlayer9\adb.exe"
    for emu in ("emulator-5556", "emulator-5558") if os.path.isfile(adb) else ():
        try:
            subprocess.run([adb, "-s", emu, "shell", "media", "volume", "--stream", "3", "--set", "0"], capture_output=True, timeout=5)
        except subprocess.TimeoutExpired:
            pass


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--mode", choices=["sound-node", "sound-local", "virtual-air", "udp"], default="sound-node")
    ap.add_argument("--role", choices=["p1", "p2"], default="p1", help="sound-node: which player this PC is")
    args, bridge_args = ap.parse_known_args()   # e.g. --volume 0.3 goes to acoustic_bridge.py
    mute_emulators()   # game music would sit on top of the link

    os.makedirs(os.path.join(HERE, "logs"), exist_ok=True)
    log = open(os.path.join(HERE, "logs", f"{datetime.now():%Y%m%d_%H%M%S}.log"), "w", encoding="utf-8")
    lock = threading.Lock()

    def pump(name, p):
        for line in p.stdout:
            with lock:
                log.write(f"{datetime.now():%H:%M:%S.%f}"[:12] + f" [{name}] {line}")
                log.flush()
            if "[TICK]" not in line and "[VOLUME]" not in line:
                print(f"[{name}] {line}", end="", flush=True)

    procs = []
    try:
        for role in [args.role] if args.mode == "sound-node" else ["p1", "p2"]:
            game, tx, rx = PORTS[role]
            procs.append((role.upper(), subprocess.Popen(
                [os.path.join(SERVER_DIR, "ClashRoyale.exe"), "--role", role, "--port", str(game), "--bridge-tx", f"127.0.0.1:{tx}", "--bridge-rx", str(rx), "--trace"], cwd=SERVER_DIR, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, encoding="utf-8", errors="replace")))
        procs.append(("AIR", subprocess.Popen(
            [sys.executable, "-u", os.path.join(HERE, "acoustic_bridge.py"), "--mode", args.mode, "--role", args.role] + bridge_args,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, encoding="utf-8", errors="replace")))
        for name, p in procs:
            threading.Thread(target=pump, args=(name, p), daemon=True).start()
        print(f">>> running, mode {args.mode}. Ctrl+C stops it. <<<", flush=True)
        while all(p.poll() is None for _, p in procs):
            time.sleep(.5)
        print("a process has ended, stopping the rest", flush=True)
    except KeyboardInterrupt:
        pass
    finally:
        for _, p in procs:
            p.kill()


if __name__ == "__main__":
    main()
