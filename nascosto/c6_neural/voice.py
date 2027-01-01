"""Received audio + phonemes -> speech, with three networks: one places the phonemes in time, one makes a clean mel
spectrum of the noisy audio and the phonemes, and Vocos plays that. SPDX-License-Identifier: MIT"""
from __future__ import annotations

import os
from typing import Sequence

import numpy as np
from scipy.signal import resample_poly

from nascosto.contracts import PhonemeEvent

from .features import features, tuned
from .place import NEAR_MS, UNKNOWN, frames, phones, place

FILES = (
    "place.onnx",
    "mel.onnx",
    "vocos.onnx",
)
N_FFT, HOP = 1024, 256      # Vocos, 24 kHz
# How far to believe the audio, by the voice's level over the noise in dB. A voice under the noise says the words wrong if the
# networks listen to nothing else, and isn't the talker's if they don't listen at all.
HEARD_WHEN = (              # of when things were said
    (-12.0, 0.0),
    (-9.0, 0.3),
    (-6.0, 0.3),
    (-4.0, 1.0),
)
HEARD_HOW = (               # of how they sounded: the share of the spectrum made with the audio, against the one made without
    (-13.0, 0.0),
    (-10.0, 0.5),
    (-6.0, 0.5),
    (-4.0, 1.0),
)
PEAK = 0.6                  # of full scale, whatever the level
ROUGH_TIMES_DB = -5.0       # under this the events' own times, found in the same noise, are worth nothing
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


def _share(table: Sequence[tuple[float, float]], level_db: float) -> float:
    return float(np.interp(level_db, *zip(*table)))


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
        level_db: the voice over the noise, as Receiver estimates it. The weaker it is, the less the audio has to say, as it
        would garble the words; from about -13 dB down they are spoken from the message alone.
        Without events it cleans up the audio as well as it can by itself."""
        x = features(tuned(pcm, df_hz))
        said = phones(events)
        if said:
            ids = np.array([[p.ph_id for p in said]], np.int64)
            marks = np.array([[p[1:5] for p in said]], np.float32)
            odds, log_frames = self._place.run(None, {"audio": x[None], "ids": ids, "marks": marks})
            level = np.inf if level_db is None else level_db
            spans = place(odds[0] * _share(HEARD_WHEN, level), log_frames[0], said, None if level < ROUGH_TIMES_DB else NEAR_MS)
            heard = _share(HEARD_HOW, level)
            ids, flags = frames(said, spans, len(x))
        else:
            heard, spans, ids, flags = 1.0, None, np.full(len(x), UNKNOWN, np.int64), np.zeros((len(x), 6), np.float32)
        mel = np.zeros((), np.float32)
        for share, audio in (
            (heard, x),
            (1 - heard, np.zeros_like(x)),
        ):
            if share > 0:
                mel = mel + np.float32(share) * self._mel.run(None, {"audio": audio[None], "ids": ids[None], "flags": flags[None]})[0]
        re, im = self._vocos.run(None, {"mel": mel})
        y = resample_poly(overlap_add(re[0] + 1j * im[0]), 2, 3)
        y = np.concatenate([y, np.zeros(max(0, len(pcm) - len(y)))])[:len(pcm)]
        self.last = {
            "said": said,
            "spans": spans,
            "mel": mel[0],
        }
        # without the audio the networks speak far more quietly than with it
        return (y * PEAK / max(float(np.abs(y).max()), 1e-3)).astype(np.float32)
