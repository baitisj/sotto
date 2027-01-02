/* C1's word codec, for text: words <-> message bytes, in integers only, as c1_phoneme/word_codec.py has it with the
 * pipeline's settings (one stream, no anchors, 30 ms grid). Words outside the tables come in spelled in phonemes and
 * are shown in slashes; going out they are spelled in letters. SPDX-License-Identifier: MIT */
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include "nasc.h"

#define TOTAL 65536
#define ESCAPE (TOTAL / 100)
#define SPELLED (TOTAL * 3 / 8)
#define EVEN 32768
#define BUCKET 256
#define GRID_MS 30
#define MAX_WORDS 8192

/* ------------------------------------------------------------------ tables */

enum {
  VOCAB, CHANCE, BACKOFF, RARE, RARE_Q,
  B_UNI_Q, B_UNI_B, B_BI_N, B_BI_STEP, B_BI_Q, B_BI_B, B_TRI_N, B_TRI_STEP, B_TRI_Q,
  T_UNI_Q, T_UNI_B, T_BI_N, T_BI_STEP, T_BI_Q, T_BI_B, T_TRI_N, T_TRI_STEP, T_TRI_Q,
  CTX1, CTX2, CTX3, CTX4, CTX5, AT1, AT2, AT3, AT4, AT5, SYM1, SYM2, SYM3, SYM4, SYM5, CNT1, CNT2, CNT3, CNT4, CNT5,
  N_TABLES
};
static const char *NAMES[N_TABLES] = {
  "vocab_utf8", "chance", "backoff", "rare_utf8", "rare_q",
  "books_uni_q", "books_uni_b", "books_bi_n", "books_bi_step", "books_bi_q", "books_bi_b", "books_tri_n", "books_tri_step", "books_tri_q",
  "talks_uni_q", "talks_uni_b", "talks_bi_n", "talks_bi_step", "talks_bi_q", "talks_bi_b", "talks_tri_n", "talks_tri_step", "talks_tri_q",
  "ctx1", "ctx2", "ctx3", "ctx4", "ctx5", "at1", "at2", "at3", "at4", "at5", "sym1", "sym2", "sym3", "sym4", "sym5",
  "cnt1", "cnt2", "cnt3", "cnt4", "cnt5",
};
static struct { const void *p; int n; } tab[N_TABLES];

typedef struct {
  const uint8_t *uni_q, *uni_b, *bi_q, *bi_b, *tri_q;
  int32_t *bi_at, *tri_at;
  uint16_t *bi_word, *tri_word;
  int64_t *w, sum;                      /* the last weights asked for */
  int before, last;
} trigrams;

static trigrams model[2];
static int n_vocab, n_rare, ready, *hash, n_hash;
static const char **word;               /* the vocabulary, an empty place, then the rare ones */
static int *word_len;
static int64_t *weight, *bucket, *rare_w, *rare_sum;
static uint32_t cum[1024], freq[1024];  /* one place a bucket (the rare words have 586), or a word in one */

static const uint8_t *sounds;           /* each word's phonemes, 255 after each (voice_file.py) */
static int n_sounds, *sound_at;

void nasc_words_set(const char *name, const void *data, int bytes) {
  if (!strcmp(name, "sounds")) { sounds = data; n_sounds = bytes; free(sound_at); sound_at = 0; return; }
  for (int i = 0; i < N_TABLES; i++) if (!strcmp(name, NAMES[i])) { tab[i].p = data; tab[i].n = bytes; }
  ready = 0;
}

static const int64_t *chance(void) { return tab[CHANCE].p; }
static const int64_t *backoff(void) { return tab[BACKOFF].p; }
static uint32_t hash_of(const char *s, int n) { uint32_t h = 2166136261u; while (n--) h = (h ^ (uint8_t)*s++) * 16777619u; return h; }

static int find(const char *s, int n) {
  for (uint32_t h = hash_of(s, n);; h++) {
    int k = hash[h & (n_hash - 1)];
    if (k < 0) return -1;
    if (word_len[k] == n && !memcmp(word[k], s, n)) return k;
  }
}

static int32_t *rows(int t) {
  int n = tab[t].n / 2;
  const uint16_t *v = tab[t].p;
  int32_t *at = malloc(sizeof *at * (n + 1));
  if (!at) return 0;
  at[0] = 0;
  for (int i = 0; i < n; i++) at[i + 1] = at[i] + v[i];
  return at;
}

static uint16_t *steps(int t) {
  int n = tab[t].n / 2;
  const uint16_t *v = tab[t].p;
  uint16_t *at = malloc(sizeof *at * (n + 1)), s = 0;
  if (at) for (int i = 0; i < n; i++) at[i] = s += v[i];
  return at;
}

static int split(int t, int at) {
  const char *s = tab[t].p, *e = s + tab[t].n;
  int k = at;
  while (s <= e) {
    const char *q = s;
    while (q < e && *q != '\n') q++;
    if (word) { word[k] = s; word_len[k] = (int)(q - s); }
    k++;
    s = q + 1;
  }
  return k - at;
}

int nasc_words_ready(void) {
  if (ready) return 1;
  for (int i = 0; i < N_TABLES; i++) if (!tab[i].p) return -1;
  free(word); free(word_len); free(hash); free(weight); free(bucket); free(rare_w); free(rare_sum);
  word = 0; word_len = 0; hash = 0; weight = bucket = rare_w = rare_sum = 0;
  n_vocab = split(VOCAB, 0);
  n_rare = split(RARE, 0);
  if (n_rare != tab[RARE_Q].n || n_vocab != tab[B_UNI_Q].n) return -1;
  int all = n_vocab + 1 + n_rare;
  for (n_hash = 1; n_hash < 2 * all; n_hash *= 2) {}
  word = calloc(all, sizeof *word);
  word_len = calloc(all, sizeof *word_len);
  hash = malloc(sizeof *hash * n_hash);
  weight = malloc(sizeof *weight * n_vocab);
  bucket = malloc(sizeof *bucket * (n_vocab / BUCKET + 1));
  rare_w = malloc(sizeof *rare_w * n_rare);
  rare_sum = calloc(n_rare / BUCKET + 1, sizeof *rare_sum);
  if (!word || !word_len || !hash || !weight || !bucket || !rare_w || !rare_sum) return -1;
  split(VOCAB, 0);
  split(RARE, n_vocab + 1);
  for (int i = 0; i < n_hash; i++) hash[i] = -1;
  for (int i = 0; i < all; i++) {
    if (!word_len[i]) continue;
    uint32_t h = hash_of(word[i], word_len[i]);
    while (hash[h & (n_hash - 1)] >= 0) h++;
    hash[h & (n_hash - 1)] = i;
  }
  for (int i = 0; i < n_rare; i++) rare_sum[i / BUCKET] += rare_w[i] = chance()[((const uint8_t *)tab[RARE_Q].p)[i]];
  for (int m = 0, t = B_UNI_Q; m < 2; m++, t = T_UNI_Q) {
    trigrams *g = &model[m];
    free(g->bi_at); free(g->tri_at); free(g->bi_word); free(g->tri_word); free(g->w);
    *g = (trigrams){.uni_q = tab[t].p, .uni_b = tab[t + 1].p, .bi_q = tab[t + 4].p, .bi_b = tab[t + 5].p, .tri_q = tab[t + 8].p,
                    .bi_at = rows(t + 2), .bi_word = steps(t + 3), .tri_at = rows(t + 6), .tri_word = steps(t + 7),
                    .w = malloc(sizeof(int64_t) * n_vocab), .before = -2, .last = -2};
    if (!g->bi_at || !g->bi_word || !g->tri_at || !g->tri_word || !g->w) return -1;
  }
  return ready = 1;
}

/* a weight for every word after the words before and last; -1: not known */
static void look(trigrams *g, int before, int last) {
  if (g->before == before && g->last == last) return;
  g->before = before;
  g->last = last;
  int64_t *w = g->w;
  for (int i = 0; i < n_vocab; i++) w[i] = chance()[g->uni_q[i]];
  if (last >= 0) {
    int64_t b = backoff()[g->uni_b[last]];
    for (int i = 0; i < n_vocab; i++) w[i] = w[i] * b >> 16;
    for (int k = g->bi_at[last]; k < g->bi_at[last + 1]; k++) w[g->bi_word[k]] = chance()[g->bi_q[k]];
    if (before >= 0)
      for (int k = g->bi_at[before]; k < g->bi_at[before + 1]; k++) {
        if (g->bi_word[k] != last) continue;
        b = backoff()[g->bi_b[k]];
        for (int i = 0; i < n_vocab; i++) w[i] = w[i] * b >> 16;
        for (int q = g->tri_at[k]; q < g->tri_at[k + 1]; q++) w[g->tri_word[q]] = chance()[g->tri_q[q]];
        break;
      }
  }
  g->sum = 0;
  for (int i = 0; i < n_vocab; i++) { if (w[i] < 1) w[i] = 1; g->sum += w[i]; }
}

static int known(int id) { return id <= n_vocab ? id : -1; }

static void weigh(int before, int last, int lean) {
  trigrams *a = &model[0], *b = &model[1];
  look(a, known(before), known(last));
  look(b, known(before), known(last));
  int64_t fa = ((lean + 1024) >> 11) + 1, ka = fa * b->sum >> 24, kb = (34 - fa) * a->sum >> 24;
  memset(bucket, 0, sizeof *bucket * (n_vocab / BUCKET + 1));
  for (int i = 0; i < n_vocab; i++) {
    int64_t w = (a->w[i] * ka + b->w[i] * kb) >> 8;
    bucket[i / BUCKET] += weight[i] = w < 1 ? 1 : w;
  }
}

static int learn(int before, int last, int id, int lean) {
  if (id < 0 || id >= n_vocab) return lean;
  trigrams *a = &model[0], *b = &model[1];
  look(a, known(before), known(last));
  look(b, known(before), known(last));
  unsigned __int128 pa = (unsigned __int128)lean * (uint64_t)a->w[id] * (uint64_t)b->sum;
  unsigned __int128 pb = (unsigned __int128)(65536 - lean) * (uint64_t)b->w[id] * (uint64_t)a->sum;
  return (int)((31 * (uint64_t)((pa << 16) / (pa + pb)) + EVEN) >> 5);
}

/* weights as a table for the coder: every one at least 1, all of them TOTAL */
static void shares(const int64_t *w, int n) {
  int64_t sum = 0, left = TOTAL;
  int top = 0;
  for (int i = 0; i < n; i++) { sum += w[i]; if (w[i] > w[top]) top = i; }
  for (int i = 0; i < n; i++) left -= freq[i] = (uint32_t)(1 + w[i] * (TOTAL - n) / sum);
  freq[top] += (uint32_t)left;
  for (int i = 0, c = 0; i < n; i++) { cum[i] = c; c += freq[i]; }
}

/* ------------------------------------------------------------------ the arithmetic coder, both ways */

typedef struct {
  int writing, bad;
  uint32_t lo, hi, v;
  int pending, at, cap;                 /* bits written or read */
  uint8_t *out;
  const uint8_t *in;
} coder;

static void put(coder *c, int b) {
  for (int first = 1; first || c->pending; first = 0) {
    if (!first) c->pending--;
    if (c->at >= 8 * c->cap) { c->bad = 1; c->pending = 0; return; }
    if (c->at % 8 == 0) c->out[c->at / 8] = 0;
    c->out[c->at / 8] |= (first ? b : !b) << (7 - c->at % 8);
    c->at++;
  }
}

static uint32_t get(coder *c) {
  int p = c->at++;
  if (p > 8 * c->cap + 256) c->bad = 1;
  return p / 8 < c->cap ? c->in[p / 8] >> (7 - p % 8) & 1 : 0;
}

static uint32_t target(const coder *c) {
  uint64_t r = (uint64_t)c->hi - c->lo + 1;
  return (uint32_t)(((((uint64_t)(c->v - c->lo) + 1) << 16) - 1) / r);
}

static void pick(coder *c, uint32_t cu, uint32_t f) {
  uint64_t r = (uint64_t)c->hi - c->lo + 1;
  c->hi = (uint32_t)(c->lo + (r * (cu + f) >> 16) - 1);
  c->lo += (uint32_t)(r * cu >> 16);
  for (;;) {
    uint32_t off;
    if (c->hi < 0x80000000u) { off = 0; if (c->writing) put(c, 0); }
    else if (c->lo >= 0x80000000u) { off = 0x80000000u; if (c->writing) put(c, 1); }
    else if (c->lo >= 0x40000000u && c->hi < 0xC0000000u) { off = 0x40000000u; c->pending++; }
    else return;
    c->lo = (c->lo - off) * 2;
    c->hi = (c->hi - off) * 2 + 1;
    if (!c->writing) { c->v = (c->v - off) * 2 + get(c); c->pending = 0; }
  }
}

static int flag(coder *c, uint32_t p, int v) {
  if (!c->writing) v = target(c) < p;
  if (v) pick(c, 0, p); else pick(c, p, TOTAL - p);
  return v;
}

static int index_of(coder *c, int n, int v) {
  if (!c->writing) { uint32_t t = target(c); for (v = 0; v + 1 < n && cum[v + 1] <= t; v++) {} }
  pick(c, cum[v], freq[v]);
  return v;
}

static int golomb(coder *c, int v, int k) {
  int n = 0, base, x = 0;
  while (flag(c, TOTAL / 2, (v >> k) >= (2 << n) - 1)) if (++n > 24 || c->bad) { c->bad = 1; return 0; }
  base = ((1 << n) - 1) << k;
  for (int b = n + k - 1; b >= 0; b--) x = x * 2 + flag(c, TOTAL / 2, (v - base) >> b & 1);
  return base + x;
}

static int finish(coder *c) {
  if (c->lo > 0) {
    int n = 1;
    uint64_t v = 0;
    for (; n <= 32; n++) {
      uint64_t step = 1ull << (32 - n);
      v = (c->lo + step - 1) / step * step;
      if (v <= c->hi) break;
    }
    for (int k = 0; k < n; k++) put(c, v >> (31 - k) & 1);
  } else if (c->pending) put(c, 0);
  int len = (c->at + 7) / 8;
  while (len && !c->out[len - 1]) len--;        /* the decoder reads zeros past the end */
  return c->bad ? -1 : len;
}

static int code_word(coder *c, int before, int last, int lean, int id) {
  int first = 0, n = n_vocab, k, at;
  const int64_t *w = weight, *b = bucket;
  if (flag(c, ESCAPE, id < 0 || id >= n_vocab)) {
    if (flag(c, SPELLED, id < 0)) return -1;
    first = n_vocab + 1;
    n = n_rare;
    w = rare_w;
    b = rare_sum;
  } else weigh(before, last, lean);
  at = id - first;
  shares(b, (n + BUCKET - 1) / BUCKET);
  k = index_of(c, (n + BUCKET - 1) / BUCKET, at / BUCKET);
  n = n - k * BUCKET < BUCKET ? n - k * BUCKET : BUCKET;
  shares(w + k * BUCKET, n);
  return first + k * BUCKET + index_of(c, n, at % BUCKET);
}

/* ------------------------------------------------------------------ words spelled in phonemes */

static const char *const PHONE[64] = {
  "^", "$", " ", ".", ",", "?", "!", ":", ";", "-", "ˈ", "ˌ", "ː", "p", "b", "t",
  "d", "k", "ɡ", "ʔ", "ɾ", "f", "v", "θ", "ð", "s", "z", "ʃ", "ʒ", "h", "m", "n",
  "ŋ", "l", "ɹ", "w", "j", "r", "x", "c", "g", "i", "ɪ", "e", "ɛ", "æ", "a", "ɑ",
  "ɒ", "ɔ", "o", "ʊ", "u", "ʌ", "ə", "ɚ", "ɜ", "ɐ", "ᵻ", "ᵊ", "(", ")", "\"", "—",
};

typedef struct { uint8_t s[64]; int n; } spelled;

static void phone_table(const uint8_t *h, int len) {            /* model.Tables.symbol_table() */
  int64_t q[64], sum = 0;
  int top = 0;
  for (int i = 0; i < 64; i++) q[i] = TOTAL / 64;
  for (int n = 0; n <= len && n < 5; n++) {
    const uint32_t *ctx = tab[CTX1 + n].p, *at = tab[AT1 + n].p;
    const uint8_t *sym = tab[SYM1 + n].p;
    const uint16_t *cnt = tab[CNT1 + n].p;
    uint32_t key = 0;
    int lo = 0, hi = tab[CTX1 + n].n / 4;
    int64_t total = 0;
    for (int i = len - n; i < len; i++) key = key << 6 | h[i];
    while (lo < hi) { int mid = (lo + hi) / 2; if (ctx[mid] < key) lo = mid + 1; else hi = mid; }
    if (lo >= tab[CTX1 + n].n / 4 || ctx[lo] != key) break;
    for (uint32_t k = at[lo]; k < at[lo + 1]; k++) total += cnt[k];
    for (int i = 0; i < 64; i++) q[i] = q[i] * (3 * (int64_t)(at[lo + 1] - at[lo])) / (4 * total);
    for (uint32_t k = at[lo]; k < at[lo + 1]; k++) q[sym[k]] += (4 * cnt[k] > 3 ? 4 * (int64_t)cnt[k] - 3 : 0) * TOTAL / (4 * total);
  }
  for (int i = 0; i < 64; i++) { q[i] = 1 + q[i] * (TOTAL - 128) / TOTAL; sum += q[i]; if (q[i] > q[top]) top = i; }
  q[top] += TOTAL - sum;
  for (int i = 0, c = 0; i < 64; i++) { cum[i] = c; freq[i] = (uint32_t)q[i]; c += (int)q[i]; }
}

static int read_spelled(coder *c, spelled *cache, int *n_cache, spelled *out) {
  if (*n_cache && flag(c, TOTAL / 4, 0)) {
    int n = *n_cache, step = TOTAL / n, rem = TOTAL - step * n, split_ = rem * (step + 1), t = target(c), v;
    if (n == 1) v = 0;                                          /* nothing to code */
    else if (t < split_) { v = t / (step + 1); pick(c, v * (step + 1), step + 1); }
    else { v = rem + (t - split_) / step; pick(c, split_ + (v - rem) * step, step); }
    *out = cache[v];
    return 1;
  }
  uint8_t h[80] = {0};                                          /* starts with the mark for a beginning */
  int n = 1;
  out->n = 0;
  while (flag(c, TOTAL * 7 / 8, 0)) {
    if (out->n == 64 || c->bad) return -1;
    phone_table(h + (n > 4 ? n - 4 : 0), n > 4 ? 4 : n);
    h[n++] = out->s[out->n++] = (uint8_t)index_of(c, 64, 0);
  }
  for (int i = 0; i < *n_cache; i++) if (cache[i].n == out->n && !memcmp(cache[i].s, out->s, out->n)) return 1;
  if (*n_cache < 32) cache[(*n_cache)++] = *out;
  return 1;
}

/* ------------------------------------------------------------------ text */

static const char *const DIGIT[] = {"zero", "one", "two", "three", "four", "five", "six", "seven", "eight", "nine"};
static const char *const TEEN[] = {"ten", "eleven", "twelve", "thirteen", "fourteen", "fifteen", "sixteen", "seventeen", "eighteen", "nineteen"};
static const char *const TENS[] = {"", "", "twenty", "thirty", "forty", "fifty", "sixty", "seventy", "eighty", "ninety"};
static const char *const NATO[] = {"alfa", "bravo", "charlie", "delta", "echo", "foxtrot", "golf", "hotel", "india", "juliett", "kilo",
  "lima", "mike", "november", "oscar", "papa", "quebec", "romeo", "sierra", "tango", "uniform", "victor", "whiskey", "xray", "yankee", "zulu"};
static const char *const LETTER[] = {"ay", "bee", "see", "dee", "ee", "ef", "gee", "aitch", "eye", "jay", "kay", "el", "em", "en", "oh",
  "pee", "cue", "ar", "es", "tee", "you", "vee", "w", "ex", "why", "zee"};

typedef struct { int id[MAX_WORDS], n; } words;

static int say(words *w, const char *s) {
  int id = find(s, (int)strlen(s));
  if (id < 0 || w->n == MAX_WORDS) return 0;
  w->id[w->n++] = id;
  return 1;
}

static void number(words *w, int n) {                           /* frontend.cardinal() */
  if (n < 10) say(w, DIGIT[n]);
  else if (n < 20) say(w, TEEN[n - 10]);
  else if (n < 100) { say(w, TENS[n / 10]); if (n % 10) say(w, DIGIT[n % 10]); }
  else if (n < 1000) { say(w, DIGIT[n / 100]); say(w, "hundred"); if (n % 100) number(w, n % 100); }
  else if (n % 1000 && n >= 1100 && n / 100 % 10) {
    number(w, n / 100);
    if (n % 100 == 0) say(w, "hundred");
    else { if (n % 100 < 10) say(w, "oh"); number(w, n % 100); }
  } else { number(w, n / 1000); say(w, "thousand"); if (n % 1000) number(w, n % 1000); }
}

/* one or two letters, one or two digits, one to four letters: a callsign, or 0. A stroke and more may follow */
static int callsign(const char *s, int n) {
  int i = 0, a = 0, d = 0, b = 0;
  while (i < n && a < 2 && isalpha((uint8_t)s[i])) i++, a++;
  while (i < n && d < 2 && isdigit((uint8_t)s[i])) i++, d++;
  while (i < n && b < 4 && isalpha((uint8_t)s[i])) i++, b++;
  if (!a || !d || !b) return 0;
  if (i < n && s[i] == '/') {
    int e = i + 1;
    while (e < n && isalnum((uint8_t)s[e])) e++;
    return e == n && e - i >= 2 && e - i <= 5;
  }
  return i == n;
}

static int token(words *w, const char *s, int n) {              /* frontend.expand(), and letters for what is unknown */
  char low[64];
  int digits = 0, upper = 0, alpha = 0, dots = 0;
  if (!n) return 1;
  if (n < 1 || n > 60) return 0;
  for (int i = 0; i < n; i++) {
    low[i] = (char)tolower((uint8_t)s[i]);
    digits += !!isdigit((uint8_t)s[i]);
    upper += !!isupper((uint8_t)s[i]);
    alpha += !!isalpha((uint8_t)s[i]);
    dots += s[i] == '.';
  }
  low[n] = 0;
  if (callsign(s, n)) {
    for (int i = 0; i < n; i++) say(w, isdigit((uint8_t)s[i]) ? DIGIT[s[i] - '0'] : s[i] == '/' ? "stroke" : NATO[low[i] - 'a']);
    return 1;
  }
  if (digits == n && n <= 4 && s[0] != '0') { number(w, atoi(low)); return 1; }
  if (digits && digits + dots == n && dots <= 1) {
    if (n == 1) return say(w, DIGIT[s[0] - '0']);
    for (int i = 0; i < n; i++) say(w, s[i] == '.' ? "point" : DIGIT[s[i] - '0']);
    return 1;
  }
  static const char *const UNIT[][2] = {{"mhz", "megahertz"}, {"khz", "kilohertz"}, {"ghz", "gigahertz"}, {"hz", "hertz"}, {"km", "kilometers"}};
  for (int i = 0; i < 5; i++) if (!strcmp(low, UNIT[i][0])) return say(w, UNIT[i][1]);
  if (digits && isdigit((uint8_t)s[0])) {                       /* 5W, 20m */
    int k = 0;
    while (isdigit((uint8_t)s[k]) || s[k] == '.') k++;
    if (k + alpha == n) return token(w, s, k) && (n - k == 1 && low[k] == 'w' ? say(w, "watts") : token(w, s + k, n - k));
  }
  if (!(upper == n && n >= 2 && n <= 5) || find(low, n) >= 0) if (say(w, low)) return 1;
  int any = 0;
  for (int i = 0; i < n; i++)
    if (isdigit((uint8_t)s[i])) any |= say(w, DIGIT[s[i] - '0']);
    else if (low[i] >= 'a' && low[i] <= 'z') any |= say(w, LETTER[low[i] - 'a']);
  return any;
}

int nasc_pack_text(const char *text, int start_ms, uint8_t *out, int cap, char *skipped, int skipped_cap) {
  if (nasc_words_ready() < 0) return -1;
  words *w = calloc(1, sizeof *w);
  if (!w) return -1;
  int lost = 0;
  for (const char *s = text; *s;) {
    if (!isalnum((uint8_t)*s)) { s++; continue; }
    const char *e = s;
    while (isalnum((uint8_t)*e) || ((*e == '.' || *e == '/' || *e == '\'') && isalnum((uint8_t)e[1]))) e++;
    if (!token(w, s, (int)(e - s))) {
      int n = (int)(e - s);
      if (lost + n + 2 <= skipped_cap) { memcpy(skipped + lost, s, n); lost += n; skipped[lost++] = ' '; }
    }
    s = e;
  }
  if (skipped_cap > 0) skipped[lost] = 0;
  coder c = {.writing = 1, .hi = 0xFFFFFFFFu, .out = out, .cap = cap};
  int before = -1, last = n_vocab, lean = EVEN, n = w->n;
  pick(&c, TOTAL >> 8, TOTAL - (TOTAL >> 8));
  golomb(&c, (start_ms + GRID_MS / 2) / GRID_MS, 0);
  for (int i = 0; i < n && !c.bad; i++) {
    int id = w->id[i];
    flag(&c, TOTAL >> 6, 0);
    code_word(&c, before, last, lean, id);
    lean = learn(before, last, id, lean);
    before = last;
    last = id;
  }
  flag(&c, TOTAL >> 6, 1);
  flag(&c, TOTAL / 4, 1);               /* it ends when the words' usual lengths say */
  free(w);
  return n ? finish(&c) : 0;
}

int nasc_unpack_text(const uint8_t *msg, int len, char *out, int cap) {
  if (nasc_words_ready() < 0) return -1;
  coder c = {.hi = 0xFFFFFFFFu, .in = msg, .cap = len};
  spelled cache[32], ph;
  int n_cache = 0, before = -1, last = n_vocab, lean = EVEN, at = 0, n = 0;
  for (int i = 0; i < 32; i++) c.v = c.v * 2 + get(&c);
  if (cap < 1 || target(&c) < TOTAL >> 8) return -1;
  pick(&c, TOTAL >> 8, TOTAL - (TOTAL >> 8));
  golomb(&c, 0, 0);
  while (!flag(&c, TOTAL >> 6, 0)) {
    char say_[300];
    int l = 0;
    if (c.bad || ++n > MAX_WORDS) return -1;
    int id = code_word(&c, before, last, lean, 0);
    lean = learn(before, last, id, lean);
    if (id >= 0) { l = word_len[id] < 299 ? word_len[id] : 299; memcpy(say_, word[id], l); }
    else {
      if (read_spelled(&c, cache, &n_cache, &ph) < 0) return -1;
      say_[l++] = '/';
      for (int i = 0; i < ph.n; i++) { int k = (int)strlen(PHONE[ph.s[i]]); memcpy(say_ + l, PHONE[ph.s[i]], k); l += k; }
      say_[l++] = '/';
    }
    if (at + l + 2 > cap) return -1;
    if (at) out[at++] = ' ';
    memcpy(out + at, say_, l);
    at += l;
    before = last;
    last = id;
  }
  out[at] = 0;
  return c.bad ? -1 : n;
}

/* ------------------------------------------------------------------ how words sound */

static int sound_places(void) {
  if (sound_at) return 1;
  int all = n_vocab + 1 + n_rare, at = 0;
  if (!sounds || !(sound_at = malloc(sizeof *sound_at * all))) return -1;
  for (int i = 0; i < all; i++) {
    sound_at[i] = at;
    if (i == n_vocab) continue;                                 /* the empty place has none */
    while (at < n_sounds && sounds[at] != 255) at++;
    if (at++ >= n_sounds) { free(sound_at); sound_at = 0; return -1; }
  }
  return 1;
}

int nasc_text_sounds(const char *text, uint8_t *out, int cap) {
  int at = 0;
  if (nasc_words_ready() < 0 || sound_places() < 0) return -1;
  for (const char *s = text; *s;) {
    if (*s == ' ') { s++; continue; }
    const char *e = s;
    while (*e && *e != ' ') e++;
    int n = (int)(e - s);
    if (at < cap) out[at++] = 2;                                /* a space: a word starts */
    if (n > 2 && *s == '/' && e[-1] == '/') {
      for (const char *q = s + 1; q < e - 1;) {
        int k = 0, l = 1;
        for (; k < 64; k++) if (!strncmp(q, PHONE[k], l = (int)strlen(PHONE[k]))) break;
        if (k < 64 && at < cap) out[at++] = (uint8_t)k;
        q += k < 64 ? l : 1;
      }
    } else {
      int id = find(s, n);
      if (id >= 0) for (int i = sound_at[id]; sounds[i] != 255 && at < cap; i++) out[at++] = sounds[i];
    }
    s = e;
  }
  return at;
}
