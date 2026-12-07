/* Pruebas de la criptografía de MeshCore con vectores conocidos. GPL-3.0-or-later.
 * SHA-512: FIPS 180-4 / hashlib. Ed25519: RFC 8032 (pruebas 1-3). Claves y clave compartida: calculadas con libsodium
 * (PyNaCl: crypto_sign_ed25519_sk/pk_to_curve25519 + crypto_scalarmult). Cifrado + MAC: calculado en Python con
 * `cryptography` siguiendo Utils::encryptThenMAC de MeshCore. Par de claves de prueba: el de Identity.cpp
 * (LocalIdentity::validatePrivateKey) de MeshCore v1.19.0. */
#include "mc_cripto.h"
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

static void sha512(void)
{
    uint8_t out[64], m[200];
    mc_sha512("", 0, out);
    CHECK(igual_hex(out, "cf83e1357eefb8bdf1542850d66d8007d620e4050b5715dc83f4a921d36ce9ce"
                         "47d0d13c5d85f2b0ff8318d2877eec2f63b931bd47417a81a538327af927da3e"));
    mc_sha512("abc", 3, out);
    CHECK(igual_hex(out, "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
                         "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f"));
    for (int i = 0; i < 200; i++)
        m[i] = (uint8_t)i;
    mc_sha512_t s;   /* varios bloques y a trozos */
    mc_sha512_init(&s);
    mc_sha512_update(&s, m, 7);
    mc_sha512_update(&s, m + 7, 150);
    mc_sha512_update(&s, m + 157, 43);
    mc_sha512_final(&s, out);
    CHECK(igual_hex(out, "986058e9895e2c2ab8f9e8cbdf801db12a44842a56a91d5a4e87b1fc98b29372"
                         "2c4664142e42c3c551ff898646268cd92b84ed230b8c94bed7798d4f27cd7465"));
}

static void ed25519_rfc8032(void)
{
    static const char *v[3][4] = {
        {"9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60",
         "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a", "",
         "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b"},
        {"4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb",
         "3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c", "72",
         "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00"},
        {"c5aa8df43f9f837bedb7442f31dcb7b166d38535076f094b85ce3a2e0b4458f7",
         "fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025", "af82",
         "6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a"},
    };
    for (int k = 0; k < 3; k++) {
        uint8_t seed[32], prv[64], pub[32], msg[8], sig[64], pub2[32];
        hex(seed, v[k][0]);
        size_t ml = hex(msg, v[k][2]);
        mc_ed25519_keypair(seed, prv, pub);
        CHECK(igual_hex(pub, v[k][1]));
        mc_ed25519_derive_pub(prv, pub2);
        CHECK(memcmp(pub, pub2, 32) == 0);
        mc_ed25519_sign(sig, msg, ml, pub, prv);
        CHECK(igual_hex(sig, v[k][3]));
        CHECK(mc_ed25519_verify(sig, msg, ml, pub) == 1);
        sig[5] ^= 1;   /* firma cambiada */
        CHECK(mc_ed25519_verify(sig, msg, ml, pub) == 0);
        sig[5] ^= 1;
        msg[0] ^= 1;   /* mensaje cambiado (en la prueba 1 el byte cambiado sólo cuenta si ml > 0) */
        CHECK(mc_ed25519_verify(sig, msg, ml ? ml : 1, pub) == 0);
        msg[0] ^= 1;
        sig[63] |= 0xF0;   /* S >= L: no canónica */
        CHECK(mc_ed25519_verify(sig, msg, ml, pub) == 0);
    }
}

static void identidad_meshcore(void)
{
    /* Identity.cpp: par de claves de prueba de MeshCore (clave privada de 64 bytes, formato de orlp) */
    uint8_t prv[64], pub[32], esperado[32];
    hex(prv, "7065e18fd9fabb70c1ed90dca19907de698c88b709ea146eafd93d9b830c7b60"
             "c4681193c79bbc39945ba8064104bb618f8fd7a84a0af6f57033d6e8ddcd6471");
    hex(esperado, "1ec77175b0918ed206f9ae04ec136d6d5d4315bb26305427f645b492e9350c10");
    mc_ed25519_derive_pub(prv, pub);
    CHECK(memcmp(pub, esperado, 32) == 0);
    CHECK(mc_identity_ok(pub));
    uint8_t z[32] = {0}, f[32];
    memset(f, 0xFF, 32);
    CHECK(!mc_identity_ok(z));
    CHECK(!mc_identity_ok(f));

    /* firmar con la clave de MeshCore y verificar */
    uint8_t sig[64];
    const char *anuncio = "clave|hora|datos";
    mc_ed25519_sign(sig, (const uint8_t *)anuncio, strlen(anuncio), pub, prv);
    CHECK(mc_ed25519_verify(sig, (const uint8_t *)anuncio, strlen(anuncio), pub) == 1);
}

static void clave_compartida(void)
{
    uint8_t seedA[32], seedB[32], prvA[64], pubA[32], prvB[64], pubB[32], ab[32], ba[32];
    for (int i = 0; i < 32; i++) {
        seedA[i] = (uint8_t)(i + 1);
        seedB[i] = (uint8_t)(i + 100);
    }
    mc_ed25519_keypair(seedA, prvA, pubA);
    mc_ed25519_keypair(seedB, prvB, pubB);
    CHECK(igual_hex(prvA, "70788f1a0cea001a2631dae5d05dbd062008d5b30f50b9e29beb2a7822289044"
                          "573dfc9b6ffeb1c786a16349e70f9836876a743c31c0a7a2a70727a852eec372"));
    CHECK(igual_hex(pubA, "79b5562e8fe654f94078b112e8a98ba7901f853ae695bed7e0e3910bad049664"));
    CHECK(igual_hex(pubB, "0bbc346a57667c380120bd9c7fd7e51d2c5fdfea37cd2f5bf405b2c6bf6f2d78"));
    CHECK(mc_shared_secret(ab, pubB, prvA) == 1);
    CHECK(mc_shared_secret(ba, pubA, prvB) == 1);
    CHECK(memcmp(ab, ba, 32) == 0);
    CHECK(igual_hex(ab, "e5f548898286954a7179a75c17c61e3386d756ae0aab490707d1a047ce548c7a"));

    /* con el par de prueba de MeshCore: los dos lados llegan a lo mismo (como validatePrivateKey) */
    uint8_t tprv[64], tpub[32], s1[32], s2[32];
    hex(tprv, "7065e18fd9fabb70c1ed90dca19907de698c88b709ea146eafd93d9b830c7b60"
              "c4681193c79bbc39945ba8064104bb618f8fd7a84a0af6f57033d6e8ddcd6471");
    mc_ed25519_derive_pub(tprv, tpub);
    CHECK(mc_shared_secret(s1, tpub, prvA) == 1);
    CHECK(mc_shared_secret(s2, pubA, tprv) == 1);
    CHECK(memcmp(s1, s2, 32) == 0);

    /* clave pública que da todo ceros (y = 1: el punto neutro) */
    uint8_t neutro[32] = {1}, s3[32];
    CHECK(mc_shared_secret(s3, neutro, prvA) == 0);

    /* cifrado + MAC con la clave compartida */
    uint8_t pt[64], ct[64], dec[64];
    size_t pl = hex(pt, "10203040005069657a6120616261746964612c2070756573746f2034");
    size_t cl = mc_encrypt_then_mac(ab, ct, pt, pl);
    CHECK(cl == 34);
    CHECK(igual_hex(ct, "adfd1b058cf0e304dea932f5ba27dc6ee1edb1687769f5dadcae26c54c8a9df396e1"));
    size_t dl = mc_mac_then_decrypt(ab, dec, ct, cl);
    CHECK(dl == 32);
    CHECK(memcmp(dec, pt, pl) == 0);
    CHECK(dec[pl] == 0 && dec[31] == 0);   /* relleno con ceros */
    ct[0] ^= 1;   /* MAC mal */
    CHECK(mc_mac_then_decrypt(ab, dec, ct, cl) == 0);
    ct[0] ^= 1;
    ct[20] ^= 1;  /* texto cifrado cambiado */
    CHECK(mc_mac_then_decrypt(ab, dec, ct, cl) == 0);
    ct[20] ^= 1;
    CHECK(mc_mac_then_decrypt(ab, dec, ct, cl - 1) == 0);   /* no múltiplo de 16 */
    CHECK(mc_mac_then_decrypt(ab, dec, ct, 2) == 0);

    /* en su sitio (entrada y salida en el mismo búfer, como en un paquete) */
    uint8_t buf[64];
    memcpy(buf, pt, pl);
    CHECK(mc_encrypt_then_mac(ab, buf, buf, pl) == 34);
    CHECK(memcmp(buf, ct, 34) == 0);
    CHECK(mc_mac_then_decrypt(ab, buf, buf, 34) == 32);
    CHECK(memcmp(buf, pt, pl) == 0);
}

static void canales(void)
{
    /* canal Public de MeshCore: izOH6cXN6mrJ5e26oRXNcg== */
    uint8_t psk[16], sec[32], ct[64], pt[64];
    hex(psk, "8b3387e9c5cdea6ac9e5edbaa115cd72");
    CHECK(mc_channel_hash(psk, 16) == 0x11);
    mc_channel_secret(psk, 16, sec);
    size_t pl = hex(pt, "10203040005069657a6120616261746964612c2070756573746f2034");
    CHECK(mc_encrypt_then_mac(sec, ct, pt, pl) == 34);
    CHECK(igual_hex(ct, "cb0a931cc3cf911830f7ee003688c28adf9c648e68395f2284366dcafa6953d24adb"));

    uint8_t k[16];
    mc_hashtag_key("#caza", k);
    CHECK(igual_hex(k, "201d603b4ceb11e538e4df9a42c255c2"));
    CHECK(mc_channel_hash(k, 16) == 0xc0);
}

int main(void)
{
    sha512();
    ed25519_rfc8032();
    identidad_meshcore();
    clave_compartida();
    canales();
    if (fallos) {
        printf("test_mc_cripto: %d fallos\n", fallos);
        return 1;
    }
    printf("test_mc_cripto: todo bien\n");
    return 0;
}
