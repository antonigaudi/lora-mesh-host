/* Criptografía de MeshCore para el núcleo compatible con MeshCore (servicio mcd). GPL-3.0-or-later.
 *
 * Como MeshCore v1.19.0 (src/Identity.cpp, src/Utils.cpp, lib/ed25519, src/helpers/BaseChatMesh.cpp):
 *   identidad        = par Ed25519. Clave privada de 64 bytes como la librería ed25519 de orlp que usa MeshCore:
 *                      SHA-512(semilla) con la primera mitad recortada (clamp). Clave pública de 32 bytes.
 *   anuncios         = firma Ed25519 normal (RFC 8032) de clave pública | hora | datos.
 *   clave compartida = X25519(primera mitad de mi clave privada, su clave pública pasada de Edwards a Montgomery),
 *                      tal cual, sin SHA-256 (ed25519_key_exchange).
 *   cifrado          = MAC (2) | AES-128-ECB(16 primeros bytes del secreto, datos rellenos con ceros)
 *                      MAC = HMAC-SHA256(los 32 bytes del secreto, texto cifrado) truncado a 2 bytes.
 *   canales          = secreto de 16 o 32 bytes (los 16 que faltan, a cero); hash = SHA-256(secreto)[0].
 *                      Canal "#nombre": secreto = SHA-256("#nombre")[0..16).
 * Sin memoria dinámica. Ed25519 y SHA-512 derivados de TweetNaCl (dominio público); X25519, SHA-256 y HMAC son los de
 * nucleo/src/cripto.c; AES de tiny-AES-c (dominio público).
 */
#ifndef MC_CRIPTO_H
#define MC_CRIPTO_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MC_PUB_KEY 32
#define MC_PRV_KEY 64
#define MC_SEED 32
#define MC_SIG 64
#define MC_SECRET 32     /* secretos de nodo y de canal (los de 16 bytes, rellenos con ceros) */
#define MC_MAC 2
#define MC_BLOCK 16

typedef struct {
    uint64_t h[8];
    uint64_t n;          /* bytes procesados */
    uint8_t buf[128];
    size_t blen;
} mc_sha512_t;
void mc_sha512_init(mc_sha512_t *s);
void mc_sha512_update(mc_sha512_t *s, const void *data, size_t len);
void mc_sha512_final(mc_sha512_t *s, uint8_t out[64]);
void mc_sha512(const void *data, size_t len, uint8_t out[64]);

/* Identidad nueva a partir de 32 bytes aleatorios. MeshCore no usa claves públicas que empiecen por 0x00 o 0xFF
 * (hashes reservados): mc_identity_ok() dice si sirve; si no, se genera otra. */
void mc_ed25519_keypair(const uint8_t seed[MC_SEED], uint8_t prv[MC_PRV_KEY], uint8_t pub[MC_PUB_KEY]);
void mc_ed25519_derive_pub(const uint8_t prv[MC_PRV_KEY], uint8_t pub[MC_PUB_KEY]);
int mc_identity_ok(const uint8_t pub[MC_PUB_KEY]);
void mc_ed25519_sign(uint8_t sig[MC_SIG], const uint8_t *msg, size_t len, const uint8_t pub[MC_PUB_KEY],
                     const uint8_t prv[MC_PRV_KEY]);
/* 1 si la firma es buena. */
int mc_ed25519_verify(const uint8_t sig[MC_SIG], const uint8_t *msg, size_t len, const uint8_t pub[MC_PUB_KEY]);

/* Clave compartida con otro nodo. Devuelve 0 si sale todo ceros (clave pública inválida). */
int mc_shared_secret(uint8_t out[MC_SECRET], const uint8_t peer_pub[MC_PUB_KEY], const uint8_t prv[MC_PRV_KEY]);

/* out: MAC + texto cifrado; necesita MC_MAC + len redondeado a 16. Devuelve los bytes escritos. */
size_t mc_encrypt_then_mac(const uint8_t secret[MC_SECRET], uint8_t *out, const uint8_t *in, size_t len);
/* Comprueba el MAC y descifra. Devuelve los bytes descifrados (múltiplo de 16, con el relleno) o 0 si no vale. */
size_t mc_mac_then_decrypt(const uint8_t secret[MC_SECRET], uint8_t *out, const uint8_t *in, size_t len);

/* Canales. key: 16 o 32 bytes. */
uint8_t mc_channel_hash(const uint8_t *key, size_t len);
void mc_channel_secret(const uint8_t *key, size_t len, uint8_t secret[MC_SECRET]);
void mc_hashtag_key(const char *name, uint8_t key[16]);   /* name con la '#' delante: "#caza" */

/* AES-128 por bloques (tiny-AES-c, mc_aes128.c) */
void mc_aes128_ecb(const uint8_t key[16], const uint8_t *in, uint8_t *out, size_t len, int decrypt);

#ifdef __cplusplus
}
#endif
#endif
