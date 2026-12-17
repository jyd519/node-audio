#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/evp.h>
#include <openssl/params.h>
#include <openssl/rand.h>

#include "joye_reader.h"
#include "joye_writer.h"

#define TEST_ASSERT(cond)                                                                          \
  do {                                                                                             \
    if (!(cond)) {                                                                                 \
      fprintf(stderr, "ASSERT FAILED at %s:%d: %s\n", __FILE__, __LINE__, #cond);                  \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

static const char *TMP_FILE = "test_joye_v2_tmp.bin";

/* --- Hex helpers --- */
static int hex_val(char c) {
  if (c >= '0' && c <= '9')
    return c - '0';
  if (c >= 'a' && c <= 'f')
    return c - 'a' + 10;
  if (c >= 'A' && c <= 'F')
    return c - 'A' + 10;
  return -1;
}

static size_t decode_hex(const char *hex, uint8_t *out, size_t max_out) {
  size_t len = strlen(hex);
  TEST_ASSERT(len % 2 == 0);
  size_t out_len = len / 2;
  TEST_ASSERT(out_len <= max_out);
  for (size_t i = 0; i < out_len; ++i) {
    int hi = hex_val(hex[2 * i]);
    int lo = hex_val(hex[2 * i + 1]);
    TEST_ASSERT(hi >= 0 && lo >= 0);
    out[i] = (uint8_t)((hi << 4) | lo);
  }
  return out_len;
}

static void write_file_parts(const char *path, const uint8_t *const *parts, const size_t *lens,
                             size_t n) {
  FILE *f = fopen(path, "wb");
  TEST_ASSERT(f != NULL);
  for (size_t i = 0; i < n; ++i) {
    if (lens[i] > 0) {
      TEST_ASSERT(fwrite(parts[i], 1, lens[i], f) == lens[i]);
    }
  }
  fclose(f);
}

static void read_entire_file(const char *path, uint8_t **out_buf, size_t *out_len) {
  FILE *f = fopen(path, "rb");
  TEST_ASSERT(f != NULL);
  TEST_ASSERT(fseek(f, 0, SEEK_END) == 0);
  long sz = ftell(f);
  TEST_ASSERT(sz >= 0);
  TEST_ASSERT(fseek(f, 0, SEEK_SET) == 0);
  uint8_t *buf = (uint8_t *)malloc((size_t)sz + 1);
  TEST_ASSERT(buf != NULL);
  if (sz > 0) {
    TEST_ASSERT(fread(buf, 1, (size_t)sz, f) == (size_t)sz);
  }
  fclose(f);
  *out_buf = buf;
  *out_len = (size_t)sz;
}

static void write_entire_file(const char *path, const uint8_t *buf, size_t len) {
  FILE *f = fopen(path, "wb");
  TEST_ASSERT(f != NULL);
  if (len > 0) {
    TEST_ASSERT(fwrite(buf, 1, len, f) == len);
  }
  fclose(f);
}

/* --- Minimal JOYE v2 writer helper for unit tests --- */
static void put_u16_le(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void put_u32_le(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
  p[2] = (uint8_t)((v >> 16) & 0xFFu);
  p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void put_u64_le(uint8_t *p, uint64_t v) {
  for (int i = 0; i < 8; ++i)
    p[i] = (uint8_t)((v >> (i * 8)) & 0xFFu);
}

static void put_u32_be(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)((v >> 24) & 0xFFu);
  p[1] = (uint8_t)((v >> 16) & 0xFFu);
  p[2] = (uint8_t)((v >> 8) & 0xFFu);
  p[3] = (uint8_t)(v & 0xFFu);
}

static void put_u64_be(uint8_t *p, uint64_t v) {
  for (int i = 0; i < 8; ++i)
    p[i] = (uint8_t)((v >> ((7 - i) * 8)) & 0xFFu);
}

static void t_hmac_sha256(const uint8_t *key, size_t key_len, const uint8_t *const *parts,
                          const size_t *lens, size_t nparts, uint8_t out[32]) {
  EVP_MAC *mac = EVP_MAC_fetch(NULL, "HMAC", NULL);
  TEST_ASSERT(mac != NULL);
  EVP_MAC_CTX *ctx = EVP_MAC_CTX_new(mac);
  TEST_ASSERT(ctx != NULL);
  char alg[] = "SHA256";
  OSSL_PARAM params[2];
  params[0] = OSSL_PARAM_construct_utf8_string("digest", alg, 0);
  params[1] = OSSL_PARAM_construct_end();
  TEST_ASSERT(EVP_MAC_init(ctx, key, key_len, params) == 1);
  for (size_t i = 0; i < nparts; ++i) {
    if (lens[i] > 0)
      TEST_ASSERT(EVP_MAC_update(ctx, parts[i], lens[i]) == 1);
  }
  size_t outl = 0;
  TEST_ASSERT(EVP_MAC_final(ctx, out, &outl, 32) == 1 && outl == 32);
  EVP_MAC_CTX_free(ctx);
  EVP_MAC_free(mac);
}

static void t_derive(const uint8_t key[32], const uint8_t salt[32], const char *purpose,
                     uint8_t out[32]) {
  uint8_t prk[32];
  const uint8_t *p1[] = {key};
  size_t l1[] = {32};
  t_hmac_sha256(salt, 32, p1, l1, 1, prk);

  static const uint8_t prefix[8] = {'J', 'O', 'Y', 'E', '/', 'v', '2', '/'};
  static const uint8_t one = 0x01;
  const uint8_t *p2[] = {prefix, (const uint8_t *)purpose, &one};
  size_t l2[] = {8, strlen(purpose), 1};
  t_hmac_sha256(prk, 32, p2, l2, 3, out);
}

static void t_seal(const uint8_t key[32], const uint8_t *H, size_t H_len, uint8_t typ,
                   uint64_t index, const uint8_t *fields, size_t fields_len, const uint8_t *plain,
                   size_t plain_len, uint8_t *cipher, uint8_t tag[16]) {
  uint8_t nonce[12];
  put_u32_be(nonce, typ);
  put_u64_be(nonce + 4, index);

  uint8_t aad_mid[9];
  aad_mid[0] = typ;
  put_u64_be(aad_mid + 1, index);

  EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
  TEST_ASSERT(ctx != NULL);
  TEST_ASSERT(EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), NULL, NULL, NULL) == 1);
  TEST_ASSERT(EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, 12, NULL) == 1);
  TEST_ASSERT(EVP_EncryptInit_ex(ctx, NULL, NULL, key, nonce) == 1);

  int len = 0;
  TEST_ASSERT(EVP_EncryptUpdate(ctx, NULL, &len, H, (int)H_len) == 1);
  TEST_ASSERT(EVP_EncryptUpdate(ctx, NULL, &len, aad_mid, 9) == 1);
  if (fields_len > 0) {
    TEST_ASSERT(EVP_EncryptUpdate(ctx, NULL, &len, fields, (int)fields_len) == 1);
  }
  int outl = 0;
  if (plain_len > 0) {
    TEST_ASSERT(EVP_EncryptUpdate(ctx, cipher, &outl, plain, (int)plain_len) == 1);
  }
  int finl = 0;
  uint8_t dummy[16];
  TEST_ASSERT(EVP_EncryptFinal_ex(ctx, plain_len > 0 ? cipher + outl : dummy, &finl) == 1);
  TEST_ASSERT(outl + finl == (int)plain_len);
  TEST_ASSERT(EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, 16, tag) == 1);
  EVP_CIPHER_CTX_free(ctx);
}

typedef struct {
  FILE *f;
  uint8_t *H;
  size_t H_len;
  uint32_t capacity;
  uint8_t file_key[32];
  uint8_t end_key[32];
  uint8_t seg_key[32];
  uint64_t offset;
  uint64_t total;
  uint32_t seg_count;
  uint64_t seg_size;
  int seg_dense;
  uint8_t prev_tag[16];
} v2_builder_t;

static void v2_builder_init(v2_builder_t *b, const char *path, const char *password,
                            uint32_t capacity, const uint8_t *meta, uint16_t meta_len,
                            uint8_t salt_seed) {
  memset(b, 0, sizeof(*b));
  b->capacity = capacity;
  b->H_len = 44 + (size_t)meta_len;
  b->H = (uint8_t *)malloc(b->H_len);
  TEST_ASSERT(b->H != NULL);

  memcpy(b->H, "JOYE", 4);
  b->H[4] = 2;
  b->H[5] = 2;
  put_u16_le(b->H + 6, meta_len);
  put_u32_le(b->H + 8, capacity);
  for (int i = 0; i < 32; ++i)
    b->H[12 + i] = (uint8_t)(salt_seed + i);
  if (meta_len > 0)
    memcpy(b->H + 44, meta, meta_len);

  TEST_ASSERT(PKCS5_PBKDF2_HMAC(password, (int)strlen(password), b->H + 12, 32, 600000,
                                EVP_sha256(), 32, b->file_key) == 1);
  t_derive(b->file_key, b->H + 12, "end", b->end_key);
  memcpy(b->seg_key, b->file_key, 32);

  uint8_t htag[16];
  t_seal(b->file_key, b->H, b->H_len, 0, 0, NULL, 0, NULL, 0, NULL, htag);

  b->f = fopen(path, "wb");
  TEST_ASSERT(b->f != NULL);
  TEST_ASSERT(fwrite(b->H, 1, b->H_len, b->f) == b->H_len);
  TEST_ASSERT(fwrite(htag, 1, 16, b->f) == 16);

  b->offset = b->H_len + 16;
  b->seg_dense = 1;
  memcpy(b->prev_tag, htag, 16);
}

static void v2_builder_write_block(v2_builder_t *b, const uint8_t *plain, uint32_t len) {
  if (b->seg_count > 0 && b->seg_size != (uint64_t)b->seg_count * (uint64_t)b->capacity) {
    b->seg_dense = 0;
  }
  uint8_t head[5];
  head[0] = 1;
  put_u32_le(head + 1, len);
  uint8_t *cipher = (uint8_t *)malloc(len);
  TEST_ASSERT(cipher != NULL);
  uint8_t tag[16];
  t_seal(b->seg_key, b->H, b->H_len, 1, b->seg_count, head + 1, 4, plain, len, cipher, tag);

  TEST_ASSERT(fwrite(head, 1, 5, b->f) == 5);
  TEST_ASSERT(fwrite(cipher, 1, len, b->f) == len);
  TEST_ASSERT(fwrite(tag, 1, 16, b->f) == 16);
  free(cipher);

  b->seg_count += 1;
  b->seg_size += len;
  b->total += len;
  b->offset += (uint64_t)len + 21;
  memcpy(b->prev_tag, tag, 16);
}

static void v2_builder_write_end(v2_builder_t *b) {
  uint8_t rec[54];
  rec[0] = 2;
  put_u32_le(rec + 1, b->seg_count);
  put_u64_le(rec + 5, b->seg_size);
  rec[13] = b->seg_dense ? 1 : 0;
  put_u64_le(rec + 14, b->total);
  memcpy(rec + 22, b->prev_tag, 16);

  uint8_t off_be[8];
  put_u64_be(off_be, b->offset);
  const uint8_t *parts[] = {b->H, off_be, rec};
  size_t lens[] = {b->H_len, 8, 38};
  uint8_t full_mac[32];
  t_hmac_sha256(b->end_key, 32, parts, lens, 3, full_mac);
  memcpy(rec + 38, full_mac, 16);

  TEST_ASSERT(fwrite(rec, 1, 54, b->f) == 54);
  b->offset += 54;
  memcpy(b->prev_tag, rec + 38, 16);
}

static void v2_builder_write_append(v2_builder_t *b, uint8_t salt_seed) {
  uint8_t rec[49];
  rec[0] = 3;
  for (int i = 0; i < 32; ++i)
    rec[1 + i] = (uint8_t)(salt_seed + i);
  uint8_t new_key[32];
  t_derive(b->file_key, rec + 1, "append", new_key);

  uint8_t fields[64];
  memcpy(fields, rec + 1, 32);
  put_u64_be(fields + 32, b->offset);
  put_u64_be(fields + 40, b->total);
  memcpy(fields + 48, b->prev_tag, 16);

  t_seal(new_key, b->H, b->H_len, 3, 0, fields, 64, NULL, 0, NULL, rec + 33);
  TEST_ASSERT(fwrite(rec, 1, 49, b->f) == 49);

  memcpy(b->seg_key, new_key, 32);
  b->seg_count = 0;
  b->seg_size = 0;
  b->seg_dense = 1;
  b->offset += 49;
  memcpy(b->prev_tag, rec + 33, 16);
}

static void v2_builder_close(v2_builder_t *b) {
  if (b->f)
    fclose(b->f);
  free(b->H);
  memset(b, 0, sizeof(*b));
}

/* --- Verify exact read/seek behavior on an open reader --- */
static void verify_reader_stream(enc_reader_ctx *r, const uint8_t *expected, size_t expected_len) {
  TEST_ASSERT(enc_reader_file_size(r) == (int64_t)expected_len);

  /* Full sequential read */
  uint8_t *got = (uint8_t *)malloc(expected_len + 16);
  TEST_ASSERT(got != NULL);
  size_t pos = 0;
  while (pos < expected_len) {
    int n = enc_reader_read(r, got + pos, (int)(expected_len - pos + 16));
    TEST_ASSERT(n > 0);
    pos += (size_t)n;
  }
  TEST_ASSERT(pos == expected_len);
  TEST_ASSERT(enc_reader_read(r, got, 16) == 0);
  if (expected_len > 0) {
    TEST_ASSERT(memcmp(got, expected, expected_len) == 0);
  }
  TEST_ASSERT(enc_reader_tell(r) == (int64_t)expected_len);

  /* 1-byte short reads from start */
  TEST_ASSERT(enc_reader_seek(r, 0, SEEK_SET) == 1);
  TEST_ASSERT(enc_reader_tell(r) == 0);
  for (size_t i = 0; i < expected_len && i < 128; ++i) {
    uint8_t b = 0;
    TEST_ASSERT(enc_reader_read(r, &b, 1) == 1);
    TEST_ASSERT(b == expected[i]);
    TEST_ASSERT(enc_reader_tell(r) == (int64_t)(i + 1));
  }

  /* Seek bounds */
  TEST_ASSERT(enc_reader_seek(r, -1, SEEK_SET) == 0);
  TEST_ASSERT(enc_reader_seek(r, (int64_t)expected_len + 1, SEEK_SET) == 0);
  TEST_ASSERT(enc_reader_seek(r, 0, SEEK_END) == 1);
  TEST_ASSERT(enc_reader_tell(r) == (int64_t)expected_len);
  TEST_ASSERT(enc_reader_read(r, got, 8) == 0);

  if (expected_len >= 2) {
    int64_t mid = (int64_t)(expected_len / 2);
    TEST_ASSERT(enc_reader_seek(r, mid, SEEK_SET) == 1);
    TEST_ASSERT(enc_reader_tell(r) == mid);
    uint8_t b = 0;
    TEST_ASSERT(enc_reader_read(r, &b, 1) == 1);
    TEST_ASSERT(b == expected[mid]);

    /* SEEK_CUR backward */
    TEST_ASSERT(enc_reader_seek(r, -1, SEEK_CUR) == 1);
    TEST_ASSERT(enc_reader_tell(r) == mid);
    TEST_ASSERT(enc_reader_read(r, &b, 1) == 1);
    TEST_ASSERT(b == expected[mid]);

    /* SEEK_END backward */
    TEST_ASSERT(enc_reader_seek(r, -2, SEEK_END) == 1);
    TEST_ASSERT(enc_reader_tell(r) == (int64_t)expected_len - 2);
    TEST_ASSERT(enc_reader_read(r, &b, 1) == 1);
    TEST_ASSERT(b == expected[expected_len - 2]);
  }

  free(got);
}

/* --- Test 1: Fixed cross-language vectors (vectors.json) --- */
static void test_fixed_vectors(void) {
  const char *pwd = "Joy\xc3\xa9-\xe5\x8f\xa3\xe4\xbb\xa4-\xf0\x9f\x94\x91";

  /* Vector 1: no metadata */
  uint8_t h1[64], ht1[16], d1[32], e1[54], a1[49], ad1[32], ae1[54];
  size_t h1_l = decode_hex("4a4f59450202000000000100202122232425262728292a2b2c2d2e2f303132333435363738393a3b3c3d3e3f", h1, sizeof(h1));
  size_t ht1_l = decode_hex("66f37fd71f2aa3a3e7fdbfe400b75a09", ht1, sizeof(ht1));
  size_t d1_l = decode_hex("0103000000ef2cf1cbe3ebfb870ee4de8aa30fa02ddd648b", d1, sizeof(d1));
  size_t e1_l = decode_hex("02010000000300000000000000010300000000000000cbe3ebfb870ee4de8aa30fa02ddd648be732f62bad3e8c2299fb4417e91ac128", e1, sizeof(e1));
  size_t a1_l = decode_hex("03404142434445464748494a4b4c4d4e4f505152535455565758595a5b5c5d5e5f86ca1074ea32cd56122dd1655cf1cd30", a1, sizeof(a1));
  size_t ad1_l = decode_hex("0102000000c228b9d78b0d00f157aa23c7584bfdbc65d8", ad1, sizeof(ad1));
  size_t ae1_l = decode_hex("02010000000200000000000000010500000000000000b9d78b0d00f157aa23c7584bfdbc65d8bc3edae5b8f3a216a0b668684d69abb3", ae1, sizeof(ae1));

  /* 1a. Single-segment O(1) lazy open ("abc") */
  {
    const uint8_t *parts[] = {h1, ht1, d1, e1};
    size_t lens[] = {h1_l, ht1_l, d1_l, e1_l};
    write_file_parts(TMP_FILE, parts, lens, 4);

    TEST_ASSERT(enc_file_is_valid(TMP_FILE, pwd) == 1);
    enc_reader_ctx *r = enc_reader_new();
    TEST_ASSERT(enc_reader_open(r, TMP_FILE, pwd) == 1);
    TEST_ASSERT(enc_reader_version(r) == 2);
    TEST_ASSERT(enc_reader_get_tags(r) == NULL);
    TEST_ASSERT(enc_reader_get_metadata_len(r) == 0);
    verify_reader_stream(r, (const uint8_t *)"abc", 3);
    TEST_ASSERT(enc_reader_close(r) == 0);
  }

  /* 1b. Multi-segment APPEND ("abcde") */
  {
    const uint8_t *parts[] = {h1, ht1, d1, e1, a1, ad1, ae1};
    size_t lens[] = {h1_l, ht1_l, d1_l, e1_l, a1_l, ad1_l, ae1_l};
    write_file_parts(TMP_FILE, parts, lens, 7);

    TEST_ASSERT(enc_file_is_valid(TMP_FILE, pwd) == 1);
    enc_reader_ctx *r = enc_reader_new();
    TEST_ASSERT(enc_reader_open(r, TMP_FILE, pwd) == 1);
    TEST_ASSERT(enc_reader_version(r) == 2);
    verify_reader_stream(r, (const uint8_t *)"abcde", 5);

    /* Explicit cross-segment backward & forward seek checks */
    uint8_t ch = 0;
    TEST_ASSERT(enc_reader_seek(r, 4, SEEK_SET) == 1);
    TEST_ASSERT(enc_reader_read(r, &ch, 1) == 1 && ch == 'e');
    TEST_ASSERT(enc_reader_seek(r, 1, SEEK_SET) == 1);
    TEST_ASSERT(enc_reader_read(r, &ch, 1) == 1 && ch == 'b');
    TEST_ASSERT(enc_reader_seek(r, 1, SEEK_CUR) == 1);
    TEST_ASSERT(enc_reader_read(r, &ch, 1) == 1 && ch == 'd');
    TEST_ASSERT(enc_reader_close(r) == 0);
  }

  /* Vector 2: 14B binary metadata */
  uint8_t expected_meta[14];
  size_t emeta_l = decode_hex("6d65746100ff7b226964223a317d", expected_meta, sizeof(expected_meta));
  uint8_t mh[128], mht[16], md[32], me[54], ma[49], mad[32], mae[54];
  size_t mh_l = decode_hex("4a4f594502020e0000000100202122232425262728292a2b2c2d2e2f303132333435363738393a3b3c3d3e3f6d65746100ff7b226964223a317d", mh, sizeof(mh));
  size_t mht_l = decode_hex("c0cd3516b7730d9741054aaeedbb68ea", mht, sizeof(mht));
  size_t md_l = decode_hex("0103000000ef2cf13d93647f118de467a345743198757256", md, sizeof(md));
  size_t me_l = decode_hex("020100000003000000000000000103000000000000003d93647f118de467a34574319875725681dad376af9759e0ceb42e827e6233f6", me, sizeof(me));
  size_t ma_l = decode_hex("03404142434445464748494a4b4c4d4e4f505152535455565758595a5b5c5d5e5f3120149624b4cd6358cb692b54a8a5ea", ma, sizeof(ma));
  size_t mad_l = decode_hex("0102000000c228a2ba384d5da7ba754ff9bd0a59abb731", mad, sizeof(mad));
  size_t mae_l = decode_hex("02010000000200000000000000010500000000000000a2ba384d5da7ba754ff9bd0a59abb731764e6ca6b947cd4bb934cb3757137b64", mae, sizeof(mae));

  /* 2a. Binary metadata single-segment */
  {
    const uint8_t *parts[] = {mh, mht, md, me};
    size_t lens[] = {mh_l, mht_l, md_l, me_l};
    write_file_parts(TMP_FILE, parts, lens, 4);

    TEST_ASSERT(enc_file_is_valid(TMP_FILE, pwd) == 1);
    enc_reader_ctx *r = enc_reader_new();
    TEST_ASSERT(enc_reader_open(r, TMP_FILE, pwd) == 1);
    TEST_ASSERT(enc_reader_get_metadata_len(r) == emeta_l);
    TEST_ASSERT(enc_reader_get_tags(r) != NULL);
    TEST_ASSERT(memcmp(enc_reader_get_tags(r), expected_meta, emeta_l) == 0);
    verify_reader_stream(r, (const uint8_t *)"abc", 3);
    TEST_ASSERT(enc_reader_close(r) == 0);
  }

  /* 2b. Binary metadata multi-segment */
  {
    const uint8_t *parts[] = {mh, mht, md, me, ma, mad, mae};
    size_t lens[] = {mh_l, mht_l, md_l, me_l, ma_l, mad_l, mae_l};
    write_file_parts(TMP_FILE, parts, lens, 7);

    TEST_ASSERT(enc_file_is_valid(TMP_FILE, pwd) == 1);
    enc_reader_ctx *r = enc_reader_new();
    TEST_ASSERT(enc_reader_open(r, TMP_FILE, pwd) == 1);
    TEST_ASSERT(enc_reader_get_metadata_len(r) == emeta_l);
    TEST_ASSERT(memcmp(enc_reader_get_tags(r), expected_meta, emeta_l) == 0);
    verify_reader_stream(r, (const uint8_t *)"abcde", 5);
    TEST_ASSERT(enc_reader_close(r) == 0);
  }

  printf("[PASS] test_fixed_vectors\n");
}

/* --- Test 2: Multi-block dense, sparse, append, empty, truncation, tamper & invalid inputs --- */
static void test_v2_comprehensive(void) {
  const char *pwd = "v2-test-password-\xe5\xaf\x86\xe7\xa0\x81";
  const uint32_t cap = 65536;

  /* 2.1 Single-segment multi-block dense (65536 + 65536 + 12345 = 143417) */
  {
    size_t total = 65536 + 65536 + 12345;
    uint8_t *plain = (uint8_t *)malloc(total);
    TEST_ASSERT(plain != NULL);
    for (size_t i = 0; i < total; ++i)
      plain[i] = (uint8_t)((i * 131 + 7) & 0xFF);

    v2_builder_t b;
    v2_builder_init(&b, TMP_FILE, pwd, cap, NULL, 0, 0x10);
    v2_builder_write_block(&b, plain, 65536);
    v2_builder_write_block(&b, plain + 65536, 65536);
    v2_builder_write_block(&b, plain + 131072, 12345);
    v2_builder_write_end(&b);
    v2_builder_close(&b);

    TEST_ASSERT(enc_file_is_valid(TMP_FILE, pwd) == 1);

    enc_reader_ctx *r = enc_reader_new();
    TEST_ASSERT(enc_reader_open(r, TMP_FILE, pwd) == 1);
    TEST_ASSERT(enc_reader_file_size(r) == (int64_t)total);

    /* 32 KiB chunk reads (tests single-block cache hits) */
    uint8_t chunk[32 * 1024];
    size_t off = 0;
    while (off < total) {
      int n = enc_reader_read(r, chunk, sizeof(chunk));
      TEST_ASSERT(n > 0);
      TEST_ASSERT(memcmp(chunk, plain + off, (size_t)n) == 0);
      off += (size_t)n;
    }
    TEST_ASSERT(off == total);

    /* Cross-block seeks */
    uint8_t tmp[4096];
    TEST_ASSERT(enc_reader_seek(r, 65500, SEEK_SET) == 1);
    TEST_ASSERT(enc_reader_read(r, tmp, 200) == 200);
    TEST_ASSERT(memcmp(tmp, plain + 65500, 200) == 0);

    TEST_ASSERT(enc_reader_seek(r, 131000, SEEK_SET) == 1);
    TEST_ASSERT(enc_reader_read(r, tmp, 500) == 500);
    TEST_ASSERT(memcmp(tmp, plain + 131000, 500) == 0);

    TEST_ASSERT(enc_reader_seek(r, 100, SEEK_SET) == 1);
    TEST_ASSERT(enc_reader_read(r, tmp, 1024) == 1024);
    TEST_ASSERT(memcmp(tmp, plain + 100, 1024) == 0);
    TEST_ASSERT(enc_reader_close(r) == 0);

    /* O(1) lazy open + tampered DATA block in middle must fail on read and enc_file_is_valid */
    uint8_t *raw = NULL;
    size_t raw_len = 0;
    read_entire_file(TMP_FILE, &raw, &raw_len);
    TEST_ASSERT(raw_len > 60 + 65536 + 100);
    raw[60 + 65536 + 50] ^= 0x01; /* tamper inside block 1 ciphertext */
    write_entire_file(TMP_FILE, raw, raw_len);
    free(raw);

    TEST_ASSERT(enc_file_is_valid(TMP_FILE, pwd) == 0);
    r = enc_reader_new();
    /* O(1) open succeeds by reading only header + END */
    TEST_ASSERT(enc_reader_open(r, TMP_FILE, pwd) == 1);
    /* Reading block 0 succeeds, reading tampered block 1 returns -1 */
    TEST_ASSERT(enc_reader_seek(r, 65536, SEEK_SET) == 1);
    TEST_ASSERT(enc_reader_read(r, tmp, 64) == -1);
    TEST_ASSERT(enc_reader_close(r) == 0);

    free(plain);
  }

  /* 2.2 Sparse segment (dense=0) + APPEND multi-segment */
  {
    /* Seg 0: 10000 + 65536 + 20000 = 95536 (sparse!)
     * Seg 1 (after APPEND): 7000 + 65536 + 5000 = 77536 (sparse!) */
    size_t total = 95536 + 77536;
    uint8_t *plain = (uint8_t *)malloc(total);
    TEST_ASSERT(plain != NULL);
    for (size_t i = 0; i < total; ++i)
      plain[i] = (uint8_t)((i * 73 + 19) & 0xFF);

    v2_builder_t b;
    v2_builder_init(&b, TMP_FILE, pwd, cap, (const uint8_t *)"tag", 3, 0x30);
    v2_builder_write_block(&b, plain, 10000);
    v2_builder_write_block(&b, plain + 10000, 65536);
    v2_builder_write_block(&b, plain + 75536, 20000);
    v2_builder_write_end(&b);
    v2_builder_write_append(&b, 0x50);
    v2_builder_write_block(&b, plain + 95536, 7000);
    v2_builder_write_block(&b, plain + 102536, 65536);
    v2_builder_write_block(&b, plain + 168072, 5000);
    v2_builder_write_end(&b);
    v2_builder_close(&b);

    TEST_ASSERT(enc_file_is_valid(TMP_FILE, pwd) == 1);
    enc_reader_ctx *r = enc_reader_new();
    TEST_ASSERT(enc_reader_open(r, TMP_FILE, pwd) == 1);
    verify_reader_stream(r, plain, total);

    /* Cross-boundary reads across sparse blocks and APPEND boundary */
    uint8_t buf[1024];
    TEST_ASSERT(enc_reader_seek(r, 9900, SEEK_SET) == 1);
    TEST_ASSERT(enc_reader_read(r, buf, 300) == 300);
    TEST_ASSERT(memcmp(buf, plain + 9900, 300) == 0);

    TEST_ASSERT(enc_reader_seek(r, 95400, SEEK_SET) == 1);
    TEST_ASSERT(enc_reader_read(r, buf, 400) == 400);
    TEST_ASSERT(memcmp(buf, plain + 95400, 400) == 0);

    TEST_ASSERT(enc_reader_close(r) == 0);
    free(plain);
  }

  /* 2.3 Empty 0-byte plaintext v2 */
  {
    v2_builder_t b;
    v2_builder_init(&b, TMP_FILE, pwd, cap, NULL, 0, 0x70);
    v2_builder_write_end(&b);
    v2_builder_close(&b);

    TEST_ASSERT(enc_file_is_valid(TMP_FILE, pwd) == 1);
    enc_reader_ctx *r = enc_reader_new();
    TEST_ASSERT(enc_reader_open(r, TMP_FILE, pwd) == 1);
    verify_reader_stream(r, (const uint8_t *)"", 0);
    TEST_ASSERT(enc_reader_close(r) == 0);
  }

  /* 2.4 Unsealed & safe truncated tails */
  {
    uint8_t data[2048];
    for (size_t i = 0; i < sizeof(data); ++i)
      data[i] = (uint8_t)i;

    /* Unsealed (no END) */
    v2_builder_t b;
    v2_builder_init(&b, TMP_FILE, pwd, cap, NULL, 0, 0x90);
    v2_builder_write_block(&b, data, 1024);
    v2_builder_write_block(&b, data + 1024, 1024);
    v2_builder_close(&b);

    TEST_ASSERT(enc_file_is_valid(TMP_FILE, pwd) == 0);
    enc_reader_ctx *r = enc_reader_new();
    TEST_ASSERT(enc_reader_open(r, TMP_FILE, pwd) == 1);
    verify_reader_stream(r, data, 2048);
    TEST_ASSERT(enc_reader_close(r) == 0);

    /* All-zero tail after unsealed DATA */
    uint8_t *raw = NULL;
    size_t raw_len = 0;
    read_entire_file(TMP_FILE, &raw, &raw_len);
    uint8_t *padded = (uint8_t *)calloc(raw_len + 32, 1);
    memcpy(padded, raw, raw_len);
    write_entire_file(TMP_FILE, padded, raw_len + 32);
    TEST_ASSERT(enc_file_is_valid(TMP_FILE, pwd) == 0);
    r = enc_reader_new();
    TEST_ASSERT(enc_reader_open(r, TMP_FILE, pwd) == 1);
    verify_reader_stream(r, data, 2048);
    TEST_ASSERT(enc_reader_close(r) == 0);

    /* Non-zero garbage in zero tail -> must fail */
    padded[raw_len + 5] = 0x42;
    write_entire_file(TMP_FILE, padded, raw_len + 32);
    r = enc_reader_new();
    TEST_ASSERT(enc_reader_open(r, TMP_FILE, pwd) == 0);
    TEST_ASSERT(enc_reader_close(r) == 0);
    free(padded);

    /* Truncated DATA header (<5 bytes) */
    uint8_t *trunc1 = (uint8_t *)malloc(raw_len + 3);
    memcpy(trunc1, raw, raw_len);
    trunc1[raw_len] = 1;
    trunc1[raw_len + 1] = 10;
    trunc1[raw_len + 2] = 0;
    write_entire_file(TMP_FILE, trunc1, raw_len + 3);
    r = enc_reader_new();
    TEST_ASSERT(enc_reader_open(r, TMP_FILE, pwd) == 1);
    verify_reader_stream(r, data, 2048);
    TEST_ASSERT(enc_reader_close(r) == 0);
    free(trunc1);

    /* Truncated DATA body (< L + 21 bytes, valid L=500) */
    uint8_t *trunc2 = (uint8_t *)malloc(raw_len + 20);
    memcpy(trunc2, raw, raw_len);
    trunc2[raw_len] = 1;
    put_u32_le(trunc2 + raw_len + 1, 500);
    memset(trunc2 + raw_len + 5, 0xAA, 15);
    write_entire_file(TMP_FILE, trunc2, raw_len + 20);
    r = enc_reader_new();
    TEST_ASSERT(enc_reader_open(r, TMP_FILE, pwd) == 1);
    verify_reader_stream(r, data, 2048);
    TEST_ASSERT(enc_reader_close(r) == 0);
    free(trunc2);

    /* Truncated APPEND (<49 bytes) */
    uint8_t *trunc3 = (uint8_t *)malloc(raw_len + 20);
    memcpy(trunc3, raw, raw_len);
    trunc3[raw_len] = 3;
    memset(trunc3 + raw_len + 1, 0x11, 19);
    write_entire_file(TMP_FILE, trunc3, raw_len + 20);
    r = enc_reader_new();
    TEST_ASSERT(enc_reader_open(r, TMP_FILE, pwd) == 1);
    verify_reader_stream(r, data, 2048);
    TEST_ASSERT(enc_reader_close(r) == 0);
    free(trunc3);

    /* Truncated END (<54 bytes) */
    uint8_t *trunc4 = (uint8_t *)malloc(raw_len + 10);
    memcpy(trunc4, raw, raw_len);
    trunc4[raw_len] = 2;
    memset(trunc4 + raw_len + 1, 0x22, 9);
    write_entire_file(TMP_FILE, trunc4, raw_len + 10);
    r = enc_reader_new();
    TEST_ASSERT(enc_reader_open(r, TMP_FILE, pwd) == 1);
    verify_reader_stream(r, data, 2048);
    TEST_ASSERT(enc_reader_close(r) == 0);
    free(trunc4);

    /* Unknown record type -> must fail */
    uint8_t *bad_typ = (uint8_t *)malloc(raw_len + 10);
    memcpy(bad_typ, raw, raw_len);
    bad_typ[raw_len] = 99;
    write_entire_file(TMP_FILE, bad_typ, raw_len + 10);
    r = enc_reader_new();
    TEST_ASSERT(enc_reader_open(r, TMP_FILE, pwd) == 0);
    TEST_ASSERT(enc_reader_close(r) == 0);
    free(bad_typ);
    free(raw);
  }

  /* 2.5 Password & END-following-rule rejections */
  {
    v2_builder_t b;
    v2_builder_init(&b, TMP_FILE, pwd, cap, (const uint8_t *)"m", 1, 0xA0);
    v2_builder_write_block(&b, (const uint8_t *)"hello", 5);
    v2_builder_write_end(&b);
    v2_builder_close(&b);

    /* Wrong, empty, NULL, and invalid UTF-8 passwords */
    const char *bad_pwds[] = {
        "wrong",
        "",
        "\xe4\xb8",         /* truncated 3-byte */
        "\xc0\xaf",         /* overlong */
        "\xed\xa0\x80",     /* surrogate U+D800 */
        "\xf4\x90\x80\x80", /* > U+10FFFF */
        "\x80"              /* stray continuation */
    };
    TEST_ASSERT(enc_file_is_valid(TMP_FILE, NULL) == 0);
    enc_reader_ctx *r = enc_reader_new();
    TEST_ASSERT(enc_reader_open(r, TMP_FILE, NULL) == 0);
    TEST_ASSERT(enc_reader_close(r) == 0);

    for (size_t i = 0; i < sizeof(bad_pwds) / sizeof(bad_pwds[0]); ++i) {
      TEST_ASSERT(enc_file_is_valid(TMP_FILE, bad_pwds[i]) == 0);
      r = enc_reader_new();
      TEST_ASSERT(enc_reader_open(r, TMP_FILE, bad_pwds[i]) == 0);
      TEST_ASSERT(enc_reader_close(r) == 0);
    }

    /* Non-APPEND after END (even truncated DATA <5B) must fail */
    uint8_t *raw = NULL;
    size_t raw_len = 0;
    read_entire_file(TMP_FILE, &raw, &raw_len);
    uint8_t *after_end = (uint8_t *)malloc(raw_len + 3);
    memcpy(after_end, raw, raw_len);
    after_end[raw_len] = 1; /* DATA after END */
    after_end[raw_len + 1] = 2;
    after_end[raw_len + 2] = 0;
    write_entire_file(TMP_FILE, after_end, raw_len + 3);
    free(after_end);
    r = enc_reader_new();
    TEST_ASSERT(enc_reader_open(r, TMP_FILE, pwd) == 0);
    TEST_ASSERT(enc_reader_close(r) == 0);

    /* Tamper header metadata byte -> open must fail */
    uint8_t *tamper_h = (uint8_t *)malloc(raw_len);
    memcpy(tamper_h, raw, raw_len);
    tamper_h[44] ^= 0x01;
    write_entire_file(TMP_FILE, tamper_h, raw_len);
    free(tamper_h);
    r = enc_reader_new();
    TEST_ASSERT(enc_reader_open(r, TMP_FILE, pwd) == 0);
    TEST_ASSERT(enc_reader_close(r) == 0);

    /* Tamper END HMAC -> enc_file_is_valid must be 0 */
    uint8_t *tamper_end = (uint8_t *)malloc(raw_len);
    memcpy(tamper_end, raw, raw_len);
    tamper_end[raw_len - 1] ^= 0x01;
    write_entire_file(TMP_FILE, tamper_end, raw_len);
    free(tamper_end);
    TEST_ASSERT(enc_file_is_valid(TMP_FILE, pwd) == 0);

    free(raw);
  }

  printf("[PASS] test_v2_comprehensive\n");
}

/* --- Test 3: v1 backward compatibility & fixes --- */
static void test_v1_compat(void) {
  const char *pwd = "v1-pass";
  const unsigned char tags[] = {'a', '\0', 'b', 'c'}; /* binary tag containing 0x00 */
  size_t total = 70000;
  uint8_t *plain = (uint8_t *)malloc(total);
  TEST_ASSERT(plain != NULL);
  for (size_t i = 0; i < total; ++i)
    plain[i] = (uint8_t)((i * 37 + 3) & 0xFF);

  FILE *fp = fopen(TMP_FILE, "w+b");
  TEST_ASSERT(fp != NULL);
  enc_writer_ctx *w = enc_writer_new(fp, pwd, tags, (uint16_t)sizeof(tags));
  TEST_ASSERT(w != NULL);
  TEST_ASSERT(enc_writer_write(w, plain, total) == total);
  TEST_ASSERT(enc_writer_close(w) == 0);
  fclose(fp);

  TEST_ASSERT(enc_file_is_valid(TMP_FILE, pwd) == 1);
  TEST_ASSERT(enc_file_is_valid(TMP_FILE, "wrong") == 0);

  enc_reader_ctx *r = enc_reader_new();
  TEST_ASSERT(enc_reader_open(r, TMP_FILE, pwd) == 1);
  TEST_ASSERT(enc_reader_version(r) == 1);
  TEST_ASSERT(enc_reader_get_metadata_len(r) == sizeof(tags));
  TEST_ASSERT(memcmp(enc_reader_get_tags(r), tags, sizeof(tags)) == 0);
  verify_reader_stream(r, plain, total);

  /* Non-16B-aligned cross-block seeks */
  uint8_t buf[512];
  TEST_ASSERT(enc_reader_seek(r, 17, SEEK_SET) == 1);
  TEST_ASSERT(enc_reader_read(r, buf, 512) == 512);
  TEST_ASSERT(memcmp(buf, plain + 17, 512) == 0);

  TEST_ASSERT(enc_reader_seek(r, 50003, SEEK_SET) == 1);
  TEST_ASSERT(enc_reader_read(r, buf, 512) == 512);
  TEST_ASSERT(memcmp(buf, plain + 50003, 512) == 0);
  TEST_ASSERT(enc_reader_close(r) == 0);

  /* Tamper ciphertext -> enc_file_is_valid must return 0 */
  uint8_t *raw = NULL;
  size_t raw_len = 0;
  read_entire_file(TMP_FILE, &raw, &raw_len);
  raw[raw_len - 10] ^= 0x80;
  write_entire_file(TMP_FILE, raw, raw_len);
  free(raw);
  TEST_ASSERT(enc_file_is_valid(TMP_FILE, pwd) == 0);

  free(plain);
  printf("[PASS] test_v1_compat\n");
}

int main(void) {
  test_fixed_vectors();
  test_v2_comprehensive();
  test_v1_compat();
  remove(TMP_FILE);
  printf("ALL joye_reader_v2 TESTS PASSED!\n");
  return 0;
}
