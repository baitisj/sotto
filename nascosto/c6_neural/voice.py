"""Received audio + phonemes -> speech, with three networks: one places the phonemes in time, one makes a clean mel
spectrum of the noisy audio and the phonemes, and Vocos plays that. SPDX-License-Identifier: MIT"""
from __future__ import annotations

import os
from typing import Sequence

import numpy as np
from scipy.signal import resample_poly

from nascosto.contracts import PhonemeEvent

from .features import features, tuned
from .place import UNKNOWN, frames, phones, place

FILES = (
    "place.onnx",
    "mel.onnx",
    "vocos.onnx",
)
N_FFT, HOP = 1024, 256      # Vocos, 24 kHz
DEAF_DB = -5.8              # a voice this far under the noise says the words wrong if the networks listen to it
FAINT_TRUST = 0.3           # under it, this much is still believed of what is heard of when things were said,
LOST_DB, LOST_KNEE = -12.0, 3.0     # and from here down nothing; 3 dB higher, all of that again
WINDOW = 0.5 - 0.5 * np.cos(2 * np.pi * np.arange(N_FFT) / N_FFT)


def find_voice(folder: str | None = None) -> str | None:
    """The folder with the networks: the one given, or $NASCOSTO_VOICE; None if they aren't all there."""
    folder = folder or os.environ.get("NASCOSTO_VOICE")
    return folder if folder and all(os.path.isfile(os.path.join(folder, f)) for f in FILES) else None


def overlap_add(spec: np.ndarray) -> np.ndarray:
    """[N_FFT / 2 + 1, frames] -> audio; frame k is centred on sample k * HOP."""
    f = np.fft.irfft(spec, N_FFT, axis=0).T * WINDOW
    y, w = np.zeros((2, N_FFT + HOP * (len(f) - 1)))
    for k, a in enumerate(f):
        y[k * HOP:k * HOP + N_FFT] += a
        w[k * HOP:k * HOP + N_FFT] += WINDOW ** 2
    inside = slice(N_FFT // 2, len(y) - N_FFT // 2)
    return y[inside] / np.maximum(w[inside], 1e-8)


class NeuralVoice:
    def __init__(self, folder: str, threads: int = 2):
        import onnxruntime as ort
        o = ort.SessionOptions()
        o.intra_op_num_threads = threads
        found = find_voice(folder)
        if found is None:
            raise FileNotFoundError(f"{folder} needs {', '.join(FILES)}; see nascosto/c6_neural/README.md")
        self._place, self._mel, self._vocos = (
            ort.InferenceSession(os.path.join(found, f), o, providers=["CPUExecutionProvider"]) for f in FILES)
        self.last: dict = {}        # what the last call made on the way, for tests and plots

    def speak(self, pcm: np.ndarray, events: Sequence[PhonemeEvent], df_hz: float = 0.0,
              level_db: float | None = None) -> np.ndarray:
        """pcm: as received, 16 kHz; events: what was said, with rough times; df_hz: how far off the tuning is.
        level_db: the voice over the noise, as Receiver estimates it. Well under the noise the words are spoken from the
        message alone, at a usual pace and in a voice that isn't the talker's: the audio would only garble them.
        Without events it cleans up the audio as well as it can by itself."""
        x = features(tuned(pcm, df_hz))
        said = phones(events)
        if said:
            ids = np.array([[p.ph_id for p in said]], np.int64)
            marks = np.array([[p[1:5] for p in said]], np.float32)
            odds, log_frames = self._place.run(None, {"audio": x[None], "ids": ids, "marks": marks})
            faint = level_db is not None and level_db < DEAF_DB
            if faint:
                trust = FAINT_TRUST * float(np.clip((level_db - LOST_DB) / LOST_KNEE, 0, 1))
                spans = place(odds[0] * trust, log_frames[0], said, None)       # the rough times come from the same noise
                x = np.zeros_like(x)
            else:
                spans = place(odds[0], log_frames[0], said)
            ids, flags = frames(said, spans, len(x))
        else:
            spans, ids, flags = None, np.full(len(x), UNKNOWN, np.int64), np.zeros((len(x), 6), np.float32)
        mel = self._mel.run(None, {"audio": x[None], "ids": ids[None], "flags": flags[None]})[0]
        re, im = self._vocos.run(None, {"mel": mel})
        y = resample_poly(overlap_add(re[0] + 1j * im[0]), 2, 3)
        y = np.concatenate([y, np.zeros(max(0, len(pcm) - len(y)))])[:len(pcm)]
        self.last = {
            "said": said,
            "spans": spans,
            "mel": mel[0],
        }
        return (y / max(1.0, np.abs(y).max() / 0.99)).astype(np.float32)
