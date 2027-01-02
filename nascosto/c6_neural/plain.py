"""The neural voice in plain C (nascosto/c/nasc_voice.c): the same networks in 4 bits, docs/nascosto-voice.bin, with no
ONNX runtime. PlainVoice speaks as NeuralVoice does. The C is compiled once, on first use, into ~/.cache/nascosto/.
SPDX-License-Identifier: MIT"""
from __future__ import annotations

import ctypes as C
from functools import lru_cache
import glob
import hashlib
import os
import platform
import shlex
import shutil
import subprocess
import tempfile
import threading
from typing import Sequence

import numpy as np

from nascosto.contracts import PhonemeEvent

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
WEIGHTS = os.path.join(ROOT, "docs", "nascosto-voice.bin")
SOURCE = os.path.join(ROOT, "nascosto", "c")
KISS = os.path.join(ROOT, "c", "kissfft")
FLAGS = (
    "-std=gnu99",
    "-O3",
    "-ffast-math",
    "-Dkiss_fft_scalar=double",
    "-fPIC",
    "-shared",
)
COMPILERS = (
    "cc",
    "gcc",
    "clang",
)
_BUSY = threading.Lock()    # the C keeps one voice for the whole process


class PlainVoiceError(RuntimeError):
    """Says what to do about it."""


def compiler() -> list[str] | None:
    """$CC, else the first C compiler found."""
    for cc in (os.environ.get("CC", ""), *COMPILERS):
        words = shlex.split(cc)
        if words and shutil.which(words[0]):
            return words
    return None


def sources() -> list[str]:
    c = [f for f in sorted(glob.glob(os.path.join(SOURCE, "nasc_*.c"))) if not f.endswith("nasc_wasm.c")]
    return [*c, os.path.join(KISS, "kiss_fft.c")]


def library() -> str:
    """Where the compiled C goes: a new name whenever the sources change."""
    h = hashlib.sha256(" ".join((platform.system(), platform.machine(), *FLAGS)).encode())
    for f in (*sources(), *sorted(glob.glob(os.path.join(SOURCE, "*.h"))), *sorted(glob.glob(os.path.join(KISS, "*.h")))):
        with open(f, "rb") as fh:
            h.update(fh.read())
    cache = os.environ.get("XDG_CACHE_HOME") or os.path.join(os.path.expanduser("~"), ".cache")
    return os.path.join(cache, "nascosto", f"libnascosto-{h.hexdigest()[:16]}.so")


def available() -> bool:
    """Whether PlainVoice() can work here: its files are in the checkout, and the C is compiled or can be."""
    return os.path.isfile(WEIGHTS) and os.path.isdir(SOURCE) and (compiler() is not None or os.path.isfile(library()))


def build() -> str:
    """Compiles the C if it isn't yet; returns the library."""
    path = library()
    if os.path.isfile(path):
        return path
    cc = compiler()
    if cc is None:
        raise PlainVoiceError("the neural voice needs a C compiler: install gcc or clang")
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with tempfile.TemporaryDirectory(dir=os.path.dirname(path)) as d:
        made = os.path.join(d, "lib.so")
        r = subprocess.run([*cc, *FLAGS, "-I", SOURCE, "-I", KISS, "-o", made, *sources(), "-lm"], capture_output=True, text=True)
        if r.returncode:
            raise PlainVoiceError(f"{cc[0]} could not compile the neural voice: {r.stderr.strip()[-500:]}")
        os.replace(made, path)
    return path


@lru_cache(maxsize=1)
def _load() -> C.CDLL:
    x = C.CDLL(build())
    x.nasc_voice_set.argtypes = [C.c_char_p, C.c_int]
    x.nasc_speak_sounds.argtypes = [C.c_void_p, C.c_int, C.c_double, C.c_char_p, C.c_int, C.c_void_p, C.c_void_p]
    with open(WEIGHTS, "rb") as f:
        data = f.read()
    if x.nasc_voice_set(data, len(data)) != 1:
        raise PlainVoiceError(f"{WEIGHTS} isn't the voice this code expects")
    return x


class PlainVoice:
    def __init__(self):
        with _BUSY:
            self._lib = _load()

    def speak(self, pcm: np.ndarray, events: Sequence[PhonemeEvent], df_hz: float = 0.0) -> np.ndarray:
        """As NeuralVoice.speak(): pcm as received, 16 kHz; events: what was said; df_hz: how far off the tuning is."""
        x = np.ascontiguousarray(pcm, np.float64)
        y = np.zeros_like(x)
        ids = bytes(e.ph_id for e in events)
        with _BUSY:
            n = self._lib.nasc_speak_sounds(x.ctypes.data, len(x), df_hz, ids, len(ids), y.ctypes.data, None)
        if n < 0:
            raise PlainVoiceError("the neural voice needs at least a quarter of a second of audio, and memory for it")
        return y.astype(np.float32)
