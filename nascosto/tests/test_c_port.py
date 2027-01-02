"""nascosto/c against the Python it is ported from: each part, and each end with the other's. SPDX-License-Identifier: MIT"""
from __future__ import annotations

from functools import lru_cache
import json
import os
import re
import shutil
import subprocess

import numpy as np
import pytest

pytest.importorskip("fcntl")
if shutil.which("cc") is None or shutil.which("make") is None:
    pytest.skip("needs cc and make", allow_module_level=True)

from nascosto.c1_phoneme import WordCodec
from nascosto.c2_fec import interleave as I
from nascosto.c2_fec import polar, slot_weights
from nascosto.c3_wm_tx import PitchPhaseEmbedder, TrebleLift
from nascosto.c3_wm_tx.hiss import burst
from nascosto.c4_channel import HfSsbChannel
from nascosto.c5_wm_rx.hissrx import HissReader
from nascosto.c7_eval import runner as C7
from nascosto.contracts import ChannelConfig, HissSlotTx
from nascosto.pipeline.link import PipelineConfig, Receiver, Transmitter, cut
from nascosto.pipeline.voice_prep import prepare
from nascosto.tests import clib
from nascosto.tests.clib import lib, p

TEXT = "the quick brown fox jumps over the lazy dog near the radio tower at noon"
RARE = "hello shtchiptsov there vanslyperken tardigrades"
CASES = [
    (1, -10.0),
    (0, -1.0),
]


@lru_cache(maxsize=1)
def voice() -> np.ndarray:
    return np.asarray(dict(C7.load_corpus())["libri_2428_m"], float)


def air(x: np.ndarray, snr: float) -> np.ndarray:
    cfg = ChannelConfig(snr_db=snr, cfo_hz=50.0, filter_preset="ssb_crystal8", seed=1)
    return np.asarray(HfSsbChannel(level_s=len(voice()) / 16000).apply(np.asarray(x, np.float32), cfg), float)


@pytest.mark.parametrize("n", [12, 194, 1009, 34304])
def test_fft(n):
    rng = np.random.default_rng(n)
    x = rng.normal(size=n) + 1j * rng.normal(size=n)
    for inv, want in ((0, np.fft.fft(x)), (1, np.fft.ifft(x))):
        y = x.copy()
        assert lib().nasc_fft(p(y), n, inv) >= 0
        assert np.abs(y - want).max() < 1e-6 * np.abs(want).max()


@pytest.mark.parametrize("n", [1024, 2048, 4096])
def test_polar(n):
    rng = np.random.default_rng(n)
    info = rng.integers(0, 2, (1, 144)).astype(np.uint8)
    coded = np.zeros(n, np.uint8)
    lib().nasc_polar_encode(p(info), 144, p(coded), n)
    assert (coded == polar.encode(info, n)[0]).all()
    soft = ((2.0 * coded - 1) * 0.5 + rng.normal(0, 1, n) * 0.5).astype(np.float32) * (1024 / n) ** 0.5
    got = np.zeros((32, 144), np.uint8)
    assert lib().nasc_polar_decode(p(soft), n, 144, 32, p(got)) == 32
    want = polar.decode(soft[None], 144, 32, "boxplus")[0]
    assert (got[0] == want[0]).all() and (got[0] == info[0]).all()


@pytest.mark.parametrize("size", [21, 46, 100, 300])
def test_plan_and_encode(size):
    rng = np.random.default_rng(size)
    cfg = I.InterleaveConfig(min_block_info=0.0)
    msg, w = rng.bytes(size), rng.random(700)
    packets = I.cut(msg, cfg)
    groups, mine = I.plan(w, len(packets), cfg), (clib.Group * 64)()
    m = lib().nasc_plan(p(w), 700, len(packets), mine)
    assert [(g.start_slot, g.span, g.n_blocks) for g in groups] == [(g.start, g.span, g.blocks) for g in mine[:m]]
    bits = np.zeros((700, 168), np.uint8)
    lib().nasc_fec_encode(msg, size, mine, m, 4096, 700, p(bits))
    assert (bits == I.encode(packets, groups, 700, cfg)).all()


def test_sender():
    v = voice()
    lifted = np.zeros_like(v)
    lib().nasc_lift(p(v), len(v), p(lifted))
    want = TrebleLift().push(v)
    assert np.abs(lifted - want).max() < 1e-9
    mine = np.array(want)
    lib().nasc_prepare(p(mine), len(mine))
    z = np.ascontiguousarray(prepare(want), float)
    assert np.abs(mine - z).max() < 1e-5
    slots = len(z) // 512
    bits = np.random.default_rng(1).integers(0, 2, (slots, 120)).astype(np.uint8)
    w = np.zeros(slots)
    lib().nasc_slot_weights(p(z), len(z), p(w))
    assert np.abs(w - slot_weights(z)).max() < 1e-5
    y = z.copy()
    lib().nasc_add_hiss(p(z), p(y), len(z), p(bits), slots, 120)
    hiss = [HissSlotTx(j, tuple(b.tolist())) for j, b in enumerate(bits)]
    assert np.abs(y - PitchPhaseEmbedder().embed(z, [], hiss=hiss)).max() < 1e-5
    b = np.zeros(lib().nasc_burst_len(32))
    lib().nasc_burst(p(bits), 32, 120, 7, p(b))
    assert np.abs(b - burst(bits[:32], 7)).max() < 1e-4


def test_words():
    codec = WordCodec(anchor_interval_ms=None)
    for text in (
        TEXT,
        RARE,
        "We met at 1950 or 2027 with 305 friends, running 100 watts into a dipole.",
    ):
        msg, skipped = clib.pack_text(text, 900)
        assert not skipped
        words = " ".join(w[0] for w in codec._read_units(msg)[2])
        assert clib.unpack_text(msg) == words
        assert clib.unpack_text(codec.pack_text(text)) == words
    assert clib.unpack_text(clib.pack_text(TEXT)[0]) == TEXT
    assert clib.unpack_text(b"") is None


def test_words_reads_any_bytes():
    rng = np.random.default_rng(5)
    for n in range(300):
        clib.unpack_text(rng.bytes(n % 90))


@pytest.mark.parametrize("burst_s,snr", CASES)
def test_reads_what_python_sends(burst_s, snr):
    msg, _ = clib.pack_text(TEXT)
    cfg = PipelineConfig(burst_s=burst_s)
    x = air(Transmitter(cfg=cfg).send(voice().astype(np.float32), events=[], packets=cut(msg, cfg.interleaved_fec().cfg)).pcm, snr)
    llr, start, info = HissReader().read(x)
    mine, soft = clib.read_hiss(x)
    assert (mine.start, mine.row) == (start, info["pattern_row"])
    assert (mine.burst_end or None, mine.burst_units) == info["burst"] or not burst_s
    assert mine.df == pytest.approx(info["df"], abs=0.01)
    assert mine.evidence == pytest.approx(info["evidence"], rel=1e-3)
    assert soft.shape == llr.shape and np.abs(soft - llr).max() < 1e-2
    r = clib.receive(x)
    assert r.whole and bytes(r.msg[: r.msg_len]) == msg


@pytest.mark.parametrize("burst_s,snr", CASES)
def test_python_reads_what_it_sends(burst_s, snr):
    msg, _ = clib.pack_text(TEXT)
    x = air(clib.send(voice(), msg, burst_s), snr)
    h = Receiver(PipelineConfig(burst_s=burst_s)).listen(x)
    assert h.whole and b"".join(b.payload for b in h.blocks) == msg
    r = clib.receive(x)
    assert r.whole and bytes(r.msg[: r.msg_len]) == msg


def test_several_packets_and_no_hiss():
    msg = np.random.default_rng(2).bytes(100)
    r = clib.receive(air(clib.send(voice(), msg, 1), -3.0))
    assert r.whole and r.packets > 1 and bytes(r.msg[: r.msg_len]) == msg
    r = clib.receive(air(voice(), 10.0))
    assert not r.whole and not r.packets


@pytest.mark.parametrize("fading", [0, 1, 2, 3])
def test_channel_level(fading):
    """The demo's channel: the noise is snr_db below the voice in 300-2700 Hz, and fading keeps the mean power."""
    v = voice()

    def band(x):
        s, f = np.abs(np.fft.rfft(x)) ** 2, np.fft.rfftfreq(len(x), 1 / 16000)
        return s[(f >= 300) & (f <= 2700)].sum()

    quiet = []
    for seed in range(1, 9 if fading else 2):
        runs = []
        for snr in (200.0, 5.0):
            x = v.copy()
            assert lib().nasc_channel(p(x), len(x), snr, 0.0, 0, fading, 0, seed) == 1
            runs.append(x)
        assert 10 * np.log10(band(v) / band(runs[1] - runs[0])) == pytest.approx(5.0, abs=0.3)
        quiet.append(band(runs[0]) / band(v))
    assert 10 * np.log10(np.mean(quiet)) == pytest.approx(0.0, abs=2.0 if fading else 0.05)


@pytest.mark.skipif(shutil.which("node") is None, reason="needs node 22")
def test_wasm(tmp_path):
    """The page's own build sends what the native library does, and reads it."""
    major = int(re.match(r"v(\d+)", subprocess.check_output(["node", "--version"], text=True))[1])
    if major < 22:
        pytest.skip("needs node 22")
    v = voice().astype(np.float32)
    v.tofile(tmp_path / "v.f32")
    script = os.path.join(clib.ROOT, "c", "check_wasm.mjs")
    r = subprocess.run(["node", script, str(tmp_path / "v.f32"), TEXT, str(tmp_path / "out.f32")], capture_output=True, text=True)
    assert r.returncode == 0, r.stdout + r.stderr
    out = np.fromfile(tmp_path / "out.f32", np.float32)
    want = clib.send(v, clib.pack_text(TEXT)[0], 1)
    assert out.shape == want.shape and np.abs(out - want).max() < 1e-5


def test_how_words_sound():
    """The committed list is what the front end says, and a message's words give the phonemes the Python's receiver gets."""
    from nascosto.c.voice_file import sounds
    with np.load(os.path.join(clib.DOCS, "nascosto-sounds.npz")) as z:
        assert np.array_equal(z["sounds"], sounds())
    codec = WordCodec(anchor_interval_ms=None, espeak=False)
    for text in (
        TEXT,
        RARE,
    ):
        msg = codec.pack_text(text)
        out = np.zeros(2000, np.uint8)
        n = lib().nasc_text_sounds(clib.unpack_text(msg).encode(), p(out), len(out))
        assert out[1:n].tolist() == [e.ph_id for e in codec.unpack(msg)][1:-1]


@lru_cache(maxsize=1)
def noisy() -> tuple[np.ndarray, str]:
    with open(os.path.join(clib.ROOT, "data", "transcripts.json"), encoding="utf-8") as f:
        text = json.load(f)["clips"]["libri_2428_m"]["text"]
    return air(prepare(voice()), 0.0), clib.unpack_text(clib.pack_text(text.lower())[0])


def test_voice_is_clearer_than_what_came_in():
    from pystoi import stoi
    x, text = noisy()
    y = clib.speak(x, text, 50.0)
    assert np.abs(y).max() == pytest.approx(0.6)
    assert stoi(voice(), y, 16000) > max(0.72, stoi(voice(), x, 16000) + 0.1)


def test_voice_matches_the_networks():
    """Against the full-size ONNX files, when $NASCOSTO_VOICE has them: its waves drift, its speech does not."""
    pytest.importorskip("onnxruntime")
    from pystoi import stoi
    from nascosto.c6_neural import NeuralVoice, find_voice
    if find_voice() is None:
        pytest.skip("needs $NASCOSTO_VOICE")
    x, text = noisy()
    codec = WordCodec(anchor_interval_ms=None, espeak=False)
    want = NeuralVoice(find_voice()).speak(x, codec.unpack(codec.pack_text(text)), 50.0)
    assert stoi(want, clib.speak(x, text, 50.0), 16000) > 0.93
