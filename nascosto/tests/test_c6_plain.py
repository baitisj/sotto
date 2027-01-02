"""The neural voice in plain C, as Python callers use it. SPDX-License-Identifier: MIT"""
from __future__ import annotations

import os

import numpy as np
import pytest

from nascosto.c1_phoneme import WordCodec
from nascosto.c6_neural import PlainVoice, PlainVoiceError, plain
from nascosto.tests import clib


def test_speaks_events_as_the_c_speaks_their_words():
    codec = WordCodec(anchor_interval_ms=None, espeak=False)
    msg = codec.pack_text("good morning")
    pcm = np.random.default_rng(1).normal(0, 0.05, 20000)
    y = PlainVoice().speak(pcm, codec.unpack(msg), 30.0)
    assert np.allclose(y, clib.speak(pcm, clib.unpack_text(msg), 30.0), atol=1e-3)


def test_too_short_a_take_is_refused():
    with pytest.raises(PlainVoiceError, match="quarter of a second"):
        PlainVoice().speak(np.zeros(100), [])


def test_no_compiler(monkeypatch, tmp_path):
    monkeypatch.setenv("XDG_CACHE_HOME", str(tmp_path))
    monkeypatch.setenv("PATH", str(tmp_path))
    monkeypatch.delenv("CC", raising=False)
    assert not plain.available()
    with pytest.raises(PlainVoiceError, match="install gcc or clang"):
        plain.build()


def test_a_failed_compile_leaves_nothing(monkeypatch, tmp_path):
    monkeypatch.setenv("XDG_CACHE_HOME", str(tmp_path))
    monkeypatch.setenv("CC", "false")
    with pytest.raises(PlainVoiceError, match="could not compile"):
        plain.build()
    assert os.listdir(tmp_path / "nascosto") == []
