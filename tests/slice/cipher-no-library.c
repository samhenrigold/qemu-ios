/* A build without a crypto library (the browser's) must still do AES-CBC: the
 * S5L8930 CDMA turns a cipher it cannot get into a channel error, and iOS 5.1.1
 * panics on that ("CDMA M2M error interrupt") as soon as an app encrypts through
 * /dev/aes_0. Minecraft PE did on its first start.
 *
 * Against OpenSSL: in place, in two calls that chain, all three key lengths.
 *
 * SLICE crypto/cipher-stub.c.inc file
 * PKG openssl
 * CFLAGS -Wno-deprecated-declarations -I$ROOT/include
 */
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <openssl/aes.h>
#define QEMU_AES_H      /* OpenSSL's AES_KEY and block functions instead of crypto/aes.c's */
typedef struct Error Error;
typedef enum { QCRYPTO_CIPHER_ALGO_AES_128, QCRYPTO_CIPHER_ALGO_AES_192, QCRYPTO_CIPHER_ALGO_AES_256, QCRYPTO_CIPHER_ALGO_DES } QCryptoCipherAlgo;
typedef enum { QCRYPTO_CIPHER_MODE_ECB, QCRYPTO_CIPHER_MODE_CBC } QCryptoCipherMode;
typedef struct QCryptoCipherDriver QCryptoCipherDriver;
typedef struct { const QCryptoCipherDriver *driver; } QCryptoCipher;
struct QCryptoCipherDriver {
    int (*cipher_encrypt)(QCryptoCipher *, const void *, void *, size_t, Error **);
    int (*cipher_decrypt)(QCryptoCipher *, const void *, void *, size_t, Error **);
    int (*cipher_setiv)(QCryptoCipher *, const uint8_t *, size_t, Error **);
    void (*cipher_free)(QCryptoCipher *);
};
#define container_of(p, type, member) ((type *)((char *)(p) - offsetof(type, member)))
#define g_new0(type, n) ((type *)calloc(n, sizeof(type)))
#define g_free free
#define error_setg(...) ((void)0)
#define qcrypto_cipher_validate_key_length(...) true
#include "slice.h"

int main(void)
{
    enum { LEN = 4096, FIRST = 1008 };
    static uint8_t plain[LEN], want[LEN], buf[LEN];
    uint8_t key[32], iv[16], chain[16];

    for (int i = 0; i < LEN; i++) plain[i] = i * 7 + i / 256;
    for (int i = 0; i < 32; i++) key[i] = 0xa0 ^ i * 5;
    for (int i = 0; i < 16; i++) iv[i] = 0x31 + i * 11;
    for (int alg = QCRYPTO_CIPHER_ALGO_AES_128; alg <= QCRYPTO_CIPHER_ALGO_AES_256; alg++) {
        size_t nkey = 16 + 8 * alg;
        AES_KEY k;
        QCryptoCipher *c = qcrypto_cipher_ctx_new(alg, QCRYPTO_CIPHER_MODE_CBC, key, nkey, NULL);

        assert(c);
        AES_set_encrypt_key(key, nkey * 8, &k);
        memcpy(chain, iv, 16);
        AES_cbc_encrypt(plain, want, LEN, &k, chain, AES_ENCRYPT);

        memcpy(buf, plain, LEN);
        assert(!c->driver->cipher_setiv(c, iv, 16, NULL));
        assert(!c->driver->cipher_encrypt(c, buf, buf, FIRST, NULL));
        assert(!c->driver->cipher_encrypt(c, buf + FIRST, buf + FIRST, LEN - FIRST, NULL));
        assert(!memcmp(buf, want, LEN));

        assert(!c->driver->cipher_setiv(c, iv, 16, NULL));
        assert(!c->driver->cipher_decrypt(c, buf, buf, FIRST, NULL));
        assert(!c->driver->cipher_decrypt(c, buf + FIRST, buf + FIRST, LEN - FIRST, NULL));
        assert(!memcmp(buf, plain, LEN));

        assert(c->driver->cipher_encrypt(c, buf, buf, 15, NULL) < 0);
        c->driver->cipher_free(c);
    }
    assert(!qcrypto_cipher_ctx_new(QCRYPTO_CIPHER_ALGO_DES, QCRYPTO_CIPHER_MODE_CBC, key, 8, NULL));
    assert(!qcrypto_cipher_ctx_new(QCRYPTO_CIPHER_ALGO_AES_128, QCRYPTO_CIPHER_MODE_ECB, key, 16, NULL));
    puts("AES-CBC without a crypto library: ok");
    return 0;
}
