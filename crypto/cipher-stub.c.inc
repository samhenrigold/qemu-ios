/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * QEMU Crypto cipher impl without a crypto library: AES in CBC mode only,
 * on crypto/aes.c, for the device models whose guests use an AES engine
 *
 * Copyright (c) 2025 Red Hat, Inc.
 *
 */

#include "crypto/aes.h"

typedef struct QCryptoAESCBC {
    QCryptoCipher base;
    AES_KEY enc, dec;
    uint8_t iv[AES_BLOCK_SIZE];
} QCryptoAESCBC;

static int qcrypto_aes_cbc_check(size_t len, Error **errp)
{
    if (len % AES_BLOCK_SIZE) {
        error_setg(errp, "Length %zu must be a multiple of block size %d",
                   len, AES_BLOCK_SIZE);
        return -1;
    }
    return 0;
}

static int qcrypto_aes_cbc_encrypt(QCryptoCipher *cipher, const void *in,
                                   void *out, size_t len, Error **errp)
{
    QCryptoAESCBC *c = container_of(cipher, QCryptoAESCBC, base);
    const uint8_t *from = in;
    uint8_t *to = out;

    if (qcrypto_aes_cbc_check(len, errp) < 0) {
        return -1;
    }
    for (; len; len -= AES_BLOCK_SIZE, from += AES_BLOCK_SIZE, to += AES_BLOCK_SIZE) {
        for (int i = 0; i < AES_BLOCK_SIZE; i++) {
            c->iv[i] ^= from[i];
        }
        AES_encrypt(c->iv, c->iv, &c->enc);
        memcpy(to, c->iv, AES_BLOCK_SIZE);
    }
    return 0;
}

static int qcrypto_aes_cbc_decrypt(QCryptoCipher *cipher, const void *in,
                                   void *out, size_t len, Error **errp)
{
    QCryptoAESCBC *c = container_of(cipher, QCryptoAESCBC, base);
    const uint8_t *from = in;
    uint8_t *to = out;

    if (qcrypto_aes_cbc_check(len, errp) < 0) {
        return -1;
    }
    for (; len; len -= AES_BLOCK_SIZE, from += AES_BLOCK_SIZE, to += AES_BLOCK_SIZE) {
        uint8_t next[AES_BLOCK_SIZE];   /* in and out may be one buffer */

        memcpy(next, from, AES_BLOCK_SIZE);
        AES_decrypt(next, to, &c->dec);
        for (int i = 0; i < AES_BLOCK_SIZE; i++) {
            to[i] ^= c->iv[i];
        }
        memcpy(c->iv, next, AES_BLOCK_SIZE);
    }
    return 0;
}

static int qcrypto_aes_cbc_setiv(QCryptoCipher *cipher, const uint8_t *iv,
                                 size_t niv, Error **errp)
{
    if (niv != AES_BLOCK_SIZE) {
        error_setg(errp, "IV must be %d bytes not %zu", AES_BLOCK_SIZE, niv);
        return -1;
    }
    memcpy(container_of(cipher, QCryptoAESCBC, base)->iv, iv, niv);
    return 0;
}

static void qcrypto_aes_cbc_free(QCryptoCipher *cipher)
{
    g_free(container_of(cipher, QCryptoAESCBC, base));
}

static const QCryptoCipherDriver qcrypto_aes_cbc_driver = {
    .cipher_encrypt = qcrypto_aes_cbc_encrypt,
    .cipher_decrypt = qcrypto_aes_cbc_decrypt,
    .cipher_setiv = qcrypto_aes_cbc_setiv,
    .cipher_free = qcrypto_aes_cbc_free,
};

bool qcrypto_cipher_supports(QCryptoCipherAlgo alg,
                             QCryptoCipherMode mode)
{
    return mode == QCRYPTO_CIPHER_MODE_CBC &&
           (alg == QCRYPTO_CIPHER_ALGO_AES_128 ||
            alg == QCRYPTO_CIPHER_ALGO_AES_192 ||
            alg == QCRYPTO_CIPHER_ALGO_AES_256);
}

static QCryptoCipher *qcrypto_cipher_ctx_new(QCryptoCipherAlgo alg,
                                             QCryptoCipherMode mode,
                                             const uint8_t *key,
                                             size_t nkey,
                                             Error **errp)
{
    QCryptoAESCBC *c;

    if (!qcrypto_cipher_validate_key_length(alg, mode, nkey, errp)) {
        return NULL;
    }

    if (!qcrypto_cipher_supports(alg, mode)) {
        error_setg(errp, "Unsupported cipher algorithm %s with %s mode, no crypto library enabled in build",
                   QCryptoCipherAlgo_str(alg), QCryptoCipherMode_str(mode));
        return NULL;
    }

    c = g_new0(QCryptoAESCBC, 1);
    c->base.driver = &qcrypto_aes_cbc_driver;
    AES_set_encrypt_key(key, nkey * 8, &c->enc);
    AES_set_decrypt_key(key, nkey * 8, &c->dec);
    return &c->base;
}
