/* Criptografía del cifrado con clave pública (PKI) de Meshtastic. GPL-3.0-or-later.
 *
 * Como el firmware 2.8.4 (src/mesh/CryptoEngine.cpp, aes-ccm.cpp):
 *   clave compartida = SHA-256( X25519(mi clave privada, su clave pública) )
 *   cifrado          = AES-256-CCM, L = 2, etiqueta de 8 bytes, nonce de 13 bytes:
 *                      id (LE32) | nonce extra (LE32) | from (LE32) | 0
 *   en el aire       = texto cifrado | etiqueta (8) | nonce extra (4)      (12 bytes más)
 *   prueba de ACK    = HMAC-SHA256(clave compartida, "ack" | LE32 from | LE32 to | LE32 request_id | Routing)[0..8)
 * Sin memoria dinámica. X25519 derivado de TweetNaCl (dominio público).
 */
#ifndef NUCLEO_CRIPTO_H
#define NUCLEO_CRIPTO_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NUCLEO_PKI_OVERHEAD 12   /* MESHTASTIC_PKC_OVERHEAD */
#define NUCLEO_ACK_PROOF_LEN 8

typedef struct {
    uint32_t h[8];
    uint64_t n;
    uint8_t buf[64];
    size_t blen;
} nc_sha256_t;
void nc_sha256_init(nc_sha256_t *s);
void nc_sha256_update(nc_sha256_t *s, const void *data, size_t len);
void nc_sha256_final(nc_sha256_t *s, uint8_t out[32]);
void nc_sha256(const void *data, size_t len, uint8_t out[32]);
void nc_hmac_sha256(const uint8_t *key, size_t klen, const uint8_t *data, size_t len, uint8_t out[32]);

/* X25519 (RFC 7748). out = escalar * punto. */
void nc_x25519(uint8_t out[32], const uint8_t scalar[32], const uint8_t point[32]);

/* AES-256-CCM con L = 2 (nonce de 13 bytes) y etiqueta de m bytes, sin datos asociados. */
void nc_ccm_encrypt(const uint8_t key[32], const uint8_t nonce[13], size_t m, const uint8_t *in, size_t len,
                    uint8_t *out, uint8_t *tag);
int nc_ccm_decrypt(const uint8_t key[32], const uint8_t nonce[13], size_t m, const uint8_t *in, size_t len,
                   const uint8_t *tag, uint8_t *out);   /* 1 si la etiqueta es correcta */

/* Claves de un nodo: priv se recorta (clamp) como hace el firmware y se calcula la pública. */
void nucleo_pki_keypair(uint8_t priv[32], uint8_t pub[32]);
/* Clave compartida con otro nodo. Devuelve 0 si su clave pública es débil (X25519 da todo ceros). */
int nucleo_pki_shared(const uint8_t priv[32], const uint8_t peer_pub[32], uint8_t shared[32]);
/* out tiene que tener len + 12 bytes. */
void nucleo_pki_encrypt(const uint8_t shared[32], uint32_t from, uint32_t id, uint32_t extra_nonce, const uint8_t *in,
                        size_t len, uint8_t *out);
/* in: lo que va tras la cabecera (len incluye los 12 bytes). out: len - 12 bytes. 1 si se descifra bien. */
int nucleo_pki_decrypt(const uint8_t shared[32], uint32_t from, uint32_t id, const uint8_t *in, size_t len,
                       uint8_t *out);
void nucleo_ack_proof(const uint8_t shared[32], uint32_t ack_from, uint32_t ack_to, uint32_t request_id,
                      const uint8_t *routing, size_t routing_len, uint8_t proof[NUCLEO_ACK_PROOF_LEN]);

#ifdef __cplusplus
}
#endif
#endif
