"""
Fetches the two projects this one builds on and adds our changes:  python sources.py

  ref_astral              AstralRoyaleLegacy, the game server
  shell_apk/ZettaBridge   runs the 32-bit game on 64-bit phones; our app is a version of its launcher

Our own files are in patches/<name>/files, changes to theirs in patches/<name>/changes.patch.
Work in the checkouts, commit there, then `python sources.py --save` updates patches/.
"""
import argparse
import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
SOURCES = {
    "server": ("ref_astral", "https://github.com/Greedycell/AstralRoyaleLegacy", "3dd1f2f65278b2ea7d3dc1d88d96a47c849290ff"),
    "android": ("shell_apk/ZettaBridge", "https://github.com/ZailoxTT/ZettaBridge", "80943798d59a6caffcb0b9cc5e9267b2dcddff2f"),
}


def git(*args, cwd=None):
    return subprocess.run(["git", "-c", "core.quotepath=off", *args], cwd=cwd, check=True, stdout=subprocess.PIPE).stdout


def fetch(name, path, url, base):
    if os.path.isdir(path):
        return print(f"{name}: {path} is there already")
    print(f"{name}: {url}")
    git("clone", "-q", "-c", "core.autocrlf=false", "--no-checkout", url, path)
    git("checkout", "-q", "-b", "acoustic", base, cwd=path)
    ours = os.path.join(HERE, "patches", name)
    git("apply", "--whitespace=nowarn", os.path.join(ours, "changes.patch"), cwd=path)
    shutil.copytree(os.path.join(ours, "files"), path, dirs_exist_ok=True)
    git("add", "-A", cwd=path)
    git("-c", "user.name=sources.py", "-c", "user.email=sources@localhost", "commit", "-q", "-m", "Acoustic Royale", cwd=path)


def save(name, path, url, base):
    if git("status", "--porcelain", "--ignore-submodules=all", cwd=path).strip():
        sys.exit(f"{path}: commit your changes first")
    ours = os.path.join(HERE, "patches", name)
    shutil.rmtree(ours, ignore_errors=True)
    os.makedirs(ours)
    added = git("diff", "--no-renames", "--diff-filter=A", "--name-only", base, "HEAD", cwd=path).decode().splitlines()
    for f in added:
        to = os.path.join(ours, "files", *f.split("/"))
        os.makedirs(os.path.dirname(to), exist_ok=True)
        with open(to, "wb") as out:
            out.write(git("show", f"HEAD:{f}", cwd=path))
    with open(os.path.join(ours, "changes.patch"), "wb") as out:
        out.write(git("diff", "--no-renames", "--diff-filter=a", "--binary", "--ignore-submodules=all", base, "HEAD", cwd=path))
    print(f"{name}: {len(added)} files of our own")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--save", action="store_true")
    args = ap.parse_args()
    for name, (path, url, base) in SOURCES.items():
        (save if args.save else fetch)(name, os.path.join(HERE, *path.split("/")), url, base)


if __name__ == "__main__":
    main()
