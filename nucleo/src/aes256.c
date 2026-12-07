/* tiny-AES-c en modo CTR con clave de 256 bits y nombres propios, para poder tener las dos en el mismo programa.
 * tiny-AES-c incrementa el IV entero en big-endian; con paquetes de <= 255 bytes (16 bloques) y los 4 últimos bytes
 * del nonce a cero equivale al contador de 4 bytes de Meshtastic. */
#define CBC 0
#define ECB 1
#define CTR 1
#define AES256 1
#define AES_ctx aes256_ctx
#define AES_init_ctx aes256_init_ctx
#define AES_init_ctx_iv aes256_init_ctx_iv
#define AES_ctx_set_iv aes256_ctx_set_iv
#define AES_CTR_xcrypt_buffer aes256_ctr_xcrypt
#define AES_ECB_encrypt aes256_ecb_encrypt
#define AES_ECB_decrypt aes256_ecb_decrypt
#include "../third_party/tiny-AES-c/aes.c"
#include "aes_ctr.h"

void nucleo_aes256_ctr(const uint8_t key[32], const uint8_t iv[16], uint8_t *buf, size_t len)
{
    struct AES_ctx c;
    AES_init_ctx_iv(&c, key, iv);
    AES_CTR_xcrypt_buffer(&c, buf, len);
}

/* Bloques sueltos (para AES-CCM del cifrado con clave pública). */
_Static_assert(sizeof(struct AES_ctx) <= sizeof(nucleo_aes256_t), "nucleo_aes256_t pequeño");

void nucleo_aes256_init(nucleo_aes256_t *a, const uint8_t key[32])
{
    AES_init_ctx((struct AES_ctx *)(void *)a->ctx, key);
}

void nucleo_aes256_block(const nucleo_aes256_t *a, uint8_t blk[16])
{
    AES_ECB_encrypt((const struct AES_ctx *)(const void *)a->ctx, blk);
}
