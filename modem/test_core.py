"""Silent self-test of the modem core: python modem/test_core.py"""
import numpy as np
import acoustic_core as ac

A, B, C = bytes(range(6)), bytes(range(50, 56)), bytes(range(100, 106))
HOP = 480


def play(events, secs):
    """events: {hop index: [(payload, prio, copies)]}, 0 copies = cancel; returns the waveform and what a receiver makes of it (payload -> seconds)"""
    tx, rx, out, got = ac.Transmitter(ac.BAND_A, .5), ac.Receiver(ac.BAND_A), [], {}
    rng = np.random.default_rng(0)
    for _ in range(20):   # a receiver needs a moment of signal before the first frame
        rx.push(rng.normal(0, 1e-3, HOP).astype(np.float32))
    for k in range(int(secs * 100)):
        for e in events.get(k, []):
            play.accepted = tx.submit(*e) if e[2] else tx.cancel(e[0])
        x = tx.pull(HOP)
        out.append(x)
        for f in rx.push(x * 0.1 + rng.normal(0, 1e-3, HOP).astype(np.float32)):
            got.setdefault(f.payload, ((k + 1) * HOP / ac.SR, f.copy_index))
    return np.concatenate(out), got


x, got = play({0: [(A, ac.CARD, 2)]}, .6)
n, sp = ac.frame_len(6), ac.copy_spacing(6)
for c in (0, 1):
    w = ac.encode(ac.BAND_A, A, c)
    assert np.allclose(x[c * sp:c * sp + n], .5 * w, atol=1e-5), f"copy {c} is not where the receiver expects it"
assert got[A][1] == 0 and got[A][0] < .17
print(f"card alone: decoded {got[A][0] * 1e3:.0f} ms after submit")

for name, prio, copies in (("emote", ac.EMOTE, 2), ("ack", ac.ACK, 1), ("sync", ac.SYNC, 1)):
    x, got = play({0: [(B, prio, copies)], 6: [(A, ac.CARD, 2)]}, 1.2)
    print(f"card 60 ms into an {name}: card decoded {got[A][0] * 1e3 - 60:.0f} ms after submit, {name} {'at %.0f ms' % (got[B][0] * 1e3) if B in got else 'dropped'}")
    assert got[A][0] - .06 < .18 and (B in got) == (prio != ac.SYNC)

x, got = play({0: [(A, ac.CARD, 3)], 3: [(B, ac.CARD, 3)], 5: [(C, ac.ACK, 1)]}, 1.5)
print("two cards 30 ms apart, then an ack:", {k[0]: round(v[0] * 1e3) for k, v in got.items()})
assert set(got) == {A, B, C} and got[B][0] < .34 and got[C][0] < .47, "an ACK must go before card repeats"

# 350 ms into a card with many copies: the next card's first repeat comes before the old card's third
x, got = play({0: [(A, ac.CARD, 6)], 35: [(B, ac.CARD, 6)]}, 2)
at = lambda payload, copy: int(np.argmax(np.abs(np.correlate(x, ac.encode(ac.BAND_A, payload, copy)[1632:], "valid")))) - 1632
gap = (at(B, 1) - at(B, 0)) / sp
assert abs(gap - 1) < .02, f"the second card's repeat came {gap:.1f} copies after it"
on_air = lambda x: np.flatnonzero(np.abs(x) > 1e-4)[-1] / ac.SR
x, got = play({0: [(A, ac.CARD, 6)], 30: [(A, ac.CARD, 0)]}, 1.5)
print(f"card with 6 copies, confirmed after 300 ms: silent from {on_air(x) * 1e3:.0f} ms on")
assert on_air(x) < .31

# a resend that is still queued must not be queued twice, and may not hold up an ACK
x, got = play({k: [(A, ac.RESEND, 2)] for k in range(0, 60, 5)} | {12: [(C, ac.ACK, 1)]}, 2)
busy = np.flatnonzero(np.abs(x) > 1e-4)[-1] / ac.SR
print(f"12 resends within 0.6 s occupy the air for {busy:.2f} s, ack decoded after {got[C][0] * 1e3 - 120:.0f} ms")
assert busy < 1.1 and got[C][0] - .12 < .34

H, G = bytes(range(16)), bytes(range(16, 32))
x, got = play({0: [(H, ac.MATCH, 4)], 25: [(G, ac.MATCH, 4)]}, 1.6)
print(f"GO submitted 250 ms into four HELLOs: decoded {got[G][0] * 1e3 - 250:.0f} ms later")
assert got[G][0] - .25 < .23

play({0: [(A, ac.CARD, 1)], 2: [(B, ac.SYNC, 1)]}, .4)
assert not play.accepted, "SYNC must not queue behind other traffic"

def limit_after(own, peer, secs=30):
    """The volume limit of a phone that sends a heartbeat every 0.9 s, hears itself with factor `own`, and a loud peer in between"""
    tx, delay = ac.Transmitter(ac.BAND_A, .2), [np.zeros(HOP, np.float32)] * 6
    for k in range(secs * 100):
        if k % 90 == 0:
            tx.submit(A, ac.SYNC)
        delay.append(tx.pull(HOP))
        tx.mic_block(np.clip(own * delay.pop(0) + (peer if k % 90 in range(40, 54) or k % 270 < 14 else 0), -1, 1))
    return tx.limit()


loud, fine, other = limit_after(8, 0), limit_after(1, 0), limit_after(1, .9)
print(f"volume limit with a microphone that clips on our own speaker {loud:.2f}, one that does not {fine:.2f}, a loud peer {other:.2f}")
assert loud < .09 and fine == other > .6

rx, rng = ac.Receiver(ac.BAND_A), np.random.default_rng(1)
assert not sum(len(rx.push(rng.normal(0, .02, HOP).astype(np.float32))) for _ in range(3000)), "frame decoded from pure noise"
print("30 s of noise: no false frame\nall ok")
