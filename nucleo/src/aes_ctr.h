/* AES-CTR de Meshtastic (contador de 4 bytes, IV = nonce de 16). tiny-AES-c (dominio público) compilado dos veces. */
#ifndef NUCLEO_AES_CTR_H
#define NUCLEO_AES_CTR_H
#include <stdint.h>
#include <stddef.h>
void nucleo_aes128_ctr(const uint8_t key[16], const uint8_t iv[16], uint8_t *buf, size_t len);
void nucleo_aes256_ctr(const uint8_t key[32], const uint8_t iv[16], uint8_t *buf, size_t len);
/* AES-256 por bloques (cifrar un bloque de 16 bytes en su sitio) */
typedef struct { uint64_t ctx[33]; } nucleo_aes256_t;   /* tabla de claves de tiny-AES (256 B), alineada */
void nucleo_aes256_init(nucleo_aes256_t *a, const uint8_t key[32]);
void nucleo_aes256_block(const nucleo_aes256_t *a, uint8_t blk[16]);
#endif
