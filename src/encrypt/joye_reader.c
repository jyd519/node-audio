#include "joye_reader.h"

#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <share.h>
#endif

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/params.h>

#if defined(__linux__)
#define _fseeki64 fseeko64
#define _ftelli64 ftello64
#elif !defined(_WIN32)
#define _fseeki64 fseeko
#define _ftelli64 ftello
#endif

#ifdef __APPLE__
#define _ftelli64 ftello
#define _fseeki64 fseeko
#endif

/* --- Common constants --- */
#define FILE_SIG "JOYE"
#define SIG_LENGTH 4

/* --- v1 constants --- */
#define V1_FILE_VER 1
#define V1_IV_LENGTH 16
#define V1_AUTH_LENGTH 32
#define V1_KEY_SIZE 32
#define V1_BLOCK_SIZE 16
#define V1_PBKDF2_ITERS 2145

/* --- v2 constants --- */
#define V2_FILE_VER 2
#define V2_FIXED_HEADER 44
#define V2_MIN_HEADER 60
#define V2_MAX_METADATA 0xffffu
#define V2_TAG_SIZE 16
#define V2_DATA_TYPE 1
#define V2_END_TYPE 2
#define V2_APPEND_TYPE 3
#define V2_DATA_OVERHEAD 21
#define V2_END_SIZE 54
#define V2_APPEND_SIZE 49
#define V2_MAX_BLOCKS 65536u
#define V2_MAX_SEGMENT ((uint64_t)1 << 32)
#define V2_PASSWORD_SUITE 2
#define V2_PASSWORD_ITERATIONS 600000
#define V2_KEY_SIZE 32
#define V2_SALT_SIZE 32
#define V2_MIN_CAPACITY 65536u
#define V2_MAX_CAPACITY 1048576u

typedef struct v2_block_t {
  uint64_t plain_start;
  uint64_t phys_offset;
  uint32_t plain_len;
} v2_block_t;

typedef struct v2_segment_t {
  uint64_t start;
  uint64_t phys_offset;
  uint64_t size;
  uint32_t count;
  int dense;
  uint8_t seg_key[V2_KEY_SIZE];
  v2_block_t *blocks;
  size_t cap_blocks;
} v2_segment_t;

struct enc_reader_ctx {
  FILE *file;
  int version;
  int valid;
  int64_t size;
  int64_t current_pos;
  char *tags;
  size_t tags_len;
  EVP_CIPHER_CTX *dec_ctx;

  /* v1 state */
  uint8_t v1_key[V1_KEY_SIZE];
  uint8_t v1_iv[V1_IV_LENGTH];
  uint8_t v1_base_iv[V1_IV_LENGTH];
  uint8_t v1_auth[V1_AUTH_LENGTH];
  int64_t v1_data_pos;

  /* v2 state */
  uint32_t v2_capacity;
  uint8_t *v2_header; /* H: 44 + metaLen */
  size_t v2_header_len;
  uint64_t v2_header_size; /* 60 + metaLen */
  uint8_t v2_header_tag[V2_TAG_SIZE];
  uint8_t v2_file_key[V2_KEY_SIZE];
  uint8_t v2_end_key[V2_KEY_SIZE];
  EVP_MAC *v2_hmac_mac;
  EVP_MAC_CTX *v2_hmac_ctx;
  v2_segment_t *v2_segments;
  size_t v2_num_segments;
  size_t v2_cap_segments;
  int v2_sealed;
  int v2_truncated;

  /* v2 single-block cache and scratch */
  uint8_t *v2_cache_buf;
  uint8_t *v2_cipher_buf;
  int v2_cache_valid;
  size_t v2_cache_seg_idx;
  uint32_t v2_cache_blk_idx;
  uint32_t v2_cache_plain_len;
};

/* --- Endian helpers --- */
static uint16_t read_u16_le(const uint8_t *p) {
  return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t read_u32_le(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static uint64_t read_u64_le(const uint8_t *p) {
  uint64_t v = 0;
  for (int i = 0; i < 8; ++i) {
    v |= ((uint64_t)p[i]) << (i * 8);
  }
  return v;
}

static void write_u32_le(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
  p[2] = (uint8_t)((v >> 16) & 0xFFu);
  p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void write_u64_le(uint8_t *p, uint64_t v) {
  for (int i = 0; i < 8; ++i) {
    p[i] = (uint8_t)((v >> (i * 8)) & 0xFFu);
  }
}

static void write_u32_be(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)((v >> 24) & 0xFFu);
  p[1] = (uint8_t)((v >> 16) & 0xFFu);
  p[2] = (uint8_t)((v >> 8) & 0xFFu);
  p[3] = (uint8_t)(v & 0xFFu);
}

static void write_u64_be(uint8_t *p, uint64_t v) {
  for (int i = 0; i < 8; ++i) {
    p[i] = (uint8_t)((v >> ((7 - i) * 8)) & 0xFFu);
  }
}

/* --- File & UTF-8 helpers --- */
static FILE *open_file_rb(const char *filename) {
  if (!filename) {
    return NULL;
  }
#ifdef _WIN32
  FILE *file = NULL;
  int nchars = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, filename, -1, NULL, 0);
  if (nchars > 0) {
    wchar_t *wpath = (wchar_t *)malloc((size_t)nchars * sizeof(wchar_t));
    if (wpath) {
      if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, filename, -1, wpath, nchars) > 0) {
        file = _wfsopen(wpath, L"rb", _SH_DENYWR);
      }
      free(wpath);
    }
  }
  if (!file) {
    fopen_s(&file, filename, "rb");
  }
  return file;
#else
  return fopen(filename, "rb");
#endif
}

static int read_buffer_n(FILE *file, void *buf, size_t buf_size) {
  if (buf_size == 0) {
    return 1;
  }
  size_t read_sz = fread(buf, 1, buf_size, file);
  return read_sz == buf_size ? 1 : 0;
}

static int is_valid_nonempty_utf8(const char *s) {
  if (!s || s[0] == '\0') {
    return 0;
  }
  const uint8_t *p = (const uint8_t *)s;
  while (*p != '\0') {
    uint8_t b0 = p[0];
    if (b0 <= 0x7Fu) {
      p += 1;
    } else if (b0 >= 0xC2u && b0 <= 0xDFu) {
      uint8_t b1 = p[1];
      if (b1 < 0x80u || b1 > 0xBFu) {
        return 0;
      }
      p += 2;
    } else if (b0 == 0xE0u) {
      uint8_t b1 = p[1], b2 = p[2];
      if (b1 < 0xA0u || b1 > 0xBFu || b2 < 0x80u || b2 > 0xBFu) {
        return 0;
      }
      p += 3;
    } else if ((b0 >= 0xE1u && b0 <= 0xECu) || (b0 >= 0xEEu && b0 <= 0xEFu)) {
      uint8_t b1 = p[1], b2 = p[2];
      if (b1 < 0x80u || b1 > 0xBFu || b2 < 0x80u || b2 > 0xBFu) {
        return 0;
      }
      p += 3;
    } else if (b0 == 0xEDu) {
      uint8_t b1 = p[1], b2 = p[2];
      if (b1 < 0x80u || b1 > 0x9Fu || b2 < 0x80u || b2 > 0xBFu) {
        return 0;
      }
      p += 3;
    } else if (b0 == 0xF0u) {
      uint8_t b1 = p[1], b2 = p[2], b3 = p[3];
      if (b1 < 0x90u || b1 > 0xBFu || b2 < 0x80u || b2 > 0xBFu || b3 < 0x80u || b3 > 0xBFu) {
        return 0;
      }
      p += 4;
    } else if (b0 >= 0xF1u && b0 <= 0xF3u) {
      uint8_t b1 = p[1], b2 = p[2], b3 = p[3];
      if (b1 < 0x80u || b1 > 0xBFu || b2 < 0x80u || b2 > 0xBFu || b3 < 0x80u || b3 > 0xBFu) {
        return 0;
      }
      p += 4;
    } else if (b0 == 0xF4u) {
      uint8_t b1 = p[1], b2 = p[2], b3 = p[3];
      if (b1 < 0x80u || b1 > 0x8Fu || b2 < 0x80u || b2 > 0xBFu || b3 < 0x80u || b3 > 0xBFu) {
        return 0;
      }
      p += 4;
    } else {
      return 0;
    }
  }
  return 1;
}

/* --- Context cleanup / reset --- */
static void free_v2_segment(v2_segment_t *seg) {
  if (!seg) {
    return;
  }
  if (seg->blocks) {
    free(seg->blocks);
    seg->blocks = NULL;
  }
  seg->cap_blocks = 0;
  OPENSSL_cleanse(seg->seg_key, sizeof(seg->seg_key));
}

static void reset_ctx_state(enc_reader_ctx *ctx) {
  if (!ctx) {
    return;
  }
  if (ctx->dec_ctx) {
    EVP_CIPHER_CTX_free(ctx->dec_ctx);
    ctx->dec_ctx = NULL;
  }
  if (ctx->file) {
    fclose(ctx->file);
    ctx->file = NULL;
  }
  if (ctx->tags) {
    free(ctx->tags);
    ctx->tags = NULL;
  }
  ctx->tags_len = 0;

  if (ctx->v2_header) {
    free(ctx->v2_header);
    ctx->v2_header = NULL;
  }
  ctx->v2_header_len = 0;
  ctx->v2_header_size = 0;

  if (ctx->v2_hmac_ctx) {
    EVP_MAC_CTX_free(ctx->v2_hmac_ctx);
    ctx->v2_hmac_ctx = NULL;
  }
  if (ctx->v2_hmac_mac) {
    EVP_MAC_free(ctx->v2_hmac_mac);
    ctx->v2_hmac_mac = NULL;
  }

  if (ctx->v2_segments) {
    for (size_t i = 0; i < ctx->v2_num_segments; ++i) {
      free_v2_segment(&ctx->v2_segments[i]);
    }
    free(ctx->v2_segments);
    ctx->v2_segments = NULL;
  }
  ctx->v2_num_segments = 0;
  ctx->v2_cap_segments = 0;

  if (ctx->v2_cache_buf) {
    OPENSSL_cleanse(ctx->v2_cache_buf, ctx->v2_capacity);
    free(ctx->v2_cache_buf);
    ctx->v2_cache_buf = NULL;
  }
  if (ctx->v2_cipher_buf) {
    free(ctx->v2_cipher_buf);
    ctx->v2_cipher_buf = NULL;
  }

  OPENSSL_cleanse(ctx->v1_key, sizeof(ctx->v1_key));
  OPENSSL_cleanse(ctx->v1_iv, sizeof(ctx->v1_iv));
  OPENSSL_cleanse(ctx->v1_base_iv, sizeof(ctx->v1_base_iv));
  OPENSSL_cleanse(ctx->v1_auth, sizeof(ctx->v1_auth));
  OPENSSL_cleanse(ctx->v2_header_tag, sizeof(ctx->v2_header_tag));
  OPENSSL_cleanse(ctx->v2_file_key, sizeof(ctx->v2_file_key));
  OPENSSL_cleanse(ctx->v2_end_key, sizeof(ctx->v2_end_key));

  ctx->version = 0;
  ctx->valid = 0;
  ctx->size = 0;
  ctx->current_pos = 0;
  ctx->v1_data_pos = 0;
  ctx->v2_capacity = 0;
  ctx->v2_sealed = 0;
  ctx->v2_truncated = 0;
  ctx->v2_cache_valid = 0;
  ctx->v2_cache_seg_idx = 0;
  ctx->v2_cache_blk_idx = 0;
  ctx->v2_cache_plain_len = 0;
}

enc_reader_ctx *enc_reader_new() {
  enc_reader_ctx *ctx = (enc_reader_ctx *)calloc(1, sizeof(enc_reader_ctx));
  if (!ctx) {
    return NULL;
  }
  ctx->valid = 0;
  return ctx;
}

int64_t enc_reader_file_size(enc_reader_ctx *ctx) { return ctx ? ctx->size : 0; }

const char *enc_reader_get_tags(enc_reader_ctx *ctx) { return ctx ? ctx->tags : NULL; }

size_t enc_reader_get_metadata_len(enc_reader_ctx *ctx) { return ctx ? ctx->tags_len : 0; }

int enc_reader_version(enc_reader_ctx *ctx) { return ctx ? ctx->version : 0; }

int64_t enc_reader_tell(enc_reader_ctx *ctx) { return ctx ? ctx->current_pos : 0; }

int enc_reader_close(enc_reader_ctx *ctx) {
  if (!ctx) {
    return 0;
  }
  reset_ctx_state(ctx);
  free(ctx);
  return 0;
}

/* ========================================================================= */
/*                                 v1 PATH                                   */
/* ========================================================================= */

static int v1_generate_key(const char *password, const unsigned char *salt, int salt_len,
                           unsigned char *key, int key_len) {
  const char *pwd = password ? password : "";
  const EVP_MD *digest = EVP_sha256();
  if (PKCS5_PBKDF2_HMAC(pwd, (int)strlen(pwd), salt, salt_len, V1_PBKDF2_ITERS, digest, key_len,
                        key) != 1) {
    return 0;
  }
  return 1;
}

static int v1_repos(enc_reader_ctx *ctx, uint64_t pos) {
  uint64_t block_counter = pos / V1_BLOCK_SIZE;

  memcpy(ctx->v1_iv, ctx->v1_base_iv, V1_IV_LENGTH);

  /* Add 128-bit big-endian block counter to IV with full carry propagation */
  uint64_t counter = block_counter;
  int carry = 0;
  for (int i = 15; i >= 0; --i) {
    int add = ctx->v1_iv[i] + (int)(counter & 0xFFu) + carry;
    ctx->v1_iv[i] = (uint8_t)(add & 0xFFu);
    carry = add >> 8;
    counter >>= 8;
  }

  if (EVP_DecryptInit_ex(ctx->dec_ctx, NULL, NULL, NULL, ctx->v1_iv) != 1) {
    return -1;
  }

  uint64_t block_offset = pos % V1_BLOCK_SIZE;
  if (block_offset > 0) {
    uint8_t dummy_input[V1_BLOCK_SIZE] = {0};
    uint8_t dummy_output[V1_BLOCK_SIZE];
    int outlen = 0;
    if (EVP_DecryptUpdate(ctx->dec_ctx, dummy_output, &outlen, dummy_input, (int)block_offset) !=
        1) {
      return -1;
    }
  }

  return 1;
}

static int open_v1(enc_reader_ctx *ctx, const char *password) {
  uint8_t size_buf[8];
  uint8_t tlen_buf[2];
  uint16_t tags_len = 0;

  ctx->version = V1_FILE_VER;

  if (!read_buffer_n(ctx->file, ctx->v1_iv, V1_IV_LENGTH)) {
    goto fail;
  }
  memcpy(ctx->v1_base_iv, ctx->v1_iv, V1_IV_LENGTH);

  if (!read_buffer_n(ctx->file, size_buf, 8)) {
    goto fail;
  }
  uint64_t raw_size = read_u64_le(size_buf);
  if (raw_size > (uint64_t)INT64_MAX) {
    goto fail;
  }
  ctx->size = (int64_t)raw_size;

  if (!read_buffer_n(ctx->file, ctx->v1_auth, V1_AUTH_LENGTH)) {
    goto fail;
  }

  if (!v1_generate_key(password, ctx->v1_iv, V1_IV_LENGTH, ctx->v1_key, V1_KEY_SIZE)) {
    goto fail;
  }

  if (!read_buffer_n(ctx->file, tlen_buf, 2)) {
    goto fail;
  }
  tags_len = read_u16_le(tlen_buf);
  ctx->tags_len = tags_len;
  if (tags_len > 0) {
    ctx->tags = (char *)malloc((size_t)tags_len + 1);
    if (!ctx->tags) {
      goto fail;
    }
    ctx->tags[tags_len] = '\0';
    if (!read_buffer_n(ctx->file, ctx->tags, tags_len)) {
      goto fail;
    }
  }

  ctx->v1_data_pos = _ftelli64(ctx->file);
  if (ctx->v1_data_pos < 0) {
    goto fail;
  }

  if (ctx->size == 0) {
    if (_fseeki64(ctx->file, 0, SEEK_END) != 0) {
      goto fail;
    }
    int64_t end_pos = _ftelli64(ctx->file);
    if (end_pos < ctx->v1_data_pos) {
      goto fail;
    }
    ctx->size = end_pos - ctx->v1_data_pos;
    if (_fseeki64(ctx->file, ctx->v1_data_pos, SEEK_SET) != 0) {
      goto fail;
    }
  }

  ctx->dec_ctx = EVP_CIPHER_CTX_new();
  if (!ctx->dec_ctx) {
    goto fail;
  }

  if (1 != EVP_DecryptInit_ex(ctx->dec_ctx, EVP_aes_256_ctr(), NULL, ctx->v1_key, ctx->v1_iv)) {
    goto fail;
  }

  ctx->current_pos = 0;
  ctx->valid = 1;
  return 1;

fail:
  reset_ctx_state(ctx);
  return 0;
}

static int v1_read(enc_reader_ctx *ctx, unsigned char *buf, int buf_size) {
  if (ctx->current_pos >= ctx->size) {
    return 0;
  }

  int64_t remaining = ctx->size - ctx->current_pos;
  int want = (remaining < (int64_t)buf_size) ? (int)remaining : buf_size;
  if (want <= 0) {
    return 0;
  }

  size_t read_sz = fread(buf, 1, (size_t)want, ctx->file);
  if (read_sz == 0) {
    return ferror(ctx->file) ? -1 : 0;
  }

  int len = 0;
  if (1 != EVP_DecryptUpdate(ctx->dec_ctx, buf, &len, buf, (int)read_sz)) {
    return -1;
  }

  assert((size_t)len == read_sz);
  ctx->current_pos += len;
  return len;
}

static int v1_is_valid(const char *filename, const char *password) {
  EVP_MAC *mac = NULL;
  EVP_MAC_CTX *hmac_ctx = NULL;
  OSSL_PARAM params[2];
  char alg_sha256[] = "SHA256";
  int rc = 0;
  unsigned char auth_tag[V1_AUTH_LENGTH] = {0};
  size_t auth_len = 0;
  const size_t buf_sz = 16 * 1024;
  unsigned char *buf = NULL;
  uint64_t total_read = 0;

  enc_reader_ctx *ctx = enc_reader_new();
  if (!ctx) {
    return 0;
  }
  if (!enc_reader_open(ctx, filename, password) || ctx->version != V1_FILE_VER) {
    enc_reader_close(ctx);
    return 0;
  }

  mac = EVP_MAC_fetch(NULL, "HMAC", NULL);
  if (!mac) {
    goto fail;
  }
  hmac_ctx = EVP_MAC_CTX_new(mac);
  if (!hmac_ctx) {
    goto fail;
  }

  params[0] = OSSL_PARAM_construct_utf8_string("digest", alg_sha256, 0);
  params[1] = OSSL_PARAM_construct_end();
  if (EVP_MAC_init(hmac_ctx, ctx->v1_key, V1_KEY_SIZE, params) != 1) {
    goto fail;
  }

  if (ctx->tags && ctx->tags_len > 0) {
    if (EVP_MAC_update(hmac_ctx, (const unsigned char *)ctx->tags, ctx->tags_len) != 1) {
      goto fail;
    }
  }

  buf = (unsigned char *)malloc(buf_sz);
  if (!buf) {
    goto fail;
  }

  for (;;) {
    size_t read_sz = fread(buf, 1, buf_sz, ctx->file);
    if (read_sz == 0) {
      if (ferror(ctx->file)) {
        goto fail;
      }
      break;
    }
    total_read += read_sz;
    if (EVP_MAC_update(hmac_ctx, buf, read_sz) != 1) {
      goto fail;
    }
  }

  if (total_read != (uint64_t)ctx->size) {
    goto fail;
  }

  if (EVP_MAC_final(hmac_ctx, auth_tag, &auth_len, V1_AUTH_LENGTH) != 1 ||
      auth_len != V1_AUTH_LENGTH) {
    goto fail;
  }

  rc = (CRYPTO_memcmp(auth_tag, ctx->v1_auth, V1_AUTH_LENGTH) == 0) ? 1 : 0;

fail:
  if (buf) {
    free(buf);
  }
  if (hmac_ctx) {
    EVP_MAC_CTX_free(hmac_ctx);
  }
  if (mac) {
    EVP_MAC_free(mac);
  }
  enc_reader_close(ctx);
  return rc;
}

/* ========================================================================= */
/*                                 v2 PATH                                   */
/* ========================================================================= */

static int v2_hmac_parts(EVP_MAC_CTX *hmac_ctx, const uint8_t *key, size_t key_len,
                         const uint8_t *const *parts, const size_t *lens, size_t num_parts,
                         uint8_t out[32]) {
  char alg_sha256[] = "SHA256";
  OSSL_PARAM params[2];
  params[0] = OSSL_PARAM_construct_utf8_string("digest", alg_sha256, 0);
  params[1] = OSSL_PARAM_construct_end();

  if (EVP_MAC_init(hmac_ctx, key, key_len, params) != 1) {
    return 0;
  }
  for (size_t i = 0; i < num_parts; ++i) {
    if (lens[i] > 0 && EVP_MAC_update(hmac_ctx, parts[i], lens[i]) != 1) {
      return 0;
    }
  }
  size_t out_len = 0;
  if (EVP_MAC_final(hmac_ctx, out, &out_len, 32) != 1 || out_len != 32) {
    return 0;
  }
  return 1;
}

/*
 * Single-block HKDF-SHA256:
 *   prk = HMAC-SHA256(key = salt[32], data = key[32])
 *   out = HMAC-SHA256(key = prk[32], data = "JOYE/v2/" || purpose || 0x01)
 */
static int v2_derive_key(EVP_MAC_CTX *hmac_ctx, const uint8_t key[32], const uint8_t salt[32],
                         const char *purpose, uint8_t out[32]) {
  uint8_t prk[32];
  const uint8_t *p1[] = {key};
  size_t l1[] = {32};
  if (!v2_hmac_parts(hmac_ctx, salt, 32, p1, l1, 1, prk)) {
    OPENSSL_cleanse(prk, sizeof(prk));
    return 0;
  }

  static const uint8_t prefix[8] = {'J', 'O', 'Y', 'E', '/', 'v', '2', '/'};
  static const uint8_t one = 0x01;
  size_t purpose_len = strlen(purpose);
  const uint8_t *p2[] = {prefix, (const uint8_t *)purpose, &one};
  size_t l2[] = {sizeof(prefix), purpose_len, 1};

  int ok = v2_hmac_parts(hmac_ctx, prk, sizeof(prk), p2, l2, 3, out);
  OPENSSL_cleanse(prk, sizeof(prk));
  return ok;
}

static int v2_unseal(enc_reader_ctx *ctx, const uint8_t key[32], uint8_t typ, uint64_t index,
                     const uint8_t *fields, size_t fields_len, const uint8_t *cipher,
                     size_t cipher_len, const uint8_t tag[V2_TAG_SIZE], uint8_t *plain) {
  uint8_t nonce[12];
  write_u32_be(nonce, (uint32_t)typ);
  write_u64_be(nonce + 4, index);

  uint8_t aad_mid[9];
  aad_mid[0] = typ;
  write_u64_be(aad_mid + 1, index);

  if (EVP_CIPHER_CTX_reset(ctx->dec_ctx) != 1) {
    goto fail;
  }
  if (EVP_DecryptInit_ex(ctx->dec_ctx, EVP_aes_256_gcm(), NULL, NULL, NULL) != 1) {
    goto fail;
  }
  if (EVP_CIPHER_CTX_ctrl(ctx->dec_ctx, EVP_CTRL_GCM_SET_IVLEN, sizeof(nonce), NULL) != 1) {
    goto fail;
  }
  if (EVP_DecryptInit_ex(ctx->dec_ctx, NULL, NULL, key, nonce) != 1) {
    goto fail;
  }

  int len = 0;
  if (EVP_DecryptUpdate(ctx->dec_ctx, NULL, &len, ctx->v2_header, (int)ctx->v2_header_len) != 1) {
    goto fail;
  }
  if (EVP_DecryptUpdate(ctx->dec_ctx, NULL, &len, aad_mid, (int)sizeof(aad_mid)) != 1) {
    goto fail;
  }
  if (fields_len > 0 &&
      EVP_DecryptUpdate(ctx->dec_ctx, NULL, &len, fields, (int)fields_len) != 1) {
    goto fail;
  }

  int out_len = 0;
  if (cipher_len > 0) {
    if (EVP_DecryptUpdate(ctx->dec_ctx, plain, &out_len, cipher, (int)cipher_len) != 1) {
      goto fail;
    }
  }

  if (EVP_CIPHER_CTX_ctrl(ctx->dec_ctx, EVP_CTRL_GCM_SET_TAG, V2_TAG_SIZE, (void *)tag) != 1) {
    goto fail;
  }

  int fin_len = 0;
  uint8_t fin_dummy[16];
  uint8_t *fin_out = (plain && cipher_len > 0) ? (plain + out_len) : fin_dummy;
  if (EVP_DecryptFinal_ex(ctx->dec_ctx, fin_out, &fin_len) != 1) {
    goto fail;
  }

  if (cipher_len > 0 && (size_t)(out_len + fin_len) != cipher_len) {
    goto fail;
  }

  return 1;

fail:
  if (plain && cipher_len > 0) {
    OPENSSL_cleanse(plain, cipher_len);
  }
  return 0;
}

static int v2_verify_end_hmac(enc_reader_ctx *ctx, uint64_t end_phys_offset,
                              const uint8_t rec[V2_END_SIZE]) {
  uint8_t off_be[8];
  write_u64_be(off_be, end_phys_offset);

  const uint8_t *parts[] = {ctx->v2_header, off_be, rec};
  size_t lens[] = {ctx->v2_header_len, sizeof(off_be), 38};
  uint8_t expected[32];

  if (!v2_hmac_parts(ctx->v2_hmac_ctx, ctx->v2_end_key, V2_KEY_SIZE, parts, lens, 3, expected)) {
    OPENSSL_cleanse(expected, sizeof(expected));
    return 0;
  }

  int ok = (CRYPTO_memcmp(expected, rec + 38, V2_TAG_SIZE) == 0) ? 1 : 0;
  OPENSSL_cleanse(expected, sizeof(expected));
  return ok;
}

static int v2_push_segment(enc_reader_ctx *ctx, const v2_segment_t *seg) {
  if (ctx->v2_num_segments == ctx->v2_cap_segments) {
    size_t new_cap = ctx->v2_cap_segments ? ctx->v2_cap_segments * 2 : 4;
    v2_segment_t *arr = (v2_segment_t *)realloc(ctx->v2_segments, new_cap * sizeof(v2_segment_t));
    if (!arr) {
      return 0;
    }
    ctx->v2_segments = arr;
    ctx->v2_cap_segments = new_cap;
  }
  ctx->v2_segments[ctx->v2_num_segments++] = *seg;
  return 1;
}

static int v2_seg_push_block(v2_segment_t *seg, uint64_t plain_start, uint64_t phys_offset,
                             uint32_t plain_len) {
  if (seg->count == seg->cap_blocks) {
    size_t new_cap = seg->cap_blocks ? seg->cap_blocks * 2 : 16;
    if (new_cap > V2_MAX_BLOCKS) {
      new_cap = V2_MAX_BLOCKS;
    }
    v2_block_t *arr = (v2_block_t *)realloc(seg->blocks, new_cap * sizeof(v2_block_t));
    if (!arr) {
      return 0;
    }
    seg->blocks = arr;
    seg->cap_blocks = new_cap;
  }
  seg->blocks[seg->count].plain_start = plain_start;
  seg->blocks[seg->count].phys_offset = phys_offset;
  seg->blocks[seg->count].plain_len = plain_len;
  return 1;
}

/*
 * Try O(1) lazy open when the file ends with a valid single-segment dense END record.
 * Returns:
 *   1  if O(1) open succeeded
 *   0  if fast-path criteria not met (caller falls back to full scan)
 *  -1  if I/O or allocation error
 */
static int try_fast_open_v2(enc_reader_ctx *ctx, uint64_t file_len) {
  if (file_len < ctx->v2_header_size + V2_END_SIZE) {
    return 0;
  }

  uint64_t end_offset = file_len - V2_END_SIZE;
  if (end_offset > (uint64_t)INT64_MAX) {
    return -1;
  }
  if (_fseeki64(ctx->file, (int64_t)end_offset, SEEK_SET) != 0) {
    return -1;
  }

  uint8_t rec[V2_END_SIZE];
  if (!read_buffer_n(ctx->file, rec, V2_END_SIZE)) {
    return -1;
  }

  if (rec[0] != V2_END_TYPE) {
    return 0;
  }
  if (!v2_verify_end_hmac(ctx, end_offset, rec)) {
    return 0;
  }

  uint32_t n = read_u32_le(rec + 1);
  uint64_t size = read_u64_le(rec + 5);
  uint8_t dense = rec[13];
  uint64_t total = read_u64_le(rec + 14);
  const uint8_t *prev_tag = rec + 22;

  if (n > V2_MAX_BLOCKS || size > V2_MAX_SEGMENT) {
    return 0;
  }
  if (size < (uint64_t)n || size > (uint64_t)n * (uint64_t)ctx->v2_capacity) {
    return 0;
  }
  if (total < size || total > (uint64_t)INT64_MAX) {
    return 0;
  }
  if (dense == 1) {
    if (n != 0 && size < (uint64_t)(n - 1) * (uint64_t)ctx->v2_capacity + 1) {
      return 0;
    }
  } else if (dense == 0) {
    if (n < 2 || size >= (uint64_t)n * (uint64_t)ctx->v2_capacity) {
      return 0;
    }
  } else {
    return 0;
  }

  uint64_t end_data_bytes = size + (uint64_t)n * V2_DATA_OVERHEAD;
  if (end_data_bytes > end_offset - ctx->v2_header_size) {
    return 0;
  }
  uint64_t seg_start = end_offset - end_data_bytes;
  if (!(seg_start >= ctx->v2_header_size + V2_APPEND_SIZE ||
        (seg_start == ctx->v2_header_size && total == size))) {
    return 0;
  }

  if (dense == 1 && size == total && end_offset == ctx->v2_header_size + end_data_bytes &&
      (n > 0 || CRYPTO_memcmp(prev_tag, ctx->v2_header_tag, V2_TAG_SIZE) == 0)) {
    if (n > 0) {
      v2_segment_t seg;
      memset(&seg, 0, sizeof(seg));
      seg.start = 0;
      seg.phys_offset = ctx->v2_header_size;
      seg.size = total;
      seg.count = n;
      seg.dense = 1;
      memcpy(seg.seg_key, ctx->v2_file_key, V2_KEY_SIZE);
      if (!v2_push_segment(ctx, &seg)) {
        OPENSSL_cleanse(seg.seg_key, sizeof(seg.seg_key));
        return -1;
      }
    }
    ctx->size = (int64_t)total;
    ctx->v2_sealed = 1;
    ctx->v2_truncated = 0;
    return 1;
  }

  return 0;
}

static int check_all_zero_tail(FILE *file, uint64_t rem_bytes) {
  uint8_t buf[16 * 1024];
  while (rem_bytes > 0) {
    size_t want = rem_bytes > sizeof(buf) ? sizeof(buf) : (size_t)rem_bytes;
    size_t got = fread(buf, 1, want, file);
    if (got != want) {
      return 0;
    }
    for (size_t i = 0; i < got; ++i) {
      if (buf[i] != 0) {
        return 0;
      }
    }
    rem_bytes -= got;
  }
  return 1;
}

static int scan_v2(enc_reader_ctx *ctx, uint64_t file_len) {
  if (ctx->v2_header_size > (uint64_t)INT64_MAX ||
      _fseeki64(ctx->file, (int64_t)ctx->v2_header_size, SEEK_SET) != 0) {
    return 0;
  }

  uint8_t *scratch = (uint8_t *)malloc((size_t)ctx->v2_capacity + V2_DATA_OVERHEAD);
  uint8_t *plain_scratch = (uint8_t *)malloc((size_t)ctx->v2_capacity);
  if (!scratch || !plain_scratch) {
    free(scratch);
    free(plain_scratch);
    return 0;
  }

  uint64_t offset = ctx->v2_header_size;
  uint64_t total = 0;
  uint8_t last_typ = 0;
  uint8_t prev_tag[V2_TAG_SIZE];
  memcpy(prev_tag, ctx->v2_header_tag, V2_TAG_SIZE);

  v2_segment_t cur;
  memset(&cur, 0, sizeof(cur));
  cur.start = 0;
  cur.phys_offset = ctx->v2_header_size;
  cur.size = 0;
  cur.count = 0;
  cur.dense = 1;
  memcpy(cur.seg_key, ctx->v2_file_key, V2_KEY_SIZE);

  int ok = 0;
  int truncated = 0;

  while (offset < file_len) {
    uint64_t rem = file_len - offset;
    uint8_t typ = 0;
    if (!read_buffer_n(ctx->file, &typ, 1)) {
      goto cleanup;
    }

    if (typ == 0x00) {
      if (!check_all_zero_tail(ctx->file, rem - 1)) {
        goto cleanup;
      }
      truncated = 1;
      break;
    }

    if (last_typ == V2_END_TYPE && typ != V2_APPEND_TYPE) {
      goto cleanup;
    }

    if (typ == V2_DATA_TYPE) {
      if (rem < 5) {
        truncated = 1;
        break;
      }
      uint8_t len_bytes[4];
      if (!read_buffer_n(ctx->file, len_bytes, 4)) {
        goto cleanup;
      }
      uint32_t L = read_u32_le(len_bytes);
      if (L == 0 || L > ctx->v2_capacity) {
        goto cleanup;
      }
      if (cur.count >= V2_MAX_BLOCKS) {
        goto cleanup;
      }
      if (cur.size + L > V2_MAX_SEGMENT) {
        goto cleanup;
      }
      if (total > (uint64_t)INT64_MAX - L) {
        goto cleanup;
      }
      uint64_t rec_len = (uint64_t)L + V2_DATA_OVERHEAD;
      if (offset > UINT64_MAX - rec_len) {
        goto cleanup;
      }
      if (rem < rec_len) {
        truncated = 1;
        break;
      }

      if (!read_buffer_n(ctx->file, scratch, (size_t)L + V2_TAG_SIZE)) {
        goto cleanup;
      }

      if (cur.count > 0 && cur.size != (uint64_t)cur.count * (uint64_t)ctx->v2_capacity) {
        cur.dense = 0;
      }

      const uint8_t *cipher = scratch;
      const uint8_t *tag = scratch + L;
      if (!v2_unseal(ctx, cur.seg_key, V2_DATA_TYPE, cur.count, len_bytes, 4, cipher, L, tag,
                     plain_scratch)) {
        goto cleanup;
      }

      if (!v2_seg_push_block(&cur, cur.size, offset, L)) {
        goto cleanup;
      }

      cur.count += 1;
      cur.size += L;
      total += L;
      offset += rec_len;
      last_typ = V2_DATA_TYPE;
      memcpy(prev_tag, tag, V2_TAG_SIZE);
    } else if (typ == V2_APPEND_TYPE) {
      if (rem < V2_APPEND_SIZE) {
        truncated = 1;
        break;
      }
      if (offset > UINT64_MAX - V2_APPEND_SIZE) {
        goto cleanup;
      }

      uint8_t body[V2_APPEND_SIZE - 1];
      if (!read_buffer_n(ctx->file, body, sizeof(body))) {
        goto cleanup;
      }

      const uint8_t *R = body;
      const uint8_t *tag = body + V2_SALT_SIZE;

      uint8_t new_key[V2_KEY_SIZE];
      if (!v2_derive_key(ctx->v2_hmac_ctx, ctx->v2_file_key, R, "append", new_key)) {
        OPENSSL_cleanse(new_key, sizeof(new_key));
        goto cleanup;
      }

      uint8_t fields[64];
      memcpy(fields, R, 32);
      write_u64_be(fields + 32, offset);
      write_u64_be(fields + 40, total);
      memcpy(fields + 48, prev_tag, V2_TAG_SIZE);

      if (!v2_unseal(ctx, new_key, V2_APPEND_TYPE, 0, fields, sizeof(fields), NULL, 0, tag, NULL)) {
        OPENSSL_cleanse(new_key, sizeof(new_key));
        goto cleanup;
      }

      if (cur.count > 0) {
        if (cur.dense && cur.blocks) {
          free(cur.blocks);
          cur.blocks = NULL;
          cur.cap_blocks = 0;
        }
        if (!v2_push_segment(ctx, &cur)) {
          OPENSSL_cleanse(new_key, sizeof(new_key));
          goto cleanup;
        }
        memset(&cur, 0, sizeof(cur));
      } else {
        free_v2_segment(&cur);
      }

      offset += V2_APPEND_SIZE;
      cur.start = total;
      cur.phys_offset = offset;
      cur.size = 0;
      cur.count = 0;
      cur.dense = 1;
      memcpy(cur.seg_key, new_key, V2_KEY_SIZE);
      OPENSSL_cleanse(new_key, sizeof(new_key));

      last_typ = V2_APPEND_TYPE;
      memcpy(prev_tag, tag, V2_TAG_SIZE);
    } else if (typ == V2_END_TYPE) {
      if (rem < V2_END_SIZE) {
        truncated = 1;
        break;
      }
      if (offset > UINT64_MAX - V2_END_SIZE) {
        goto cleanup;
      }

      uint8_t rec[V2_END_SIZE];
      rec[0] = V2_END_TYPE;
      if (!read_buffer_n(ctx->file, rec + 1, V2_END_SIZE - 1)) {
        goto cleanup;
      }

      if (!v2_verify_end_hmac(ctx, offset, rec)) {
        goto cleanup;
      }

      uint8_t expected_fields[38];
      expected_fields[0] = V2_END_TYPE;
      write_u32_le(expected_fields + 1, cur.count);
      write_u64_le(expected_fields + 5, cur.size);
      expected_fields[13] = cur.dense ? 1 : 0;
      write_u64_le(expected_fields + 14, total);
      memcpy(expected_fields + 22, prev_tag, V2_TAG_SIZE);

      if (CRYPTO_memcmp(rec, expected_fields, sizeof(expected_fields)) != 0) {
        goto cleanup;
      }

      offset += V2_END_SIZE;
      last_typ = V2_END_TYPE;
      memcpy(prev_tag, rec + 38, V2_TAG_SIZE);
    } else {
      goto cleanup;
    }
  }

  if (cur.count > 0) {
    if (cur.dense && cur.blocks) {
      free(cur.blocks);
      cur.blocks = NULL;
      cur.cap_blocks = 0;
    }
    if (!v2_push_segment(ctx, &cur)) {
      goto cleanup;
    }
    memset(&cur, 0, sizeof(cur));
  } else {
    free_v2_segment(&cur);
  }

  ctx->size = (int64_t)total;
  ctx->v2_truncated = (truncated || offset < file_len) ? 1 : 0;
  ctx->v2_sealed = (last_typ == V2_END_TYPE && !ctx->v2_truncated && offset == file_len) ? 1 : 0;
  ok = 1;

cleanup:
  free_v2_segment(&cur);
  OPENSSL_cleanse(plain_scratch, ctx->v2_capacity);
  free(plain_scratch);
  free(scratch);
  return ok;
}

static int open_v2_ex(enc_reader_ctx *ctx, const uint8_t sig_ver[5], const char *password,
                      int allow_fast_open) {
  ctx->version = V2_FILE_VER;

  if (!is_valid_nonempty_utf8(password)) {
    goto fail;
  }

  if (_fseeki64(ctx->file, 0, SEEK_END) != 0) {
    goto fail;
  }
  int64_t flen64 = _ftelli64(ctx->file);
  if (flen64 < (int64_t)V2_MIN_HEADER) {
    goto fail;
  }
  uint64_t file_len = (uint64_t)flen64;

  if (_fseeki64(ctx->file, 5, SEEK_SET) != 0) {
    goto fail;
  }

  uint8_t fixed[V2_FIXED_HEADER];
  memcpy(fixed, sig_ver, 5);
  if (!read_buffer_n(ctx->file, fixed + 5, V2_FIXED_HEADER - 5)) {
    goto fail;
  }

  if (fixed[5] != V2_PASSWORD_SUITE) {
    goto fail;
  }

  uint16_t meta_len = read_u16_le(fixed + 6);
  uint32_t capacity = read_u32_le(fixed + 8);
  if (capacity < V2_MIN_CAPACITY || capacity > V2_MAX_CAPACITY ||
      (capacity & (capacity - 1u)) != 0) {
    goto fail;
  }

  uint64_t header_size = (uint64_t)V2_MIN_HEADER + meta_len;
  if (file_len < header_size) {
    goto fail;
  }

  ctx->v2_capacity = capacity;
  ctx->v2_header_len = (size_t)V2_FIXED_HEADER + meta_len;
  ctx->v2_header_size = header_size;
  ctx->v2_header = (uint8_t *)malloc(ctx->v2_header_len);
  if (!ctx->v2_header) {
    goto fail;
  }
  memcpy(ctx->v2_header, fixed, V2_FIXED_HEADER);

  if (meta_len > 0) {
    if (!read_buffer_n(ctx->file, ctx->v2_header + V2_FIXED_HEADER, meta_len)) {
      goto fail;
    }
    ctx->tags = (char *)malloc((size_t)meta_len + 1);
    if (!ctx->tags) {
      goto fail;
    }
    memcpy(ctx->tags, ctx->v2_header + V2_FIXED_HEADER, meta_len);
    ctx->tags[meta_len] = '\0';
    ctx->tags_len = meta_len;
  }

  if (!read_buffer_n(ctx->file, ctx->v2_header_tag, V2_TAG_SIZE)) {
    goto fail;
  }

  const uint8_t *file_salt = ctx->v2_header + 12;
  if (PKCS5_PBKDF2_HMAC(password, (int)strlen(password), file_salt, V2_SALT_SIZE,
                        V2_PASSWORD_ITERATIONS, EVP_sha256(), V2_KEY_SIZE,
                        ctx->v2_file_key) != 1) {
    goto fail;
  }

  ctx->dec_ctx = EVP_CIPHER_CTX_new();
  if (!ctx->dec_ctx) {
    goto fail;
  }
  ctx->v2_hmac_mac = EVP_MAC_fetch(NULL, "HMAC", NULL);
  if (!ctx->v2_hmac_mac) {
    goto fail;
  }
  ctx->v2_hmac_ctx = EVP_MAC_CTX_new(ctx->v2_hmac_mac);
  if (!ctx->v2_hmac_ctx) {
    goto fail;
  }

  if (!v2_unseal(ctx, ctx->v2_file_key, 0, 0, NULL, 0, NULL, 0, ctx->v2_header_tag, NULL)) {
    goto fail;
  }

  if (!v2_derive_key(ctx->v2_hmac_ctx, ctx->v2_file_key, file_salt, "end", ctx->v2_end_key)) {
    goto fail;
  }

  if (allow_fast_open) {
    int fast_rc = try_fast_open_v2(ctx, file_len);
    if (fast_rc < 0) {
      goto fail;
    }
    if (fast_rc == 1) {
      ctx->current_pos = 0;
      ctx->valid = 1;
      return 1;
    }
  }

  if (!scan_v2(ctx, file_len)) {
    goto fail;
  }

  ctx->current_pos = 0;
  ctx->valid = 1;
  return 1;

fail:
  reset_ctx_state(ctx);
  return 0;
}

static size_t v2_find_segment(const enc_reader_ctx *ctx, uint64_t pos) {
  size_t lo = 0;
  size_t hi = ctx->v2_num_segments;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    const v2_segment_t *seg = &ctx->v2_segments[mid];
    if (pos < seg->start) {
      hi = mid;
    } else if (pos >= seg->start + seg->size) {
      lo = mid + 1;
    } else {
      return mid;
    }
  }
  return ctx->v2_num_segments;
}

static uint32_t v2_find_sparse_block(const v2_segment_t *seg, uint64_t rel_pos) {
  uint32_t lo = 0;
  uint32_t hi = seg->count;
  while (lo < hi) {
    uint32_t mid = lo + (hi - lo) / 2;
    const v2_block_t *blk = &seg->blocks[mid];
    if (rel_pos < blk->plain_start) {
      hi = mid;
    } else if (rel_pos >= blk->plain_start + blk->plain_len) {
      lo = mid + 1;
    } else {
      return mid;
    }
  }
  return seg->count;
}

static int v2_read(enc_reader_ctx *ctx, unsigned char *buf, int buf_size) {
  if (ctx->current_pos >= ctx->size) {
    return 0;
  }

  int copied = 0;
  while (copied < buf_size && ctx->current_pos < ctx->size) {
    uint64_t pos = (uint64_t)ctx->current_pos;
    size_t seg_idx = v2_find_segment(ctx, pos);
    if (seg_idx >= ctx->v2_num_segments) {
      return -1;
    }
    const v2_segment_t *seg = &ctx->v2_segments[seg_idx];
    uint64_t rel = pos - seg->start;

    uint32_t blk_idx = 0;
    uint64_t blk_plain_start = 0;
    uint64_t blk_phys_offset = 0;
    uint32_t blk_plain_len = 0;

    if (seg->dense) {
      blk_idx = (uint32_t)(rel / ctx->v2_capacity);
      if (blk_idx >= seg->count) {
        return -1;
      }
      blk_plain_start = (uint64_t)blk_idx * ctx->v2_capacity;
      blk_phys_offset = seg->phys_offset + (uint64_t)blk_idx * ((uint64_t)ctx->v2_capacity + V2_DATA_OVERHEAD);
      uint64_t rem_seg = seg->size - blk_plain_start;
      blk_plain_len = rem_seg > ctx->v2_capacity ? ctx->v2_capacity : (uint32_t)rem_seg;
    } else {
      blk_idx = v2_find_sparse_block(seg, rel);
      if (blk_idx >= seg->count) {
        return -1;
      }
      const v2_block_t *blk = &seg->blocks[blk_idx];
      blk_plain_start = blk->plain_start;
      blk_phys_offset = blk->phys_offset;
      blk_plain_len = blk->plain_len;
    }

    if (!ctx->v2_cache_valid || ctx->v2_cache_seg_idx != seg_idx ||
        ctx->v2_cache_blk_idx != blk_idx) {
      ctx->v2_cache_valid = 0;
      if (!ctx->v2_cache_buf) {
        ctx->v2_cache_buf = (uint8_t *)malloc(ctx->v2_capacity);
        if (!ctx->v2_cache_buf) {
          return -1;
        }
      }
      if (!ctx->v2_cipher_buf) {
        ctx->v2_cipher_buf = (uint8_t *)malloc((size_t)ctx->v2_capacity + V2_DATA_OVERHEAD);
        if (!ctx->v2_cipher_buf) {
          return -1;
        }
      }

      if (blk_phys_offset > (uint64_t)INT64_MAX ||
          _fseeki64(ctx->file, (int64_t)blk_phys_offset, SEEK_SET) != 0) {
        return -1;
      }

      size_t rec_len = (size_t)blk_plain_len + V2_DATA_OVERHEAD;
      if (!read_buffer_n(ctx->file, ctx->v2_cipher_buf, rec_len)) {
        return -1;
      }

      if (ctx->v2_cipher_buf[0] != V2_DATA_TYPE ||
          read_u32_le(ctx->v2_cipher_buf + 1) != blk_plain_len) {
        return -1;
      }

      const uint8_t *fields = ctx->v2_cipher_buf + 1;
      const uint8_t *cipher = ctx->v2_cipher_buf + 5;
      const uint8_t *tag = cipher + blk_plain_len;
      if (!v2_unseal(ctx, seg->seg_key, V2_DATA_TYPE, blk_idx, fields, 4, cipher, blk_plain_len,
                     tag, ctx->v2_cache_buf)) {
        OPENSSL_cleanse(ctx->v2_cache_buf, ctx->v2_capacity);
        return -1;
      }

      ctx->v2_cache_valid = 1;
      ctx->v2_cache_seg_idx = seg_idx;
      ctx->v2_cache_blk_idx = blk_idx;
      ctx->v2_cache_plain_len = blk_plain_len;
    }

    uint32_t in_blk_off = (uint32_t)(rel - blk_plain_start);
    uint32_t avail = ctx->v2_cache_plain_len - in_blk_off;
    uint32_t want = (uint32_t)(buf_size - copied);
    uint32_t to_copy = avail < want ? avail : want;

    memcpy(buf + copied, ctx->v2_cache_buf + in_blk_off, to_copy);
    copied += (int)to_copy;
    ctx->current_pos += (int64_t)to_copy;
  }

  return copied;
}

static int v2_is_valid(const char *filename, const uint8_t sig_ver[5], const char *password) {
  FILE *file = open_file_rb(filename);
  if (!file) {
    return 0;
  }
  enc_reader_ctx *ctx = enc_reader_new();
  if (!ctx) {
    fclose(file);
    return 0;
  }
  ctx->file = file;

  int rc = open_v2_ex(ctx, sig_ver, password, 0);
  int valid = (rc == 1 && ctx->v2_sealed == 1 && ctx->v2_truncated == 0) ? 1 : 0;
  enc_reader_close(ctx);
  return valid;
}

/* ========================================================================= */
/*                               PUBLIC API                                  */
/* ========================================================================= */

int enc_reader_open(enc_reader_ctx *ctx, const char *filename, const char *password) {
  if (!ctx || !filename) {
    return 0;
  }
  reset_ctx_state(ctx);

  FILE *file = open_file_rb(filename);
  if (!file) {
    return 0;
  }
  ctx->file = file;

  uint8_t sig_ver[5];
  if (!read_buffer_n(ctx->file, sig_ver, sizeof(sig_ver))) {
    reset_ctx_state(ctx);
    return 0;
  }
  if (memcmp(sig_ver, FILE_SIG, SIG_LENGTH) != 0) {
    reset_ctx_state(ctx);
    return 0;
  }

  if (sig_ver[4] == V1_FILE_VER) {
    return open_v1(ctx, password);
  }
  if (sig_ver[4] == V2_FILE_VER) {
    return open_v2_ex(ctx, sig_ver, password, 1);
  }

  reset_ctx_state(ctx);
  return 0;
}

int enc_reader_read(enc_reader_ctx *ctx, unsigned char *buf, int buf_size) {
  if (!ctx || !ctx->valid || !buf) {
    return -1;
  }
  if (buf_size <= 0) {
    return 0;
  }
  if (ctx->version == V1_FILE_VER) {
    return v1_read(ctx, buf, buf_size);
  }
  if (ctx->version == V2_FILE_VER) {
    return v2_read(ctx, buf, buf_size);
  }
  return -1;
}

int enc_reader_seek(enc_reader_ctx *ctx, int64_t offset, int whence) {
  if (!ctx || !ctx->valid) {
    return -1;
  }

  int64_t base = 0;
  switch (whence) {
  case SEEK_SET:
    base = 0;
    break;
  case SEEK_CUR:
    base = ctx->current_pos;
    break;
  case SEEK_END:
    base = ctx->size;
    break;
  default:
    return 0;
  }

  if ((offset > 0 && base > INT64_MAX - offset) ||
      (offset < 0 && base < INT64_MIN - offset)) {
    return 0;
  }

  int64_t new_position = base + offset;
  if (new_position < 0 || new_position > ctx->size) {
    return 0;
  }

  if (ctx->version == V2_FILE_VER) {
    ctx->current_pos = new_position;
    return 1;
  }

  if (ctx->version == V1_FILE_VER) {
    if (ctx->v1_data_pos > INT64_MAX - new_position) {
      return -1;
    }
    int64_t file_offset = ctx->v1_data_pos + new_position;
    if (_fseeki64(ctx->file, file_offset, SEEK_SET) != 0) {
      return -1;
    }
    ctx->current_pos = new_position;
    return v1_repos(ctx, (uint64_t)new_position);
  }

  return -1;
}

int enc_file_is_valid(const char *filename, const char *password) {
  if (!filename) {
    return 0;
  }
  FILE *file = open_file_rb(filename);
  if (!file) {
    return 0;
  }
  uint8_t sig_ver[5];
  int got = read_buffer_n(file, sig_ver, sizeof(sig_ver));
  fclose(file);

  if (!got || memcmp(sig_ver, FILE_SIG, SIG_LENGTH) != 0) {
    return 0;
  }
  if (sig_ver[4] == V1_FILE_VER) {
    return v1_is_valid(filename, password);
  }
  if (sig_ver[4] == V2_FILE_VER) {
    return v2_is_valid(filename, sig_ver, password);
  }
  return 0;
}
