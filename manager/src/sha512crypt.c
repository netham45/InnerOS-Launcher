/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "installs.h"
#include "digest.h"
#include <errno.h>
#include <string.h>
#include <unistd.h>

static const char alphabet[] = "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";

int sha512crypt(const char *password, const char *salt, char out[128])
{
    size_t n = strlen(password), s = strlen(salt);
    if (!n || n > 256 || !s || s > 16 || strspn(salt,alphabet) != s) { errno = EINVAL; return -1; }
    unsigned char a[64], b[64], p[64], sp[64], pseq[256], sseq[16];
    Hash512 c;
    hash512_init(&c); hash512_add(&c,password,n); hash512_add(&c,salt,s); hash512_add(&c,password,n); hash512_end(&c,b);
    hash512_init(&c); hash512_add(&c,password,n); hash512_add(&c,salt,s);
    for (size_t left = n; left; ) { size_t k = left > 64 ? 64 : left; hash512_add(&c,b,k); left -= k; }
    for (size_t k = n; k; k >>= 1) {
        if (k & 1) hash512_add(&c,b,sizeof(b)); else hash512_add(&c,password,n);
    }
    hash512_end(&c,a);
    hash512_init(&c);
    for (size_t i = 0; i < n; ++i) hash512_add(&c,password,n);
    hash512_end(&c,p);
    for (size_t i = 0; i < n; ++i) pseq[i] = p[i%64];
    hash512_init(&c);
    for (unsigned i = 0; i < 16u + a[0]; ++i) hash512_add(&c,salt,s);
    hash512_end(&c,sp);
    memcpy(sseq,sp,s);
    for (unsigned i = 0; i < 5000; ++i) {
        hash512_init(&c);
        if (i&1) hash512_add(&c,pseq,n); else hash512_add(&c,a,sizeof(a));
        if (i%3) hash512_add(&c,sseq,s);
        if (i%7) hash512_add(&c,pseq,n);
        if (i&1) hash512_add(&c,a,sizeof(a)); else hash512_add(&c,pseq,n);
        hash512_end(&c,a);
    }
    char *ptr = out+sprintf(out,"$6$%s$",salt);
    static const unsigned char order[][3] = {
        {0,21,42},{22,43,1},{44,2,23},{3,24,45},{25,46,4},{47,5,26},{6,27,48},
        {28,49,7},{50,8,29},{9,30,51},{31,52,10},{53,11,32},{12,33,54},{34,55,13},
        {56,14,35},{15,36,57},{37,58,16},{59,17,38},{18,39,60},{40,61,19},{62,20,41}
    };
    for (size_t i = 0; i < sizeof(order)/sizeof(*order); ++i) {
        unsigned value = ((unsigned)a[order[i][0]]<<16) | ((unsigned)a[order[i][1]]<<8) | a[order[i][2]];
        for (unsigned j = 0; j < 4; ++j, value >>= 6) *ptr++ = alphabet[value&63];
    }
    *ptr++ = alphabet[a[63]&63]; *ptr++ = alphabet[a[63]>>6]; *ptr = 0;
    clear_bytes(a,sizeof(a)); clear_bytes(b,sizeof(b)); clear_bytes(p,sizeof(p));
    clear_bytes(sp,sizeof(sp)); clear_bytes(pseq,sizeof(pseq)); clear_bytes(sseq,sizeof(sseq));
    return 0;
}

int password_hash(const char *password, char out[128])
{
    unsigned char random[16];
    if (!password || random_bytes(random,sizeof(random))) { if (!password) errno = EINVAL; return -1; }
    char salt[17];
    for (size_t i = 0; i < sizeof(random); ++i) salt[i] = alphabet[random[i]&63];
    salt[16] = 0;
    return sha512crypt(password,salt,out);
}
