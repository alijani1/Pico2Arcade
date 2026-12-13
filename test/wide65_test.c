/* wide65_test.c - the Duo XL LCD's Smooth 186 scaler (src/video.cpp,
 * wide_row_65) against the original two-pass code: the same output bit for
 * bit, on random and flat pictures, every row weight. On a PC:
 *   awk '/wide65 begin/,/wide65 end/' src/video.cpp > test/wide65_new.inc
 *   gcc -O2 -I test test/wide65_test.c -o wide65_test && ./wide65_test */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define GAME_W 224
#define nullptr NULL
#define PICO_HOT_RAM(f) f
typedef struct { uint16_t a; uint8_t w0, w1; } Tap;
static const uint32_t SPREAD_M   = 0x07E0F81Fu;
static const uint32_t SPREAD_RND = 8u | (8u << 11) | (8u << 21);
static inline uint32_t spread565(uint16_t p) { uint32_t v = __builtin_bswap16(p); return (v | (v << 16)) & SPREAD_M; }
static inline uint16_t pack565(uint32_t s) { s &= SPREAD_M; return __builtin_bswap16((uint16_t)(s | (s >> 16))); }
static inline uint32_t mix16(uint32_t a, uint32_t b, uint32_t wa, uint32_t wb) { return (a * wa + b * wb + SPREAD_RND) >> 4; }
#include "wide65_new.inc"

/* the original (video.cpp before 2026-12-13's wide_row_65) */
static void old_row(const uint16_t *s0, const uint16_t *s1, uint32_t yw0, uint32_t yw1, uint16_t *out, const Tap *wide_cols, int wide_w) {
  static uint32_t vrow[GAME_W];
  if (s1) for (int x = 0; x < GAME_W; x++) vrow[x] = mix16(spread565(s0[x]), spread565(s1[x]), yw0, yw1) & SPREAD_M;
  else    for (int x = 0; x < GAME_W; x++) vrow[x] = spread565(s0[x]);
  const uint32_t *v = vrow;
  const uint32_t a0 = wide_cols[0].w0, b0 = wide_cols[0].w1, a1 = wide_cols[1].w0, b1 = wide_cols[1].w1,
                 a2 = wide_cols[2].w0, b2 = wide_cols[2].w1, a3 = wide_cols[3].w0, b3 = wide_cols[3].w1,
                 a4 = wide_cols[4].w0, b4 = wide_cols[4].w1;
  uint16_t *o = out; int g = 0;
  for (; g + 6 < GAME_W; g += 6, o += 5) {
    const uint32_t *q = v + g;
    o[0] = pack565(mix16(q[0], q[1], a0, b0)); o[1] = pack565(mix16(q[1], q[2], a1, b1));
    o[2] = pack565(mix16(q[2], q[3], a2, b2)); o[3] = pack565(mix16(q[3], q[4], a3, b3));
    o[4] = pack565(mix16(q[4], q[5], a4, b4));
  }
  for (int ox = (int)(o - out); ox < wide_w; ox++) {
    const Tap tx = wide_cols[ox];
    out[ox] = tx.w1 ? pack565(mix16(v[tx.a], v[tx.a + 1], tx.w0, tx.w1)) : pack565(v[tx.a]);
  }
}

/* video.cpp's build_taps, Smooth, 186 = 6:5 */
static void taps(Tap *t, int n, int num, int den, int src_len) {
  for (int i = 0; i < n; i++) {
    const int start = i * num, end = start + num, a = start / den;
    int cov = (a + 1) * den; if (cov > end) cov = end; cov -= start;
    int w0 = (16 * cov + num / 2) / num, w1 = 16 - w0;
    t[i].a = a;
    if (w1 && t[i].a + 1 >= src_len) { w0 = 16; w1 = 0; }
    t[i].w0 = w0; t[i].w1 = w1;
  }
}

int main(void) {
  static Tap cols[186];
  taps(cols, 186, 6, 5, GAME_W);
  static uint16_t img[2][GAME_W] __attribute__((aligned(4)));
  uint16_t a[186], b[186];
  long rows = 0, bad = 0;
  srand(1);
  for (int t = 0; t < 200000; t++) {
    const int kind = t % 4;                  /* noise, flat, flat with spots, two colours */
    const uint16_t c0 = rand(), c1 = rand();
    for (int r = 0; r < 2; r++)
      for (int x = 0; x < GAME_W; x++) {
        uint16_t p = kind == 0 ? (uint16_t)rand() : c0;
        if (kind == 2 && rand() % 20 == 0) p = rand();
        if (kind == 3) p = ((x / (1 + t % 7)) + r) & 1 ? c0 : c1;
        img[r][x] = p;
      }
    const int yw0 = t % 17, yw1 = 16 - yw0;
    const uint16_t *s1 = (yw1 && yw0) ? img[1] : NULL;
    old_row(img[0], s1, s1 ? yw0 : 16, s1 ? yw1 : 0, a, cols, 186);
    wide_row_65(img[0], s1, s1 ? yw0 : 16, s1 ? yw1 : 0, b, cols, 186);
    rows++;
    if (memcmp(a, b, sizeof a)) { if (bad++ < 5) printf("differs: test %d kind %d\n", t, kind); }
  }
  printf("%ld rows, %ld differ\n", rows, bad);
  return bad != 0;
}
