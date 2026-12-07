"""
Connects the local Clash Royale server(s) to the air (PHY v4, see modem/acoustic_core.hpp).

  --mode sound-node   PC against the phone app: one server here, the other one inside the phone
  --mode sound-local  both servers on this PC, every frame still travels speaker -> air -> microphone
  --mode virtual-air  both servers on this PC, real waveforms through measured room responses, no sound
  --mode udp          plain relay with adjustable delay and loss (tests the game logic only)

Server -> bridge datagram: frame + [priority, copies, dB louder (signed)]; 0 copies = drop what is still queued.  Bridge -> server: frame + [copy index, snr + 64].
"""
import argparse
import heapq
import os
import queue
import socket
import sys
import threading
import time

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "modem"))
import acoustic_core as ac  # noqa: E402

SR = ac.SR
TYPES = {1: "HELLO", 2: "CARD", 3: "ACK", 4: "EMOTE", 5: "SYNC", 6: "GO"}


def kind(f):
    return TYPES.get(f[0] >> 5 if len(f) == 6 else f[0], "?")


class Node:
    """One player's end of the link: UDP to its server on one side, waveforms on the other."""
    def __init__(self, role, server_tx_port, server_rx_port, gain, verbose):
        self.role, self.verbose = role, verbose
        self.tx = ac.Transmitter(ac.BAND_A if role == "p1" else ac.BAND_B, gain)
        self.rx = ac.Receiver(ac.BAND_B if role == "p1" else ac.BAND_A)
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(("127.0.0.1", server_tx_port))
        self.server = ("127.0.0.1", server_rx_port)
        self.frames, self.last = [], b""   # (snr, copy index, snr of the lower / upper subband) of everything received, for the summary
        threading.Thread(target=self._from_server, daemon=True).start()

    def _from_server(self):
        while True:
            try:
                d, _ = self.sock.recvfrom(64)
            except ConnectionResetError:   # Windows reports the server's closed port here
                continue
            if len(d) not in (9, 19):
                continue
            f, prio, copies, level_db = d[:-3], d[-3], d[-2], (d[-1] ^ 128) - 128
            if not copies:   # the peer has confirmed it
                self.tx.cancel(f)
                continue
            sent = self.tx.submit(f, prio, copies, level_db)
            if self.verbose and prio != ac.SYNC:
                print(f"  [{self.role} TX] {kind(f)} x{copies}{'' if sent else ' (dropped, channel busy)'}", flush=True)

    def hear(self, samples):
        self.tx.mic_block(samples)
        for f in self.rx.push(samples):
            if f.payload != self.last:   # later copies of a frame we already have say nothing
                self.frames.append((f.snr_db, f.copy_index, f.snr_low, f.snr_high))
            self.last = f.payload
            self.sock.sendto(f.payload + bytes([f.copy_index & 3, int(np.clip(round(f.snr_db) + 64, 0, 127))]), self.server)
            if self.verbose and kind(f.payload) != "SYNC":
                how = f"copy {f.copy_index + 1}" + (f", {f.copies} copies combined" if f.copies > 1 else "")
                print(f"  [{self.role} RX] {kind(f.payload)} snr={f.snr_db:.1f}dB low={f.snr_low:.1f} high={f.snr_high:.1f} ({how})", flush=True)


# ---------------------------------------------------------------------------------------------- real audio
def pick_wasapi_devices(sd):
    apis = sd.query_hostapis()
    for api in apis:
        if "WASAPI" in api["name"]:
            return api["default_input_device"], api["default_output_device"]
    return sd.default.device


class Audio:
    """Full-duplex sound card: `pull(n)` supplies the speaker, `hear(samples)` gets the microphone."""
    def __init__(self, pull, hear, shared_mic=False):
        import sounddevice as sd
        in_dev, out_dev = pick_wasapi_devices(sd)
        self.q = queue.Queue()
        self.overflows = self.underflows = 0

        def cb_out(out, n, t, status):
            self.underflows += bool(status.output_underflow)
            out[:, 0] = pull(n)

        def cb_in(x, n, t, status):
            self.overflows += bool(status.input_overflow)
            self.q.put(x[:, 0].copy())

        def worker():
            while True:
                hear(self.q.get())

        self.out = sd.OutputStream(device=out_dev, samplerate=SR, channels=1, dtype="float32", blocksize=240, latency="low", callback=cb_out)
        # Exclusive mode bypasses Windows' microphone "enhancements", which would treat our tones as noise
        self.inp = sd.InputStream(device=in_dev, samplerate=SR, channels=1, dtype="float32", latency=0.010,
                                  extra_settings=None if shared_mic else sd.WasapiSettings(exclusive=True), callback=cb_in)
        threading.Thread(target=worker, daemon=True).start()
        self.out.start()
        self.inp.start()
        print(f"  audio: mic latency {self.inp.latency * 1e3:.0f} ms, speaker latency {self.out.latency * 1e3:.0f} ms", flush=True)


def run_sound(args):
    if args.mode == "sound-node":
        ports = (args.p1_tx_port, args.p1_rx_port) if args.role == "p1" else (args.p2_tx_port, args.p2_rx_port)
        nodes = [Node(args.role, *ports, args.volume, True)]
    else:
        nodes = [Node("p1", args.p1_tx_port, args.p1_rx_port, args.volume, True),
                 Node("p2", args.p2_tx_port, args.p2_rx_port, args.volume, True)]

    def pull(n):
        return sum(nd.tx.pull(n) for nd in nodes)

    def hear(x):
        for nd in nodes:
            nd.hear(x)

    print(f"[BRIDGE {args.mode}] PHY v4, card airtime {ac.frame_len(6) / 48:.0f} ms, volume {args.volume}", flush=True)
    audio = Audio(pull, hear, args.shared_mic)
    while True:
        time.sleep(30)
        for nd in nodes:
            fr, nd.frames = nd.frames, []
            if fr:
                s = np.array(fr)
                print(f"  [{nd.role} link] last 30 s: {len(fr)} frames, snr median {np.median(s[:, 0]):.1f} dB (worst {s[:, 0].min():.1f}), "
                      f"low / high subband {np.median(s[:, 2]):.1f} / {np.median(s[:, 3]):.1f} dB, "
                      f"{np.mean(s[:, 1] > 0):.0%} needed a later copy, audio glitches in/out {audio.overflows}/{audio.underflows}", flush=True)


# ---------------------------------------------------------------------------------------------- simulated audio
def run_virtual(args):
    """PC (p1) and phone (p2) with the responses measured in modem/channel_a55.npz, including each device hearing itself."""
    ch = dict(np.load(os.path.join(HERE, "modem", "channel_a55.npz")))
    if args.phones:   # the phone's speaker as the PC heard it, through the phone's 26 dB more sensitive microphone
        ch["pc2phone"] = ch["phone2pc"] = ch["phone2pc"] * 20
        ch["pc2pc"], ch["noise_pc"], args.volume = ch["phone2phone"], ch["noise_phone"], args.phone_gain
    pc = Node("p1", args.p1_tx_port, args.p1_rx_port, args.volume, args.verbose)
    ph = Node("p2", args.p2_tx_port, args.p2_rx_port, args.phone_gain, args.verbose)
    B, rng = 480, np.random.default_rng(1)

    class Path:
        def __init__(self, h, delay_ms):
            self.h, self.tail = h, np.zeros(len(h) + B)
            self.fifo = np.zeros(int(delay_ms * 48))

        def __call__(self, x):
            y = np.convolve(x, self.h)
            self.tail[:len(y)] += y
            out = self.tail[:B].copy()
            self.tail = np.concatenate([self.tail[B:], np.zeros(B)])
            self.fifo = np.concatenate([self.fifo, out])
            out, self.fifo = self.fifo[:B], self.fifo[B:]
            return out

    io = args.audio_latency_ms   # speaker + microphone buffering of the two devices, as one number
    p2h, h2p, p2p, h2h = Path(ch["pc2phone"], io), Path(ch["phone2pc"], io), Path(ch["pc2pc"], io), Path(ch["phone2phone"], io)
    lvl = 10 ** (args.noise_db / 20)
    n_pc, n_ph = float(ch["noise_pc"]) * lvl, float(ch["noise_phone"]) * lvl
    print(f"[BRIDGE virtual-air] noise {args.noise_db:+.0f} dB over the measured room, audio latency {io} ms, pc {args.volume}, phone {args.phone_gain}", flush=True)
    t0, k, burst_end, burst_next = time.perf_counter(), 0, 0.0, rng.exponential(args.burst_every)
    while True:
        a, b = pc.tx.pull(B), ph.tx.pull(B)
        t, loud = k * B / SR, 1.0
        if args.burst_ms and t > burst_next:
            burst_end = t + args.burst_ms / 1e3 * rng.uniform(.5, 1.5)
            burst_next = burst_end + rng.exponential(args.burst_every)
        if t < burst_end:
            loud = 10 ** (args.burst_db / 20)
        pc.hear(np.clip(h2p(b) + p2p(a) + rng.normal(0, n_pc * loud, B), -1, 1))
        ph.hear(np.clip(p2h(a) + h2h(b) + rng.normal(0, n_ph * loud, B), -1, 1))
        k += 1
        time.sleep(max(0.0, t0 + k * B / SR - time.perf_counter()))


def run_udp(args):
    rng, lock, heap, cnt = np.random.default_rng(123), threading.Condition(), [], [0]
    out = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)

    def listen(port, dst):
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.bind(("127.0.0.1", port))
        while True:
            try:
                d, _ = s.recvfrom(64)
            except ConnectionResetError:
                continue
            if len(d) not in (9, 19):
                continue
            for c in range(d[-2]):
                if rng.random() >= args.loss:
                    with lock:
                        cnt[0] += 1
                        heapq.heappush(heap, (time.perf_counter() + args.delay_ms / 1e3 + c * 0.142 + rng.uniform(0, args.jitter_ms) / 1e3, cnt[0], d[:-3] + bytes([c, 84]), dst))
                        lock.notify()

    for a, b in ((args.p1_tx_port, args.p2_rx_port), (args.p2_tx_port, args.p1_rx_port)):
        threading.Thread(target=listen, args=(a, b), daemon=True).start()
    print(f"[BRIDGE udp] delay {args.delay_ms} ms + up to {args.jitter_ms} ms, loss {args.loss:.0%} per copy", flush=True)
    while True:
        with lock:
            while not heap or heap[0][0] > time.perf_counter():
                lock.wait(max(0.0005, heap[0][0] - time.perf_counter()) if heap else 0.5)
            _, _, d, dst = heapq.heappop(heap)
        out.sendto(d, ("127.0.0.1", dst))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--mode", choices=["sound-node", "sound-local", "virtual-air", "udp"], default="sound-node")
    ap.add_argument("--role", choices=["p1", "p2"], default="p1")
    ap.add_argument("--p1-tx-port", type=int, default=19001)
    ap.add_argument("--p1-rx-port", type=int, default=19002)
    ap.add_argument("--p2-tx-port", type=int, default=19003)
    ap.add_argument("--p2-rx-port", type=int, default=19004)
    ap.add_argument("--volume", type=float, default=0.5, help="PC speaker gain")
    ap.add_argument("--shared-mic", action="store_true", help="let other programs use the microphone too (slower, Windows may filter it)")
    ap.add_argument("--verbose", action="store_true")
    ap.add_argument("--delay-ms", type=float, default=260.0)
    ap.add_argument("--jitter-ms", type=float, default=0.0)
    ap.add_argument("--loss", type=float, default=0.0, help="udp: chance to lose each copy")
    ap.add_argument("--noise-db", type=float, default=0.0, help="virtual-air: noise relative to the measured quiet room")
    ap.add_argument("--burst-ms", type=float, default=0.0, help="virtual-air: coughs and knocks of about this length ...")
    ap.add_argument("--burst-every", type=float, default=3.0, help="... with this many seconds between them on average")
    ap.add_argument("--burst-db", type=float, default=60.0, help="... this much louder than the other noise")
    ap.add_argument("--phone-gain", type=float, default=0.095)
    ap.add_argument("--phones", action="store_true", help="a phone at both ends instead of PC and phone")
    ap.add_argument("--audio-latency-ms", type=float, default=80.0)
    args = ap.parse_args()
    try:
        {"udp": run_udp, "virtual-air": run_virtual}.get(args.mode, run_sound)(args)
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
