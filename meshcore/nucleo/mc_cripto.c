/* Criptografía de MeshCore. Ver mc_cripto.h. GPL-3.0-or-later.
 * Ed25519 y aritmética de cuerpo derivados de TweetNaCl (Bernstein y otros, dominio público). */
#include "mc_cripto.h"
#include "nucleo_cripto.h"   /* nc_sha256, nc_hmac_sha256, nc_x25519 (nucleo/src/cripto.c, sin cambios) */
#include <string.h>

/* ------------------------------------------------------------------ SHA-512 (FIPS 180-4) */
static const uint64_t K512[80] = {
    0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL,
    0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL,
    0xd807aa98a3030242ULL, 0x12835b0145706fbeULL, 0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
    0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL, 0xc19bf174cf692694ULL,
    0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
    0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL,
    0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL, 0x06ca6351e003826fULL, 0x142929670a0e6e70ULL,
    0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
    0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL,
    0xd192e819d6ef5218ULL, 0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
    0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL, 0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL,
    0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL,
    0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL,
    0xca273eceea26619cULL, 0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL,
    0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL, 0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
    0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL, 0x431d67c49c100d4cULL,
    0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL,
};

#define ROTR64(x, n) (((x) >> (n)) | ((x) << (64 - (n))))

static void sha512_block(mc_sha512_t *s, const uint8_t *p)
{
    uint64_t w[80], a, b, c, d, e, f, g, h;
    for (int i = 0; i < 16; i++) {
        w[i] = 0;
        for (int j = 0; j < 8; j++)
            w[i] = (w[i] << 8) | p[8 * i + j];
    }
    for (int i = 16; i < 80; i++) {
        uint64_t s0 = ROTR64(w[i - 15], 1) ^ ROTR64(w[i - 15], 8) ^ (w[i - 15] >> 7);
        uint64_t s1 = ROTR64(w[i - 2], 19) ^ ROTR64(w[i - 2], 61) ^ (w[i - 2] >> 6);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = s->h[0]; b = s->h[1]; c = s->h[2]; d = s->h[3];
    e = s->h[4]; f = s->h[5]; g = s->h[6]; h = s->h[7];
    for (int i = 0; i < 80; i++) {
        uint64_t t1 = h + (ROTR64(e, 14) ^ ROTR64(e, 18) ^ ROTR64(e, 41)) + ((e & f) ^ (~e & g)) + K512[i] + w[i];
        uint64_t t2 = (ROTR64(a, 28) ^ ROTR64(a, 34) ^ ROTR64(a, 39)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d;
    s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}

void mc_sha512_init(mc_sha512_t *s)
{
    static const uint64_t iv[8] = {
        0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL, 0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL,
        0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL, 0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL,
    };
    memcpy(s->h, iv, sizeof(iv));
    s->n = 0;
    s->blen = 0;
}

void mc_sha512_update(mc_sha512_t *s, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    s->n += len;
    while (len) {
        size_t k = 128 - s->blen;
        if (k > len)
            k = len;
        memcpy(s->buf + s->blen, p, k);
        s->blen += k;
        p += k;
        len -= k;
        if (s->blen == 128) {
            sha512_block(s, s->buf);
            s->blen = 0;
        }
    }
}

void mc_sha512_final(mc_sha512_t *s, uint8_t out[64])
{
    uint64_t bits = s->n * 8;
    uint8_t pad = 0x80, z = 0, l[16] = {0};
    mc_sha512_update(s, &pad, 1);
    while (s->blen != 112)
        mc_sha512_update(s, &z, 1);
    for (int i = 0; i < 8; i++)
        l[15 - i] = (uint8_t)(bits >> (8 * i));   /* longitud de 128 bits; los 64 altos, a cero */
    mc_sha512_update(s, l, 16);
    for (int i = 0; i < 8; i++)
        for (int j = 0; j < 8; j++)
            out[8 * i + j] = (uint8_t)(s->h[i] >> (56 - 8 * j));
    memset(s, 0, sizeof(*s));
}

void mc_sha512(const void *data, size_t len, uint8_t out[64])
{
    mc_sha512_t s;
    mc_sha512_init(&s);
    mc_sha512_update(&s, data, len);
    mc_sha512_final(&s, out);
}

/* ------------------------------------------------------------------ cuerpo GF(2^255 - 19) (TweetNaCl) */
typedef int64_t gf[16];

static const gf gf0 = {0}, gf1 = {1};
static const gf D = {0x78a3, 0x1359, 0x4dca, 0x75eb, 0xd8ab, 0x4141, 0x0a4d, 0x0070,
                     0xe898, 0x7779, 0x4079, 0x8cc7, 0xfe73, 0x2b6f, 0x6cee, 0x5203};
static const gf D2 = {0xf159, 0x26b2, 0x9b94, 0xebd6, 0xb156, 0x8283, 0x149a, 0x00e0,
                      0xd130, 0xeef3, 0x80f2, 0x198e, 0xfce7, 0x56df, 0xd9dc, 0x2406};
static const gf X = {0xd51a, 0x8f25, 0x2d60, 0xc956, 0xa7b2, 0x9525, 0xc760, 0x692c,
                     0xdc5c, 0xfdd6, 0xe231, 0xc0a4, 0x53fe, 0xcd6e, 0x36d3, 0x2169};
static const gf Y = {0x6658, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666,
                     0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666};
static const gf I = {0xa0b0, 0x4a0e, 0x1b27, 0xc4ee, 0xe478, 0xad2f, 0x1806, 0x2f43,
                     0xd7a7, 0x3dfb, 0x0099, 0x2b4d, 0xdf0b, 0x4fc1, 0x2480, 0x2b83};

static void set25519(gf r, const gf a) { memcpy(r, a, sizeof(gf)); }

static void car25519(gf o)
{
    for (int i = 0; i < 16; i++) {
        o[i] += (int64_t)1 << 16;
        int64_t c = o[i] >> 16;
        o[(i + 1) * (i < 15)] += c - 1 + 37 * (c - 1) * (i == 15);
        o[i] -= c * 65536;
    }
}

static void sel25519(gf p, gf q, int b)
{
    int64_t c = ~(int64_t)(b - 1);
    for (int i = 0; i < 16; i++) {
        int64_t t = c & (p[i] ^ q[i]);
        p[i] ^= t;
        q[i] ^= t;
    }
}

static void pack25519(uint8_t *o, const gf n)
{
    gf m, t;
    set25519(t, n);
    car25519(t);
    car25519(t);
    car25519(t);
    for (int j = 0; j < 2; j++) {
        m[0] = t[0] - 0xffed;
        for (int i = 1; i < 15; i++) {
            m[i] = t[i] - 0xffff - ((m[i - 1] >> 16) & 1);
            m[i - 1] &= 0xffff;
        }
        m[15] = t[15] - 0x7fff - ((m[14] >> 16) & 1);
        int b = (int)((m[15] >> 16) & 1);
        m[14] &= 0xffff;
        sel25519(t, m, 1 - b);
    }
    for (int i = 0; i < 16; i++) {
        o[2 * i] = (uint8_t)(t[i] & 0xff);
        o[2 * i + 1] = (uint8_t)(t[i] >> 8);
    }
}

static void unpack25519(gf o, const uint8_t *n)
{
    for (int i = 0; i < 16; i++)
        o[i] = n[2 * i] + ((int64_t)n[2 * i + 1] << 8);
    o[15] &= 0x7fff;
}

/* 0 si son iguales (en tiempo constante) */
static int verify32(const uint8_t *x, const uint8_t *y)
{
    unsigned d = 0;
    for (int i = 0; i < 32; i++)
        d |= x[i] ^ y[i];
    return (1 & ((d - 1) >> 8)) - 1;
}

static int neq25519(const gf a, const gf b)
{
    uint8_t c[32], d[32];
    pack25519(c, a);
    pack25519(d, b);
    return verify32(c, d);
}

static uint8_t par25519(const gf a)
{
    uint8_t d[32];
    pack25519(d, a);
    return d[0] & 1;
}

static void fadd(gf o, const gf a, const gf b) { for (int i = 0; i < 16; i++) o[i] = a[i] + b[i]; }
static void fsub(gf o, const gf a, const gf b) { for (int i = 0; i < 16; i++) o[i] = a[i] - b[i]; }

static void fmul(gf o, const gf a, const gf b)
{
    int64_t t[31];
    for (int i = 0; i < 31; i++)
        t[i] = 0;
    for (int i = 0; i < 16; i++)
        for (int j = 0; j < 16; j++)
            t[i + j] += a[i] * b[j];
    for (int i = 0; i < 15; i++)
        t[i] += 38 * t[i + 16];
    for (int i = 0; i < 16; i++)
        o[i] = t[i];
    car25519(o);
    car25519(o);
}

static void fsq(gf o, const gf a) { fmul(o, a, a); }

static void inv25519(gf o, const gf in)
{
    gf c;
    set25519(c, in);
    for (int a = 253; a >= 0; a--) {
        fsq(c, c);
        if (a != 2 && a != 4)
            fmul(c, c, in);
    }
    set25519(o, c);
}

static void pow2523(gf o, const gf in)
{
    gf c;
    set25519(c, in);
    for (int a = 250; a >= 0; a--) {
        fsq(c, c);
        if (a != 1)
            fmul(c, c, in);
    }
    set25519(o, c);
}

/* ------------------------------------------------------------------ curva de Edwards (coordenadas extendidas) */
static void ge_add(gf p[4], gf q[4])
{
    gf a, b, c, d, t, e, f, g, h;
    fsub(a, p[1], p[0]);
    fsub(t, q[1], q[0]);
    fmul(a, a, t);
    fadd(b, p[0], p[1]);
    fadd(t, q[0], q[1]);
    fmul(b, b, t);
    fmul(c, p[3], q[3]);
    fmul(c, c, D2);
    fmul(d, p[2], q[2]);
    fadd(d, d, d);
    fsub(e, b, a);
    fsub(f, d, c);
    fadd(g, d, c);
    fadd(h, b, a);
    fmul(p[0], e, f);
    fmul(p[1], h, g);
    fmul(p[2], g, f);
    fmul(p[3], e, h);
}

static void ge_cswap(gf p[4], gf q[4], uint8_t b)
{
    for (int i = 0; i < 4; i++)
        sel25519(p[i], q[i], b);
}

static void ge_pack(uint8_t *r, gf p[4])
{
    gf tx, ty, zi;
    inv25519(zi, p[2]);
    fmul(tx, p[0], zi);
    fmul(ty, p[1], zi);
    pack25519(r, ty);
    r[31] ^= (uint8_t)(par25519(tx) << 7);
}

static void ge_scalarmult(gf p[4], gf q[4], const uint8_t *s)
{
    set25519(p[0], gf0);
    set25519(p[1], gf1);
    set25519(p[2], gf1);
    set25519(p[3], gf0);
    for (int i = 255; i >= 0; --i) {
        uint8_t b = (s[i / 8] >> (i & 7)) & 1;
        ge_cswap(p, q, b);
        ge_add(q, p);
        ge_add(p, p);
        ge_cswap(p, q, b);
    }
}

static void ge_scalarbase(gf p[4], const uint8_t *s)
{
    gf q[4];
    set25519(q[0], X);
    set25519(q[1], Y);
    set25519(q[2], gf1);
    fmul(q[3], X, Y);
    ge_scalarmult(p, q, s);
}

/* Punto a partir de su codificación, cambiado de signo (para verificar). 0 si va bien. */
static int ge_unpackneg(gf r[4], const uint8_t p[32])
{
    gf t, chk, num, den, den2, den4, den6;
    set25519(r[2], gf1);
    unpack25519(r[1], p);
    fsq(num, r[1]);
    fmul(den, num, D);
    fsub(num, num, r[2]);
    fadd(den, r[2], den);
    fsq(den2, den);
    fsq(den4, den2);
    fmul(den6, den4, den2);
    fmul(t, den6, num);
    fmul(t, t, den);
    pow2523(t, t);
    fmul(t, t, num);
    fmul(t, t, den);
    fmul(t, t, den);
    fmul(r[0], t, den);
    fsq(chk, r[0]);
    fmul(chk, chk, den);
    if (neq25519(chk, num))
        fmul(r[0], r[0], I);
    fsq(chk, r[0]);
    fmul(chk, chk, den);
    if (neq25519(chk, num))
        return -1;
    if (par25519(r[0]) == (p[31] >> 7))
        fsub(r[0], gf0, r[0]);
    fmul(r[3], r[0], r[1]);
    return 0;
}

/* ------------------------------------------------------------------ escalares módulo L */
static const int64_t L[32] = {0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58, 0xd6, 0x9c, 0xf7,
                              0xa2, 0xde, 0xf9, 0xde, 0x14, 0,    0,    0,    0,    0,    0,
                              0,    0,    0,    0,    0,    0,    0,    0,    0,    0x10};

static void modL(uint8_t *r, int64_t x[64])
{
    int64_t carry;
    int i, j;
    for (i = 63; i >= 32; --i) {
        carry = 0;
        for (j = i - 32; j < i - 12; ++j) {
            x[j] += carry - 16 * x[i] * L[j - (i - 32)];
            carry = (x[j] + 128) >> 8;
            x[j] -= carry * 256;
        }
        x[j] += carry;
        x[i] = 0;
    }
    carry = 0;
    for (j = 0; j < 32; j++) {
        x[j] += carry - (x[31] >> 4) * L[j];
        carry = x[j] >> 8;
        x[j] &= 255;
    }
    for (j = 0; j < 32; j++)
        x[j] -= carry * L[j];
    for (i = 0; i < 32; i++) {
        x[i + 1] += x[i] >> 8;
        r[i] = (uint8_t)(x[i] & 255);
    }
}

static void reduce(uint8_t r[64])
{
    int64_t x[64];
    for (int i = 0; i < 64; i++)
        x[i] = r[i];
    memset(r, 0, 64);
    modL(r, x);
}

/* 1 si s < L (firma canónica, RFC 8032 5.1.7) */
static int scalar_canonical(const uint8_t s[32])
{
    for (int i = 31; i >= 0; i--) {
        if (s[i] < L[i])
            return 1;
        if (s[i] > L[i])
            return 0;
    }
    return 0;
}

/* ------------------------------------------------------------------ Ed25519 */
void mc_ed25519_derive_pub(const uint8_t prv[MC_PRV_KEY], uint8_t pub[MC_PUB_KEY])
{
    gf p[4];
    ge_scalarbase(p, prv);
    ge_pack(pub, p);
}

void mc_ed25519_keypair(const uint8_t seed[MC_SEED], uint8_t prv[MC_PRV_KEY], uint8_t pub[MC_PUB_KEY])
{
    mc_sha512(seed, MC_SEED, prv);
    prv[0] &= 248;
    prv[31] &= 63;
    prv[31] |= 64;
    mc_ed25519_derive_pub(prv, pub);
}

int mc_identity_ok(const uint8_t pub[MC_PUB_KEY]) { return pub[0] != 0x00 && pub[0] != 0xFF; }

void mc_ed25519_sign(uint8_t sig[MC_SIG], const uint8_t *msg, size_t len, const uint8_t pub[MC_PUB_KEY],
                     const uint8_t prv[MC_PRV_KEY])
{
    uint8_t r[64], h[64];
    int64_t x[64];
    gf p[4];
    mc_sha512_t s;
    mc_sha512_init(&s);
    mc_sha512_update(&s, prv + 32, 32);
    mc_sha512_update(&s, msg, len);
    mc_sha512_final(&s, r);
    reduce(r);
    ge_scalarbase(p, r);
    ge_pack(sig, p);
    mc_sha512_init(&s);
    mc_sha512_update(&s, sig, 32);
    mc_sha512_update(&s, pub, 32);
    mc_sha512_update(&s, msg, len);
    mc_sha512_final(&s, h);
    reduce(h);
    for (int i = 0; i < 64; i++)
        x[i] = 0;
    for (int i = 0; i < 32; i++)
        x[i] = r[i];
    for (int i = 0; i < 32; i++)
        for (int j = 0; j < 32; j++)
            x[i + j] += h[i] * (int64_t)prv[j];
    modL(sig + 32, x);
    memset(r, 0, sizeof(r));
}

int mc_ed25519_verify(const uint8_t sig[MC_SIG], const uint8_t *msg, size_t len, const uint8_t pub[MC_PUB_KEY])
{
    uint8_t h[64], t[32];
    gf p[4], q[4];
    mc_sha512_t s;
    if (!scalar_canonical(sig + 32))
        return 0;
    if (ge_unpackneg(q, pub))
        return 0;
    mc_sha512_init(&s);
    mc_sha512_update(&s, sig, 32);
    mc_sha512_update(&s, pub, 32);
    mc_sha512_update(&s, msg, len);
    mc_sha512_final(&s, h);
    reduce(h);
    ge_scalarmult(p, q, h);
    ge_scalarbase(q, sig + 32);
    ge_add(p, q);
    ge_pack(t, p);
    return verify32(sig, t) == 0;
}

/* ------------------------------------------------------------------ clave compartida (ed25519_key_exchange) */
int mc_shared_secret(uint8_t out[MC_SECRET], const uint8_t peer_pub[MC_PUB_KEY], const uint8_t prv[MC_PRV_KEY])
{
    /* Edwards -> Montgomery: u = (1 + y) / (1 - y) */
    gf y, one, num, den;
    uint8_t u[32];
    unpack25519(y, peer_pub);
    set25519(one, gf1);
    fadd(num, one, y);
    fsub(den, one, y);
    inv25519(den, den);
    fmul(num, num, den);
    pack25519(u, num);
    nc_x25519(out, prv, u);   /* recorta el escalar igual que ed25519_key_exchange */
    uint8_t z = 0;
    for (int i = 0; i < MC_SECRET; i++)
        z |= out[i];
    return z != 0;
}

/* ------------------------------------------------------------------ cifrado + MAC (Utils.cpp) */
size_t mc_encrypt_then_mac(const uint8_t secret[MC_SECRET], uint8_t *out, const uint8_t *in, size_t len)
{
    size_t full = len / MC_BLOCK * MC_BLOCK, enc = (len + MC_BLOCK - 1) / MC_BLOCK * MC_BLOCK;
    uint8_t mac[32], tail[MC_BLOCK] = {0};
    memcpy(tail, in + full, len - full);   /* antes de mover: in y out pueden solaparse */
    memmove(out + MC_MAC, in, full);
    if (enc > full)
        memcpy(out + MC_MAC + full, tail, MC_BLOCK);
    mc_aes128_ecb(secret, out + MC_MAC, out + MC_MAC, enc, 0);
    nc_hmac_sha256(secret, MC_SECRET, out + MC_MAC, enc, mac);
    memcpy(out, mac, MC_MAC);
    return MC_MAC + enc;
}

size_t mc_mac_then_decrypt(const uint8_t secret[MC_SECRET], uint8_t *out, const uint8_t *in, size_t len)
{
    uint8_t mac[32];
    if (len <= MC_MAC || (len - MC_MAC) % MC_BLOCK != 0)
        return 0;
    nc_hmac_sha256(secret, MC_SECRET, in + MC_MAC, len - MC_MAC, mac);
    if (((mac[0] ^ in[0]) | (mac[1] ^ in[1])) != 0)
        return 0;
    mc_aes128_ecb(secret, in + MC_MAC, out, len - MC_MAC, 1);
    return len - MC_MAC;
}

/* ------------------------------------------------------------------ canales */
uint8_t mc_channel_hash(const uint8_t *key, size_t len)
{
    uint8_t h[32];
    nc_sha256(key, len, h);
    return h[0];
}

void mc_channel_secret(const uint8_t *key, size_t len, uint8_t secret[MC_SECRET])
{
    memset(secret, 0, MC_SECRET);
    memcpy(secret, key, len > MC_SECRET ? MC_SECRET : len);
}

void mc_hashtag_key(const char *name, uint8_t key[16])
{
    uint8_t h[32];
    nc_sha256(name, strlen(name), h);
    memcpy(key, h, 16);
}
