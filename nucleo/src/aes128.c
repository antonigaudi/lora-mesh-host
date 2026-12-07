/* tiny-AES-c en modo CTR con clave de 128 bits y nombres propios, para poder tener las dos en el mismo programa.
 * tiny-AES-c incrementa el IV entero en big-endian; con paquetes de <= 255 bytes (16 bloques) y los 4 últimos bytes
 * del nonce a cero equivale al contador de 4 bytes de Meshtastic. */
#define CBC 0
#define ECB 0
#define CTR 1
#define AES128 1
#define AES_ctx aes128_ctx
#define AES_init_ctx aes128_init_ctx
#define AES_init_ctx_iv aes128_init_ctx_iv
#define AES_ctx_set_iv aes128_ctx_set_iv
#define AES_CTR_xcrypt_buffer aes128_ctr_xcrypt
#include "../third_party/tiny-AES-c/aes.c"
#include "aes_ctr.h"

void nucleo_aes128_ctr(const uint8_t key[16], const uint8_t iv[16], uint8_t *buf, size_t len)
{
    struct AES_ctx c;
    AES_init_ctx_iv(&c, key, iv);
    AES_CTR_xcrypt_buffer(&c, buf, len);
}
