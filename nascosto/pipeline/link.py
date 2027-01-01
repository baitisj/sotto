"""The transmitter and the receiver, whole: voice -> marked voice, and noisy voice -> clearer voice.

    sent = Transmitter(frontend).send(pcm)            C1 -> C2 -> C3
    heard = channel.apply(sent.pcm, cfg)              C4
    got = Receiver().receive(heard)                   C5 -> C2 -> C1 -> C6
    got.pcm

A message is one WordCodec stream, cut into as few equal packets as will hold it, one C2 block each. The synthetic voice speaks only when
all of them have arrived; until then the listener hears the audio as it came: half a message made more word errors than
plain SSB. With one_stream=False and whole_only=False every packet stands alone, and a lost one costs only its own words.

The whole clip is known before it is sent: its packets are spread over all of it, and a packet may go out before its
words are spoken. A live sender runs later by a packet or two and needs a tail to finish in, but its bit rate, and so
its odds, are the same. Packets that don't fit even at the fastest rate are dropped from the end.
SPDX-License-Identifier: MIT
"""
from __future__ import annotations

from dataclasses import dataclass, field, replace
from typing import Sequence

import numpy as np

from nascosto.c1_phoneme import WordCodec
from nascosto.c1_phoneme import symbols as S
from nascosto.c2_fec import (
    HissConfig,
    HissFec,
    InterleaveConfig,
    InterleavedFec,
    BURST_EACH,
    burst_config,
    cut,
    group_spans,
    plan_burst,
    plan_spans,
    slot_weights,
)
from nascosto.c3_wm_tx import PitchPhaseEmbedder, TrebleLift
from nascosto.c3_wm_tx.hiss import BURST_UNIT, PERIOD, burst
from nascosto.c5_wm_rx import WmReceiver
from nascosto.c5_wm_rx.hissrx import has_hiss_lock
from nascosto.c6_neural import NeuralVoice
from nascosto.c6_synth import C6Config, HybridSynth
from nascosto.c6_synth import align as AL
from nascosto.c6_synth import analysis as A
from nascosto.contracts import (
    HISS_SLOT_BITS,
    SAMPLE_RATE_HZ,
    WM_MAX_BITS,
    WM_SLOT_SAMPLES_16K,
    AnalogCue,
    DecodedBlock,
    HissSlotRx,
    HissSlotTx,
    PhonemeEvent,
    WmSlotRx,
    WmSlotTx,
)

from .voice_prep import PrepConfig, envelope, finish_gain, prepare

SLOT = WM_SLOT_SAMPLES_16K
CARRIERS = (
    "both",      # Mode H and the hiss: for weak signals
    "modeh",     # Mode H alone: sounds clean, carries little
)


def _split_events_two_layer(events: Sequence[PhonemeEvent]) -> tuple[list[PhonemeEvent], list[PhonemeEvent]]:
    """Split a PhonemeEvent sequence into two word-aligned layers at the midpoint word boundary."""
    ev = list(events)
    if not ev:
        return [], []
    spaces = [i for i, e in enumerate(ev) if e.ph_id == S.SPACE]
    if not spaces:
        return ev, []
    mid = spaces[max(0, int(len(spaces) * 0.35))]
    ev1 = ev[:mid]
    ev2 = ev[mid + 1:]
    if ev1 and ev1[-1].ph_id != S.EOS:
        t_end = ev1[-1].start_ms + ev1[-1].dur_ms
        ev1 = ev1 + [PhonemeEvent(S.EOS, t_end, 1, 255)]
    if ev2 and ev2[0].ph_id != S.BOS:
        t0 = ev2[0].start_ms
        ev2 = [PhonemeEvent(S.BOS, 0, max(1, t0), 255)] + ev2
    return ev1, ev2


@dataclass(frozen=True)
class PipelineConfig:
    """What the two ends must agree on. By default a message is one length-4096 boxplus polar block of up to 64 bytes and
    14 s, or several if it is longer, and it counts only as a whole."""
    carriers: str = "both"
    packet_bytes: int = 16                      # when every packet stands alone; one stream is cut to fit
    anchor_interval_ms: int | None = None       # times inside the message: no words lost without them
    coded_bits: int = 1024                      # of a packet that stands alone
    message_coded_bits: int = 4096              # of a packet of one stream
    kernel: str = "boxplus"
    spans: tuple[int, ...] = (
        32,
        64,
        96,
        128,
        160,
        192,
        224,
        256,
    )
    margin: float = 2.5
    next_margin: float = -4.0
    interleaved: bool = True
    block_sizes: tuple[int, ...] = InterleaveConfig.block_sizes
    list_size: int = 64
    message_list_size: int = 256
    voiced_cap: float = 2.5
    group_sizes: tuple[int, ...] = (
        1,
        2,
        3,
        4,
    )
    mixed_spans: tuple[int, ...] = InterleaveConfig.spans       # for interleaved groups; spans is for blocks on their own
    rereads: int = 3                # how often the hiss is read again, while packets are missing, with what C2 knows of the bits
    min_block_info: float = 0.0     # packets that would get less are held back; 0 sends all, as whole_only needs
    whole_only: bool = True         # the synthetic voice speaks only when the whole message has arrived
    plain_above_db: float | None = 6.0      # ... and the voice's level over the noise is under this (C6's estimate, about 1 dB
    #                                         low). One choice for the whole message: a switch inside it costs words.
    prep: PrepConfig | None = PrepConfig()  # compress and level the voice before marking (voice_prep.py)
    one_stream: bool = True         # the packets are pieces of one stream: fewer bits, no use one by one
    burst_s: int = 0                # after the voice, hiss by itself at full power, about this many seconds for each packet: for
    #                                 very weak signals
    two_layer: bool = False         # split into 2 standalone layers (2/3 energy on Layer 1, 1/3 on Layer 2)

    def __post_init__(self):
        if self.carriers not in CARRIERS:
            raise ValueError(f"carriers must be one of {CARRIERS}: {self.carriers!r}")
        if self.burst_s not in (0, *BURST_EACH):
            raise ValueError(f"burst_s must be 0 or one of {BURST_EACH}: {self.burst_s!r}")
        if self.burst_s and (self.two_layer or not self.one_stream or self.carriers != "both"):
            raise ValueError("burst_s needs one_stream, without two_layer, and carriers both")
        if self.one_stream and not self.two_layer and not (self.whole_only and self.interleaved):
            raise ValueError("one_stream needs whole_only and interleaved: a piece of a stream says nothing by itself")

    def codec(self, lm=None) -> WordCodec:
        return WordCodec(
            packet_bytes=None if (self.one_stream or self.two_layer) else self.packet_bytes,
            anchor_interval_ms=self.anchor_interval_ms,
            lm=lm,
        )

    def packets(self, events: Sequence[PhonemeEvent], lm=None) -> list[bytes]:
        if self.two_layer:
            ev1, ev2 = _split_events_two_layer(events)
            c = self.codec(lm=lm)
            b1 = c.pack(ev1) if ev1 else b""
            b2 = c.pack(ev2) if ev2 else b""
            return [b1, b2] if (b1 and b2) else ([b1] if b1 else ([b2] if b2 else []))
        if not self.one_stream:
            return self.codec(lm=lm).packets(events)
        return cut(self.codec(lm=lm).pack(events), self.interleaved_fec().cfg)

    def fec(self, budget: float = 1.0) -> HissFec:
        return HissFec(HissConfig(
            block_bytes=self.packet_bytes,
            coded_bits=self.coded_bits,
            list_size=self.list_size,
            kernel=self.kernel,
            spans=self.spans,
            energy_budget=budget,
            voiced_cap=self.voiced_cap,
            margin=self.margin,
            next_margin=self.next_margin,
        ))

    def interleaved_fec(self) -> InterleavedFec:
        cfg = InterleaveConfig(
            kernel=self.kernel,
            group_sizes=(2,) if self.two_layer else self.group_sizes,
            spans=self.mixed_spans,
            min_block_info=self.min_block_info,
            voiced_cap=self.voiced_cap,
            unequal_two_layer=self.two_layer,
        )
        if self.one_stream or self.two_layer:
            cfg = replace(cfg, block_sizes=self.block_sizes, coded_bits=self.message_coded_bits, list_size=self.message_list_size)
        else:
            cfg = replace(cfg, block_sizes=(self.packet_bytes,), coded_bits=self.coded_bits, list_size=self.list_size,
                          max_trials_per_12s=120, blind_trials_per_12s=120)
        return InterleavedFec(cfg)


@dataclass
class Sent:
    pcm: np.ndarray                     # what goes on the air
    lifted: np.ndarray                  # the same without marks: M1 compares against this
    events: list[PhonemeEvent]          # what C1 heard
    packets: list[bytes]                # all it packed, sent or not
    n_sent: int                         # how many of them went out
    spans: list[int]                    # slots each block took
    modeh: list[WmSlotTx] = field(default_factory=list)
    hiss: list[HissSlotTx] = field(default_factory=list)

    @property
    def seconds(self) -> float:
        return len(self.pcm) / SAMPLE_RATE_HZ

    @property
    def payload_bps(self) -> float:
        """What C1 asks for, whether it went out or not."""
        return 8 * sum(map(len, self.packets)) / self.seconds


def fit_budget(weights: np.ndarray, spans: Sequence[int], n_blocks: int, steps: int = 30) -> float:
    """The largest energy budget a block can have with n_blocks of them still fitting, so the slowest and
    safest rate for them. If they never fit, the budget that fits the most."""
    lo, hi = 0.0, float(np.sum(weights)) + 1.0
    if n_blocks > 0:
        for _ in range(steps):
            mid = (lo + hi) / 2
            if len(plan_spans(weights, spans, mid)) >= n_blocks:
                lo = mid
            else:
                hi = mid
    return lo


class Transmitter:
    """frontend: anything with extract(pcm, sr) -> PhonemeEvent[], such as C1's SpeechFrontend."""

    def __init__(self, frontend=None, cfg: PipelineConfig | None = None, lm=None):
        self.cfg = cfg or PipelineConfig()
        self.frontend = frontend
        self.lm = lm
        self.codec = self.cfg.codec(lm=lm)

    def send(self, pcm: np.ndarray, events: Sequence[PhonemeEvent] | None = None,
             packets: Sequence[bytes] | None = None) -> Sent:
        """events, or ready packets, stand in for the recognizer."""
        cfg = self.cfg
        pcm = np.asarray(pcm, float)
        if events is None and packets is None:
            if self.frontend is None:
                raise ValueError("no frontend: give events or packets")
            events = self.frontend.extract(pcm.astype(np.float32), SAMPLE_RATE_HZ)
        events = list(events or [])
        # with a burst, slot 0 starts up to a second before the voice, so the burst can start on a whole unit right after it
        early = -len(pcm) // SLOT % BURST_UNIT if cfg.burst_s else 0
        if packets is None:
            late = early * SLOT * 1000 // SAMPLE_RATE_HZ
            packets = cfg.packets([replace(e, start_ms=e.start_ms + late) for e in events], lm=self.lm)
        packets = list(packets)

        lifted = TrebleLift().push(pcm)
        if cfg.prep is not None:
            lifted = prepare(lifted, cfg.prep)
        c3 = PitchPhaseEmbedder()
        if cfg.burst_s:
            lifted = np.concatenate([np.zeros(early * SLOT), lifted, np.zeros(-len(lifted) % SLOT)])
        n_slots = len(lifted) // SLOT
        mask = c3.voiced_mask(lifted)[:n_slots]
        weights = slot_weights(lifted, mask)
        if cfg.burst_s:
            mask = mask + [False] * (cfg.burst_s * BURST_UNIT * len(packets))
        if cfg.interleaved:
            fec = cfg.interleaved_fec()
            groups = None
            if cfg.burst_s and packets:
                groups = plan_burst(len(mask), len(packets), cfg.burst_s * BURST_UNIT, fec.cfg)
                fec = InterleavedFec(burst_config(fec.cfg))
            hiss, modeh, groups = fec.encode_both(packets, mask, weights, groups)
            n_sent = sum(g.n_blocks for g in groups)
            used = group_spans(groups)
        else:
            budget = fit_budget(weights, cfg.spans, len(packets))
            fec = cfg.fec(budget)
            n_sent = min(len(packets), len(plan_spans(weights, cfg.spans, budget)))
            hiss, modeh, used = fec.encode_both_adaptive(b"".join(packets[:n_sent]), mask, weights)
        if cfg.carriers == "modeh":
            hiss = []
        out = c3.embed(lifted, modeh[:n_slots], hiss=hiss[:n_slots])
        if cfg.burst_s:
            tail = burst(np.array([s.bits for s in hiss[n_slots:]]), n_slots) * float(envelope(out).max())
            out = np.concatenate([out, tail])[early * SLOT:]
            lifted = np.concatenate([lifted, np.zeros(len(tail))])[early * SLOT:]
        if cfg.prep is not None:
            k = finish_gain(out, cfg.prep)
            out, lifted = out * k, lifted * k
        return Sent(out, lifted.astype(np.float32), events, packets, n_sent, used, modeh, hiss)


@dataclass
class Run:
    """Packets that arrived with none missing between them."""
    start_slot: int
    packets: list[bytes]


def runs_from_blocks(blocks: Sequence[DecodedBlock]) -> list[Run]:
    """C2's blocks as unbroken runs. C2's adaptive decoder numbers what it found and says nothing of what it
    missed, so the slots have to tell."""
    out: list[Run] = []
    end = None
    for b in sorted((b for b in blocks if b.crc_ok), key=lambda b: b.start_slot):
        if end is None or b.start_slot > end + 1:
            out.append(Run(b.start_slot, []))
        out[-1].packets.append(bytes(b.payload))
        end = b.end_slot
    return out


def _burst_at(info: dict, n: int) -> tuple[int, int] | None:
    """The burst's samples in audio of n samples. It fades in and out over about a slot."""
    end, units = info["burst"]
    if end is None:
        return None
    a = info["start"] + (end - units * BURST_UNIT) * SLOT
    return min(max(a, 0), n), min(info["start"] + (end + 2) * SLOT, n)


EDGE = 100              # cue frames: silence up to 1 s long at either end belongs to the run next to it
WRAP_MS = 15360         # WordCodec's packet times start again after this long


def timed_events(runs: Sequence[Run], codec: WordCodec, cues: Sequence[AnalogCue], n10: int,
                 shift_ms: int = 0) -> list[PhonemeEvent]:
    """Runs of packets -> phonemes, timed against the cues. Each run is lined up by itself over the time it covers.
    C6 would line up everything in one go, and stretch the last words before a gap over all of the gap.
    shift_ms: where the sender's clock starts in the received audio."""
    out: list[PhonemeEvent] = []
    for run in runs:
        ev = [e for e in codec.unpack(b"".join(run.packets)) if e.ph_id not in (S.BOS, S.EOS)]
        while ev and ev[0].ph_id == S.SPACE:
            ev = ev[1:]
        if not ev:
            continue
        # a packet goes out within a few seconds of its words
        near = run.start_slot * WM_SLOT_SAMPLES_16K * 1000 // SAMPLE_RATE_HZ
        wrap = max(0, round((near - shift_ms - ev[0].start_ms) / WRAP_MS)) * WRAP_MS + shift_ms
        done = out[-1].start_ms + out[-1].dur_ms if out else 0
        a = max(0, done // 10, (ev[0].start_ms + wrap) // 10)
        b = min(n10, -(-(ev[-1].start_ms + ev[-1].dur_ms + wrap) // 10))
        if not out and a <= EDGE:
            a = 0
        if n10 - b <= EDGE:
            b = n10
        if b - a < 4:
            continue
        edges = [PhonemeEvent(S.BOS, 0, 1, AL.ANCHOR_CONF_Q8)] if a == 0 else []
        ev = edges + [PhonemeEvent(e.ph_id, max(0, e.start_ms + wrap - 10 * a), e.dur_ms, e.conf_q8) for e in ev]
        if b == n10:
            ev.append(PhonemeEvent(S.EOS, ev[-1].start_ms + ev[-1].dur_ms, 1, AL.ANCHOR_CONF_Q8))
        part = [replace(c, frame_idx=c.frame_idx - a) for c in cues if a <= c.frame_idx < b]
        out += [replace(e, start_ms=e.start_ms + 10 * a) for e in AL.align_to_cues(ev, part, b - a)]
    return out


@dataclass
class Heard:
    """What C5 and C2 make of the audio, before any phoneme."""
    pcm: np.ndarray
    cues: list[AnalogCue]
    blocks: list[DecodedBlock]
    modeh: list[WmSlotRx]
    hiss: list[HissSlotRx]
    locked: bool                        # the hiss was found
    df_hz: float
    shift_ms: int = 0                   # where the sender's slot 0 is in pcm
    whole: bool = False                 # blocks are a whole message, from its first packet to its last
    burst: tuple[int, int] | None = None    # the samples of pcm that hold the sender's burst


@dataclass
class Received:
    pcm: np.ndarray
    events: list[PhonemeEvent]
    heard: Heard
    spoken: bool = True                 # pcm has the synthetic voice; if not, it is the audio as it was heard
    synth: np.ndarray | None = None     # the synthetic voice by itself, when there was a message to say


class Receiver:
    def __init__(self, cfg: PipelineConfig | None = None, c6: C6Config | None = None, starts_at_s: float = 0.0,
                 voice: NeuralVoice | None = None, lm=None):
        """starts_at_s: about where in the audio the message starts. C5 finds the place itself, but only to
        within a multiple of 2.05 s, so this has to be right to 1 s.
        voice: speaks in place of C6's own synthesizer, much better. Its networks are a download, so C6 is the default.
        lm: c1_phoneme.NeuralWordLM(folder); shrinks the hidden words when both ends use it."""
        self.cfg = cfg or PipelineConfig()
        self.starts_at_s = starts_at_s
        self.voice = voice
        self.lm = lm
        self.codec = self.cfg.codec(lm=lm)
        self.fec = self.cfg.interleaved_fec() if self.cfg.interleaved else self.cfg.fec()
        self.c6 = replace(c6 or C6Config(), rx_align="off")     # timed_events has done it

    def listen(self, pcm: np.ndarray) -> Heard:
        c5 = WmReceiver()
        if self.cfg.carriers == "both":
            hiss, modeh, cues = c5.demodulate_both(pcm)
            if has_hiss_lock(c5.last_hiss):
                row = c5.last_hiss["pattern_row"]
                if self.cfg.interleaved:
                    self.fec.burst(*c5.last_hiss["burst"])
                blocks = self.fec.decode_hiss(hiss, modeh, row)
                if self.cfg.interleaved:
                    for _ in range(self.cfg.rereads):
                        n = len(blocks)
                        if self.fec.last_whole:
                            break
                        expected = self.fec.expected_bits(hiss, modeh, row)[:len(hiss), :HISS_SLOT_BITS]
                        if not expected.any():
                            break
                        hiss = c5.reread_hiss(expected)
                        blocks = self.fec.decode_again(hiss, modeh, row)
                        if len(blocks) == n:
                            break
                return Heard(pcm, cues, blocks, modeh, hiss, True, float(c5.last_hiss["df"]),
                             self._shift(c5.last_hiss), getattr(self.fec, "last_whole", False), _burst_at(c5.last_hiss, len(pcm)))
            return Heard(pcm, cues, [], modeh, hiss, False, float(c5.last["df"]))
        modeh, cues = c5.demodulate(pcm, bits_per_slot=WM_MAX_BITS)
        blocks = self.fec.decode_slots(modeh)
        return Heard(pcm, cues, blocks, modeh, [], False, float(c5.last["df"]), whole=getattr(self.fec, "last_whole", False))

    def _shift(self, info: dict) -> int:
        """ms from the start of the audio to the sender's slot 0: of the places the hiss's pattern allows, the
        one nearest starts_at_s. With a burst slot 0 is up to a second before the voice, and so the nearest to half a second
        before starts_at_s."""
        first = info["start"] - info["pattern_row"] * WM_SLOT_SAMPLES_16K
        turn = PERIOD * WM_SLOT_SAMPLES_16K
        near = self.starts_at_s * SAMPLE_RATE_HZ - (BURST_UNIT * SLOT // 2 if info["burst"][0] is not None else 0)
        first += round((near - first) / turn) * turn
        return round(first * 1000 / SAMPLE_RATE_HZ)

    def speak(self, heard: Heard, runs: Sequence[Run] | None = None,
              events: Sequence[PhonemeEvent] | None = None, synth: bool = False) -> Received:
        """The voice ends where a burst begins, and nobody has to listen to that: it comes out silent.

        runs, or events that are already timed, stand in for what C2 decoded: how the bench tells one part's
        losses from another's.
        Without them, and with whole_only, a message with a piece missing leaves the audio as it was heard. So does a
        strong signal, but then the events are there to show, and synth asks for the voice to be made anyway. The neural
        voice speaks at any level: it is clearer than the received audio even at 9 dB."""
        if heard.burst is not None:
            a, b = heard.burst
            got = self.speak(replace(heard, pcm=heard.pcm[:a], cues=[c for c in heard.cues if c.frame_idx < A.n_frames(a)], burst=None),
                             runs, events, synth)
            rest = np.concatenate([np.zeros(b - a), np.asarray(heard.pcm[b:])]).astype(np.float32)
            return replace(got, pcm=np.concatenate([got.pcm, rest]), heard=heard,
                           synth=None if got.synth is None else np.concatenate([got.synth, np.zeros(len(rest), np.float32)]))
        whole_only = self.cfg.whole_only and self.cfg.interleaved and not self.cfg.two_layer
        if events is None and runs is None and whole_only and not heard.whole:
            return Received(np.asarray(heard.pcm, np.float32), [], heard, False)
        if events is None:
            n10 = A.n_frames(len(heard.pcm))
            if self.cfg.two_layer and runs is None:
                ok = [b for b in heard.blocks if b.crc_ok]
                layer_runs = [Run(b.start_slot, [b.payload]) for b in ok]
                events = timed_events(layer_runs, self.codec, heard.cues, n10, heard.shift_ms)
            else:
                events = timed_events(runs_from_blocks(heard.blocks) if runs is None else runs, self.codec, heard.cues, n10,
                                      heard.shift_ms)
        c6 = self.c6
        if whole_only and events and self.cfg.plain_above_db is not None and self.voice is None:
            if self._level(heard, events) >= self.cfg.plain_above_db:
                alone = self._voice(self.c6, events, heard)[1] if synth else None
                return Received(np.asarray(heard.pcm, np.float32), list(events), heard, False, alone)
            c6 = replace(c6, analog_snr_mid=np.inf, analog_snr_hi=np.inf)       # the synthetic voice to the end
        pcm, alone = self._voice(c6, events, heard)
        return Received(pcm, list(events), heard, True, alone if events else None)

    def _voice(self, c6: C6Config, events: Sequence[PhonemeEvent], heard: Heard) -> tuple[np.ndarray, np.ndarray]:
        """What the voice makes of it, and its synthesizer's part by itself."""
        if self.voice is not None and events:
            pcm = self.voice.speak(heard.pcm, events, heard.df_hz, self._level(heard, events))
            return pcm, pcm
        s = HybridSynth(c6)
        pcm = s.reconstruct(events, heard.cues, heard.pcm)
        return pcm, np.asarray(s.last["syn"], np.float32)

    def _level(self, heard: Heard, events: Sequence[PhonemeEvent]) -> float:
        """The voice's level over the noise, dB, while the message is spoken."""
        lt = HybridSynth(self.c6).long_term_snr(heard.cues, A.n_frames(len(heard.pcm)))
        said = lt[max(0, events[0].start_ms // 10):(events[-1].start_ms + events[-1].dur_ms) // 10 + 1]
        return float(np.median(said if len(said) else lt))

    def receive(self, pcm: np.ndarray, synth: bool = False) -> Received:
        return self.speak(self.listen(pcm), synth=synth)
