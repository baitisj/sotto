"""The burst: hiss by itself after the voice, for very weak signals (PipelineConfig.burst_s). SPDX-License-Identifier: MIT"""
from __future__ import annotations

from dataclasses import replace

import numpy as np
import pytest

from nascosto.c2_fec import InterleavedFec, plan_burst
from nascosto.c3_wm_tx.hiss import BURST_UNIT, SLOT, SR, burst
from nascosto.c4_channel import HfSsbChannel
from nascosto.c5_wm_rx import WmReceiver
from nascosto.c7_eval import runner as C7
from nascosto.contracts import HISS_LLR_PER_NAT, ChannelConfig, HissSlotRx
from nascosto.pipeline.link import PipelineConfig, Receiver, Transmitter

WEAK = PipelineConfig(burst_s=1)
RNG = np.random.default_rng(5)
MESSAGE = [RNG.bytes(46)]


@pytest.fixture(scope="module")
def voice():
    return np.asarray(dict(C7.load_corpus())["libri_2428_m"], np.float32)


@pytest.fixture(scope="module")
def sent(voice):
    return Transmitter(cfg=WEAK).send(voice, events=[], packets=MESSAGE)


def heard(sent, n_voice: int, snr_db: float, seed: int = 1, **kw) -> np.ndarray:
    """snr_db: over the voice's mean, as without a burst."""
    from nascosto.c4_channel.channel import band_power
    more = 10 * np.log10(band_power(sent.pcm, SR) / band_power(sent.pcm[:n_voice], SR))
    cfg = ChannelConfig(snr_db=snr_db + float(more), cfo_hz=50.0, filter_preset="ssb_crystal8", seed=seed, **kw)
    return np.asarray(HfSsbChannel().apply(sent.pcm, cfg), np.float32)


def test_burst_is_at_full_power_and_in_band():
    x = burst(RNG.integers(0, 2, (BURST_UNIT, 120)), 7)
    spec = np.abs(np.fft.fft(x, 2 * len(x)))
    f = np.abs(np.fft.fftfreq(2 * len(x), 1 / SR))
    env = np.abs(np.fft.ifft(np.fft.fft(x, 2 * len(x)) * 2 * (np.fft.fftfreq(2 * len(x)) > 0)))
    assert env.max() < 1.02
    middle = x[2 * SLOT:-2 * SLOT]
    assert 10 * np.log10(2 * np.mean(middle ** 2)) > -5.0       # dB under a steady tone of the same peak
    assert np.sum(spec[(f < 280) | (f > 2720)] ** 2) < 1e-3 * np.sum(spec ** 2)
    assert len(burst(np.zeros((0, 120), int), 0)) < 2 * SLOT


def test_the_voice_is_left_as_it_was(voice, sent):
    plain = Transmitter().send(voice, events=[], packets=MESSAGE)
    assert PipelineConfig().burst_s == 0 and len(plain.pcm) == len(voice)
    extra = (len(sent.pcm) - len(voice)) / SR
    assert 1.02 <= extra < 1.11
    env = lambda x: float(np.max(np.abs(x)))
    assert env(sent.pcm) <= 0.851
    a, b = sent.lifted[:len(voice)], plain.lifted
    assert np.corrcoef(a, b)[0, 1] > 0.9999 and 0.9 < np.std(a) / np.std(b) <= 1
    assert not sent.lifted[len(voice) + SLOT:].any()


@pytest.mark.parametrize("cut", (0, 2 * SLOT))
def test_reads_a_signal_10_db_weaker_than_the_hiss_alone(voice, sent, cut):
    y = heard(sent, len(voice), -13.0)
    rx = Receiver(WEAK)
    h = rx.listen(y[:len(y) - cut])
    assert h.whole and [b.payload for b in h.blocks] == MESSAGE
    a, b = h.burst
    assert abs(a - len(voice)) <= 2 * SLOT and b - a > 1.0 * SR
    assert -1050 < h.shift_ms <= 20
    got = rx.speak(h, events=[])
    assert len(got.pcm) == len(y) - cut and not got.pcm[a:b].any()


def test_a_burst_is_not_seen_where_there_is_none(voice):
    plain = Transmitter().send(voice, events=[], packets=MESSAGE)
    for snr in (0.0, 15.0):
        c5 = WmReceiver()
        c5.demodulate_hiss(heard(plain, len(voice), snr))
        assert c5.last_hiss["burst"] == (None, 0)


def test_long_messages_share_the_burst():
    fec = WEAK.interleaved_fec()
    groups = plan_burst(1000, 6, BURST_UNIT, fec.cfg)
    assert [(g.start_slot, g.span, g.n_blocks) for g in groups] == [(488, 448, 4), (936, 64, 2)]
    assert plan_burst(100, 1, BURST_UNIT, fec.cfg)[0].start_slot < 0


@pytest.mark.parametrize("each", (1, 2))
@pytest.mark.parametrize("count", (1, 2, 5))
def test_reads_the_burst_by_itself(each, count):
    rng = np.random.default_rng(10 * each + count)
    from nascosto.c2_fec import burst_config
    cfg = PipelineConfig().interleaved_fec().cfg
    end, units = 10 * BURST_UNIT + each * count * BURST_UNIT, each * count
    packets = [rng.bytes(40) for _ in range(count)]
    tx = InterleavedFec(burst_config(cfg))
    hiss, _, groups = tx.encode_both(packets, [False] * end, np.zeros(end), plan_burst(end, count, each * BURST_UNIT, cfg))
    first, row = 9, 9                       # the receiver comes in at the sender's slot 9
    sigma = 1.4 * np.sqrt(each)
    out = []
    for j, s in enumerate(hiss[first:]):
        x = np.zeros(120)
        if j + first >= end - units * BURST_UNIT:
            x = 2 * (2.0 * np.array(s.bits) - 1 + rng.normal(0, sigma, 120)) / sigma ** 2
        out.append(HissSlotRx(j, tuple(np.clip(np.round(x * HISS_LLR_PER_NAT), -127, 127).astype(int).tolist()), 0.0, 0.0))
    rx = InterleavedFec(cfg)
    rx.burst(end - first, units)
    got = rx.decode_hiss(out, [], row)
    assert [b.payload for b in got] == packets and rx.last_whole
    rx.burst(None)
    assert rx.cfg == cfg and rx.only is None


def test_settings():
    with pytest.raises(ValueError):
        PipelineConfig(burst_s=3)
    with pytest.raises(ValueError):
        PipelineConfig(burst_s=1, two_layer=True)
    with pytest.raises(ValueError):
        replace(WEAK, carriers="modeh")


def test_a_burst_brings_no_more_noise_with_it(voice, sent):
    """C4's level_s: the same noise for the same voice, burst or not."""
    cfg = ChannelConfig(snr_db=-3.0, filter_preset="ssb_crystal8", seed=1)
    for ref in ("mean", "active"):
        powers = []
        for pcm, level_s in (
            (sent.pcm[:len(voice)], None),
            (sent.pcm, len(voice) / SR),
            (sent.pcm, None),
        ):
            powers.append(HfSsbChannel(snr_ref=ref, level_s=level_s).apply_parts(pcm, cfg)["info"]["noise_band_power"])
        assert powers[1] == pytest.approx(powers[0], rel=0.03)
        assert powers[2] > 1.3 * powers[0]
