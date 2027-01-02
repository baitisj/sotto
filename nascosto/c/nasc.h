/* Nascosto in C: the hiss link, both ends, and the word codec. SPDX-License-Identifier: MIT
 *
 * A port of the Python reference (nascosto/SPEC.md), file by file:
 *   nasc_words.c   c1_phoneme/word_codec.py   words <-> message bytes
 *   nasc_fec.c     c2_fec/polar.py, framing.py, interleave.py
 *   nasc_tx.c      c3_wm_tx/hiss.py, lift.py, pipeline/voice_prep.py
 *   nasc_rx.c      c5_wm_rx/hissrx.py, fading.py
 *   nasc_link.c    pipeline/link.py, the hiss alone: no Mode H
 *   nasc_voice.c   c6_neural: the neural voice, its networks in 4 bits
 *   nasc_chan.c    c4_channel: a practice channel for demos (its noise is its own)
 * Each end works with the Python's other end. README.md says what is not here yet.
 *
 * Audio is 16 kHz mono double, full scale 1. Soft values are nats, above 0 for a 1. Functions that return
 * int return a count or 1 for success, and a value below 0 when they fail. */
#ifndef NASC_H
#define NASC_H
#include <stdint.h>

#define NASC_SR 16000
#define NASC_SLOT 512
#define NASC_TONES 75
#define NASC_BITS 120            /* of the hiss, per slot */
#define NASC_COLS 168            /* places per slot: the hiss's, then Mode H's 48 */
#define NASC_PERIOD 64           /* slots before the hiss's known pattern repeats */
#define NASC_UNIT 32             /* slots in a unit of a burst; blocks start on multiples */
#define NASC_MAX_BLOCK 64        /* bytes */
#define NASC_MAX_PACKETS 64

typedef struct { double r, i; } nasc_cpx;

/* ---- nasc_fft.c: any length, to about 1e-7 (inv: with the 1/n) ---- */
int nasc_fft(nasc_cpx *x, int n, int inv);

/* ---- nasc_fec.c ---- */
typedef struct { int start, span, blocks; } nasc_group;
typedef struct {
  int start, end;                /* slots of its group; end is one past the last */
  int blocks, order;             /* in the group, and which of them */
  int size, len;                 /* bytes of the block, and of them payload */
  int marks;                     /* 32: first group of the message; 64: last */
  double margin;                 /* bits of evidence beyond chance */
  uint8_t data[NASC_MAX_BLOCK];
} nasc_found;
typedef struct {
  int coded_bits;                /* 4096, or 2048 with a burst */
  int list_size;
  int room_before, room_after;   /* slots allowed for beside the ones heard */
  int n_only;                    /* groups the blocks must be in, or -1: anywhere */
  nasc_group only[256];
  int n_found, whole;
  nasc_found found[NASC_MAX_PACKETS];
} nasc_fec;

int nasc_polar_encode(const uint8_t *info, int k, uint8_t *coded, int n);
/* the likeliest first, k bits each: returns how many */
int nasc_polar_decode(const float *soft, int n, int k, int width, uint8_t *out);
int nasc_coded(int size, int coded_bits);
int nasc_block_size(int message_bytes);      /* cut(): the packet size that takes the fewest bits */
int nasc_plan(const double *weights, int n_slots, int n_blocks, nasc_group *out);
int nasc_plan_burst(int end, int n_blocks, int each, nasc_group *out);
/* bits: [n_slots][168]; groups may start before slot 0, and that part is left out */
int nasc_fec_encode(const uint8_t *msg, int len, const nasc_group *g, int n_groups, int coded_bits, int n_slots, uint8_t *bits);
void nasc_fec_init(nasc_fec *f);
void nasc_fec_burst(nasc_fec *f, int end, int units);        /* units 0: there is none */
/* llr: [n_slots][168]; row: the sender's slot number, modulo 64, of the first. Returns the packets found */
int nasc_fec_decode(nasc_fec *f, const float *llr, int n_slots, int row);
int nasc_fec_decode_again(nasc_fec *f, const float *llr, int n_slots, int row);
/* out: [n_slots][168], -1 to 1. Returns 1 if anything is known */
int nasc_fec_expected(nasc_fec *f, const float *llr, int n_slots, int row, float *out);

/* ---- nasc_tx.c ---- */
extern double nasc_window[768], nasc_under_speech[NASC_TONES], nasc_band[321];
extern int nasc_start[NASC_TONES];
extern uint8_t nasc_turns[NASC_PERIOD][NASC_TONES], nasc_known[NASC_PERIOD][NASC_TONES];
void nasc_tables(void);          /* fills them; safe to call again */
double nasc_speech_gain(double level_db);
void nasc_lift(const double *x, int n, double *y);
int nasc_prepare(double *x, int n);
int nasc_envelope_peak(const double *x, int n, double *peak);
int nasc_slot_weights(const double *x, int n, double *w);    /* [n / 512] */
/* adds the hiss to y, as loud as the voice allows; bits: [n_slots][stride], the first 120 used */
int nasc_add_hiss(const double *voice, double *y, int n, const uint8_t *bits, int n_slots, int stride);
int nasc_burst_len(int n_slots);
int nasc_burst(const uint8_t *bits, int n_slots, int stride, int first, double *out);

/* ---- nasc_rx.c ---- */
typedef struct nasc_rx nasc_rx;
typedef void (*nasc_progress)(double done);  /* 0 to 1 */
nasc_rx *nasc_rx_new(void);
void nasc_rx_free(nasc_rx *r);
int nasc_rx_read(nasc_rx *r, const double *pcm, int n, nasc_progress tell);  /* returns the slots read */
int nasc_rx_reread(nasc_rx *r, const float *expected, int stride);
typedef struct {
  int slots, start, row;         /* slot 0 starts at this sample, and is this row of the pattern */
  double df, evidence, sigma, tau, delay, peak;
  int burst_end, burst_units;    /* units 0: there is none */
  const float *llr;              /* [slots][120] */
} nasc_rx_info;
void nasc_rx_get(const nasc_rx *r, nasc_rx_info *info);
#define NASC_MIN_EVIDENCE 36.0

/* ---- nasc_link.c ---- */
int nasc_send_len(int n_voice, int msg_len, int burst_s);    /* samples nasc_send() writes, at most */
/* voice and message -> what goes on the air. burst_s 0, 1 or 2. Returns the samples written */
int nasc_send(const double *voice, int n, const uint8_t *msg, int len, int burst_s, int prep, double *out);
typedef struct {
  int locked, whole, packets;
  int msg_len;
  double df, evidence;
  int burst_units, rereads;
  int voice_end;                 /* the sample where the burst starts, or n */
  uint8_t msg[NASC_MAX_PACKETS * NASC_MAX_BLOCK];
} nasc_received;
int nasc_receive(const double *pcm, int n, nasc_received *out, nasc_progress tell);

/* ---- nasc_words.c ---- */
/* The arrays of c1_phoneme/data/word_tables.npz and tables.npz, by name, as they are there. They must outlive
 * the words. nasc_words_ready() then returns 1, or -1 when one is missing. */
void nasc_words_set(const char *name, const void *data, int bytes);
int nasc_words_ready(void);
int nasc_pack_text(const char *text, int start_ms, uint8_t *out, int cap, char *skipped, int skipped_cap);
int nasc_unpack_text(const uint8_t *msg, int len, char *out, int cap);
/* Words as nasc_unpack_text() gives them -> SottoTTS symbols, a space before each word. Needs one more array, "sounds"
 * (docs/nascosto-sounds.npz). Returns how many, or -1 */
int nasc_text_sounds(const char *text, uint8_t *out, int cap);

/* ---- nasc_voice.c ---- */
/* file: docs/nascosto-voice.bin. Takes 105 MB of memory; the file may go afterwards */
int nasc_voice_set(const void *file, int bytes);
/* The received audio (without the burst) and the words in it -> the voice again, peak 0.6; df: how far off tune.
 * Returns the number of phonemes said, or -1 */
int nasc_speak(const double *pcm, int n, double df, const char *text, double *out, nasc_progress tell);
/* The same from SottoTTS symbols, as nasc_text_sounds() gives them; needs no word tables */
int nasc_speak_sounds(const double *pcm, int n, double df, const uint8_t *ids, int n_ids, double *out, nasc_progress tell);

/* ---- nasc_chan.c ---- */
/* fading: 0 none, 1 good, 2 moderate, 3 poor. level_n: snr_db counts from the first level_n samples (0: all) */
int nasc_channel(double *x, int n, double snr_db, double cfo_hz, int crystal, int fading, int level_n, uint32_t seed);
#endif
