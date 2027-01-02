"""The neural voice's ONNX files -> docs/nascosto-voice.bin for nasc_voice.c: big matrices in 4 bits, by output in blocks of
32 inputs with a scale each, everything else in half precision. And how each word of the tables sounds -> docs/nascosto-sounds.npz.

    python -m nascosto.c.voice_file VOICE_FOLDER        needs onnx
    python -m nascosto.c.voice_file --sounds
SPDX-License-Identifier: MIT
"""
from __future__ import annotations

import os
import sys

import numpy as np

DOCS = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "docs")
MAGIC = b"NASCVO\x01\x04"
BLOCK = 32


def four_bits(w: np.ndarray) -> bytes:
    """[inputs, outputs] -> for each output and block, a half-precision scale and 32 numbers from -8 to 7. The scale is the
    best of a few by squared error."""
    a = np.pad(w.T, ((0, 0), (0, -len(w) % BLOCK))).reshape(w.shape[1], -1, BLOCK).astype(np.float64)
    top = np.take_along_axis(a, np.abs(a).argmax(-1)[..., None], -1)
    best, scale, worst = None, None, None
    for k in np.linspace(0.45, 1, 12):
        for s in (-top / 8 * k, np.abs(top) / 7 * k):
            s = s.astype(np.float16).astype(np.float64)
            s[s == 0] = 2.0 ** -24
            q = np.clip(np.round(a / s), -8, 7)
            err = ((q * s - a) ** 2).sum(-1, keepdims=True)
            if best is None:
                best, scale, worst = q, s, err
            else:
                best, scale, worst = np.where(err < worst, q, best), np.where(err < worst, s, scale), np.minimum(err, worst)
    n = (best + 8).astype(np.uint8)
    packed = n[..., ::2] | n[..., 1::2] << 4
    return np.concatenate([scale.astype("<f2").view(np.uint8).reshape(*packed.shape[:2], 2), packed], -1).tobytes()


class Net:
    """One network's weights by their PyTorch names; the export left a linear layer's matrix without one."""

    def __init__(self, path: str):
        import onnx
        from onnx import numpy_helper
        g = onnx.load(path).graph
        self.w = {t.name: numpy_helper.to_array(t) for t in g.initializer}
        made = {n.output[0]: n for n in g.node}
        for n in g.node:
            if n.op_type == "Add":
                bias = next((i for i in n.input if i.endswith(".bias")), None)
                by = next((made[i] for i in n.input if i in made and made[i].op_type == "MatMul"), None)
                if bias and by is not None and by.input[1] in self.w:
                    self.w[bias[:-4] + "weight"] = self.w[by.input[1]].T

    def half(self, name: str) -> bytes:
        return self.w[name].astype("<f2").tobytes()

    def norm(self, name: str) -> bytes:
        return self.half(name + ".weight") + self.half(name + ".bias")

    def linear(self, name: str, bits: int = 4) -> bytes:
        w = self.w[name + ".weight"].T
        return (four_bits(w) if bits == 4 else w.T.astype("<f2").tobytes()) + self.half(name + ".bias")

    def block(self, name: str, dw="dw", n="n", a="a", b="b", g="g") -> bytes:
        return b"".join((
            self.w[f"{name}.{dw}.weight"][:, 0].T.astype("<f2").tobytes(),
            self.half(f"{name}.{dw}.bias"),
            self.norm(f"{name}.{n}"),
            self.linear(f"{name}.{a}"),
            self.linear(f"{name}.{b}"),
            self.half(f"{name}.{g}"),
        ))


def voice(folder: str) -> bytes:
    p, m, v = (Net(os.path.join(folder, f)) for f in ("place.onnx", "mel.onnx", "vocos.onnx"))
    bone = "net.backbone."
    conv = v.w[bone + "embed.weight"].transpose(0, 2, 1)        # [512, 7 frames, 100]
    return b"".join((
        MAGIC,
        p.linear("net.i"),
        *(p.block(f"net.enc.{k}") for k in range(10)),
        p.norm("net.qn"),
        p.linear("net.q"),
        p.linear("net.sil", 16),
        p.half("net.pe.weight"),
        p.linear("net.fl", 16),
        *(p.block(f"net.txt.{k}") for k in range(4)),
        p.norm("net.kn"),
        p.linear("net.k"),
        p.linear("net.du", 16),
        m.linear("net.i"),
        *(m.block(f"net.enc.{k}") for k in range(6)),
        m.half("net.pe.weight"),
        m.linear("net.fl", 16),
        m.linear("net.j"),
        *(m.block(f"net.dec.{k}") for k in range(8)),
        m.norm("net.spl"),
        m.linear("net.sp.0"),
        m.linear("net.sp.2"),
        m.norm("net.nl"),
        m.linear("net.o"),
        conv.astype("<f2").tobytes(),
        v.half(bone + "embed.bias"),
        v.norm(bone + "norm"),
        *(v.block(f"{bone}convnext.{k}", "dwconv", "norm", "pwconv1", "pwconv2", "gamma") for k in range(8)),
        v.norm(bone + "final_layer_norm"),
        v.linear("net.head.out"),
    ))


def sounds() -> np.ndarray:
    """SottoTTS symbols of every word in word_tables.npz, in order, 255 after each: by tts/stts_frontend.py, without espeak."""
    from nascosto.c1_phoneme.word_codec import _spell_fallback, word_tables
    t = word_tables()
    return np.array([i for w in t.vocab_list[:] if w for i in (*_spell_fallback(w), 255)], np.uint8)


if __name__ == "__main__":
    if sys.argv[1:] == ["--sounds"]:
        np.savez_compressed(os.path.join(DOCS, "nascosto-sounds.npz"), sounds=sounds())
    else:
        with open(os.path.join(DOCS, "nascosto-voice.bin"), "wb") as f:
            f.write(voice(sys.argv[1]))
