/* fastq.c: can a UV-5R Mini module retune the BK4829 faster than the image's 30 ms tune?
 * Receive only, no flash, no transmitter needed: it uses one of the radio's own spurs as the
 * signal. The image's driver refuses writes to 0x30 0x33 0x36 0x37, but the frequency word
 * (0x38 low, 0x39 high, Hz / 10) is writable. This asks whether the chip follows a frequency
 * word written while it is receiving, without the state register being re-armed.
 *
 *   1. sweep 430.0-449.9 MHz in 100 kHz steps with the image's tune; find the loudest bin (a
 *      spur, or any carrier) and a quiet bin 1 MHz away
 *   2. for each wait in 1.5, 3, 6, 12, 30 ms, four times: tune to the quiet bin the normal way,
 *      write the spur's frequency word straight into 0x38/0x39, wait, read the level; then tune
 *      to the spur the normal way and read it there too
 *   3. say each result; return 1 if the written word heard the spur (within 6 dB of a real
 *      tune) at some wait, 0 if it did not, 2 if no spur stood out
 * Lines: "sweep ...", "ref ...", "w <us> off <dBm> raw <dBm> tuned <dBm> rb <0x39><0x38> <0x30>"
 * SPDX-License-Identifier: MIT */
#include "mini_mod.h"

#define LO_HZ   430000000u
#define STEP_HZ 100000u
#define NBIN    200

static int16_t lvl[NBIN];

static int rssi(const mm_api_t *a) {                 /* dBm, mean of 4 reads 1 ms apart */
  int s = 0;
  for (int i = 0; i < 4; i++) { s += mm_rssi2(a); a->delay_us(1000); }
  return s / 8;
}

static void say5(const mm_api_t *a, const char *k, int32_t v1, const char *k2, int32_t v2,
                 const char *k3, int32_t v3) {
  char t[96], *p = t;
  p = mm_put(p, k); p = mm_int(p, v1);
  p = mm_put(p, k2); p = mm_int(p, v2);
  p = mm_put(p, k3); p = mm_int(p, v3);
  a->say(t);
}

static void raw_word(const mm_api_t *a, uint32_t hz) {
  uint32_t w = hz / 10u;
  a->fd_write(0x38, (uint16_t)(w & 0xFFFFu));
  a->fd_write(0x39, (uint16_t)(w >> 16));
}

int mm_main(const mm_api_t *api, uint8_t *ram, uint32_t ram_len) {
  static const uint32_t waits[5] = {1500, 3000, 6000, 12000, 30000};
  int best = 0, i, k, r, hits = 0;
  int32_t sum = 0;
  char t[96], *p;
  uint32_t t0 = api->ms();
  (void)ram; (void)ram_len;

  for (i = 0; i < NBIN; i++) {
    api->tune(LO_HZ + (uint32_t)i * STEP_HZ, 1);
    lvl[i] = (int16_t)rssi(api);
    sum += lvl[i];
    if (lvl[i] > lvl[best]) best = i;
    if ((i & 15) == 15 && api->poll()) return 3;
  }
  {
    int mean = (int)(sum / NBIN);
    say5(api, "sweep ms ", (int32_t)(api->ms() - t0), " mean ", mean, " max ", lvl[best]);
    p = mm_put(t, "ref ");
    p = mm_int(p, (int32_t)(LO_HZ + (uint32_t)best * STEP_HZ));
    p = mm_put(p, " over mean ");
    p = mm_int(p, lvl[best] - mean);
    api->say(t);
    if (lvl[best] - mean < 6) return 2;
  }

  {
    uint32_t ref = LO_HZ + (uint32_t)best * STEP_HZ;
    int q = best + 10 < NBIN ? best + 10 : best - 10;         /* 1 MHz away */
    uint32_t off = LO_HZ + (uint32_t)q * STEP_HZ;
    say5(api, "off ", (int32_t)off, " lvl ", lvl[q], " w30 ", api->fd_write(0x30, 0xBFF1));
    for (k = 0; k < 5; k++) {
      for (r = 0; r < 4; r++) {
        int ro, rr, rt;
        uint16_t b38, b39, b30;
        api->tune(off, 1);
        ro = rssi(api);
        raw_word(api, ref);
        api->delay_us(waits[k]);
        rr = rssi(api);
        b38 = api->fd_read(0x38); b39 = api->fd_read(0x39); b30 = api->fd_read(0x30);
        api->tune(ref, 1);
        rt = rssi(api);
        if (rr >= rt - 3 && rr >= ro + 5) hits++;
        p = mm_put(t, "w ");
        p = mm_int(p, (int32_t)waits[k]);
        p = mm_put(p, " off "); p = mm_int(p, ro);
        p = mm_put(p, " raw "); p = mm_int(p, rr);
        p = mm_put(p, " tuned "); p = mm_int(p, rt);
        p = mm_put(p, " rb "); p = mm_hex(p, b39, 4); p = mm_hex(p, b38, 4);
        p = mm_put(p, " "); p = mm_hex(p, b30, 4);
        api->say(t);
        if (api->poll()) return 3;
      }
    }
  }
  say5(api, "hits ", hits, " of ", 20, " ms ", (int32_t)(api->ms() - t0));
  return hits ? 1 : 0;
}
