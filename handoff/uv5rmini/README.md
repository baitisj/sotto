# UV-5R Mini handoff from hamlet (2026-12-07)

Files for a blowfang thread to take into `radios/uv5rmini/` with tests. Nothing here builds in sotto.

- `gen_uscan.py`: makes `uscan.c`, the K6 fast scan (`c/k6/mod/scan.c`) as a Mini RAM module, by four mechanical edits behind a shim (fast in-band retune: 0x38/0x39, then 0x30 = 0x0200 and 0xBFF1; the image's tune otherwise). On image 4 (12-07 06:48Z, 2 m 144-148 MHz at 10 kHz): `Z sw=2 bins=800 ms=43021 bps=18 hot=2`, `uscan fast=0 slow=833 image refuses 0x30`.
- `fastq.c`: the probe that showed a written frequency word alone is not heard (0 of 20, waits of 1.5-30 ms, the 432.000 MHz spur as the signal).
- `0001-image5-rf_poke-0x30-receive-rearm.patch`: hamlet's local image-5 guard change (commit 30ad1a8 on a75069b). SUPERSEDED by the coordinator's image 5 on claude/project-thread-9twdo6; kept for reference only. Its staged images on hamlet are renamed `*.SUPERSEDED-do-not-flash`.
- `mini_modrun.py`: hamlet's one-command build, sign and run helper (`~/blowfang-work/bin/`).
