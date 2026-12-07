"""
Compares the last match as the PC and the phone saw it:  python check_match.py

Reads the newest file in logs/ (written by start_pc_demo.py) and the phone's log (over adb).
Both clients now and then report a checksum of their battlefield; wherever they did so for the same tick, the two must agree.
"""
import argparse
import glob
import os
import re
import statistics as st
import sys

HERE = os.path.dirname(os.path.abspath(__file__))


def last_match(text, match_id=None):
    parts = re.split(r"(?=\[ACOUSTIC\] >>> BATTLE START \(matchId=\d+)", text)[1:]
    if match_id:
        parts = [p for p in parts if f"(matchId={match_id}," in p[:80]]
    if not parts:
        return None, ""
    return re.search(r"matchId=(\d+)", parts[-1])[1], parts[-1].split("Battle ended, state reset")[0]


def phone_log():
    import build_phone
    keep = r"BATTLE START|Battle ended|\[TICK\] first|\[CARD|\[CLOCK\]|\[VOLUME\]|\[link\]"
    return build_phone.phone(f"logcat -d -v time -s AcousticEngine:V CR-Server:V | grep -E '{keep}' | tail -c 150000")


def describe(name, t):
    rx = [(int(c), int(s)) for c, s in re.findall(r"\[CARD RX\].* copy=(\d+) .*slack=(-?\d+)ms", t)]
    tx = [(int(a), int(c)) for a, c in re.findall(r"\[CARD TX\] seq=\d+ tick=\d+ \(([+-]?\d+)\) copies=(\d+)", t)]
    late = [s for _, s in rx if s < 0]
    print(f"{name}: received {len(rx)} cards, {len(late)} too late{f' (by {[-s for s in late]} ms)' if late else ''}"
          + (f", {sum(c > 1 for c, _ in rx)} needed a later copy, time to spare {st.median(s for _, s in rx):.0f} ms (median)" if rx else ""))
    if tx:
        level = [int(q) for q in re.findall(r"heartbeats ([-+]?\d+) dB", t)]
        print(f"  sent {len(tx)} cards, on the field {st.median(1000 + 50 * a for a, _ in tx):.0f} ms after the tap (median), {st.mean(c for _, c in tx):.1f} copies each, "
              f"{t.count('no ACK, resending')} resends, {t.count('[CLOCK]')} clock moves" + (f", heartbeats {st.mean(level):+.0f} dB, up to {max(level):+d} dB" if level else ""))
    for line in re.findall(r"link\] last 30 s: (.*)", t):
        print("  heard:", line)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--pc-log", help="default: the newest file in logs/")
    ap.add_argument("--phone-log", help="a saved log instead of asking the phone")
    args = ap.parse_args()
    logs = sorted(glob.glob(os.path.join(HERE, "logs", "*.log")))
    if not args.pc_log and not logs:
        sys.exit("no PC log yet: start the match with start_pc_demo.py")

    def read(p):
        with open(p, encoding="utf-8", errors="replace") as f:
            return f.read()
    match_id, pc = last_match(read(args.pc_log or logs[-1]))
    if not match_id:
        sys.exit("no match in the PC log")
    _, ph = last_match(read(args.phone_log) if args.phone_log else phone_log(), match_id)
    if not ph:
        print(f"the phone's log does not contain match {match_id} any more")
    describe("PC", pc)
    if ph:
        describe("phone", ph)
        a, b = ({int(t): c for c, t in re.findall(r"\[TICK\] first=(-?\d+) tick=(\d+) ", x)} for x in (pc, ph))
        both = sorted(set(a) & set(b))
        wrong = [t for t in both if a[t] != b[t]]
        if not both:
            print("battlefields: no common tick to compare in this match")
        elif wrong:
            good = [t for t in both if t < wrong[0]]
            print(f"battlefields: DIFFERENT from {wrong[0] / 20:.0f} s on (last equal at {f'{good[-1] / 20:.0f} s' if good else 'no tick'}; {len(both)} ticks compared)")
        else:
            print(f"battlefields: identical at all {len(both)} common ticks, the last one at {both[-1] / 20:.0f} s")


if __name__ == "__main__":
    main()
