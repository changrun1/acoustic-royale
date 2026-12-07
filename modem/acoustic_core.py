"""ctypes binding for acoustic_core.dll (PHY v4). The same C++ core runs on the phone."""
import ctypes as C
import os
from dataclasses import dataclass
import numpy as np

_dll = C.CDLL(os.path.join(os.path.dirname(os.path.abspath(__file__)), "acoustic_core.dll"), winmode=0)
SR = 48000
BAND_A, BAND_B = 0, 1                                  # P1 transmits on A, P2 on B
CARD, ACK, MATCH, EMOTE, SYNC, RESEND = range(6)       # what a frame is; decides who goes first


class _CFrame(C.Structure):
    _fields_ = [("plen", C.c_int32), ("copies", C.c_int32), ("iters", C.c_int32), ("copy_index", C.c_int32),
                ("start", C.c_int64), ("emitted", C.c_int64), ("snr_db", C.c_float), ("quality", C.c_float),
                ("snr_low", C.c_float), ("snr_high", C.c_float),
                ("payload", C.c_uint8 * 16)]


_f = np.ctypeslib.ndpointer(np.float32, flags="C_CONTIGUOUS")
for name, res, args in (
    ("ac_frame_len", C.c_int, [C.c_int]), ("ac_copy_spacing", C.c_int, [C.c_int]),
    ("ac_encode", C.c_int, [C.c_int, C.c_char_p, C.c_int, C.c_int, _f, C.c_int]),
    ("ac_rx_new", C.c_void_p, [C.c_int]), ("ac_rx_free", None, [C.c_void_p]),
    ("ac_rx_config", None, [C.c_void_p, C.c_float, C.c_float, C.c_int, C.c_int]),
    ("ac_rx_push", C.c_int, [C.c_void_p, _f, C.c_int, C.POINTER(_CFrame), C.c_int]),
    ("ac_rx_stats", None, [C.c_void_p, C.POINTER(C.c_double)]),
    ("ac_tx_new", C.c_void_p, [C.c_int]), ("ac_tx_free", None, [C.c_void_p]),
    ("ac_tx_gain", None, [C.c_void_p, C.c_float]),
    ("ac_tx_mic_block", None, [C.c_void_p, _f, C.c_int]), ("ac_tx_limit", C.c_float, [C.c_void_p]),
    ("ac_tx_submit", C.c_int, [C.c_void_p, C.c_char_p, C.c_int, C.c_int, C.c_int, C.c_int]),
    ("ac_tx_cancel", None, [C.c_void_p, C.c_char_p, C.c_int]),
    ("ac_tx_pull", None, [C.c_void_p, _f, C.c_int]),
):
    fn = getattr(_dll, name); fn.restype = res; fn.argtypes = args


@dataclass
class Frame:
    payload: bytes
    snr_db: float
    quality: float
    copies: int        # copies whose soft information was combined
    copy_index: int    # which copy completed the frame (0 = the first)
    iters: int
    start: int
    emitted: int
    snr_low: float     # the lower and the upper subband alone
    snr_high: float


def frame_len(plen): return _dll.ac_frame_len(plen)
def copy_spacing(plen): return _dll.ac_copy_spacing(plen)


def encode(band, payload, copy=0):
    buf = np.zeros(20000, np.float32)
    return buf[:_dll.ac_encode(band, bytes(payload), len(payload), copy, buf, len(buf))].copy()


class Receiver:
    def __init__(self, band): self.h = _dll.ac_rx_new(band); self._out = (_CFrame * 16)()
    def __del__(self): _dll.ac_rx_free(self.h)

    def config(self, thresh=0.70, pair_thresh=0.50, iters=3, combine=True):
        _dll.ac_rx_config(self.h, thresh, pair_thresh, iters, int(combine))

    def push(self, x):
        x = np.ascontiguousarray(x, np.float32)
        n = _dll.ac_rx_push(self.h, x, len(x), self._out, 16)
        return [Frame(bytes(f.payload[:f.plen]), f.snr_db, f.quality, f.copies, f.copy_index, f.iters, f.start, f.emitted, f.snr_low, f.snr_high)
                for f in self._out[:n]]

    def stats(self):
        a = (C.c_double * 4)(); _dll.ac_rx_stats(self.h, a)
        return dict(candidates=int(a[0]), attempts=int(a[1]), max_hop_us=a[3])


class Transmitter:
    def __init__(self, band, gain=1.0): self.h = _dll.ac_tx_new(band); self.set_gain(gain)
    def __del__(self): _dll.ac_tx_free(self.h)
    def set_gain(self, g): _dll.ac_tx_gain(self.h, g)
    def mic_block(self, x): _dll.ac_tx_mic_block(self.h, np.ascontiguousarray(x, np.float32), len(x))
    def limit(self): return _dll.ac_tx_limit(self.h)

    def submit(self, payload, prio, copies=1, level_db=0):
        return bool(_dll.ac_tx_submit(self.h, bytes(payload), len(payload), prio, copies, level_db))

    def cancel(self, payload): _dll.ac_tx_cancel(self.h, bytes(payload), len(payload))

    def pull(self, n):
        out = np.zeros(n, np.float32); _dll.ac_tx_pull(self.h, out, n)
        return out
