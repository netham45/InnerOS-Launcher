/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef INNEROS_DIGEST_H
#define INNEROS_DIGEST_H
#ifdef INNEROS_PS5
#include <mbedtls/sha1.h>
#include <mbedtls/sha256.h>
#include <mbedtls/sha512.h>
typedef mbedtls_sha512_context Hash512;
typedef mbedtls_sha256_context Hash256;
static inline void hash256_init(Hash256 *c) { mbedtls_sha256_init(c); mbedtls_sha256_starts(c,0); }
static inline void hash256_add(Hash256 *c, const void *p, size_t n) { mbedtls_sha256_update(c,p,n); }
static inline void hash256_end(Hash256 *c, unsigned char out[32]) { mbedtls_sha256_finish(c,out); mbedtls_sha256_free(c); }
static inline void hash512_init(Hash512 *c) { mbedtls_sha512_init(c); mbedtls_sha512_starts(c, 0); }
static inline void hash512_add(Hash512 *c, const void *p, size_t n) { mbedtls_sha512_update(c, p, n); }
static inline void hash512_end(Hash512 *c, unsigned char out[64]) { mbedtls_sha512_finish(c, out); mbedtls_sha512_free(c); }
static inline void hash256(const void *p, size_t n, unsigned char out[32]) { mbedtls_sha256(p,n,out,0); }
static inline void hash1(const void *p, size_t n, unsigned char out[20]) { mbedtls_sha1(p,n,out); }
#else
#define OPENSSL_SUPPRESS_DEPRECATED
#include <openssl/sha.h>
typedef SHA512_CTX Hash512;
typedef SHA256_CTX Hash256;
static inline void hash256_init(Hash256 *c) { SHA256_Init(c); }
static inline void hash256_add(Hash256 *c, const void *p, size_t n) { SHA256_Update(c,p,n); }
static inline void hash256_end(Hash256 *c, unsigned char out[32]) { SHA256_Final(out,c); }
static inline void hash512_init(Hash512 *c) { SHA512_Init(c); }
static inline void hash512_add(Hash512 *c, const void *p, size_t n) { SHA512_Update(c, p, n); }
static inline void hash512_end(Hash512 *c, unsigned char out[64]) { SHA512_Final(out, c); }
static inline void hash256(const void *p, size_t n, unsigned char out[32]) { SHA256(p,n,out); }
static inline void hash1(const void *p, size_t n, unsigned char out[20]) { SHA1(p,n,out); }
#endif
#endif
