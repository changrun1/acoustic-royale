"""
End-to-end test without the game: two real servers, a bridge between them, two scripted clients speaking the real
protocol. Both sides play cards and emotes at random times; the report shows what the link does to them.

  python test_e2e_sound_match.py                          real waveforms through the measured room, silent
  python test_e2e_sound_match.py --noise-db 20            the same with 20 dB more noise
  python test_e2e_sound_match.py --mode sound-local       through this PC's speaker and microphone
"""
import argparse
import os
import random
import re
import socket
import struct
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
SERVER_DIR = os.path.join(HERE, "ref_astral", "ClashRoyale", "bin", "Release", "net8.0")
SERVER_EXE = os.path.join(SERVER_DIR, "ClashRoyale.exe")
BRIDGE_PY = os.path.join(HERE, "acoustic_bridge.py")
RC4_KEY = b"fhsd6f86f67rt8fw78fw789we78r9789wer6renonce"


class Rc4:
    def __init__(self, key: bytes):
        self.s = list(range(256))
        j = 0
        for i in range(256):
            j = (j + self.s[i] + key[i % len(key)]) & 0xFF
            self.s[i], self.s[j] = self.s[j], self.s[i]
        self.i = 0
        self.j = 0
        for _ in range(len(key)):
            self._prga()

    def _prga(self) -> int:
        self.i = (self.i + 1) & 0xFF
        self.j = (self.j + self.s[self.i]) & 0xFF
        self.s[self.i], self.s[self.j] = self.s[self.j], self.s[self.i]
        return self.s[(self.s[self.i] + self.s[self.j]) & 0xFF]

    def crypt(self, data: bytes) -> bytes:
        return bytes(b ^ self._prga() for b in data)


def write_vint(v: int) -> bytes:
    out = bytearray()
    temp = (v >> 25) & 0x40
    flipped = v ^ (v >> 31)
    temp |= v & 0x3F
    v >>= 6
    flipped >>= 6
    if flipped == 0:
        out.append(temp & 0xFF)
        return bytes(out)
    out.append((temp | 0x80) & 0xFF)
    while True:
        b = v & 0x7F
        flipped >>= 7
        if flipped != 0:
            b |= 0x80
        out.append(b)
        v >>= 7
        if flipped == 0:
            break
    return bytes(out)


def read_vint(buf: bytes, off: int):
    b = buf[off]; off += 1
    sign = (b >> 6) & 1
    res = b & 0x3F
    shift = 6
    while b & 0x80:
        b = buf[off]; off += 1
        res |= (b & 0x7F) << shift
        shift += 7
    if sign:
        res |= -(1 << shift)
    return res, off


def write_sc_str(s: str) -> bytes:
    b = s.encode("utf-8")
    return struct.pack(">i", len(b)) + b


class CRClient:
    def __init__(self, name: str, port: int):
        self.name = name
        self.low_id = 1 if name == "ClientP1" else 2
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=15.0)
        self.sock.settimeout(1.0)
        self.enc = Rc4(RC4_KEY)
        self.dec = Rc4(RC4_KEY)
        self.rx_msgs = []
        self.running = True
        self.in_battle = False
        self.heartbeats = []   # (when, turn)
        self.cards = []
        self.emotes = []
        self.sector_state_ts = None
        threading.Thread(target=self._rx_loop, daemon=True).start()

    def clock_ms(self, at=None):
        """The client's clock: follows the heartbeats, which leave at turn * 500 ms"""
        hb = self.heartbeats
        return 0.0 if not hb else hb[-1][1] * 500 + ((at or time.perf_counter()) - hb[-1][0]) * 1e3

    def send_msg(self, msg_id: int, payload: bytes, version: int = 0):
        enc_pay = self.enc.crypt(payload)
        ln = len(enc_pay)
        hdr = struct.pack(">H", msg_id) + bytes([(ln >> 16) & 0xFF, (ln >> 8) & 0xFF, ln & 0xFF]) + struct.pack(">H", version)
        self.sock.sendall(hdr + enc_pay)

    def _recvn(self, n: int) -> bytes:
        buf = bytearray()
        while len(buf) < n and self.running:
            try:
                c = self.sock.recv(n - len(buf))
                if not c:
                    return b""
                buf.extend(c)
            except socket.timeout:
                continue
            except OSError:   # closed by us or by the server
                return b""
        return bytes(buf)

    def _rx_loop(self):
        while self.running:
            hdr = self._recvn(7)
            if len(hdr) < 7:
                break
            msg_id = struct.unpack(">H", hdr[:2])[0]
            ln = (hdr[2] << 16) | (hdr[3] << 8) | hdr[4]
            body = self._recvn(ln)
            if len(body) < ln:
                break
            plain = self.dec.crypt(body)
            self.rx_msgs.append((msg_id, plain))
            if msg_id == 21903:  # SectorStateMessage
                # Parse IsCompressed(1B), Time(VInt), Checksum(VInt), Timestamp(VInt)
                off = 1
                _, off = read_vint(plain, off)
                _, off = read_vint(plain, off)
                ts, off = read_vint(plain, off)
                self.sector_state_ts = ts
                self.in_battle = True
            elif msg_id == 21902:  # SectorHearbeatMessage
                turn, off = read_vint(plain, 0)
                _, off = read_vint(plain, off)
                cnt, off = read_vint(plain, off)
                now = time.perf_counter()
                if not self.heartbeats or turn > self.heartbeats[-1][1]:   # a repeated turn only carries a card
                    self.heartbeats.append((now, turn))
                for _ in range(cnt):
                    # type, tick, checksum, high id, low id, deck, class, instance, spell index, [enemy flag, card,] level, x, y
                    v = []
                    while len(v) < 5 or len(v) < (12 if v[4] == self.low_id else 14):
                        x, off = read_vint(plain, off)
                        v.append(x)
                    self.cards.append(dict(at=now, clock=self.clock_ms(), tick=v[1], sender=v[4], deck=v[5], x=v[-2], y=v[-1]))
            elif msg_id == 22952:  # BattleEventMessage (Emote!)
                self.emotes.append(plain)

    def login(self):
        # LoginMessage(10101)
        p = bytearray()
        p += struct.pack(">q", 0)         # UserId = 0
        p += write_sc_str("")             # UserToken = ""
        p += write_vint(3)                # Major
        p += write_vint(0)                # Minor
        p += write_vint(377)              # Build
        p += write_sc_str("e5864423de82158bb4b7f1df49cd9b1b2336cd3c")
        p += struct.pack(">i", 0)
        for s in ["udid", "mac", "Pixel", "adid", "16"]:
            p += write_sc_str(s)
        p += bytes([1])                   # IsAndroid
        p += write_sc_str("")
        p += write_sc_str("android_id")
        p += write_sc_str("en-US")
        self.send_msg(10101, bytes(p))

    def start_matchmake(self):
        # EndClientTurnMessage(14102): Tick, Checksum, Count=1, CmdType=525 (StartMatchmakeCommand)
        # Base LogicCommand.Decode(): Tick, Checksum, HighId, LowId; then StartMatchmakeCommand: VInt, VInt, Bool(Is2V2)
        p = bytearray()
        p += write_vint(10)   # Tick
        p += write_vint(0)    # Checksum
        p += write_vint(1)    # Count = 1
        p += write_vint(525)  # StartMatchmakeCommand
        p += write_vint(10)   # cmd Tick
        p += write_vint(0)    # cmd Checksum
        p += write_vint(0)    # HighId
        p += write_vint(1 if self.name == "ClientP1" else 2)  # LowId
        p += write_vint(0)
        p += write_vint(0)
        p += bytes([0])       # Is2V2 = false
        self.send_msg(14102, bytes(p))

    def send_empty_sector_cmd(self, tick: int):
        # Keep battle alive (client sends SectorCommandMessage 12904 periodically)
        p = write_vint(0) + write_vint(tick) + write_vint(0)
        self.send_msg(12904, p)

    def drop_card(self, tick: int, sender_low: int, deck_idx: int, cls_id: int, inst_id: int, spell_idx: int, lvl: int, x: int, y: int):
        p = bytearray()
        p += write_vint(0)
        p += write_vint(tick)
        p += write_vint(1)           # Count = 1
        p += write_vint(1)           # DoSpellCommand (Type=1)
        p += write_vint(tick)        # the 1.9.2 client stamps its message tick
        p += write_vint(0)           # Checksum
        p += write_vint(0)           # SenderHighId
        p += write_vint(sender_low)  # SenderLowId
        p += write_vint(deck_idx)
        p += write_vint(cls_id)
        p += write_vint(inst_id)
        p += write_vint(spell_idx)
        p += write_vint(lvl)
        p += write_vint(x)
        p += write_vint(y)
        self.send_msg(12904, bytes(p))

    def send_emote(self, tick: int, sender_low: int, emote_id: int):
        p = bytearray()
        p += write_vint(3)           # Type 3 = Emote
        p += write_vint(0)
        p += write_vint(sender_low)
        p += write_vint(0)
        p += write_vint(tick)
        p += write_vint(0)
        p += write_vint(emote_id)
        p += write_vint(0)
        self.send_msg(12951, bytes(p))

    def close(self):
        self.running = False
        try:
            self.sock.close()
        except Exception:
            pass


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--mode", default="virtual-air", choices=["virtual-air", "sound-local", "udp"])
    ap.add_argument("--secs", type=float, default=60)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--base-port", type=int, default=29000, help="keeps clear of a running game")
    ap.add_argument("--noise-db", type=float, default=0)
    ap.add_argument("--keep-logs", help="write the raw server and bridge output to this file")
    args, bridge_args = ap.parse_known_args()
    b, rng = args.base_port, random.Random(args.seed)
    procs, log, ready = [], [], threading.Event()

    def start(tag, cmd, cwd=None):
        p = subprocess.Popen(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, encoding="utf-8", errors="replace")
        procs.append(p)

        def pump():
            for line in p.stdout:
                log.append((time.perf_counter(), tag, line.rstrip()))
        threading.Thread(target=pump, daemon=True).start()

    try:
        for i, role in enumerate(("p1", "p2")):
            start(role.upper(), [SERVER_EXE, "--role", role, "--port", str(b + i), "--bridge-tx", f"127.0.0.1:{b + 11 + 2 * i}", "--bridge-rx", str(b + 12 + 2 * i)], SERVER_DIR)
        extra = ["--noise-db", str(args.noise_db)] if args.mode == "virtual-air" else []
        start("AIR", [sys.executable, "-u", BRIDGE_PY, "--mode", args.mode, "--p1-tx-port", str(b + 11), "--p1-rx-port", str(b + 12), "--p2-tx-port", str(b + 13), "--p2-rx-port", str(b + 14)] + extra + bridge_args)
        t0 = time.time()
        while sum("Listening on" in l for _, _, l in log) < 2 and time.time() - t0 < 30:
            time.sleep(.1)
        time.sleep(1)
        cl = [CRClient("ClientP1", b), CRClient("ClientP2", b + 1)]
        for c in cl:
            c.login()
        time.sleep(1)
        t0 = time.perf_counter()
        for c in cl:
            c.start_matchmake()
            time.sleep(.3)
        while not all(c.in_battle for c in cl) and time.perf_counter() - t0 < 40:
            time.sleep(.05)
        assert all(c.in_battle for c in cl), "matchmaking failed"
        match_s = time.perf_counter() - t0
        assert cl[0].sector_state_ts == cl[1].sector_state_ts

        # random play: a card every ~3 s and an emote every ~6 s on each side, sometimes both at once
        begin, offs, sent, n_emotes = time.perf_counter(), [], [], [0, 0]
        plan = [(rng.uniform(4, args.secs), i, "emote") for i in (0, 1) for _ in range(int(args.secs / 6))]
        for i in (0, 1):   # elixir allows a card every ~3 s on average; two in quick succession now and then
            t = rng.uniform(4, 6)
            while t < args.secs:
                plan.append((t, i, "card"))
                if rng.random() < .25:
                    plan.append((t + rng.uniform(.25, .8), i, "card"))
                    t += 3
                t += rng.uniform(1.2, 4.5)
        plan.sort()
        beat = [2.0, 2.0]
        while plan or time.perf_counter() - begin < args.secs + 4:
            t = time.perf_counter() - begin
            for i, c in enumerate(cl):
                if t > beat[i]:
                    beat[i] += 2.0
                    c.send_empty_sector_cmd(int(c.clock_ms() / 50))
            while plan and plan[0][0] <= t:
                _, i, what = plan.pop(0)
                tick = int(cl[i].clock_ms() / 50)
                if what == "card":
                    deck, x, y = rng.randrange(8), rng.randrange(1, 35) * 500, rng.randrange(1, 63) * 500
                    sent.append(dict(i=i, at=time.perf_counter(), tick=tick, deck=deck, x=x, y=y))
                    cl[i].drop_card(tick, i + 1, deck, 26, 0, 0, 1, x, y)
                else:
                    cl[i].send_emote(tick, i + 1, rng.randrange(1, 8))
                    n_emotes[i] += 1
            if t > 8:
                now = time.perf_counter()
                offs.append(cl[1].clock_ms(now) - cl[0].clock_ms(now))
            time.sleep(.02)

        # every card must reach both clients exactly once, with the same tick
        def find(c, s):
            return [k for k in c.cards if k["sender"] == s["i"] + 1 and (k["deck"], k["x"], k["y"]) == (s["deck"], s["x"], s["y"]) and abs(k["at"] - s["at"]) < 15]
        late, extra_ticks, bad = [[], []], [], 0
        for s in sent:
            own, far = find(cl[s["i"]], s), find(cl[1 - s["i"]], s)
            if len(own) != 1 or len(far) != 1 or own[0]["tick"] != far[0]["tick"]:
                bad += 1
                continue
            late[s["i"]].append(far[0]["clock"] - far[0]["tick"] * 50)
            extra_ticks.append(own[0]["tick"] - s["tick"])
        txt = "\n".join(l for _, _, l in log)
        q = lambda v, p: sorted(v)[min(len(v) - 1, int(p * len(v)))] if v else float("nan")
        print(f"matchmaking {match_s:.1f} s | clocks apart: median {q(offs, .5):+.0f} ms, 5-95% {q(offs, .05):+.0f}..{q(offs, .95):+.0f} | clock moves: {txt.count('[CLOCK]')}")
        print(f"cards {len(sent)}: {bad} lost, doubled or different | added delay: median {q(extra_ticks, .5) * 50} ms, max {max(extra_ticks or [0]) * 50} ms")
        for i, name in enumerate(("P1->P2", "P2->P1")):
            print(f"  {name}: reached the other client {q(late[i], .5):.0f} ms after its tick (median), worst {max(late[i] or [0]):.0f} ms")
        rtt = [int(x) for x in re.findall(r"confirmed by ACK after (\d+) ms \(retries 0", txt)]
        print(f"  ACK round trip median {q(rtt, .5)} ms | resends {txt.count('no ACK, resending')} | given up {txt.count('LOST after')} | too late {txt.count(' LATE')}")
        print(f"  needed a later copy: {len(re.findall(r'CARD RX.*copy=[23]', txt))}/{txt.count('[CARD RX]')} | emotes delivered {len(cl[1].emotes)}/{n_emotes[0]} and {len(cl[0].emotes)}/{n_emotes[1]}")
        if args.keep_logs:
            open(args.keep_logs, "w", encoding="utf-8").write("\n".join(f"{t - begin:8.3f} [{g}] {l}" for t, g, l in log))
        for c in cl:
            c.close()
        return 1 if bad else 0
    finally:
        for p in procs:
            p.kill()


if __name__ == "__main__":
    sys.exit(main())
