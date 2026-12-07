/* Pruebas de la criptografía PKI con vectores conocidos. GPL-3.0-or-later.
 * SHA-256: FIPS 180-4 y los del firmware de Meshtastic (test/test_crypto). HMAC: RFC 4231. X25519: RFC 7748 y
 * Wycheproof (los mismos que usa el firmware). PKI: el paquete de radio real del test oficial test_PKC. */
#include "aes_ctr.h"
#include "nucleo_cripto.h"
#include <stdio.h>
#include <string.h>

static int fallos;
#define CHECK(c) do { if (!(c)) { fallos++; printf("FALLO %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static size_t hex(uint8_t *out, const char *h)
{
    size_t n = 0;
    while (h[0] && h[1]) {
        unsigned v;
        sscanf(h, "%2x", &v);
        out[n++] = (uint8_t)v;
        h += 2;
    }
    return n;
}

static int igual_hex(const uint8_t *b, const char *h)
{
    uint8_t e[256];
    size_t n = hex(e, h);
    return memcmp(b, e, n) == 0;
}

int main(void)
{
    uint8_t o[64], k[32], p[32], b[128], d[128];

    /* SHA-256 */
    nc_sha256("", 0, o);
    CHECK(igual_hex(o, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    nc_sha256("abc", 3, o);
    CHECK(igual_hex(o, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    b[0] = 0xd3;
    nc_sha256(b, 1, o);
    CHECK(igual_hex(o, "28969cdfa74a12c82f3bad960b0b000aca2ac329deea5c2328ebc6f2ba9802c1"));
    nc_sha256("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", 56, o);   /* dos bloques */
    CHECK(igual_hex(o, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));

    /* HMAC-SHA256, RFC 4231 caso 2 */
    nc_hmac_sha256((const uint8_t *)"Jefe", 4, (const uint8_t *)"what do ya want for nothing?", 28, o);
    CHECK(igual_hex(o, "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"));

    /* AES-256 por bloques (FIPS 197 / SP 800-38A) */
    nucleo_aes256_t a;
    hex(k, "603DEB1015CA71BE2B73AEF0857D77811F352C073B6108D72D9810A30914DFF4");
    nucleo_aes256_init(&a, k);
    hex(b, "6BC1BEE22E409F96E93D7E117393172A");
    nucleo_aes256_block(&a, b);
    CHECK(igual_hex(b, "F3EED1BDB5D2A03C064B5A7E3DB181F8"));

    /* X25519, RFC 7748 6.1: claves públicas y secreto de Alice y Bob */
    uint8_t ap[32], bp[32], apub[32], bpub[32];
    hex(ap, "77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a");
    hex(bp, "5dab087e624a8a4b79e17f8b83800ee66f3bb1292618b6fd1c2f8b27ff88e0eb");
    nucleo_pki_keypair(ap, apub);
    nucleo_pki_keypair(bp, bpub);
    CHECK(igual_hex(apub, "8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a"));
    CHECK(igual_hex(bpub, "de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f"));
    nc_x25519(o, ap, bpub);
    CHECK(igual_hex(o, "4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742"));
    nc_x25519(o, bp, apub);
    CHECK(igual_hex(o, "4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742"));

    /* X25519, Wycheproof (los del firmware, test_DH25519) */
    hex(p, "504a36999f489cd2fdbc08baff3d88fa00569ba986cba22548ffde80f9806829");
    hex(k, "c8a9d5a91091ad851c668b0736c1c9a02936c0d3ad62670858088047ba057475");
    nc_x25519(o, k, p);
    CHECK(igual_hex(o, "436a2c040cf45fea9b29a0cb81b1f41458f863d0d61b453d0a982720d6d61320"));
    hex(p, "63aa40c6e38346c5caf23a6df0a5e6c80889a08647e551b3563449befcfc9733");
    hex(k, "d85d8c061a50804ac488ad774ac716c3f5ba714b2712e048491379a500211958");
    nc_x25519(o, k, p);
    CHECK(igual_hex(o, "279df67a7c4611db4708a0e8282b195e5ac0ed6f4b2f292c6fbd0acac30d1332"));
    hex(p, "ecffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f");   /* punto débil */
    hex(k, "18630f93598637c35da623a74559cf944374a559114c7937811041fc8605564a");
    CHECK(nucleo_pki_shared(k, p, o) == 0);
    hex(p, "f7e13a1a067d2f4e1061bf9936fde5be6b0c2494a8f809cbac7f290ef719e91c");   /* con SHA-256 detrás */
    hex(k, "10300724f3bea134eb1575245ef26ff9b8ccd59849cd98ce1a59002fe1d5986c");
    CHECK(nucleo_pki_shared(k, p, o) == 1);
    CHECK(igual_hex(o, "24becd5dfed9e9289ba2e15b82b0d54f8e9aacb72f5e4248c58d8d74b451ce76"));

    /* PKI: paquete de radio real del test oficial test_PKC (cabecera 16 + 22 bytes) */
    uint8_t radio[64], shared[32];
    size_t rl = hex(radio, "8c646d7a2909000062d6b2136b00000040df24abfcc30a17a3d9046726099e796a1c036a792b");
    hex(p, "db18fc50eea47f00251cb784819a3cf5fc361882597f589f0d7ff820e8064457");
    hex(k, "a00330633e63522f8a4d81ec6d9d1e6617f6c8ffd3a4c698229537d44e522277");
    CHECK(nucleo_pki_shared(k, p, shared) == 1);
    CHECK(igual_hex(shared, "777b1545c9d6f9a2"));
    CHECK(rl == 38);
    CHECK(nucleo_pki_decrypt(shared, 0x0929, 0x13b2d662, radio + 16, rl - 16, d) == 1);
    CHECK(igual_hex(d, "08011204746573744800"));   /* Data { portnum = 1, payload = "test", bitfield = 0 } */
    radio[20] ^= 1;   /* un bit cambiado: la etiqueta tiene que fallar */
    CHECK(nucleo_pki_decrypt(shared, 0x0929, 0x13b2d662, radio + 16, rl - 16, d) == 0);
    radio[20] ^= 1;
    /* cifrar con el mismo nonce extra da exactamente los bytes de radio */
    hex(d, "08011204746573744800");   /* el descifrado fallido de arriba borra la salida */
    nucleo_pki_encrypt(shared, 0x0929, 0x13b2d662, 0x2b796a03, d, 10, b);
    CHECK(memcmp(b, radio + 16, 22) == 0);

    /* Dos nodos: el secreto compartido es el mismo en los dos sentidos y un mensaje va y vuelve */
    uint8_t s1[32], s2[32], msg[40];
    CHECK(nucleo_pki_shared(ap, bpub, s1) && nucleo_pki_shared(bp, apub, s2) && memcmp(s1, s2, 32) == 0);
    memcpy(msg, "\x08\x01\x12\x0bpieza en 4", 15);
    nucleo_pki_encrypt(s1, 0x11111111, 0x22222222, 0x33333333, msg, 15, b);
    CHECK(nucleo_pki_decrypt(s2, 0x11111111, 0x22222222, b, 15 + 12, d) == 1 && memcmp(d, msg, 15) == 0);
    CHECK(nucleo_pki_decrypt(s2, 0x11111112, 0x22222222, b, 15 + 12, d) == 0);   /* otro from: falla */

    /* Prueba de ACK: HMAC de "ack" | from | to | request_id | Routing, recortado a 8 bytes */
    uint8_t routing[2] = {0x18, 0x00}, pr[8], buf[17];
    nucleo_ack_proof(s1, 0xB0B, 0xA11CE, 0x12345678, routing, 2, pr);
    memcpy(buf, "ack\x0b\x0b\x00\x00\xce\x11\x0a\x00\x78\x56\x34\x12\x18\x00", 17);
    nc_hmac_sha256(s1, 32, buf, 17, o);
    CHECK(memcmp(pr, o, 8) == 0);

    printf(fallos ? "MAL (%d fallos)\n" : "OK cripto (%d fallos)\n", fallos);
    return fallos != 0;
}
