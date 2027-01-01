"""Unit and false-alarm tests for asymmetric 2:1 two-layer interleaved Polar FEC.
SPDX-License-Identifier: MIT"""
from __future__ import annotations

import numpy as np

from nascosto.c2_fec import Group, InterleaveConfig, InterleavedFec, interleave as I
from nascosto.contracts import HISS_LLR_PER_NAT, HissSlotRx, PhonemeEvent, WmSlotRx
from nascosto.c1_phoneme import symbols as S
from nascosto.pipeline.link import PipelineConfig, _split_events_two_layer


def _to_rx(bits: np.ndarray, sigma_h: float, rng: np.random.Generator):
    n = len(bits)
    s_h = 2.0 * bits[:, :120] - 1.0
    y_h = s_h + rng.normal(0.0, sigma_h, s_h.shape)
    L_h = 2.0 * y_h / (sigma_h ** 2)
    q_h = np.clip(np.round(L_h * HISS_LLR_PER_NAT), -127, 127).astype(int)
    hiss = [HissSlotRx(j, tuple(v), 0.0, 0.0) for j, v in enumerate(q_h.tolist())]
    modeh = [WmSlotRx(j, 0, 0, (), 0.0, 0.0, 0.0) for j in range(n)]
    return hiss, modeh


def test_asymmetric_two_layer_roundtrip_and_layer1_survival():
    rng = np.random.default_rng(13)
    cfg = InterleaveConfig(
        block_sizes=(12, 16, 20, 24, 28),
        coded_bits=4096,
        list_size=64,
        group_sizes=(2,),
        spans=(128, 192, 256),
        min_block_info=0.0,
        unequal_two_layer=True,
    )
    fec = InterleavedFec(cfg)
    p0 = rng.bytes(12)  # smaller Layer 0 (2/3 of places)
    p1 = rng.bytes(26)  # larger Layer 1 (1/3 of places)
    grp = [Group(0, 192, 2)]
    grid = I.encode([p0, p1], grp, 192, cfg)

    # Moderate noise: both layers decode with independent sizes
    h_rx, m_rx = _to_rx(grid, sigma_h=2.5, rng=rng)
    blocks = fec.decode_hiss(h_rx, m_rx, pattern_row=0)
    assert [b.payload for b in blocks] == [p0, p1]

    # Erase Layer 1 completely: Layer 0 still decodes cleanly on its own
    block_map, _ = I._layout(192, 2, cfg.coded(12), True)
    bmat = block_map.reshape(192, I.COLS)
    h_erased = []
    for j, s in enumerate(h_rx):
        arr = np.array(s.llr, int)
        arr[bmat[j, :120] == 1] = 0
        h_erased.append(HissSlotRx(j, tuple(arr.tolist()), 0.0, 0.0))
    blocks_l0 = fec.decode_hiss(h_erased, m_rx, pattern_row=0)
    assert [b.payload for b in blocks_l0] == [p0]


def test_asymmetric_two_layer_no_false_alarms_on_noise():
    rng = np.random.default_rng(99)
    cfg = InterleaveConfig(
        block_sizes=(12, 16, 20, 24, 28),
        coded_bits=4096,
        list_size=32,
        group_sizes=(2,),
        spans=(128, 192, 256),
        unequal_two_layer=True,
    )
    for trial in range(6):
        llr = np.zeros((256, I.COLS), np.float32)
        llr[:, :120] = rng.normal(0.0, 0.3, (256, 120))
        found = I.decode(llr, pattern_row=trial % 64, cfg=cfg)
        assert found == [], f"false alarm on noise trial {trial}: {found}"


def test_split_events_two_layer_preserves_words():
    # Build 6 synthetic words separated by S.SPACE
    ev = [PhonemeEvent(S.BOS, 0, 10, 255)]
    t = 10
    for w in range(6):
        if w > 0:
            ev.append(PhonemeEvent(S.SPACE, t, 1, 254))
        ev.append(PhonemeEvent(S.ID["t"], t, 50, 254))
        ev.append(PhonemeEvent(S.ID["a"], t + 50, 80, 254))
        t += 150
    ev.append(PhonemeEvent(S.EOS, t, 1, 255))

    ev1, ev2 = _split_events_two_layer(ev)
    assert ev1 and ev2
    assert ev1[-1].ph_id == S.EOS
    assert ev2[0].ph_id == S.BOS
    cfg = PipelineConfig(two_layer=True)
    assert cfg.interleaved_fec().cfg.unequal_two_layer is True
