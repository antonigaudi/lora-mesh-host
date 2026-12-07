/* AES-128 en modo ECB para MeshCore: tiny-AES-c (dominio público) compilado otra vez con nombres propios, para que
 * no choque con las copias del núcleo de Meshtastic (nucleo/src/aes128.c y aes256.c) si se enlazan juntas.
 * GPL-3.0-or-later. */
#define CBC 0
#define ECB 1
#define CTR 0
#define AES128 1
#define AES_ctx mc_aes128_ctx
#define AES_init_ctx mc_aes128_init_ctx
#define AES_ECB_encrypt mc_aes128_ecb_encrypt
#define AES_ECB_decrypt mc_aes128_ecb_decrypt
#include "../../nucleo/third_party/tiny-AES-c/aes.c"
#include "mc_cripto.h"

/* len múltiplo de 16; in y out pueden solaparse. */
void mc_aes128_ecb(const uint8_t key[16], const uint8_t *in, uint8_t *out, size_t len, int decrypt)
{
    struct AES_ctx c;
    AES_init_ctx(&c, key);
    for (size_t i = 0; i + 16 <= len; i += 16) {
        if (out != in)
            memmove(out + i, in + i, 16);
        if (decrypt)
            AES_ECB_decrypt(&c, out + i);
        else
            AES_ECB_encrypt(&c, out + i);
    }
    memset(&c, 0, sizeof(c));
}
