/* Criptografía del cifrado con clave pública de Meshtastic: SHA-256, HMAC, X25519, AES-256-CCM. GPL-3.0-or-later.
 * X25519 derivado de TweetNaCl (Bernstein, Lange, Schwabe y otros; dominio público). Ver nucleo_cripto.h. */
#include "nucleo_cripto.h"
#include "aes_ctr.h"
#include <string.h>

/* ------------------------------------------------------------------ SHA-256 (FIPS 180-4) */
static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

#define ROTR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_block(nc_sha256_t *s, const uint8_t *p)
{
    uint32_t w[64], a, b, c, d, e, f, g, h;
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROTR(w[i - 15], 7) ^ ROTR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROTR(w[i - 2], 17) ^ ROTR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = s->h[0]; b = s->h[1]; c = s->h[2]; d = s->h[3];
    e = s->h[4]; f = s->h[5]; g = s->h[6]; h = s->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = h + (ROTR(e, 6) ^ ROTR(e, 11) ^ ROTR(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
        uint32_t t2 = (ROTR(a, 2) ^ ROTR(a, 13) ^ ROTR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d;
    s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}

void nc_sha256_init(nc_sha256_t *s)
{
    static const uint32_t h0[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memcpy(s->h, h0, sizeof(h0));
    s->n = 0;
    s->blen = 0;
}

void nc_sha256_update(nc_sha256_t *s, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    s->n += len;
    while (len) {
        size_t k = 64 - s->blen < len ? 64 - s->blen : len;
        memcpy(s->buf + s->blen, p, k);
        s->blen += k;
        p += k;
        len -= k;
        if (s->blen == 64) {
            sha256_block(s, s->buf);
            s->blen = 0;
        }
    }
}

void nc_sha256_final(nc_sha256_t *s, uint8_t out[32])
{
    uint64_t bits = s->n * 8;
    uint8_t pad = 0x80, z = 0, l[8];
    nc_sha256_update(s, &pad, 1);
    while (s->blen != 56)
        nc_sha256_update(s, &z, 1);
    for (int i = 0; i < 8; i++)
        l[i] = (uint8_t)(bits >> (56 - 8 * i));
    nc_sha256_update(s, l, 8);
    for (int i = 0; i < 8; i++) {
        out[4 * i] = (uint8_t)(s->h[i] >> 24);
        out[4 * i + 1] = (uint8_t)(s->h[i] >> 16);
        out[4 * i + 2] = (uint8_t)(s->h[i] >> 8);
        out[4 * i + 3] = (uint8_t)s->h[i];
    }
}

void nc_sha256(const void *data, size_t len, uint8_t out[32])
{
    nc_sha256_t s;
    nc_sha256_init(&s);
    nc_sha256_update(&s, data, len);
    nc_sha256_final(&s, out);
}

void nc_hmac_sha256(const uint8_t *key, size_t klen, const uint8_t *data, size_t len, uint8_t out[32])
{
    uint8_t k[64], pad[64], inner[32];
    memset(k, 0, sizeof(k));
    if (klen > 64)
        nc_sha256(key, klen, k);
    else
        memcpy(k, key, klen);
    nc_sha256_t s;
    for (int i = 0; i < 64; i++)
        pad[i] = k[i] ^ 0x36;
    nc_sha256_init(&s);
    nc_sha256_update(&s, pad, 64);
    nc_sha256_update(&s, data, len);
    nc_sha256_final(&s, inner);
    for (int i = 0; i < 64; i++)
        pad[i] = k[i] ^ 0x5c;
    nc_sha256_init(&s);
    nc_sha256_update(&s, pad, 64);
    nc_sha256_update(&s, inner, 32);
    nc_sha256_final(&s, out);
}

/* ------------------------------------------------------------------ X25519 (TweetNaCl) */
typedef int64_t gf[16];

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
    for (int i = 0; i < 16; i++)
        t[i] = n[i];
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
    for (int a = 0; a < 16; a++)
        c[a] = in[a];
    for (int a = 253; a >= 0; a--) {
        fsq(c, c);
        if (a != 2 && a != 4)
            fmul(c, c, in);
    }
    for (int a = 0; a < 16; a++)
        o[a] = c[a];
}

void nc_x25519(uint8_t out[32], const uint8_t scalar[32], const uint8_t point[32])
{
    static const gf k121665 = {0xDB41, 1};
    uint8_t z[32];
    int64_t x[80];
    gf a, b, c, d, e, f;
    memcpy(z, scalar, 32);
    z[31] = (uint8_t)((scalar[31] & 127) | 64);
    z[0] &= 248;
    unpack25519(x, point);
    for (int i = 0; i < 16; i++) {
        b[i] = x[i];
        d[i] = a[i] = c[i] = 0;
    }
    a[0] = d[0] = 1;
    for (int i = 254; i >= 0; --i) {
        int r = (z[i >> 3] >> (i & 7)) & 1;
        sel25519(a, b, r);
        sel25519(c, d, r);
        fadd(e, a, c);
        fsub(a, a, c);
        fadd(c, b, d);
        fsub(b, b, d);
        fsq(d, e);
        fsq(f, a);
        fmul(a, c, a);
        fmul(c, b, e);
        fadd(e, a, c);
        fsub(a, a, c);
        fsq(b, a);
        fsub(c, d, f);
        fmul(a, c, k121665);
        fadd(a, a, d);
        fmul(c, c, a);   /* z2 = E * (AA + a24 * E) */
        fmul(a, d, f);   /* x2 = AA * BB */
        fmul(d, b, x);
        fsq(b, e);
        sel25519(a, b, r);
        sel25519(c, d, r);
    }
    for (int i = 0; i < 16; i++) {
        x[i + 16] = a[i];
        x[i + 32] = c[i];
        x[i + 48] = b[i];
        x[i + 64] = d[i];
    }
    inv25519(x + 32, x + 32);
    fmul(x + 16, x + 16, x + 32);
    pack25519(out, x + 16);
    memset(z, 0, sizeof(z));
}

/* ------------------------------------------------------------------ AES-256-CCM (L = 2), como aes-ccm.cpp */
static void put_be16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }

static void ccm_mac(const nucleo_aes256_t *k, const uint8_t nonce[13], size_t m, const uint8_t *msg, size_t len,
                    uint8_t x[16])
{
    x[0] = (uint8_t)((((m - 2) / 2) << 3) | 1);   /* sin datos asociados, M', L' = 1 */
    memcpy(x + 1, nonce, 13);
    put_be16(x + 14, (uint16_t)len);
    nucleo_aes256_block(k, x);
    for (size_t i = 0; i < len; i += 16) {
        size_t l = len - i < 16 ? len - i : 16;
        for (size_t j = 0; j < l; j++)
            x[j] ^= msg[i + j];
        nucleo_aes256_block(k, x);
    }
}

static void ccm_ctr(const nucleo_aes256_t *k, const uint8_t nonce[13], const uint8_t *in, size_t len, uint8_t *out,
                    uint8_t s0[16])
{
    uint8_t a[16], s[16];
    a[0] = 1;   /* L' */
    memcpy(a + 1, nonce, 13);
    put_be16(a + 14, 0);
    memcpy(s0, a, 16);
    nucleo_aes256_block(k, s0);
    for (size_t i = 0, ctr = 1; i < len; i += 16, ctr++) {
        put_be16(a + 14, (uint16_t)ctr);
        memcpy(s, a, 16);
        nucleo_aes256_block(k, s);
        size_t l = len - i < 16 ? len - i : 16;
        for (size_t j = 0; j < l; j++)
            out[i + j] = in[i + j] ^ s[j];
    }
}

void nc_ccm_encrypt(const uint8_t key[32], const uint8_t nonce[13], size_t m, const uint8_t *in, size_t len,
                    uint8_t *out, uint8_t *tag)
{
    nucleo_aes256_t k;
    uint8_t x[16], s0[16];
    nucleo_aes256_init(&k, key);
    ccm_mac(&k, nonce, m, in, len, x);
    ccm_ctr(&k, nonce, in, len, out, s0);
    for (size_t i = 0; i < m; i++)
        tag[i] = x[i] ^ s0[i];
    memset(&k, 0, sizeof(k));
}

int nc_ccm_decrypt(const uint8_t key[32], const uint8_t nonce[13], size_t m, const uint8_t *in, size_t len,
                   const uint8_t *tag, uint8_t *out)
{
    nucleo_aes256_t k;
    uint8_t x[16], s0[16], d = 0;
    nucleo_aes256_init(&k, key);
    ccm_ctr(&k, nonce, in, len, out, s0);
    ccm_mac(&k, nonce, m, out, len, x);
    for (size_t i = 0; i < m; i++)
        d |= (uint8_t)(x[i] ^ s0[i] ^ tag[i]);   /* comparación en tiempo constante */
    memset(&k, 0, sizeof(k));
    if (d) {
        memset(out, 0, len);
        return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------ PKI de Meshtastic */
static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

void nucleo_pki_keypair(uint8_t priv[32], uint8_t pub[32])
{
    static const uint8_t base[32] = {9};
    priv[0] &= 248;
    priv[31] = (uint8_t)((priv[31] & 127) | 64);
    nc_x25519(pub, priv, base);
}

int nucleo_pki_shared(const uint8_t priv[32], const uint8_t peer_pub[32], uint8_t shared[32])
{
    uint8_t dh[32], z = 0;
    nc_x25519(dh, priv, peer_pub);
    for (int i = 0; i < 32; i++)
        z |= dh[i];
    if (!z)   /* punto débil (orden pequeño): Curve25519::dh2 lo rechaza */
        return 0;
    nc_sha256(dh, 32, shared);
    memset(dh, 0, sizeof(dh));
    return 1;
}

/* CryptoEngine::initNonce: id (64 bits LE) | from (LE32), y el nonce extra encima de los bytes 4..7 */
static void pki_nonce(uint8_t nonce[13], uint32_t from, uint32_t id, uint32_t extra)
{
    put_le32(nonce, id);
    put_le32(nonce + 4, extra);
    put_le32(nonce + 8, from);
    nonce[12] = 0;
}

void nucleo_pki_encrypt(const uint8_t shared[32], uint32_t from, uint32_t id, uint32_t extra_nonce, const uint8_t *in,
                        size_t len, uint8_t *out)
{
    uint8_t nonce[13];
    pki_nonce(nonce, from, id, extra_nonce);
    nc_ccm_encrypt(shared, nonce, 8, in, len, out, out + len);
    put_le32(out + len + 8, extra_nonce);
}

int nucleo_pki_decrypt(const uint8_t shared[32], uint32_t from, uint32_t id, const uint8_t *in, size_t len,
                       uint8_t *out)
{
    if (len <= NUCLEO_PKI_OVERHEAD)
        return 0;
    size_t clen = len - NUCLEO_PKI_OVERHEAD;
    uint8_t nonce[13];
    pki_nonce(nonce, from, id, get_le32(in + clen + 8));
    return nc_ccm_decrypt(shared, nonce, 8, in, clen, in + clen, out);
}

void nucleo_ack_proof(const uint8_t shared[32], uint32_t ack_from, uint32_t ack_to, uint32_t request_id,
                      const uint8_t *routing, size_t routing_len, uint8_t proof[NUCLEO_ACK_PROOF_LEN])
{
    uint8_t msg[15 + 64], mac[32];
    if (routing_len > 64)
        routing_len = 64;
    memcpy(msg, "ack", 3);
    put_le32(msg + 3, ack_from);
    put_le32(msg + 7, ack_to);
    put_le32(msg + 11, request_id);
    memcpy(msg + 15, routing, routing_len);
    nc_hmac_sha256(shared, 32, msg, 15 + routing_len, mac);
    memcpy(proof, mac, NUCLEO_ACK_PROOF_LEN);
}
