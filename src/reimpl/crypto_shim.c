#include "reimpl/crypto_shim.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __vita__
#include <psp2/kernel/rng.h>
#endif

/* ==========================================================================
 * Compact MD5 (RFC 1321) — CommonCrypto ABI-compatible context (92 bytes)
 * ========================================================================== */
typedef struct {
    uint32_t A, B, C, D;
    uint32_t Nl, Nh;
    uint32_t data[16];
    int      num;
} dust_cc_md5_ctx_t;

static inline uint32_t rotl32(uint32_t x, uint32_t n) { return (x << n) | (x >> (32 - n)); }
static inline uint32_t rotr32(uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); }
static inline uint64_t rotr64(uint64_t x, uint32_t n) { return (x >> n) | (x << (64 - n)); }

static void md5_transform(uint32_t st[4], const uint8_t block[64]) {
    static const uint32_t k[64] = {
        0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,
        0x698098d8,0x8b44f7af,0xffff5bb1,0x895cd7be,0x6b901122,0xfd987193,0xa679438e,0x49b40821,
        0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,
        0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,0xa9e3e905,0xfcefa3f8,0x676f02d9,0x8d2a4c8a,
        0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,
        0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,
        0xf4292244,0x432aff97,0xab9423a7,0xfc93a039,0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,
        0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391
    };
    static const uint8_t s[64] = {
        7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22,
        5,9,14,20,5,9,14,20,5,9,14,20,5,9,14,20,
        4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23,
        6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21
    };
    uint32_t m[16];
    for (int i = 0; i < 16; i++) {
        m[i] = (uint32_t)block[i*4] | ((uint32_t)block[i*4+1] << 8) |
               ((uint32_t)block[i*4+2] << 16) | ((uint32_t)block[i*4+3] << 24);
    }
    uint32_t a = st[0], b = st[1], c = st[2], d = st[3];
    for (int i = 0; i < 64; i++) {
        uint32_t f, g;
        if (i < 16)      { f = (b & c) | ((~b) & d); g = (uint32_t)i; }
        else if (i < 32) { f = (d & b) | ((~d) & c); g = (uint32_t)(5*i + 1) & 15; }
        else if (i < 48) { f = b ^ c ^ d;            g = (uint32_t)(3*i + 5) & 15; }
        else             { f = c ^ (b | (~d));       g = (uint32_t)(7*i) & 15; }
        uint32_t tmp = d;
        d = c; c = b;
        b = b + rotl32(a + f + k[i] + m[g], s[i]);
        a = tmp;
    }
    st[0] += a; st[1] += b; st[2] += c; st[3] += d;
}

static int shim_CC_MD5_Init(dust_cc_md5_ctx_t *c) {
    if (!c) return 0;
    memset(c, 0, sizeof(*c));
    c->A = 0x67452301u; c->B = 0xefcdab89u; c->C = 0x98badcfeu; c->D = 0x10325476u;
    return 1;
}

static int shim_CC_MD5_Update(dust_cc_md5_ctx_t *c, const void *data, uint32_t len) {
    if (!c || (!data && len)) return 0;
    const uint8_t *p = (const uint8_t *)data;
    uint8_t *buf = (uint8_t *)c->data;
    uint64_t bits = ((uint64_t)c->Nh << 32) | c->Nl;
    bits += (uint64_t)len * 8ULL;
    c->Nl = (uint32_t)bits;
    c->Nh = (uint32_t)(bits >> 32);
    uint32_t st[4] = { c->A, c->B, c->C, c->D };
    while (len > 0) {
        size_t take = (size_t)(64 - c->num);
        if (take > len) take = len;
        memcpy(buf + c->num, p, take);
        c->num += (int)take; p += take; len -= (uint32_t)take;
        if (c->num == 64) { md5_transform(st, buf); c->num = 0; }
    }
    c->A = st[0]; c->B = st[1]; c->C = st[2]; c->D = st[3];
    return 1;
}

static int shim_CC_MD5_Final(uint8_t *md, dust_cc_md5_ctx_t *c) {
    if (!md || !c) return 0;
    uint32_t nl = c->Nl, nh = c->Nh;
    uint8_t pad = 0x80;
    shim_CC_MD5_Update(c, &pad, 1);
    uint8_t zero = 0;
    while (c->num != 56) shim_CC_MD5_Update(c, &zero, 1);
    uint8_t lenb[8] = {
        (uint8_t)nl, (uint8_t)(nl>>8), (uint8_t)(nl>>16), (uint8_t)(nl>>24),
        (uint8_t)nh, (uint8_t)(nh>>8), (uint8_t)(nh>>16), (uint8_t)(nh>>24)
    };
    shim_CC_MD5_Update(c, lenb, 8);
    uint32_t st[4] = { c->A, c->B, c->C, c->D };
    for (int i = 0; i < 4; i++) {
        md[i*4+0] = (uint8_t)(st[i]);
        md[i*4+1] = (uint8_t)(st[i] >> 8);
        md[i*4+2] = (uint8_t)(st[i] >> 16);
        md[i*4+3] = (uint8_t)(st[i] >> 24);
    }
    return 1;
}

/* ==========================================================================
 * Compact SHA-1 (FIPS 180-4) — CommonCrypto ABI-compatible context (96 bytes)
 * ========================================================================== */
typedef struct {
    uint32_t h0, h1, h2, h3, h4;
    uint32_t Nl, Nh;
    uint32_t data[16];
    int      num;
} dust_cc_sha1_ctx_t;

static void sha1_transform(uint32_t st[5], const uint8_t block[64]) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)block[i*4] << 24) | ((uint32_t)block[i*4+1] << 16) |
               ((uint32_t)block[i*4+2] << 8) | (uint32_t)block[i*4+3];
    }
    for (int i = 16; i < 80; i++) w[i] = rotl32(w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16], 1);
    uint32_t a = st[0], b = st[1], c = st[2], d = st[3], e = st[4];
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20)      { f = (b & c) | ((~b) & d); k = 0x5A827999u; }
        else if (i < 40) { f = b ^ c ^ d;            k = 0x6ED9EBA1u; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
        else             { f = b ^ c ^ d;            k = 0xCA62C1D6u; }
        uint32_t tmp = rotl32(a, 5) + f + e + k + w[i];
        e = d; d = c; c = rotl32(b, 30); b = a; a = tmp;
    }
    st[0] += a; st[1] += b; st[2] += c; st[3] += d; st[4] += e;
}

static int shim_CC_SHA1_Init(dust_cc_sha1_ctx_t *c) {
    if (!c) return 0;
    memset(c, 0, sizeof(*c));
    c->h0 = 0x67452301u; c->h1 = 0xEFCDAB89u; c->h2 = 0x98BADCFEu;
    c->h3 = 0x10325476u; c->h4 = 0xC3D2E1F0u;
    return 1;
}

static int shim_CC_SHA1_Update(dust_cc_sha1_ctx_t *c, const void *data, uint32_t len) {
    if (!c || (!data && len)) return 0;
    const uint8_t *p = (const uint8_t *)data;
    uint8_t *buf = (uint8_t *)c->data;
    uint64_t bits = ((uint64_t)c->Nh << 32) | c->Nl;
    bits += (uint64_t)len * 8ULL;
    c->Nl = (uint32_t)bits; c->Nh = (uint32_t)(bits >> 32);
    uint32_t st[5] = { c->h0, c->h1, c->h2, c->h3, c->h4 };
    while (len > 0) {
        size_t take = (size_t)(64 - c->num);
        if (take > len) take = len;
        memcpy(buf + c->num, p, take);
        c->num += (int)take; p += take; len -= (uint32_t)take;
        if (c->num == 64) { sha1_transform(st, buf); c->num = 0; }
    }
    c->h0 = st[0]; c->h1 = st[1]; c->h2 = st[2]; c->h3 = st[3]; c->h4 = st[4];
    return 1;
}

static int shim_CC_SHA1_Final(uint8_t *md, dust_cc_sha1_ctx_t *c) {
    if (!md || !c) return 0;
    uint32_t nl = c->Nl, nh = c->Nh;
    uint8_t pad = 0x80;
    shim_CC_SHA1_Update(c, &pad, 1);
    uint8_t zero = 0;
    while (c->num != 56) shim_CC_SHA1_Update(c, &zero, 1);
    uint8_t lenb[8] = {
        (uint8_t)(nh>>24), (uint8_t)(nh>>16), (uint8_t)(nh>>8), (uint8_t)nh,
        (uint8_t)(nl>>24), (uint8_t)(nl>>16), (uint8_t)(nl>>8), (uint8_t)nl
    };
    shim_CC_SHA1_Update(c, lenb, 8);
    uint32_t st[5] = { c->h0, c->h1, c->h2, c->h3, c->h4 };
    for (int i = 0; i < 5; i++) {
        md[i*4+0] = (uint8_t)(st[i] >> 24);
        md[i*4+1] = (uint8_t)(st[i] >> 16);
        md[i*4+2] = (uint8_t)(st[i] >> 8);
        md[i*4+3] = (uint8_t)(st[i]);
    }
    return 1;
}

/* ==========================================================================
 * Compact SHA-256 (FIPS 180-4) — CommonCrypto ABI-compatible (104 bytes)
 * ========================================================================== */
typedef struct {
    uint32_t count[2];
    uint32_t hash[8];
    uint32_t wbuf[16];
} dust_cc_sha256_ctx_t;

static void sha256_transform(uint32_t st[8], const uint8_t block[64]) {
    static const uint32_t k[64] = {
        0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
        0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
        0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
        0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
        0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
        0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
        0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
        0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
    };
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)block[i*4] << 24) | ((uint32_t)block[i*4+1] << 16) |
               ((uint32_t)block[i*4+2] << 8) | (uint32_t)block[i*4+3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(w[i-15], 7) ^ rotr32(w[i-15], 18) ^ (w[i-15] >> 3);
        uint32_t s1 = rotr32(w[i-2], 17) ^ rotr32(w[i-2], 19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint32_t a=st[0], b=st[1], c=st[2], d=st[3], e=st[4], f=st[5], g=st[6], h=st[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + k[i] + w[i];
        uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        h=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
    }
    st[0]+=a; st[1]+=b; st[2]+=c; st[3]+=d; st[4]+=e; st[5]+=f; st[6]+=g; st[7]+=h;
}

static int shim_CC_SHA256_Init(dust_cc_sha256_ctx_t *c) {
    if (!c) return 0;
    memset(c, 0, sizeof(*c));
    c->hash[0]=0x6a09e667u; c->hash[1]=0xbb67ae85u; c->hash[2]=0x3c6ef372u; c->hash[3]=0xa54ff53au;
    c->hash[4]=0x510e527fu; c->hash[5]=0x9b05688cu; c->hash[6]=0x1f83d9abu; c->hash[7]=0x5be0cd19u;
    return 1;
}

static int shim_CC_SHA256_Update(dust_cc_sha256_ctx_t *c, const void *data, uint32_t len) {
    if (!c || (!data && len)) return 0;
    const uint8_t *p = (const uint8_t *)data;
    uint8_t *buf = (uint8_t *)c->wbuf;
    uint64_t total = ((uint64_t)c->count[1] << 32) | c->count[0];
    uint32_t num = (uint32_t)(total & 63u);
    total += len;
    c->count[0] = (uint32_t)total;
    c->count[1] = (uint32_t)(total >> 32);
    while (len > 0) {
        size_t take = 64 - num;
        if (take > len) take = len;
        memcpy(buf + num, p, take);
        num += (uint32_t)take; p += take; len -= (uint32_t)take;
        if (num == 64) { sha256_transform(c->hash, buf); num = 0; }
    }
    return 1;
}

static int shim_CC_SHA256_Final(uint8_t *md, dust_cc_sha256_ctx_t *c) {
    if (!md || !c) return 0;
    uint64_t total_bits = (((uint64_t)c->count[1] << 32) | c->count[0]) * 8ULL;
    uint8_t pad = 0x80;
    shim_CC_SHA256_Update(c, &pad, 1);
    uint8_t zero = 0;
    while ((((uint64_t)c->count[1] << 32) | c->count[0]) % 64 != 56) {
        shim_CC_SHA256_Update(c, &zero, 1);
    }
    uint8_t lenb[8];
    for (int i = 0; i < 8; i++) lenb[i] = (uint8_t)(total_bits >> (56 - i * 8));
    shim_CC_SHA256_Update(c, lenb, 8);
    for (int i = 0; i < 8; i++) {
        md[i*4+0] = (uint8_t)(c->hash[i] >> 24);
        md[i*4+1] = (uint8_t)(c->hash[i] >> 16);
        md[i*4+2] = (uint8_t)(c->hash[i] >> 8);
        md[i*4+3] = (uint8_t)(c->hash[i]);
    }
    return 1;
}

/* ==========================================================================
 * Compact SHA-512 / SHA-384 (FIPS 180-4) — CommonCrypto ABI (208 bytes)
 * ========================================================================== */
typedef struct {
    uint64_t count[2];
    uint64_t hash[8];
    uint64_t wbuf[16];
} dust_cc_sha512_ctx_t;

static void sha512_transform(uint64_t st[8], const uint8_t block[128]) {
    static const uint64_t k[80] = {
        0x428a2f98d728ae22ULL,0x7137449123ef65cdULL,0xb5c0fbcfec4d3b2fULL,0xe9b5dba58189dbbcULL,
        0x3956c25bf348b538ULL,0x59f111f1b605d019ULL,0x923f82a4af194f9bULL,0xab1c5ed5da6d8118ULL,
        0xd807aa98a3030242ULL,0x12835b0145706fbeULL,0x243185be4ee4b28cULL,0x550c7dc3d5ffb4e2ULL,
        0x72be5d74f27b896fULL,0x80deb1fe3b1696b1ULL,0x9bdc06a725c71235ULL,0xc19bf174cf692694ULL,
        0xe49b69c19ef14ad2ULL,0xefbe4786384f25e3ULL,0x0fc19dc68b8cd5b5ULL,0x240ca1cc77ac9c65ULL,
        0x2de92c6f592b0275ULL,0x4a7484aa6ea6e483ULL,0x5cb0a9dcbd41fbd4ULL,0x76f988da831153b5ULL,
        0x983e5152ee66dfabULL,0xa831c66d2db43210ULL,0xb00327c898fb213fULL,0xbf597fc7beef0ee4ULL,
        0xc6e00bf33da88fc2ULL,0xd5a79147930aa725ULL,0x06ca6351e003826fULL,0x142929670a0e6e70ULL,
        0x27b70a8546d22ffcULL,0x2e1b21385c26c926ULL,0x4d2c6dfc5ac42aedULL,0x53380d139d95b3dfULL,
        0x650a73548baf63deULL,0x766a0abb3c77b2a8ULL,0x81c2c92e47edaee6ULL,0x92722c851482353bULL,
        0xa2bfe8a14cf10364ULL,0xa81a664bbc423001ULL,0xc24b8b70d0f89791ULL,0xc76c51a30654be30ULL,
        0xd192e819d6ef5218ULL,0xd69906245565a910ULL,0xf40e35855771202aULL,0x106aa07032bbd1b8ULL,
        0x19a4c116b8d2d0c8ULL,0x1e376c085141ab53ULL,0x2748774cdf8eeb99ULL,0x34b0bcb5e19b48a8ULL,
        0x391c0cb3c5c95a63ULL,0x4ed8aa4ae3418acbULL,0x5b9cca4f7763e373ULL,0x682e6ff3d6b2b8a3ULL,
        0x748f82ee5defb2fcULL,0x78a5636f43172f60ULL,0x84c87814a1f0ab72ULL,0x8cc702081a6439ecULL,
        0x90befffa23631e28ULL,0xa4506cebde82bde9ULL,0xbef9a3f7b2c67915ULL,0xc67178f2e372532bULL,
        0xca273eceea26619cULL,0xd186b8c721c0c207ULL,0xeada7dd6cde0eb1eULL,0xf57d4f7fee6ed178ULL,
        0x06f067aa72176fbaULL,0x0a637dc5a2c898a6ULL,0x113f9804bef90daeULL,0x1b710b35131c471bULL,
        0x28db77f523047d84ULL,0x32caab7b40c72493ULL,0x3c9ebe0a15c9bebcULL,0x431d67c49c100d4cULL,
        0x4cc5d4becb3e42b6ULL,0x597f299cfc657e2aULL,0x5fcb6fab3ad6faecULL,0x6c44198c4a475817ULL
    };
    uint64_t w[80];
    for (int i = 0; i < 16; i++) {
        w[i] = 0;
        for (int j = 0; j < 8; j++) w[i] = (w[i] << 8) | block[i*8 + j];
    }
    for (int i = 16; i < 80; i++) {
        uint64_t s0 = rotr64(w[i-15], 1) ^ rotr64(w[i-15], 8) ^ (w[i-15] >> 7);
        uint64_t s1 = rotr64(w[i-2], 19) ^ rotr64(w[i-2], 61) ^ (w[i-2] >> 6);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint64_t a=st[0], b=st[1], c=st[2], d=st[3], e=st[4], f=st[5], g=st[6], h=st[7];
    for (int i = 0; i < 80; i++) {
        uint64_t S1 = rotr64(e, 14) ^ rotr64(e, 18) ^ rotr64(e, 41);
        uint64_t ch = (e & f) ^ ((~e) & g);
        uint64_t t1 = h + S1 + ch + k[i] + w[i];
        uint64_t S0 = rotr64(a, 28) ^ rotr64(a, 34) ^ rotr64(a, 39);
        uint64_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint64_t t2 = S0 + maj;
        h=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
    }
    st[0]+=a; st[1]+=b; st[2]+=c; st[3]+=d; st[4]+=e; st[5]+=f; st[6]+=g; st[7]+=h;
}

static int shim_CC_SHA512_Init(dust_cc_sha512_ctx_t *c) {
    if (!c) return 0;
    memset(c, 0, sizeof(*c));
    c->hash[0]=0x6a09e667f3bcc908ULL; c->hash[1]=0xbb67ae8584caa73bULL;
    c->hash[2]=0x3c6ef372fe94f82bULL; c->hash[3]=0xa54ff53a5f1d36f1ULL;
    c->hash[4]=0x510e527fade682d1ULL; c->hash[5]=0x9b05688c2b3e6c1fULL;
    c->hash[6]=0x1f83d9abfb41bd6bULL; c->hash[7]=0x5be0cd19137e2179ULL;
    return 1;
}

static int shim_CC_SHA384_Init(dust_cc_sha512_ctx_t *c) {
    if (!c) return 0;
    memset(c, 0, sizeof(*c));
    c->hash[0]=0xcbbb9d5dc1059ed8ULL; c->hash[1]=0x629a292a367cd507ULL;
    c->hash[2]=0x9159015a3070dd17ULL; c->hash[3]=0x152fecd8f70e5939ULL;
    c->hash[4]=0x67332667ffc00b31ULL; c->hash[5]=0x8eb44a8768581511ULL;
    c->hash[6]=0xdb0c2e0d64f98fa7ULL; c->hash[7]=0x47b5481dbefa4fa4ULL;
    return 1;
}

static int shim_CC_SHA512_Update(dust_cc_sha512_ctx_t *c, const void *data, uint32_t len) {
    if (!c || (!data && len)) return 0;
    const uint8_t *p = (const uint8_t *)data;
    uint8_t *buf = (uint8_t *)c->wbuf;
    uint32_t num = (uint32_t)(c->count[0] & 127u);
    c->count[0] += len;
    while (len > 0) {
        size_t take = 128 - num;
        if (take > len) take = len;
        memcpy(buf + num, p, take);
        num += (uint32_t)take; p += take; len -= (uint32_t)take;
        if (num == 128) { sha512_transform(c->hash, buf); num = 0; }
    }
    return 1;
}

static int sha512_final_words(uint8_t *md, dust_cc_sha512_ctx_t *c, int words) {
    if (!md || !c) return 0;
    uint64_t bits = c->count[0] * 8ULL;
    uint8_t pad = 0x80;
    shim_CC_SHA512_Update(c, &pad, 1);
    uint8_t zero = 0;
    while ((c->count[0] % 128) != 112) shim_CC_SHA512_Update(c, &zero, 1);
    uint8_t lenb[16];
    memset(lenb, 0, 8);
    for (int i = 0; i < 8; i++) lenb[8 + i] = (uint8_t)(bits >> (56 - i * 8));
    shim_CC_SHA512_Update(c, lenb, 16);
    for (int i = 0; i < words; i++) {
        for (int j = 0; j < 8; j++) md[i*8 + j] = (uint8_t)(c->hash[i] >> (56 - j * 8));
    }
    return 1;
}

static int shim_CC_SHA512_Final(uint8_t *md, dust_cc_sha512_ctx_t *c) { return sha512_final_words(md, c, 8); }
static int shim_CC_SHA384_Final(uint8_t *md, dust_cc_sha512_ctx_t *c) { return sha512_final_words(md, c, 6); }

/* MD2 / MD4 minimal stubs */
static int shim_CC_MD24_Init(void *c) { if (c) memset(c, 0, 64); return 1; }
static int shim_CC_MD24_Update(void *c, const void *d, uint32_t l) { (void)c; (void)d; (void)l; return 1; }
static int shim_CC_MD24_Final(uint8_t *md, void *c) { (void)c; if (md) memset(md, 0, 16); return 1; }

/* CCCryptor stubs */
static int32_t shim_CCCryptorCreate(uint32_t op, uint32_t alg, uint32_t opts,
                                    const void *key, size_t keyLen, const void *iv, void **cryptorRef) {
    (void)op; (void)alg; (void)opts; (void)key; (void)keyLen; (void)iv;
    if (cryptorRef) *cryptorRef = calloc(1, 32);
    return 0;
}
static int32_t shim_CCCryptorUpdate(void *cryptorRef, const void *dataIn, size_t dataInLen,
                                    void *dataOut, size_t dataOutAvail, size_t *dataOutMoved) {
    (void)cryptorRef;
    size_t n = dataInLen < dataOutAvail ? dataInLen : dataOutAvail;
    if (dataIn && dataOut && n > 0) memcpy(dataOut, dataIn, n);
    if (dataOutMoved) *dataOutMoved = n;
    return 0;
}
static int32_t shim_CCCryptorRelease(void *cryptorRef) { free(cryptorRef); return 0; }

/* SecRandomCopyBytes */
static int shim_SecRandomCopyBytes(void *rnd, size_t count, uint8_t *bytes) {
    (void)rnd;
    if (!bytes || count == 0) return 0;
#ifdef __vita__
    sceKernelGetRandomNumber(bytes, (unsigned int)count);
#else
    for (size_t i = 0; i < count; i++) bytes[i] = (uint8_t)(rand() & 0xFF);
#endif
    return 0;
}

/* Offline Security / SecureTransport (SSL* / Sec*) stubs */
static int32_t shim_sec_err(void) { return -9800; /* errSSLProtocol / offline */ }
static void   *shim_sec_null(void) { return NULL; }
static uintptr_t shim_sec_zero(void) { return 0; }

static const dust_sym_t g_crypto_syms[] = {
    { "_CCCryptorCreate",                    (void *)shim_CCCryptorCreate },
    { "_CCCryptorRelease",                   (void *)shim_CCCryptorRelease },
    { "_CCCryptorUpdate",                    (void *)shim_CCCryptorUpdate },
    { "_CC_MD2_Final",                       (void *)shim_CC_MD24_Final },
    { "_CC_MD2_Init",                        (void *)shim_CC_MD24_Init },
    { "_CC_MD2_Update",                      (void *)shim_CC_MD24_Update },
    { "_CC_MD4_Final",                       (void *)shim_CC_MD24_Final },
    { "_CC_MD4_Init",                        (void *)shim_CC_MD24_Init },
    { "_CC_MD4_Update",                      (void *)shim_CC_MD24_Update },
    { "_CC_MD5_Final",                       (void *)shim_CC_MD5_Final },
    { "_CC_MD5_Init",                        (void *)shim_CC_MD5_Init },
    { "_CC_MD5_Update",                      (void *)shim_CC_MD5_Update },
    { "_CC_SHA1_Final",                      (void *)shim_CC_SHA1_Final },
    { "_CC_SHA1_Init",                       (void *)shim_CC_SHA1_Init },
    { "_CC_SHA1_Update",                     (void *)shim_CC_SHA1_Update },
    { "_CC_SHA256_Final",                    (void *)shim_CC_SHA256_Final },
    { "_CC_SHA256_Init",                     (void *)shim_CC_SHA256_Init },
    { "_CC_SHA256_Update",                   (void *)shim_CC_SHA256_Update },
    { "_CC_SHA384_Final",                    (void *)shim_CC_SHA384_Final },
    { "_CC_SHA384_Init",                     (void *)shim_CC_SHA384_Init },
    { "_CC_SHA384_Update",                   (void *)shim_CC_SHA512_Update },
    { "_CC_SHA512_Final",                    (void *)shim_CC_SHA512_Final },
    { "_CC_SHA512_Init",                     (void *)shim_CC_SHA512_Init },
    { "_CC_SHA512_Update",                   (void *)shim_CC_SHA512_Update },

    /* SSL* offline stubs */
    { "_SSLClose",                           (void *)shim_sec_err },
    { "_SSLCopyPeerTrust",                   (void *)shim_sec_err },
    { "_SSLCreateContext",                   (void *)shim_sec_null },
    { "_SSLGetNegotiatedCipher",             (void *)shim_sec_err },
    { "_SSLGetNegotiatedProtocolVersion",    (void *)shim_sec_err },
    { "_SSLGetPeerDomainName",               (void *)shim_sec_err },
    { "_SSLGetPeerDomainNameLength",         (void *)shim_sec_err },
    { "_SSLHandshake",                       (void *)shim_sec_err },
    { "_SSLRead",                            (void *)shim_sec_err },
    { "_SSLSetCertificate",                  (void *)shim_sec_err },
    { "_SSLSetClientSideAuthenticate",       (void *)shim_sec_err },
    { "_SSLSetConnection",                   (void *)shim_sec_err },
    { "_SSLSetEnabledCiphers",               (void *)shim_sec_err },
    { "_SSLSetIOFuncs",                      (void *)shim_sec_err },
    { "_SSLSetPeerDomainName",               (void *)shim_sec_err },
    { "_SSLSetProtocolVersionMax",           (void *)shim_sec_err },
    { "_SSLSetProtocolVersionMin",           (void *)shim_sec_err },
    { "_SSLSetSessionOption",                (void *)shim_sec_err },
    { "_SSLWrite",                           (void *)shim_sec_err },

    /* Sec* offline stubs */
    { "_SecCertificateCopyData",             (void *)shim_sec_null },
    { "_SecCertificateCopySubjectSummary",   (void *)shim_sec_null },
    { "_SecCertificateCreateWithData",       (void *)shim_sec_null },
    { "_SecCertificateGetTypeID",            (void *)shim_sec_zero },
    { "_SecIdentityCopyCertificate",         (void *)shim_sec_err },
    { "_SecIdentityGetTypeID",               (void *)shim_sec_zero },
    { "_SecItemCopyMatching",                (void *)shim_sec_err },
    { "_SecKeyGetTypeID",                    (void *)shim_sec_zero },
    { "_SecPKCS12Import",                    (void *)shim_sec_err },
    { "_SecPolicyCreateSSL",                 (void *)shim_sec_null },
    { "_SecRandomCopyBytes",                 (void *)shim_SecRandomCopyBytes },
    { "_SecTrustCreateWithCertificates",     (void *)shim_sec_err },
    { "_SecTrustEvaluate",                   (void *)shim_sec_err },
    { "_SecTrustGetCertificateAtIndex",      (void *)shim_sec_null },
    { "_SecTrustGetCertificateCount",        (void *)shim_sec_zero },
    { "_SecTrustSetAnchorCertificates",      (void *)shim_sec_err },
    { "_SecTrustSetAnchorCertificatesOnly",  (void *)shim_sec_err },
};

const dust_sym_t *dust_get_crypto_symbols(size_t *count) {
    if (count) *count = sizeof(g_crypto_syms) / sizeof(g_crypto_syms[0]);
    return g_crypto_syms;
}
