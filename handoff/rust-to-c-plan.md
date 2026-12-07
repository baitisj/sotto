# Plan: move blowfang's firmware from Rust to C (proposal, 2026-12-07)

Asked by Jeff on 2026-12-07 ("What do you think about moving the rest of the project away from Rust and into C or C++?"); he approved sending this plan to the coordinator, with **Gemini doing code review against this plan** and **another worker migrating the UV-21 base to C**.

## Where the code is today (blowfang, commit 61e0be5)

| Part | Language | Lines |
| --- | --- | --- |
| K6 firmware image (`radios/k6/fw/src`) | Rust | ~30,100 hand-written |
| K6 register crate (`radios/k6/fw/kd32f328-pac`) | Rust (generated) | ~955 |
| UV-21 firmware image (`radios/uv21/fw`) | Rust | ~6,300 |
| Shared crate (`radios/common-rs`) | Rust | ~350 |
| RAM modules (K6 `c/k6`, UV-21 `radios/uv21/mod`, Mini `radios/uv5rmini/mod`), `c/common` (SURF core, fast scan, modems, M17, sotto, `mod_core`, `radio_api.h`), UV-380 OpenRTX, the whole UV-5R Mini | C | ~99,600 |

The UV-5R Mini can only be C (JieLi pi32v2, no Rust target; the SDK and BT controller libraries are C).

## Decision proposed

- **C (C11), not C++.** On these MCUs C++ without exceptions/RTTI/heap adds rules but little value; the module ABI is C.
- **No big-bang rewrite.** Migrate in steps, each step keeping the radio working and bench-verified.

## Steps

1. **New and shared code in C now.** Everything radio-neutral goes to `c/common` behind `radio_api.h`; the Rust images call it through FFI, as the UV-21 already runs C modules. First pieces:
   - BK48xx power table (REG_36 bias byte + gain bits), per Jeff's nicsure TD-H3 note: one calibrated table for K6 / UV-21 / Mini.
   - BLE-KISS host (from the Mini's `mod/ble.c`, the radio-neutral part).
   - The K6 <-> Mini link packet (`c/k6/mod/minilink.h` + the Mini's `linkrx` framing), D/2400 FSK.
2. **UV-21 image to C first** (worker assignment). ~6,300 lines, younger, still changing. Follow the Mini's pattern: a small C system image with a C core behind it, the module arena and signed-module loader, SURF from `c/common/surf_core.inc`, same `radio_api.h` prefix. Keep the existing update/bootloader path untouched; flash-safe staging and the no-hands flash path as for the Mini. Acceptance: feature parity with the current Rust image on the bench (boot, keys, screen incl. the RGB subpixel font, SURF, CW wake on 440.850, signed RAM modules over cable and over the air, the [S12] sotto 1200 player), CI green, a byte-reproducible local build on hamlet.
3. **K6 last, piece by piece.** Swap a subsystem only when it needs real work anyway. Port the **transmit guard (txdog) and the update/install path first** and test them hardest (70 cm only, time limit, CW ID). Then UART/ARQ, EXPLORE, pager.
4. **Replace Rust's guarantees with checks:** host builds of `c/common` with ASan/UBSan in CI; the simulators as gates (the Mini's `emu_system.py`, flux_radio for the K6, a UV-21 equivalent); `-Wall -Werror`, bounds-checked buffer helpers in `c/common`.

## Review (Gemini) — what to check against this plan

- No change to a radio's update/bootloader path in a migration PR; the transmit guard is ported 1:1 with tests before anything else on the K6.
- Shared code really is radio-neutral (no radio pins/registers in `c/common` outside `radio_api.h` hooks).
- Module ABI unchanged (existing signed modules keep loading), or a level bump with the loader refusing old ones cleanly.
- CI scope per the project's "Keep CI scoped" rule (a UV-21 C PR builds/tests only the UV-21 and `c/common` users).
- Memory safety: buffer lengths on every packet/FIFO path, no unbounded loops without watchdog feeding (the Mini's BLE+TX hang of 2026-12-07 is the cautionary example).

## Risks

- K6 is the most-used radio: regressions cost bench time; hence last and piecewise.
- Losing Rust's compile-time safety in core paths: mitigated by step 4.
- Rewrite time: weeks of thread work plus bench validation per radio.

## Jeff's decisions (2026-12-07, his answers to the coordinator's questions)

1. **Provenance:** write the C from scratch, based on facts (registers, timings, measured behaviour), not by translating anyone else's code. Keep any GPL-3 code (e.g. OpenRTX on the UV-380) in its own tree. Never link it into or copy it into `c/common` or the blowfang images.
2. **Plan:** agreed as proposed above (C11, no big-bang, UV-21 first, K6 last).
3. **K6:** no new features in Rust. When the K6 needs a new feature, use it as the chance to move that piece to a C core, step by step. So step 3 above now applies whenever a feature is needed, not only when a subsystem needs real work.

### What changes for the review (Gemini)
- Flag any C that looks translated from a GPL-3 source, and any GPL-3 file reachable from `c/common` or an image's build.
- Flag new K6 behaviour added in Rust.
