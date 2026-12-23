#pragma once

#include "lib.c"
#include "sha1.c"

// RFC 9562 UUIDs: 16 bytes, most significant first.

#define UUID_LEN 16
// `xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx`.
#define UUID_STRING_LEN 36

typedef struct {
  u8 bytes[UUID_LEN];
} Uuid;

__attribute__((warn_unused_result)) static u8 uuid_version(Uuid uuid) {
  return uuid.bytes[6] >> 4;
}

// The RFC variant is `10` in the top two bits of byte 8.
__attribute__((warn_unused_result)) static bool uuid_is_rfc_variant(Uuid uuid) {
  return 0x80 == (uuid.bytes[8] & 0xc0);
}

// Version 5: the SHA-1 of the namespace then the name, truncated, with the
// version and variant bits written over.
__attribute__((unused, warn_unused_result)) static Uuid
uuid_v5(Uuid namespace_uuid, Bytes name) {
  Sha1Ctx ctx = {0};
  sha1_init(&ctx);
  sha1_update(&ctx, namespace_uuid.bytes, UUID_LEN);
  sha1_update(&ctx, name.data, name.len);
  u8 digest[SHA1_DIGEST_LENGTH] = {0};
  sha1_final(&ctx, digest);

  Uuid res = {0};
  memcpy(res.bytes, digest, UUID_LEN);
  res.bytes[6] = (u8)((res.bytes[6] & 0x0f) | 0x50);
  res.bytes[8] = (u8)((res.bytes[8] & 0x3f) | 0x80);

  assert(5 == uuid_version(res));
  assert(uuid_is_rfc_variant(res));
  return res;
}

// Lowercase, hyphenated. Not NUL terminated.
__attribute__((unused)) static void uuid_to_string(Uuid uuid,
                                                   u8 dst[UUID_STRING_LEN]) {
  assert(dst);

  static const u8 hex[] = "0123456789abcdef";
  usize j = 0;
  for (usize i = 0; i < UUID_LEN; i++) {
    if (4 == i || 6 == i || 8 == i || 10 == i) {
      dst[j] = '-';
      j += 1;
    }
    dst[j] = hex[uuid.bytes[i] >> 4];
    dst[j + 1] = hex[uuid.bytes[i] & 0xf];
    j += 2;
  }
  assert(UUID_STRING_LEN == j);
}
