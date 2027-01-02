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
| `nasc_chan.c` | `c4_channel`: the same recipe with other random numbers, for the demo |

## What is not

- Mode H, the bits in the phase of the harmonics, and with it the cancelling of the voice under the hiss.
  A message sent by the Python carries both, and this receiver reads the hiss alone. Without a burst it
  can need a stronger signal than the Python receiver.
- The speech recognizer (132 MB) and the neural voice (105 MB): ONNX networks that would need a runtime.
- The synthesizer (`c6_synth`).
- The phoneme speller. A word in neither table is sent by its letters, where the Python sends its sounds.

Reading 13 s of audio takes about 3 s native and 5 to 7 s in WebAssembly, on one core.

## Differences from the Python

The FFT is the repository's kiss_fft, good to about 1e-7, and the channel fit uses a real basis where the
Python uses a complex one. Soft values agree to 1e-5 in the cases tried. Messages are the same bytes.
