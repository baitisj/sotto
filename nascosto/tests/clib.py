"""nascosto/c from Python, for its tests. SPDX-License-Identifier: MIT"""
from __future__ import annotations

import ctypes as C
from functools import lru_cache
import os
import subprocess

import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DOCS = os.path.join(os.path.dirname(ROOT), "docs")
DATA = os.path.join(ROOT, "c1_phoneme", "data")


class Group(C.Structure):
    _fields_ = [(k, C.c_int) for k in ("start", "span", "blocks")]


class Info(C.Structure):
    _fields_ = [
        *((k, C.c_int) for k in ("slots", "start", "row")),
        *((k, C.c_double) for k in ("df", "evidence", "sigma", "tau", "delay", "peak")),
        *((k, C.c_int) for k in ("burst_end", "burst_units")),
        ("llr", C.POINTER(C.c_float)),
    ]


class Received(C.Structure):
    _fields_ = [
        *((k, C.c_int) for k in ("locked", "whole", "packets", "msg_len")),
        *((k, C.c_double) for k in ("df", "evidence")),
        *((k, C.c_int) for k in ("burst_units", "rereads", "voice_end")),
        ("msg", C.c_uint8 * 4096),
    ]


@lru_cache(maxsize=1)
def lib() -> C.CDLL:
    """Built afresh when a source changed. One pytest worker builds it at a time."""
    import fcntl

    c = os.path.join(ROOT, "c")
    os.makedirs(os.path.join(c, "build"), exist_ok=True)
    with open(os.path.join(c, "build", "lock"), "w") as f:
        fcntl.flock(f, fcntl.LOCK_EX)
        subprocess.run(["make", "-s", "-C", c], check=True)
    x = C.CDLL(os.path.join(c, "build", "libnascosto.so"))
    x.nasc_rx_new.restype = C.c_void_p
    x.nasc_rx_free.argtypes = [C.c_void_p]
    x.nasc_rx_get.argtypes = [C.c_void_p, C.c_void_p]
    x.nasc_rx_read.argtypes = [C.c_void_p, C.c_void_p, C.c_int, C.c_void_p]
    x.nasc_rx_reread.argtypes = [C.c_void_p, C.c_void_p, C.c_int]
    x.nasc_channel.argtypes = [C.c_void_p, C.c_int, C.c_double, C.c_double, C.c_int, C.c_int, C.c_int, C.c_uint32]
    x.nasc_speak.argtypes = [C.c_void_p, C.c_int, C.c_double, C.c_char_p, C.c_void_p, C.c_void_p]
    x.nasc_tables()
    for name in ("word_tables", "tables"):
        with np.load(os.path.join(DATA, name + ".npz")) as z:
            for k in z.files:
                a = np.ascontiguousarray(z[k])
                _KEPT.append(a)
                x.nasc_words_set(k.encode(), p(a), a.nbytes)
    with np.load(os.path.join(DOCS, "nascosto-sounds.npz")) as z:
        _KEPT.append(z["sounds"])
        x.nasc_words_set(b"sounds", p(_KEPT[-1]), _KEPT[-1].nbytes)
    assert x.nasc_words_ready() == 1
    return x


_KEPT: list[np.ndarray] = []


def p(a: np.ndarray):
    return a.ctypes.data_as(C.c_void_p)


def pack_text(text: str, start_ms: int = 0) -> tuple[bytes, str]:
    out, skipped = np.zeros(4096, np.uint8), C.create_string_buffer(1000)
    n = lib().nasc_pack_text(text.encode(), start_ms, p(out), len(out), skipped, len(skipped))
    assert n >= 0
    return out[:n].tobytes(), skipped.value.decode()


def unpack_text(msg: bytes) -> str | None:
    out = C.create_string_buffer(8000)
    return out.value.decode() if lib().nasc_unpack_text(msg, len(msg), out, len(out)) >= 0 else None


def send(voice: np.ndarray, msg: bytes, burst_s: int = 1, prep: bool = True) -> np.ndarray:
    x = np.ascontiguousarray(voice, float)
    out = np.zeros(lib().nasc_send_len(len(x), len(msg), burst_s))
    n = lib().nasc_send(p(x), len(x), msg, len(msg), burst_s, int(prep), p(out))
    assert n > 0, n
    return out[:n]


def receive(pcm: np.ndarray) -> Received:
    x, r = np.ascontiguousarray(pcm, float), Received()
    assert lib().nasc_receive(p(x), len(x), C.byref(r), None) >= 0
    return r


def read_hiss(pcm: np.ndarray) -> tuple[Info, np.ndarray]:
    x, i = np.ascontiguousarray(pcm, float), Info()
    r = lib().nasc_rx_new()
    assert lib().nasc_rx_read(r, p(x), len(x), None) > 0
    lib().nasc_rx_get(r, C.byref(i))
    llr = np.ctypeslib.as_array(i.llr, (i.slots, 120)).copy()
    lib().nasc_rx_free(r)
    return i, llr


def speak(pcm: np.ndarray, text: str, df_hz: float = 0.0) -> np.ndarray:
    with open(os.path.join(DOCS, "nascosto-voice.bin"), "rb") as f:
        data = f.read()
    assert lib().nasc_voice_set(data, len(data)) == 1
    x = np.ascontiguousarray(pcm, float)
    y = np.zeros_like(x)
    assert lib().nasc_speak(p(x), len(x), df_hz, text.encode(), p(y), None) >= 0
    return y
