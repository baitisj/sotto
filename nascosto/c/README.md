# Nascosto in C

The hiss link of [Nascosto](../SPEC.md), both ends, and the word codec, ported from the Python. It needs only
a C compiler and libm. Compiled to WebAssembly it runs [docs/nascosto-demo.html](../../docs/nascosto-demo.html).
Each end works with the Python's other end, and `nascosto/tests/test_c_port.py` checks that.

```
make            # build/libnascosto.so
make wasm       # build/nascosto.wasm: clang, lld, wasi-libc, libclang-rt-18-dev-wasm32
make install    # copies it and the word tables to docs/; run it after every change here
node check_wasm.mjs
```

## What is ported

| File | From |
|---|---|
| `nasc_words.c` | `c1_phoneme/word_codec.py`: words to message bytes and back |
| `nasc_fec.c` | `c2_fec`: polar code, list decoder, framing, interleaving |
| `nasc_tx.c` | `c3_wm_tx/hiss.py`, `lift.py`, `pipeline/voice_prep.py`: compressor, hiss, burst |
| `nasc_rx.c` | `c5_wm_rx/hissrx.py`, `fading.py`: finds the signal, its tuning and its fading, and reads it |
| `nasc_link.c` | `pipeline/link.py`, the hiss alone, with rereads |
| `nasc_voice.c` | `c6_neural`: finds when each word was said, and makes the voice again from the noisy audio and the words |
| `nasc_chan.c` | `c4_channel`: the same recipe with other random numbers, for the demo |

## What is not

- Mode H, the bits in the phase of the harmonics, and with it the cancelling of the voice under the hiss.
  A message sent by the Python carries both, and this receiver reads the hiss alone. Without a burst it
  can need a stronger signal than the Python receiver.
- The speech recognizer, a 132 MB ONNX network that would need a runtime.
- The synthesizer (`c6_synth`).
- The phoneme speller. A word in neither table is sent by its letters, where the Python sends its sounds.

## The neural voice in 4 bits

`docs/nascosto-voice.bin` is `nascosto-voice-2`'s three networks, 15.6 MB in place of 105: `voice_file.py` stores the big
matrices in 4 bits, in blocks of 32 inputs with a scale each, and the rest in half precision. Nothing was trained again.
Seven clips, 239 words, one set of noise, words wrong and STOI:

| Weights | Size | 0 dB | -9 dB |
|---|---|---|---|
| 32 bits | 105 MB | 5.0%, 0.81 | 6.3%, 0.69 |
| 8 bits | 31 MB | 4.6%, 0.81 | 5.9%, 0.69 |
| 4 bits | 18.5 MB as ONNX, 15.6 here | 5.0%, 0.79 | 6.7%, 0.67 |
| 3 bits, estimated | 12 MB | 6.7%, 0.77 | 5.0%, 0.66 |
| 2 bits, estimated | 9 MB | 5.4%, 0.72 | 4.6%, 0.59 |

`docs/nascosto-sounds.npz` is how each of the 215,000 words of the tables sounds, by sotto's own front end
(`tts/stts_frontend.py`, no espeak-ng). `python -m nascosto.c.voice_file` makes both files. The networks are written out in
C, so the page needs no ONNX runtime: 12 s of speech take about 2 s on one core, native or in WebAssembly.

Reading 13 s of audio takes about 3 s native and 5 to 7 s in WebAssembly, on one core.

## Differences from the Python

The FFT is the repository's kiss_fft, good to about 1e-7, and the channel fit uses a real basis where the
Python uses a complex one. Soft values agree to 1e-5 in the cases tried. Messages are the same bytes.
