"""Psychoacoustic-model-guided embedding (race/psycho.py): masking model, deterministic indexing,
strength-only adaptation, and clean loopback. SPDX-License-Identifier: MIT"""
from __future__ import annotations

import numpy as np
import pytest

from nascosto.c3_wm_tx.race import psycho as ps
from nascosto.c3_wm_tx.race.race import Clip, ssb

SR = 16000
SLOT = 512


def vowel(f0: float, seconds: float = 1.6, seed: int = 0) -> np.ndarray:
    """A steady voice with a slow pitch wobble, every harmonic at its own phase."""
    n = int(SR * seconds)
    t = np.arange(n) / SR
    phi = 2 * np.pi * np.cumsum(f0 * (1 + 0.01 * np.sin(2 * np.pi * 2.5 * t))) / SR
    rng = np.random.default_rng(seed)
    x = sum(k ** -0.8 * np.cos(k * phi + rng.uniform(0, 2 * np.pi)) for k in range(1, int(3400 / f0) + 1))
    return 0.2 * x / np.max(np.abs(x))


@pytest.fixture(scope="module")
def clip120():
    x = vowel(120.0)
    c = Clip(x)
    assert (c.f0 > 0).mean() > 0.6
    return c


# ---- the masking model ----

def test_scales_and_spreading():
    f = np.linspace(100, 4000, 50)
    assert np.all(np.diff(ps.bark(f)) > 0) and np.all(np.diff(ps.erb(f)) > 0)
    assert np.allclose(ps.bark_inv(ps.bark(f)), f, atol=1.0)
    assert abs(ps.spread_db(0.0)) < 0.1
    assert ps.spread_db(1.0) > ps.spread_db(-1.0)           # upward spread of masking is wider
    assert ps.spread_db(-3.0) < -40 and -25 < ps.spread_db(3.0) < -15
    assert ps.ath_db(1000.0) < ps.ath_db(100.0)
    assert np.all(np.diff(ps.post_mask_db([0, 32, 64, 128, 200])) > 0)


def test_tone_masks_asymmetrically_and_tonality():
    t = np.arange(SR) / SR
    tone = 0.3 * np.sin(2 * np.pi * 1000 * t)
    mm = ps.MaskModel(tone)
    j = mm.n // 2
    q = mm.part_of(1000.0)
    assert mm.alpha[j, q] > 0.8                                # a tone is tonal
    up, down = mm.part_of(ps.bark_inv(ps.bark(1000) + 3)), mm.part_of(ps.bark_inv(ps.bark(1000) - 3))
    assert mm.T[j, up] > 10 * mm.T[j, down]                    # masks more above than below
    # tone masks noise at -(14.5 + z) dB, give or take the spreading/normalization
    rel = 10 * np.log10(mm.T[j, q] / mm.B[j, q])
    assert -(14.5 + mm.zc[q]) - 6 < rel < -(14.5 + mm.zc[q]) + 6
    noise = 0.05 * np.random.default_rng(0).standard_normal(SR)
    mn = ps.MaskModel(noise)
    assert np.median(mn.alpha) < 0.3                           # white noise is not tonal
    rel_n = np.median(10 * np.log10(mn.T / mn.B))
    assert rel_n > rel + 8                                     # noise masks far better than a tone


def test_post_masking_decays_to_absolute_threshold():
    x = np.zeros(SR)
    x[:SLOT * 8] = 0.3 * np.random.default_rng(1).standard_normal(SLOT * 8)
    mm = ps.MaskModel(x)
    q = mm.part_of(1500.0)
    after = mm.T[8:16, q]
    assert np.all(np.diff(after) <= 1e-30)                     # monotone forward-masking shadow
    assert after[0] < mm.T[7, q] and after[0] > 1e3 * mm.ath[q]
    assert np.isclose(mm.T[20, q], mm.ath[q])                  # gone after ~200 ms


# ---- deterministic indexing, strength-only adaptation ----

def test_order_is_a_function_of_pitch_only():
    p = ps.Params()
    k = np.arange(2, 30)
    a = ps.order_of(k, 120.0, p)
    assert np.array_equal(a, ps.order_of(k, 120.0, ps.Params(margin_db=20.0, fm_res=0.001, dsss_margin_db=30)))
    assert np.all(a[k * 120 < p.pilot_hz] == 0)
    assert np.all(np.diff(a[a > 0]) >= 0)                      # resolved (1 bit) below unresolved (2 bits)
    assert set(a[a > 0]) == {1, 2}


def test_plan_indexing_independent_of_mask_strength(clip120):
    plans = []
    for p in (ps.Params(dsss=False), ps.Params(dsss=False, margin_db=15.0, fm_res=0.003, fm_unres=0.02),
              ps.Params(dsss=False, fm_res=0.05, fm_unres=0.2)):
        _, rd = ps.psycho(clip120, np.random.default_rng(1), p)
        plans.append([(j, k, o) for j, k, o, _ in rd.plan])
        assert len(rd.plan) > 50
        a = np.array(rd.stats["alpha"])
        assert np.all((a >= 0) & (a <= 1))
    assert plans[0] == plans[1] == plans[2]


def test_strict_model_moves_phase_less(clip120):
    q = []
    for p in (ps.Params(dsss=False, fm_res=0.004, fm_unres=0.02, onset=False),
              ps.Params(dsss=False, fm_res=0.05, fm_unres=0.2)):
        y, rd = ps.psycho(clip120, np.random.default_rng(1), p)
        q.append((np.mean(rd.stats["alpha"]), ps.fm_metrics(clip120, clip120.x, y)["fm_lo"]))
    assert q[0][0] < q[1][0] and q[0][1] < q[1][1]


def test_dsss_layout_depends_on_slot_only():
    pn, own = ps.dsss_layout(17, 15)
    pn2, own2 = ps.dsss_layout(17, 15)
    assert np.array_equal(pn, pn2) and np.array_equal(own, own2)
    assert np.bincount(own).min() == np.bincount(own).max() == 10   # 150 dims, 10 per bit
    assert not np.array_equal(ps.dsss_layout(18, 15)[0], pn)


# ---- loopback ----

def test_clean_phase_loopback(clip120):
    y, rd = ps.psycho(clip120, np.random.default_rng(3), ps.Params(dsss=False))
    out = rd(ssb(y), 1e-3)
    for s, d in out[:2]:
        assert len(s) > 30
        assert np.mean((s > 0) != (d > 0)) < 0.05


def test_dsss_below_mask_and_decodes():
    rng = np.random.default_rng(5)
    x = np.zeros(SR)
    x[:SLOT * 10] = vowel(150.0, SLOT * 10 / SR)                # voiced, then a fricative-like noise
    x[SLOT * 10:SLOT * 20] = 0.03 * rng.standard_normal(SLOT * 10)
    c = Clip(x)
    mm = ps.MaskModel(x, c.n)
    p = ps.Params(iss_cap=4.0)
    y, (plan, nb) = ps.add_dsss(c, mm, x.copy(), p, np.random.default_rng(1))
    w = y - x
    assert plan and all(not c.f0[j] for j, _ in plan)
    assert np.all(w[[j for j in range(c.n) if c.f0[j]][0] * SLOT:][:SLOT] == 0)   # voiced slots untouched
    noisy = [j for j, _ in plan if 11 <= j <= 18]
    assert noisy
    for j in noisy:                                           # within ~mask (ISS may add a little)
        wm = ps.MaskModel(np.concatenate([np.zeros(SLOT * j), w[j * SLOT:(j + 1) * SLOT], np.zeros(SLOT * 2)]), j + 1)
        band = (mm.fc > 400) & (mm.fc < 2600)
        assert np.mean(10 * np.log10(wm.B[j, band] / mm.T[j, band])) < 3.0
    s, d = ps.read_dsss((plan, nb), ssb(y), 1.0)
    sel = np.concatenate([np.isin(j, noisy) * np.ones(nb, bool) for j, _ in plan])
    assert np.mean((s[sel] > 0) != (d[sel] > 0)) < 0.1


def test_baseline_dqpsk_split_matches_renderer():
    from nascosto.c3_wm_tx.race.render_examples import dqpsk_split as rend
    c = Clip(vowel(140.0, 1.0, seed=2))
    y, rd = ps.dqpsk_split(c, np.random.default_rng(1), 600.0)
    assert np.allclose(y, rend(c, np.random.default_rng(1), split_hz=600.0))
    s, d = rd(ssb(y), 1e-3)
    assert len(s) > 30 and np.mean((s > 0) != (d > 0)) < 0.05
