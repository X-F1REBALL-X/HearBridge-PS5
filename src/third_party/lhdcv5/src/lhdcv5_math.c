/*
 * Math helpers: fast power-of-2 / sqrt approximations and a log2 table.
 * Copyright (C) 2025, The Android Open Source Project
 * SPDX-License-Identifier: Apache-2.0
 */
#include "lhdcv5_int.h"

static inline float bits_to_f32(uint32_t u) {
  float f;
  memcpy(&f, &u, 4);
  return f;
}

static inline uint32_t f32_to_bits(float f) {
  uint32_t u;
  memcpy(&u, &f, 4);
  return u;
}

float lv5e_power_of_2(float x) {
  float offset = (x < 0.0f) ? 1.0f : 0.0f;
  float clip = (x < -126.0f) ? -126.0f : x;
  int32_t w = (int32_t)clip;
  float z = clip - (float)w + offset;
  uint32_t bits = (uint32_t)((float)(1u << 23) *
                             (clip + 121.274055f + 27.728024f / (4.8425255f - z) -
                              1.4901291f * z));
  return bits_to_f32(bits);
}

float lv5e_sqrtf(float x) {
  const float threehalfs = 1.5f;
  float x2 = x * 0.5f;
  float y = x;
  uint32_t i = f32_to_bits(y);
  i = 0x5f3759df - (i >> 1);
  y = bits_to_f32(i);
  y = y * (threehalfs - x2 * y * y);
  return 1.0f / y;
}

static const uint8_t LOG2_256_TABLE[256] = {
    0, 0, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 3, 3, 3, 3, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
    4, 4, 4, 4, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5,
    5, 5, 5, 5, 5, 5, 5, 5, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6,
    6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6,
    6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7,
    7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7,
    7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7,
    7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7,
    7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7,
    7, 7, 7, 7};

uint8_t lv5e_log_2(uint32_t val) {
  if (val == 0) {
    return 0;
  } else if (val <= 0xff) {
    return (uint8_t)(LOG2_256_TABLE[val] + 1);
  } else if (val <= 0xffff) {
    return (uint8_t)(LOG2_256_TABLE[val >> 8] + 9);
  } else if (val <= 0xffffff) {
    return (uint8_t)(LOG2_256_TABLE[val >> 16] + 17);
  } else {
    return (uint8_t)(LOG2_256_TABLE[val >> 24] + 25);
  }
}

/* ------------------------------------------------------------------ */
/* Deterministic double sin/cos/floor, used only while building the    */
/* fixed-point tables at init. Added by HearBridge (Apache-2.0): they  */
/* keep the encoder free of a libm dependency, because the PS5 payload */
/* import allowlist has no math symbols. The generated tables are      */
/* bit-identical to libm's (see README.hearbridge.md).                 */
/* ------------------------------------------------------------------ */

#define LV5E_PI     3.14159265358979323846264338327950288
#define LV5E_PIO2   1.57079632679489661923132169163975144
#define LV5E_PIO2_LO 6.12323399573676603586882014729198302e-17

double lv5e_floor(double x) {
  /* |x| is far below 2^63 in this codec; truncate then correct negatives. */
  double t = (double)(long long)x;
  return (t > x) ? t - 1.0 : t;
}

/* sin/cos on [-pi/4, pi/4], Taylor through x^17 / x^18. */
static double sin_kernel(double x) {
  double z = x * x;
  double p = -1.0 / 355687428096000.0;              /* -1/17! */
  p = p * z + 1.0 / 1307674368000.0;                /*  1/15! */
  p = p * z - 1.0 / 6227020800.0;                   /* -1/13! */
  p = p * z + 1.0 / 39916800.0;                     /*  1/11! */
  p = p * z - 1.0 / 362880.0;                       /* -1/9!  */
  p = p * z + 1.0 / 5040.0;                         /*  1/7!  */
  p = p * z - 1.0 / 120.0;                          /* -1/5!  */
  p = p * z + 1.0 / 6.0;                            /*  1/3!  */
  p = p * z - 1.0;                                  /* -1     */
  return -x * p;
}

static double cos_kernel(double x) {
  double z = x * x;
  double p = 1.0 / 6402373705728000.0;              /* 1/18! */
  p = p * z - 1.0 / 20922789888000.0;               /* 1/16! */
  p = p * z + 1.0 / 87178291200.0;                  /* 1/14! */
  p = p * z - 1.0 / 479001600.0;                    /* 1/12! */
  p = p * z + 1.0 / 3628800.0;                      /* 1/10! */
  p = p * z - 1.0 / 40320.0;                        /* 1/8!  */
  p = p * z + 1.0 / 720.0;                          /* 1/6!  */
  p = p * z - 1.0 / 24.0;                           /* 1/4!  */
  p = p * z + 0.5;                                  /* 1/2!  */
  p = p * z - 1.0;                                  /* 1     */
  return -p;
}

/* Reduce to r in [-pi/4, pi/4] and a quadrant. */
static double reduce_quadrant(double x, int *q) {
  double k = lv5e_floor(x / LV5E_PIO2 + 0.5);
  int i = (int)k;
  *q = ((i % 4) + 4) % 4;
  return (x - k * LV5E_PIO2) - k * LV5E_PIO2_LO;
}

double lv5e_sin(double x) {
  int q;
  double r = reduce_quadrant(x, &q);
  switch (q) {
    case 0: return sin_kernel(r);
    case 1: return cos_kernel(r);
    case 2: return -sin_kernel(r);
    default: return -cos_kernel(r);
  }
}

double lv5e_cos(double x) {
  int q;
  double r = reduce_quadrant(x, &q);
  switch (q) {
    case 0: return cos_kernel(r);
    case 1: return -sin_kernel(r);
    case 2: return -cos_kernel(r);
    default: return sin_kernel(r);
  }
}
