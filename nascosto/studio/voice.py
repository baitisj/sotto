"""Fetch the neural voice (nascosto/c6_neural), so Decode speaks more like the talker. SPDX-License-Identifier: MIT

get_voice() works as recognizer.get_recognizer() does: the networks go to models/<MODEL>/ under
~/.local/share/nascosto-studio/, from sotto's GitHub release, each checked against a pinned SHA-256, and
onnxruntime to the app's own packages when this Python lacks it. Until then C6's own synthesizer speaks.

nascosto-voice-1, the one before, garbles the words of weak signals with this code. Its release also holds the optional
language model (recognizer.LM_URL).
"""
from __future__ import annotations

import importlib.util
import os
import threading

from nascosto.c6_neural import find_voice

from . import recognizer as R
from .config import data_dir

MODEL = "nascosto-voice-2"
URL = f"https://github.com/baitisj/sotto/releases/download/{MODEL}"
FILES = {                                # name: bytes, SHA-256
    "place.onnx": (22753119, "fe140a5cdefd386513c927a40efa34d3b8c095a8499878225c677402ab2543c9"),
    "mel.onnx": (28400752, "fd44c1aa52c1cb68da786570f4bdf4172edd8858c55f6a200506590c37164390"),
    "vocos.onnx": (54156398, "4efdbef7d5499c5d0caa81500b9ef67945bb89862e7645663fa6692759bd4997"),
    "LICENSE.txt": (1677, "7178cb82431d0bd310356efab8fc8f16bfc12485ae15d10474ae9fb1ac38347f"),
}
PACKAGES = {                             # module: what pip installs
    "onnxruntime": "onnxruntime==1.32.0",
}


def model_dir() -> str:
    return os.path.join(data_dir(), "models", MODEL)


def voice_dir() -> str | None:
    """The folder to load: $NASCOSTO_VOICE if it has the networks, else the one fetched here; None without either."""
    return find_voice() or find_voice(model_dir())


def missing_packages() -> list[str]:
    R.use_packages()
    return [m for m in PACKAGES if importlib.util.find_spec(m) is None]


def ready() -> bool:
    return voice_dir() is not None and not missing_packages()


def get_voice(progress: R.Progress = None, cancel: threading.Event | None = None) -> str:
    """Fetch whatever is missing; returns the voice's folder."""
    say = progress or (lambda _m: None)
    cancel = cancel or threading.Event()
    if voice_dir() is None:
        R.fetch(model_dir(), URL, FILES, "the voice", say, cancel)
    need = missing_packages()
    if need:
        R.install(need, PACKAGES, "the voice", missing_packages, say, cancel)
    return voice_dir()
