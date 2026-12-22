#pragma once

#include "lib.c"

// SHA-1 as specified in FIPS 180-4. Broken for signatures, but still what name
// based UUIDs (RFC 9562 version 5) are defined with. Not for anything that needs
// collision resistance.
//
//   Sha1Ctx ctx = {0};
//   sha1_init(&ctx);
//   sha1_update(&ctx, data, len);
//   u8 digest[SHA1_DIGEST_LENGTH] = {0};
//   sha1_final(&ctx, digest);

#define SHA1_DIGEST_LENGTH 20
#define SHA1_BLOCK_LENGTH 64

typedef struct {
  u32 h[5];
  // Total bytes fed so far. The length in bits must fit a `u64`.
  u64 len;
  u8 block[SHA1_BLOCK_LENGTH];
  // Bytes of `block` in use, always less than a block.
  usize block_len;
} Sha1Ctx;

__attribute__((warn_unused_result)) static u32 sha1_rotl(u32 x, u32 n) {
  assert(n > 0);
  assert(n < 32);

  return (x << n) | (x >> (32 - n));
}

static void sha1_compress(u32 h[5], const u8 block[SHA1_BLOCK_LENGTH]) {
  assert(h);
  assert(block);

  u32 w[80] = {0};
  for (usize i = 0; i < 16; i++) {
    w[i] = (u32)block[i * 4] << 24 | (u32)block[i * 4 + 1] << 16 |
           (u32)block[i * 4 + 2] << 8 | (u32)block[i * 4 + 3];
  }
  for (usize i = 16; i < 80; i++) {
    w[i] = sha1_rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
  }

  u32 a = h[0];
  u32 b = h[1];
  u32 c = h[2];
  u32 d = h[3];
  u32 e = h[4];

  for (usize i = 0; i < 80; i++) {
    u32 f = 0;
    u32 k = 0;
    if (i < 20) {
      f = (b & c) | (~b & d);
      k = 0x5a827999;
    } else if (i < 40) {
      f = b ^ c ^ d;
      k = 0x6ed9eba1;
    } else if (i < 60) {
      f = (b & c) | (b & d) | (c & d);
      k = 0x8f1bbcdc;
    } else {
      f = b ^ c ^ d;
      k = 0xca62c1d6;
    }

    const u32 tmp = sha1_rotl(a, 5) + f + e + k + w[i];
    e = d;
    d = c;
    c = sha1_rotl(b, 30);
    b = a;
    a = tmp;
  }

  h[0] += a;
  h[1] += b;
  h[2] += c;
  h[3] += d;
  h[4] += e;
}

static void sha1_init(Sha1Ctx *ctx) {
  assert(ctx);

  *ctx = (Sha1Ctx){
      .h = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0},
  };
}

static void sha1_update(Sha1Ctx *ctx, const u8 *data, usize len) {
  assert(ctx);
  assert(ctx->block_len < SHA1_BLOCK_LENGTH);
  if (0 == len) {
    return;
  }
  assert(data);

  // The length in bits is a `u64`.
  assert(!__builtin_add_overflow(ctx->len, (u64)len, &ctx->len));
  assert(ctx->len < ((u64)1 << 61));

  usize consumed = 0;
  // Each turn either fills the block or takes the rest of `data`.
  const usize turns_max = len / SHA1_BLOCK_LENGTH + 2;
  for (usize turn = 0; turn < turns_max; turn++) {
    if (consumed == len) {
      break;
    }
    assert(consumed < len);

    const usize space = SHA1_BLOCK_LENGTH - ctx->block_len;
    const usize take = min(space, len - consumed);
    memcpy(ctx->block + ctx->block_len, data + consumed, take);
    ctx->block_len += take;
    consumed += take;

    if (SHA1_BLOCK_LENGTH == ctx->block_len) {
      sha1_compress(ctx->h, ctx->block);
      ctx->block_len = 0;
    }
  }
  assert(consumed == len);
  assert(ctx->block_len < SHA1_BLOCK_LENGTH);
}

static void sha1_final(Sha1Ctx *ctx, u8 res[SHA1_DIGEST_LENGTH]) {
  assert(ctx);
  assert(res);
  assert(ctx->block_len < SHA1_BLOCK_LENGTH);

  const u64 len_bits = ctx->len * 8;

  // A `1` bit, zeros, then the length on the last 8 bytes of a block.
  ctx->block[ctx->block_len] = 0x80;
  ctx->block_len += 1;
  if (ctx->block_len > SHA1_BLOCK_LENGTH - 8) {
    memset(ctx->block + ctx->block_len, 0,
           SHA1_BLOCK_LENGTH - ctx->block_len);
    sha1_compress(ctx->h, ctx->block);
    ctx->block_len = 0;
  }
  memset(ctx->block + ctx->block_len, 0,
         SHA1_BLOCK_LENGTH - 8 - ctx->block_len);
  for (usize i = 0; i < 8; i++) {
    ctx->block[SHA1_BLOCK_LENGTH - 1 - i] = (u8)(len_bits >> (8 * i));
  }
  sha1_compress(ctx->h, ctx->block);

  for (usize i = 0; i < 5; i++) {
    res[i * 4 + 0] = (u8)(ctx->h[i] >> 24);
    res[i * 4 + 1] = (u8)(ctx->h[i] >> 16);
    res[i * 4 + 2] = (u8)(ctx->h[i] >> 8);
    res[i * 4 + 3] = (u8)(ctx->h[i] >> 0);
  }

  // The context is spent.
  *ctx = (Sha1Ctx){0};
}
