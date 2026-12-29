"""Psychoacoustic-model-guided embedding for Nascosto (SPEC.md Section 7, "Further Work").
SPDX-License-Identifier: MIT

An experiment in the style of race.py (whole clips, the receiver is handed the sender's pitch phase,
slot grid and tuning), not the C3 embedder. Three pieces:

1. ``MaskModel``: a lightweight MPEG-1 Model-2 / Johnston-style Bark masking model on the
   300-2700 Hz SSB audio, one 32 ms slot at a time. Half-Bark partition energies, Schroeder
   spreading function (+25 dB/Bark down, -10 dB/Bark up), local-SFM tonality offsets
   (tone masks noise at -(14.5 + z) dB, noise masks noise at -5.5 dB), Terhardt absolute threshold,
   and temporal masking: post-masking 8 + 30 log10(1 + dt / 40 ms) dB below the earlier slot's
   threshold for up to ~200 ms, and 25 dB pre-masking from the next slot. ``T[j, q]`` is the
   noise energy partition ``q`` of slot ``j`` can hide.

2. ``psycho``: adaptive per-harmonic time-differential phase modulation. For every voiced slot and
   harmonic the model gives an allowed phase step

       dtheta_allow = max(dtheta_mask, dtheta_fm)

   * ``dtheta_mask``: the error a step leaves, ``P_k 4 sin^2(dtheta / 2)``, must stay under the
     harmonic's share of ``T`` (harmonics in spectral valleys / post-masking shadows: unlimited).
   * ``dtheta_fm``: a phase step glided over one slot is a transient mistuning of peak
     ``dtheta / (pi T_slot)`` Hz. Resolved harmonics (fewer than ~1 per ERB, the ones the 3b FM
     tremolo comes from) get a ~1-2 % mistuning limit; unresolved harmonics (several per ERB, where
     the ear only hears the envelope) get ~6-8 %. Loudness jumps (onsets/offsets) relax it.

   The *modulation order* is a deterministic function the blind receiver can compute from f0 alone:
   ``N = ERB(k f0) / f0`` harmonics per ERB. Below ``pilot_hz``: unmodulated pilots. Resolved
   (``N < n_qpsk``): 1 bit, a differential step ``+-min(dtheta_allow, pi/2)`` read as
   ``sign(Im(z_j conj z_{j-1}))`` -- decodable for any step size, so the step is a *continuous
   strength* and soft LLRs weight it automatically. Unresolved (``N >= n_qpsk``): pi/4-DQPSK with
   steps scaled by ``alpha in [0.75, 1]`` (still on the right side of both decision axes).
   Optionally (``n_8psk``) strongly unresolved harmonics carry pi/8-D8PSK (3 bits).

3. Masked DSSS: every slot the sender does not phase-mark (``f0 == 0``: fricatives, voicing edges,
   pauses) carries ``dsss_bits`` spread-spectrum bits on 75 DFT bins x (cos, sin) of 344-2656 Hz,
   noise-shaped per bin to ``T(f, j) - dsss_margin`` -- strictly below the instantaneous
   simultaneous + post-masking threshold, so silent pauses (threshold = absolute threshold) get
   essentially nothing, the 50-150 ms shadow after vowels and unvoiced consonants get the most.
   Informed (ISS-style) host cancellation removes host interference that opposes the bit, capped
   at ``iss_cap``. Bit/chip indexing depends on the slot number only.

The blind-receiver invariant holds by construction: which ``(slot, harmonic, bit)`` or
``(slot, dsss bit)`` exists depends only on the slot grid, f0 and fixed tables; the masking model
only sets continuous amplitudes / step sizes.

    python -m nascosto.c3_wm_tx.race.psycho [--clips N] [--json OUT] [NAME ...]

SPDX-License-Identifier: MIT
"""
from __future__ import annotations

import argparse
from concurrent.futures import ProcessPoolExecutor
from dataclasses import dataclass, replace
import json
import os
import sys

import numpy as np

from .. import dsp
from ..embedder import KMAX, SLOT
from ..measure import DATA, load, papr_db
from .race import SNRS, Clip, information, ssb, triplets
from .render_examples import dx_preemph

SR = 16000
T_SLOT = SLOT / SR                                   # 32 ms
STEPS4 = np.array([-3, -1, 1, 3]) * np.pi / 4        # pi/4-DQPSK steps; bits (Re > 0, Im > 0)
STEPS8 = np.array([-7, -5, -3, -1, 1, 3, 5, 7]) * np.pi / 8
DSSS_BINS = np.arange(11, 86)                        # 344 .. 2656 Hz on the 31.25 Hz slot grid


# ---- psychoacoustic scales ----

def bark(f):
    """Zwicker/Terhardt critical-band rate (Bark)."""
    f = np.asarray(f, float)
    return 13.0 * np.arctan(0.00076 * f) + 3.5 * np.arctan((f / 7500.0) ** 2)


def bark_inv(z):
    g = np.linspace(0.0, 8000.0, 16001)
    return np.interp(z, bark(g), g)


def erb(f):
    """Glasberg & Moore equivalent rectangular bandwidth (Hz)."""
    return 24.7 * (4.37 * np.asarray(f, float) / 1000.0 + 1.0)


def spread_db(dz):
    """Schroeder spreading function, dz = maskee - masker in Bark (0 dB peak)."""
    d = np.asarray(dz, float) + 0.474
    return 15.81 + 7.5 * d - 17.5 * np.sqrt(1.0 + d * d)


def ath_db(f):
    """Terhardt absolute threshold of hearing (dB SPL)."""
    k = np.maximum(np.asarray(f, float), 20.0) / 1000.0
    return 3.64 * k ** -0.8 - 6.5 * np.exp(-0.6 * (k - 3.3) ** 2) + 1e-3 * k ** 4


def post_mask_db(dt_ms):
    """How far (dB) the forward-masking threshold has fallen dt_ms after the masker's slot."""
    return 8.0 + 30.0 * np.log10(1.0 + np.asarray(dt_ms, float) / 40.0)


class MaskModel:
    """Masking threshold of the 300-2700 Hz audio per 32 ms slot on half-Bark partitions.

    B[j, q]: signal energy (mean-square share) of partition q in slot j.
    T[j, q]: noise energy partition q can hide (simultaneous + temporal + absolute threshold).
    """

    NFFT = 1024

    def __init__(self, x: np.ndarray, n: int | None = None, lo: float = 250.0, hi: float = 2800.0,
                 step: float = 0.5, ref_spl: float = 70.0, post_ms: float = 200.0,
                 pre_db: float = 25.0, tonal_sfm: float = 12.0) -> None:
        xs = ssb(np.asarray(x, float))
        self.n = n = n or len(xs) // SLOT
        xs = np.pad(xs, (0, max(0, n * SLOT - len(xs))))
        f = np.fft.rfftfreq(self.NFFT, 1 / SR)
        edges = np.arange(bark(lo), bark(hi) + step, step)
        self.edges = edges
        self.zc = (edges[:-1] + edges[1:]) / 2
        self.fc = bark_inv(self.zc)
        nq = len(self.zc)
        part = np.digitize(bark(f), edges) - 1
        ok = (part >= 0) & (part < nq)
        A = np.zeros((len(f), nq))
        A[np.flatnonzero(ok), part[ok]] = 1.0
        self.bw_hz = np.maximum(A.sum(0), 1.0) * SR / self.NFFT

        w = np.hanning(SLOT + 1)[:-1]
        fr = xs[:n * SLOT].reshape(n, SLOT) * w
        X = np.fft.rfft(fr, self.NFFT, axis=1)
        P = np.abs(X) ** 2 / (self.NFFT * np.sum(w * w))
        P[:, 1:-1] *= 2.0                                  # sum over bins = windowed mean square
        self.P, self.f = P, f
        self.B = P @ A

        # local tonality from the spectral flatness within +-0.75 Bark of each partition
        W = (np.abs(bark(f)[:, None] - self.zc[None, :]) <= 0.75).astype(float)
        W /= np.maximum(W.sum(0), 1.0)
        eps = 1e-20
        sfm = 10 * np.log10(np.exp(np.log(P + eps) @ W) / (P @ W + eps) + eps)
        self.alpha = np.clip((-sfm - 3.0) / tonal_sfm, 0.0, 1.0)

        S = 10 ** (spread_db(self.zc[None, :] - self.zc[:, None]) / 10)       # [masker, maskee]
        flat = A.sum(0)
        E = (self.B @ S) / ((flat @ S) / np.maximum(flat, 1.0))
        offset = self.alpha * (14.5 + self.zc) + (1 - self.alpha) * 5.5
        T_inst = E * 10 ** (-offset / 10)

        ms = np.mean(fr ** 2, 1) / np.mean(w ** 2)
        ref = np.percentile(ms, 90) + 1e-20
        self.spl_offset = ref_spl - 10 * np.log10(ref)    # dB SPL = 10 log10(ms) + spl_offset
        self.ath = 10 ** ((ath_db(self.fc) - self.spl_offset) / 10)

        T = T_inst.copy()
        for i in range(1, int(post_ms / (1000 * T_SLOT)) + 1):
            if i >= n:
                break
            T[i:] = np.maximum(T[i:], T_inst[:-i] * 10 ** (-post_mask_db(i * 1000 * T_SLOT - 16) / 10))
        if n > 1:
            T[:-1] = np.maximum(T[:-1], T_inst[1:] * 10 ** (-pre_db / 10))
        self.T_inst = T_inst
        self.T = np.maximum(T, self.ath[None, :])
        self.level_db = 10 * np.log10(ms + 1e-20)

    def part_of(self, f) -> np.ndarray:
        return np.clip(np.digitize(bark(f), self.edges) - 1, 0, len(self.zc) - 1)

    def density(self, j: int, f) -> np.ndarray:
        """Hideable noise power per Hz at frequencies f in slot j."""
        q = self.part_of(f)
        return self.T[j, q] / self.bw_hz[q]


# ---- parameters ----

@dataclass(frozen=True)
class Params:
    preemph: bool = True
    pilot_hz: float = 450.0       # below: unmodulated pilots
    hi_hz: float = 2700.0
    n_qpsk: float = 1.0           # ERB(k f0)/f0 at or above which a harmonic carries pi/4-DQPSK
    n_8psk: float = 99.0          # ... and pi/8-D8PSK
    margin_db: float = 0.0        # extra safety under the masking threshold (phase errors)
    fm_res: float = 0.015         # transient mistuning limit, resolved harmonics (fraction of f)
    fm_unres: float = 0.08        # ... unresolved harmonics
    n_res: float = 0.5            # harmonics per ERB at/below which a harmonic is resolved
    n_unres: float = 2.0          # ... at/above which it is unresolved
    onset: bool = True            # relax the FM limit on loudness jumps
    qpsk_min: float = 0.75        # smallest DQPSK step scale that keeps both decision axes
    track: str = "freeze"         # freeze: phase held against the pitch; natural: offset on top
    dsss: bool = True
    dsss_bits: int = 15
    dsss_margin_db: float = 3.0
    iss_cap: float = 1.0
    dsss_voiced: bool = False     # unused placeholder for inter-harmonic DSSS in voiced slots


def fm_limit(f, f0, p: Params) -> np.ndarray:
    """Transient-mistuning limit (fraction of f) from resolvedness N = ERB(f)/f0."""
    N = erb(f) / f0
    r = np.clip((np.log(N) - np.log(p.n_res)) / (np.log(p.n_unres) - np.log(p.n_res)), 0.0, 1.0)
    return np.exp(np.log(p.fm_res) + r * (np.log(p.fm_unres) - np.log(p.fm_res)))


def order_of(k, f0, p: Params) -> np.ndarray:
    """Bits per harmonic, from pitch only (what a blind receiver knows): 0 pilot, 1, 2 or 3."""
    k = np.asarray(k)
    f = k * f0
    N = erb(f) / f0
    o = np.where(N >= p.n_8psk, 3, np.where(N >= p.n_qpsk, 2, 1))
    return np.where(f < p.pilot_hz, 0, o)


def allowance(c: Clip, mm: MaskModel, zmid: np.ndarray, j: int, ks: np.ndarray, p: Params):
    """Allowed phase step (rad) and SMR (dB) for harmonics ks of voiced slot j."""
    f0 = c.f0[j]
    f = ks * f0
    Pk = 2 * np.abs(zmid[ks, j]) ** 2 + 1e-20
    q = mm.part_of(f)
    allk = np.arange(1, KMAX + 1)
    qa = mm.part_of(allk * f0)
    nh = np.array([max(1, int(np.sum(qa == v))) for v in q])
    share = mm.T[j, q] * 10 ** (-p.margin_db / 10) / nh
    smr = 10 * np.log10(Pk / share)
    d_mask = 2 * np.arcsin(np.minimum(1.0, np.sqrt(share / Pk) / 2))
    tm = 1.0
    if p.onset and j > 0:
        dl = abs(mm.level_db[j] - mm.level_db[j - 1])
        tm = 1.0 + np.clip((dl - 3.0) / 6.0, 0.0, 2.0)
    d_fm = np.pi * T_SLOT * fm_limit(f, f0, p) * f * tm
    return np.maximum(d_mask, d_fm), smr


# ---- the embedder ----

def _gray8(i):
    th = STEPS8[i]
    return np.stack([np.cos(th) > 0, np.sin(th) > 0, np.abs(np.cos(th)) > np.abs(np.sin(th))], -1).astype(int)


def psycho(c: Clip, rng: np.random.Generator, p: Params, mm: MaskModel | None = None):
    """Marked audio and a reader for the psychoacoustic scheme on clip analysis c."""
    mm = mm or MaskModel(c.x, c.n)
    zmid = c.mid(c.z)
    now = np.angle(zmid)
    target = np.full((KMAX + 1, c.n), np.nan)
    prev = np.full(KMAX + 1, np.nan)          # last target (freeze) or offset (natural)
    last = np.full(KMAX + 1, -9)              # last slot that set harmonic k
    plan = []                                 # (j, k, order, bits)
    stats = dict(alpha=[], smr=[], order=[], f=[], amp=[])
    for j in range(c.n):
        if not c.f0[j]:
            continue
        ks = c.ks(j, p.pilot_hz, p.hi_hz)
        if not len(ks):
            continue
        orders = order_of(ks, c.f0[j], p)
        allow, smr = allowance(c, mm, zmid, j, ks, p)
        for k, o, a, s in zip(ks, orders, allow, smr):
            base = prev[k] if last[k] == j - 1 else np.nan
            if o == 0:
                continue
            if np.isnan(base):                # first slot of a run anchors to the natural phase
                step, bits = None, None
                prev[k] = now[k, j] if p.track == "freeze" else 0.0
            else:
                if o == 1:
                    b = int(rng.integers(0, 2))
                    step = (2 * b - 1) * min(a, np.pi / 2)
                    bits = np.array([b])
                    alpha = min(a, np.pi / 2) / (np.pi / 2)
                elif o == 2:
                    sym = int(rng.integers(0, 4))
                    alpha = float(np.clip(a / (3 * np.pi / 4), p.qpsk_min, 1.0))
                    step = STEPS4[sym] * alpha
                    bits = np.array([sym in (1, 2), sym >= 2], int)
                else:
                    sym = int(rng.integers(0, 8))
                    alpha = float(np.clip(a / (7 * np.pi / 8), 0.9, 1.0))
                    step = STEPS8[sym] * alpha
                    bits = _gray8(sym)
                prev[k] = base + step
                plan.append((j, int(k), int(o), bits))
                stats["alpha"].append(alpha), stats["smr"].append(s), stats["order"].append(o)
                stats["f"].append(k * c.f0[j]), stats["amp"].append(abs(zmid[k, j]))
            target[k, j] = prev[k] if p.track == "freeze" else now[k, j] + prev[k]
            last[k] = j
    y = c.turn(target)
    inner = (plan,)
    dplan = None
    if p.dsss:
        y, dplan = add_dsss(c, mm, y, p, rng)

    def reader(r, sigma):
        z = c.mid(c.harmonics(r))
        parts = {1: ([], []), 2: ([], []), 3: ([], []), 4: ([], [])}
        for j, k, o, bits in inner[0]:
            d = z[k, j] * np.conj(z[k, j - 1]) / sigma ** 2
            if o == 1:
                parts[1][0].append([d.imag]), parts[1][1].append(bits)
            elif o == 2:
                parts[2][0].append([d.real, d.imag]), parts[2][1].append(bits)
            else:
                parts[3][0].append([d.real, d.imag]), parts[3][1].append(bits[:2])
                parts[4][0].append([(abs(d.real) - abs(d.imag)) * np.sqrt(0.5)]), parts[4][1].append(bits[2:])
        out = []
        for key in (1, 2, 3, 4):
            s, d = parts[key]
            out.append((np.concatenate(s) if s else np.zeros(0), np.concatenate(d) if d else np.zeros(0)))
        if dplan is not None:
            out.append(read_dsss(dplan, r, sigma))
        return out

    reader.plan, reader.dplan, reader.stats = plan, dplan, stats
    return y, reader


# ---- masked DSSS in the slots that carry no phase marks ----

_TAPER = None


def _basis():
    """[2 * len(DSSS_BINS), SLOT] cos/sin basis under a Tukey taper (no clicks at slot edges)."""
    global _TAPER
    if _TAPER is None:
        t = np.arange(SLOT)
        r = 64
        w = np.ones(SLOT)
        ramp = 0.5 - 0.5 * np.cos(np.pi * (np.arange(r) + 0.5) / r)
        w[:r], w[-r:] = ramp, ramp[::-1]
        arg = 2 * np.pi * DSSS_BINS[:, None] * t[None, :] / SLOT
        _TAPER = (w, np.concatenate([np.cos(arg), np.sin(arg)]) * w)
    return _TAPER


def dsss_layout(j: int, nbits: int):
    """Deterministic chip signs and bit assignment of the 150 dims for slot j (slot index only)."""
    g = np.random.default_rng(0x5EED + 7919 * j)
    nd = 2 * len(DSSS_BINS)
    perm = g.permutation(nd)
    pn = g.choice([-1.0, 1.0], nd)
    owner = np.empty(nd, int)
    owner[perm] = np.arange(nd) % nbits
    return pn, owner


def add_dsss(c: Clip, mm: MaskModel, y: np.ndarray, p: Params, rng: np.random.Generator):
    w, basis = _basis()
    host = ssb(y)
    fbin = DSSS_BINS * SR / SLOT
    mw2 = np.mean(w ** 2)
    out = y.copy()
    plan = []
    for j in range(c.n):
        if c.f0[j]:
            continue
        pn, owner = dsss_layout(j, p.dsss_bits)
        allow = mm.density(j, fbin) * (SR / SLOT) * 10 ** (-p.dsss_margin_db / 10)   # power per bin
        g = np.sqrt(allow / mw2)                    # cos and sin coefficients share one bin's power
        g = np.concatenate([g, g])
        seg = host[j * SLOT:(j + 1) * SLOT]
        bits = rng.integers(0, 2, p.dsss_bits)
        wm = np.zeros(SLOT)
        for b in range(p.dsss_bits):
            m = owner == b
            u = pn[m] @ basis[m]
            v = (pn[m] * g[m]) @ basis[m]
            gv = v @ u
            if gv <= 0:
                continue
            s = 2.0 * bits[b] - 1.0
            hh = (seg @ u) / gv                      # host along the bit, in watermark units
            kappa = s * (1.0 + min(p.iss_cap, max(0.0, -s * hh)))
            wm += kappa * v
        out[j * SLOT:(j + 1) * SLOT] += wm
        plan.append((j, bits))
    return out, (plan, p.dsss_bits)


def read_dsss(dplan, r, sigma):
    plan, nbits = dplan
    _, basis = _basis()
    s, d = [], []
    for j, bits in plan:
        pn, owner = dsss_layout(j, nbits)
        seg = r[j * SLOT:(j + 1) * SLOT]
        proj = basis @ seg
        v = np.array([np.sum(pn[owner == b] * proj[owner == b]) for b in range(nbits)])
        s.append(v / sigma ** 2), d.append(bits)
    return (np.concatenate(s), np.concatenate(d)) if s else (np.zeros(0), np.zeros(0))


# ---- baselines with readers ----

def dqpsk_split(c: Clip, rng: np.random.Generator, split_hz: float = 600.0, hi_hz: float = 2700.0):
    """render_examples.dqpsk_split (same rng use, same audio) plus a 1-slot differential reader."""
    target = np.full((KMAX + 1, c.n), np.nan)
    now = np.angle(c.mid(c.z))
    prev = np.full(KMAX + 1, np.nan)
    plan = []
    for j in range(c.n):
        if not c.f0[j]:
            prev[:] = np.nan
            continue
        for k in c.ks(j, split_hz, hi_hz):
            if np.isnan(prev[k]):
                target[k, j] = now[k, j]
            else:
                sym = int(rng.integers(0, 4))
                target[k, j] = prev[k] + STEPS4[sym]
                plan.append((j, int(k), np.array([sym in (1, 2), sym >= 2], int)))
            prev[k] = target[k, j]
    y = c.turn(target)

    def reader(r, sigma):
        z = c.mid(c.harmonics(r))
        s = [np.array([(z[k, j] * np.conj(z[k, j - 1])).real, (z[k, j] * np.conj(z[k, j - 1])).imag]) / sigma ** 2
             for j, k, _ in plan]
        return (np.concatenate(s), np.concatenate([b for _, _, b in plan])) if s else (np.zeros(0), np.zeros(0))
    reader.plan = plan
    return y, reader


# ---- clean-audio perceptual metrics ----

def _erb_bands(lo=300.0, hi=2700.0, n=16):
    e = np.linspace(np.log(erb(lo)), np.log(erb(hi)), n + 1)
    f = (np.exp(e) / 24.7 - 1) * 1000 / 4.37
    return list(zip(f[:-1], f[1:]))


def envelope_metrics(ref: np.ndarray, y: np.ndarray) -> dict:
    """Per ERB band (300-2700 Hz): 1 - correlation of the <30 Hz temporal envelopes, and the change
    (dB) in 30-150 Hz envelope fluctuation ("roughness") of the marked audio against the reference."""
    n = len(ref)
    F = np.fft.rfftfreq(n, 1 / SR)
    R, Y = np.fft.rfft(ref), np.fft.rfft(y)
    dist, rough = [], []
    fe = np.fft.rfftfreq(n, 1 / SR)
    for a, b in _erb_bands():
        m = (F >= a) & (F < b)
        h = np.zeros(n, complex)
        envs = []
        for S in (R, Y):
            spec = np.zeros(len(F), complex)
            spec[m] = S[m]
            full = np.zeros(n, complex)
            full[:len(F)] = 2 * spec
            envs.append(np.abs(np.fft.ifft(full)))
        E = [np.fft.rfft(e) for e in envs]
        slow = [np.fft.irfft(e * (fe < 30), n) for e in E]
        fast = [np.fft.irfft(e * ((fe >= 30) & (fe < 150)), n) for e in E]
        dist.append(1 - np.corrcoef(slow[0], slow[1])[0, 1])
        r0 = np.mean(fast[0] ** 2) / (np.mean(envs[0]) ** 2 + 1e-20)
        r1 = np.mean(fast[1] ** 2) / (np.mean(envs[1]) ** 2 + 1e-20)
        rough.append(10 * np.log10((r1 + 1e-12) / (r0 + 1e-12)))
        del h
    return dict(env=float(np.mean(dist)), rough=float(np.mean(rough)))


def fm_metrics(c: Clip, ref: np.ndarray, y: np.ndarray) -> dict:
    """Amplitude-weighted RMS of the extra slot-to-slot phase step (as peak FM deviation in Hz over a
    32 ms raised-cosine glide) added to harmonics 300-750 Hz (the FM-tremolo region) and 750-2700 Hz."""
    zr, zy = c.mid(c.harmonics(ref)), c.mid(c.harmonics(y))
    out = {}
    for name, lo, hi in (("fm_lo", 300.0, 750.0), ("fm_hi", 750.0, 2700.0)):
        num = den = 0.0
        for j in range(1, c.n):
            if not (c.f0[j] and c.f0[j - 1]):
                continue
            ks = c.ks(j, lo, hi)
            if not len(ks):
                continue
            dr = zr[ks, j] * np.conj(zr[ks, j - 1])
            dy = zy[ks, j] * np.conj(zy[ks, j - 1])
            e = np.angle(dy * np.conj(dr))
            wgt = np.abs(zr[ks, j]) ** 2
            num += np.sum(wgt * (e / (np.pi * T_SLOT)) ** 2)
            den += np.sum(wgt)
        out[name] = float(np.sqrt(num / max(den, 1e-20)))
    return out


def nmr_metric(mm: MaskModel, ref: np.ndarray, y: np.ndarray) -> dict:
    """Noise-to-mask ratio of the marking error under the reference's own masking threshold."""
    e = ssb(y) - ssb(ref)
    em = MaskModel(e, mm.n)
    loud = mm.B > mm.ath[None, :]
    r = 10 * np.log10((em.B + 1e-20) / mm.T)
    return dict(nmr=float(np.mean(r[loud])), nmr_pos=float(np.mean(r[loud] > 0)))


# ---- benchmark ----

def build(name: str, x: np.ndarray):
    """(reference audio, clip analysis, marked audio, reader, mask model) for scheme name."""
    pre = name.startswith("preemph_") or (name.startswith("psy") and VARIANTS[name].preemph)
    ref = dx_preemph(x) if pre else x
    c = Clip(ref)
    rng = np.random.default_rng(1)
    mm = None
    if name == "layout1":
        y, reader = triplets(c, rng)
    elif name in ("dqpsk600", "preemph_dqpsk600"):
        y, reader = dqpsk_split(c, rng, 600.0)
    elif name in ("dqpsk750", "preemph_dqpsk750"):
        y, reader = dqpsk_split(c, rng, 750.0)
    else:
        mm = MaskModel(ref, c.n)
        y, reader = psycho(c, rng, VARIANTS[name], mm)
    return ref, c, y, reader, mm


VARIANTS: dict[str, Params] = {
    # psychoacoustic phase only (no DSSS), DX pre-emphasis on
    "psy_phase": Params(dsss=False),
    "psy_phase_600": Params(dsss=False, pilot_hz=600.0),
    "psy_phase_loose": Params(dsss=False, fm_res=0.025, fm_unres=0.10),
    "psy_phase_strict": Params(dsss=False, fm_res=0.010, fm_unres=0.06),
    "psy_phase_nat": Params(dsss=False, track="natural"),
    "psy_phase_8psk": Params(dsss=False, n_8psk=2.0),
    "psy_phase_q07": Params(dsss=False, n_qpsk=0.7),
    "psy_phase_nopre": Params(dsss=False, preemph=False),
    # phase + masked DSSS
    "psy_full": Params(),
    "psy_full_m0": Params(dsss_margin_db=0.0),
    "psy_full_m6": Params(dsss_margin_db=6.0),
    "psy_full_600_m6": Params(pilot_hz=600.0, dsss_margin_db=6.0),
    "psy_full_600_m9": Params(pilot_hz=600.0, dsss_margin_db=9.0),
    "psy_full_600_m12": Params(pilot_hz=600.0, dsss_margin_db=12.0),
    "psy_full_q07": Params(n_qpsk=0.7),
    "psy_full_loose": Params(fm_res=0.025, fm_unres=0.10),
    "psy_full_nopre": Params(preemph=False),
    "psy_dsss_only": Params(pilot_hz=1e5),
}


def run(a):
    name, path = a
    x = load(path)
    ref, c, y, reader, mm = build(name, x)
    from pesq import pesq
    from pystoi import stoi
    mm_ref = mm if mm is not None else MaskModel(ref, c.n)
    q = dict(pesq=4.549 - pesq(16000, ref.astype("f4"), y.astype("f4"), "nb"), stoi=1 - stoi(ref, y, 16000),
             papr=papr_db(ssb(y)) - papr_db(ssb(ref)), papr_abs=papr_db(ssb(y)), papr_orig=papr_db(ssb(x)),
             sec=len(x) / 16000, voiced=float((c.f0 > 0).mean()))
    q.update(envelope_metrics(ssb(ref), ssb(y)))
    q.update(fm_metrics(c, ref, y))
    q.update(nmr_metric(mm_ref, ref, y))
    st = getattr(reader, "stats", None)
    if st and st["alpha"]:
        a_ = np.array(st["alpha"]); w = np.array(st["amp"]) ** 2
        q["alpha_mean"] = float(np.mean(a_)); q["alpha_wmean"] = float(np.sum(a_ * w) / np.sum(w))
    ys = ssb(y)
    got = {}
    for snr in SNRS:
        sigma = np.sqrt(np.mean(ys ** 2) / 10 ** (snr / 10) * 8000 / 2400)
        r = reader(ys + ssb(sigma * np.random.default_rng(99).standard_normal(len(y))), sigma)
        got[snr] = r if isinstance(r, list) else [r]
    return q, got


def summarize(name: str, res: list) -> dict:
    keys = res[0][0].keys()
    q = {k: float(np.mean([r[0].get(k, np.nan) for r in res])) for k in keys}
    q["pesq_worst"] = float(max(r[0]["pesq"] for r in res))
    sec = sum(r[0]["sec"] for r in res)
    rates = {}
    for snr in SNRS:
        parts = []
        for part in range(len(res[0][1][snr])):
            s = np.concatenate([r[1][snr][part][0] for r in res])
            d = np.concatenate([r[1][snr][part][1] for r in res])
            parts.append(dict(bps=information(s, d) / sec, err=float(np.mean((s > 0) != (d > 0))) if len(s) else np.nan,
                              raw=len(s) / sec))
        rates[snr] = dict(total=sum(p["bps"] for p in parts), parts=parts)
    return dict(name=name, quality=q, rates=rates)


def table(rows: list[dict]) -> str:
    out = ["| Scheme | 0 dB | 3 dB | 6 dB | clean | PESQ drop | STOI drop | PAPR (SSB) | env dist | rough dB | FM lo Hz | FM hi Hz | NMR dB |",
           "|---|---|---|---|---|---|---|---|---|---|---|---|---|"]
    for r in rows:
        q, t = r["quality"], r["rates"]
        out.append(f"| {r['name']} | {t[0]['total']:.0f} | {t[3]['total']:.0f} | {t[6]['total']:.0f} | {t[100]['total']:.0f} | "
                   f"{q['pesq']:.2f} | {q['stoi']:.3f} | {q['papr_abs']:.1f} ({q['papr']:+.1f}) | {q['env']:.3f} | "
                   f"{q['rough']:+.2f} | {q['fm_lo']:.1f} | {q['fm_hi']:.1f} | {q['nmr']:+.1f} |")
    return "\n".join(out)


def corpus_paths() -> list[str]:
    with open(os.path.join(DATA, "corpus_manifest.json")) as f:
        return [os.path.join(DATA, c["path"]) for c in json.load(f)["clips"]]


def render_listening(out_dir: str, html_path: str, max_sec: float = 6.0) -> list[dict]:
    """Render RMS-matched 6 s A/B listening WAVs and a self-contained HTML player."""
    import base64
    from .render_examples import CLIPS, to_wav_bytes

    os.makedirs(out_dir, exist_ok=True)
    os.makedirs(os.path.dirname(os.path.abspath(html_path)), exist_ok=True)
    specs = [
        ("original_preemph", "Original + DX Pre-emph (+6 dB/oct, unmarked reference)", None),
        ("preemph_dqpsk_split_600", "DX Pre-emph + pi/4-DQPSK Split (600-2700 Hz) — 35/46/59 bps, PESQ -0.36", "preemph_dqpsk600"),
        ("psy_phase_600", "Psycho Adaptive Phase (pilots <600 Hz, no DSSS) — 27/36/46 bps, PESQ -0.29", "psy_phase_600"),
        ("psy_phase_strict", "Psycho Adaptive Phase Strict (pilots <450 Hz, 1% FM) — 32/42/53 bps, PESQ -0.34", "psy_phase_strict"),
        ("psy_full_600_m12", "Psycho Phase + Masked DSSS (-12 dB margin) — 30/41/53 bps, PESQ -0.41", "psy_full_600_m12"),
        ("psy_full_600_m9", "Psycho Phase + Masked DSSS (-9 dB margin) — 33/45/60 bps, PESQ -0.52", "psy_full_600_m9"),
        ("psy_full_600_m6", "Psycho Phase + Masked DSSS (-6 dB margin) — 37/52/71 bps, PESQ -0.68", "psy_full_600_m6"),
        ("psy_full", "Psycho Full (pilots <450 Hz + Masked DSSS -3 dB) — 50/71/96 bps, PESQ -0.96", "psy_full"),
    ]
    rows = []
    for cid, rel in CLIPS:
        path = os.path.normpath(os.path.join(DATA, rel))
        x = load(path)[:int(max_sec * SR)]
        y_ref = ssb(dx_preemph(x))
        ref_rms = float(np.sqrt(np.mean(y_ref ** 2)) + 1e-12)
        items = []
        for key, label, scheme in specs:
            y = y_ref if scheme is None else ssb(build(scheme, x)[2])
            y_n = np.clip(y * (ref_rms / (float(np.sqrt(np.mean(y ** 2))) + 1e-12)), -0.98, 0.98)
            wb = to_wav_bytes(y_n)
            fname = f"{cid}__{key}.wav"
            with open(os.path.join(out_dir, fname), "wb") as f:
                f.write(wb)
            items.append({
                "key": key,
                "label": label,
                "file": fname,
                "papr_db": round(float(papr_db(y_n)), 2),
                "b64": base64.b64encode(wb).decode("ascii"),
            })
        rows.append({"clip": cid, "items": items})

    cards = []
    for row in rows:
        trs = []
        for it in row["items"]:
            trs.append(
                f"<tr><td><strong>{it['label']}</strong><br><span class='meta'>PAPR {it['papr_db']:.2f} dB</span></td>"
                f"<td><audio controls preload='none' src='data:audio/wav;base64,{it['b64']}'></audio></td></tr>"
            )
        cards.append(f"<section class='card'><h2>{row['clip']}</h2><table>{''.join(trs)}</table></section>")
    html = f"""<!doctype html>
<html lang="en"><head><meta charset="utf-8"><title>Nascosto — Psychoacoustic-Guided SSB Watermarking</title>
<style>
  body {{ font-family: system-ui, -apple-system, sans-serif; max-width: 920px; margin: 24px auto; padding: 0 16px; background: #0f1419; color: #e6edf3; }}
  h1 {{ font-size: 1.4rem; margin-bottom: 4px; }}
  p.sub {{ color: #8b949e; margin-top: 0; font-size: 0.92rem; }}
  .card {{ background: #161b22; border: 1px solid #30363d; border-radius: 10px; padding: 14px 18px; margin: 16px 0; }}
  h2 {{ margin: 0 0 10px; font-size: 1.05rem; color: #79c0ff; }}
  table {{ width: 100%; border-collapse: collapse; }}
  td {{ padding: 8px 6px; border-top: 1px solid #21262d; vertical-align: middle; }}
  .meta {{ color: #8b949e; font-size: 0.8rem; }}
  audio {{ width: 320px; height: 34px; }}
</style></head><body>
<h1>Nascosto: Psychoacoustic-Model-Guided Embedding (Clean 300–2700 Hz, DX Pre-emphasis)</h1>
<p class="sub">All clips are RMS-matched 6 s excerpts. Compare unmarked DX pre-emphasized voice, static pi/4-DQPSK Split (600–2700 Hz), adaptive ERB/SMR phase modulation, and masked unvoiced/post-masking DSSS at -12, -9, -6, and -3 dB masking margins. Bitrates shown are 8-clip ideal-code capacities at 0 / 3 / 6 dB SNR (2.4 kHz BW).</p>
{''.join(cards)}
</body></html>"""
    with open(html_path, "w") as f:
        f.write(html)
    return rows


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("names", nargs="*")
    ap.add_argument("--clips", type=int, default=0)
    ap.add_argument("--json", default=None)
    ap.add_argument("--workers", type=int, default=None)
    ap.add_argument("--render-dir", default=None)
    ap.add_argument("--render-html", default=None)
    a = ap.parse_args()
    if a.render_dir and a.render_html:
        rows = render_listening(a.render_dir, a.render_html)
        for r in rows:
            print(r["clip"], [(i["key"], i["papr_db"]) for i in r["items"]])
        return
    paths = corpus_paths()
    if a.clips:
        paths = paths[:a.clips]
    names = a.names or ["layout1", "preemph_dqpsk600"] + list(VARIANTS)
    with ProcessPoolExecutor(a.workers) as pool:
        res = list(pool.map(run, [(n, p) for n in names for p in paths]))
    rows = [summarize(n, res[i * len(paths):(i + 1) * len(paths)]) for i, n in enumerate(names)]
    for r in rows:
        parts = " ".join(f"{s}dB:" + "+".join(f"{p['bps']:.0f}" for p in r["rates"][s]["parts"]) for s in (0, 3, 6))
        print(r["name"], parts, {k: round(v, 3) for k, v in r["quality"].items() if k.startswith("alpha")}, file=sys.stderr)
    print(table(rows))
    if a.json:
        with open(a.json, "w") as f:
            json.dump(rows, f, indent=1, default=float)


if __name__ == "__main__":
    main()
