"""Makes the listening clips and the curve of docs/nascosto.html. SPDX-License-Identifier: MIT

    python docs/samples/nascosto/render.py OUT --words DIR --voice DIR --asr parakeet:DIR [--jobs 4]

Run from the repository root. The models are those of nascosto/pipeline/README.md: nascosto-words-1,
nascosto-voice-2 and sherpa-onnx's Parakeet (which only counts the word errors).

Everything is simulated: the eight corpus clips through nascosto/c4_channel's sideband channel (crystal
filter at both ends, 50 Hz off tune, white noise, no fading), one set of noise, nothing picked by hand.
The level is the voice's mean power as sent, over the noise in 2.4 kHz; a burst is not counted as voice.
"""
import argparse
import json
import multiprocessing as mp
import os
import subprocess
import sys
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

import numpy as np
import soundfile as sf

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT))
SR = 16000
SEED = 2027
LISTEN = ("libri_251_m", "libri_3536_f")
LEVELS = {                      # burst in seconds: levels in dB
    1: (0, -3, -6, -9, -12, -15, -18),
    0: (3, 0, -3, -6, -9),
}


def clips():
    man = ROOT / "nascosto/data/corpus_manifest.json"
    for c in json.loads(man.read_text())["clips"]:
        x, sr = sf.read((man.parent / c["path"]).resolve())
        assert sr == SR
        yield c["id"], x[:12 * SR].astype(np.float32)


def save(path, x):
    path.parent.mkdir(parents=True, exist_ok=True)
    sf.write(path, np.asarray(x, float) / np.abs(x).max() * 0.8, SR)


def send(job):
    from nascosto.c1_phoneme import SpeechFrontend, open_recognizer
    from nascosto.pipeline import PipelineConfig, transmit
    out, words, name, pcm = job
    fe = SpeechFrontend(open_recognizer(words))
    info = {}
    for burst in LEVELS:
        tx = transmit(pcm, frontend=fe, cfg=PipelineConfig(burst_s=burst))
        np.save(out / f"{name}_b{burst}.npy", tx.marked)
        info[burst] = {"payload_bytes": len(tx.payload), "blocks": tx.info["blocks"], "sent_s": round(len(tx.marked) / SR, 2)}
        if burst:
            save(out / "wav" / f"{name}_sent.wav", tx.marked)
    save(out / "wav" / f"{name}_original.wav", pcm)
    return name, info


def hear(job):
    from nascosto.c4_channel import HfSsbChannel
    from nascosto.c6_neural import NeuralVoice
    from nascosto.c7_eval.asr import get_asr
    from nascosto.c7_eval.metrics import stoi
    from nascosto.contracts import ChannelConfig
    from nascosto.pipeline import PipelineConfig, receive
    out, voice, asr, k, name, pcm, burst, db = job
    n = len(pcm)
    sent = np.load(out / f"{name}_b{burst}.npy").astype(float)
    y = HfSsbChannel(level_s=n / SR).apply(sent, ChannelConfig(snr_db=float(db), cfo_hz=50.0, filter_preset="ssb_crystal8", seed=SEED + k))
    y = np.asarray(y, np.float32)
    rx = receive(y, cfg=PipelineConfig(burst_s=burst), voice=NeuralVoice(voice, 1))
    a = get_asr(asr)
    save(out / "wav" / f"{name}_b{burst}_{db}_received.wav", y)
    save(out / "wav" / f"{name}_b{burst}_{db}_decoded.wav", rx.boosted)
    return {
        "clip": name,
        "burst_s": burst,
        "db": db,
        "whole": bool(rx.info["whole"]),
        "spoken": bool(rx.info["spoken"]),
        "text_plain": a.transcribe(y[:n]),
        "text_decoded": a.transcribe(rx.boosted[:n].astype(np.float32)),
        "text_clean": a.transcribe(pcm),
        "stoi_plain": stoi(pcm, y[:n], SR),
        "stoi_decoded": stoi(pcm, rx.boosted[:n], SR),
    }


def page(sent, rows):
    """What docs/nascosto.html reads: the curve over all clips, and what each radio understood in the clips one can hear."""
    curve = []
    for b, dbs in LEVELS.items():
        for db in dbs:
            s = [r for r in rows if (r["burst_s"], r["db"]) == (b, db)]
            if s:
                n = sum(r["words"] for r in s)
                curve.append({
                    "burst_s": b,
                    "db": db,
                    "messages": len(s),
                    "whole": sum(r["whole"] for r in s),
                    "wrong_plain": round(100 * sum(r["errors_plain"] for r in s) / n, 1),
                    "wrong_decoded": round(100 * sum(r["errors_decoded"] for r in s) / n, 1),
                    "stoi_plain": round(sum(r["stoi_plain"] for r in s) / len(s), 3),
                    "stoi_decoded": round(sum(r["stoi_decoded"] for r in s) / len(s), 3),
                })
    keep = (
        "clip",
        "db",
        "whole",
        "words",
        "errors_plain",
        "errors_decoded",
        "text_plain",
        "text_decoded",
    )
    return {
        "curve": curve,
        "levels": list(LEVELS[1]),
        "sent_s": {c: sent[c][1]["sent_s"] for c in LISTEN},
        "listen": [{k: r[k] for k in keep} for r in rows if r["clip"] in LISTEN and r["burst_s"]],
    }


def main():
    p = argparse.ArgumentParser()
    p.add_argument("out", type=Path)
    p.add_argument("--words", required=True)
    p.add_argument("--voice", required=True)
    p.add_argument("--asr", required=True)
    p.add_argument("--jobs", type=int, default=4)
    p.add_argument("--only", help="burst:level, for a quick try")
    a = p.parse_args()
    (a.out / "wav").mkdir(parents=True, exist_ok=True)
    from nascosto.c7_eval.metrics import edit_distance, normalize_text
    truth = {k: v["text"] for k, v in json.loads((ROOT / "nascosto/data/transcripts.json").read_text())["clips"].items()}
    cs = list(clips())
    jobs = [(a.out, a.voice, a.asr, k, name, pcm, b, db) for b, dbs in LEVELS.items() for db in dbs for k, (name, pcm) in enumerate(cs)]
    if a.only:
        b, db = map(int, a.only.split(":"))
        cs = [c for c in cs if c[0] in LISTEN]
        jobs = [j for j in jobs if j[4] in LISTEN and j[6:] == (b, db)]
    with ProcessPoolExecutor(a.jobs, mp.get_context("spawn")) as ex:
        sent = dict(ex.map(send, [(a.out, a.words, *c) for c in cs]))
        rows = []
        for r in ex.map(hear, jobs):
            ref = normalize_text(truth[r["clip"]] or r["text_clean"])
            r["words"] = len(ref)
            for w in ("plain", "decoded"):
                r["errors_" + w] = edit_distance(ref, normalize_text(r["text_" + w]))
            rows.append(r)
            print(r["clip"], r["burst_s"], r["db"], r["whole"], r["errors_plain"], r["errors_decoded"], r["words"], flush=True)
    (a.out / "rows.json").write_text(json.dumps({"sent": sent, "rows": rows}, indent=1))
    (a.out / "page.json").write_text(json.dumps(page(sent, rows), indent=1))
    for w in sorted((a.out / "wav").glob("*.wav")):
        if w.name.startswith(LISTEN) and "_b0_" not in w.name:
            subprocess.run(["ffmpeg", "-y", "-loglevel", "error", "-i", w, "-b:a", "48k", a.out / (w.stem.replace("_b1", "") + ".mp3")], check=True)


if __name__ == "__main__":
    os.environ.setdefault("OMP_NUM_THREADS", "1")
    main()
