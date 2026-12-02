#pragma once
#include <openssl/aes.h>
typedef AES_KEY aes_decrypt_ctx;
static inline int aes_decrypt_key128(const unsigned char *key, aes_decrypt_ctx *ctx)
{ return AES_set_decrypt_key(key, 128, ctx); }
static inline int aes_decrypt(const unsigned char *src, unsigned char *dst, const aes_decrypt_ctx *ctx)
{ AES_decrypt(src, dst, ctx); return 0; }
