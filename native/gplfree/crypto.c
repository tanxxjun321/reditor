/*
 * Clean-room reimplementation of the crypto helpers declared in crypto.h,
 * using the OpenSSL 3 EVP API. Written from scratch for AirMirror so that
 * the project can ship without GPLv3 code.
 *
 * Behavioral contract (mirrors what the original library's callers rely on):
 *  - AES-CTR runs in "encrypt" direction for both operations; only the
 *    encrypt entry point tracks partial-block position, and
 *    aes_ctr_start_fresh_block() skips ahead to the next block boundary by
 *    discarding keystream bytes when a block is partially consumed.
 *  - AES-CBC is initialized with padding disabled; callers pass
 *    block-aligned lengths, and reset() restores the original key and IV.
 *  - GCM helpers use a 16-byte IV and a 16-byte tag; decrypt returns -1 on
 *    tag mismatch.
 *  - ed25519_key_generate() loads a PEM key from keyfile when given one,
 *    creating and persisting a fresh key otherwise; with an empty keyfile it
 *    instead derives a deterministic (insecure but persistent) key from
 *    SHA-512(salt || device_id). *result reports whether a new key was
 *    written to keyfile.
 *  - Unrecoverable OpenSSL errors are fatal (message + exit), matching the
 *    fail-fast contract the callers assume.
 */

#include "crypto.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/evp.h>
#include <openssl/err.h>
#include <openssl/rand.h>
#include <openssl/pem.h>
#include <openssl/sha.h>

/* Salt mixed with the device id to derive the persistent fallback key. */
#define DEVICE_KEY_SALT "UxPlay-Persistent-Not-Secure-Public-Key"

/* Abort on errors that cannot be reported through the API's return values. */
static void crypto_fail(const char *where) {
    unsigned long code = ERR_get_error();
    fprintf(stderr, "fatal crypto error in %s: %s\n", where,
            code ? ERR_error_string(code, NULL) : "operation failed");
    exit(EXIT_FAILURE);
}

/* ------------------------------------------------------------------ AES */

struct aes_ctx_s {
    EVP_CIPHER_CTX *cipher;
    uint8_t stored_key[AES_128_BLOCK_SIZE];
    uint8_t stored_iv[AES_128_BLOCK_SIZE];
    aes_direction_t mode;
    int partial; /* CTR: bytes consumed in the current keystream block */
};

static aes_ctx_t *aes_create(const uint8_t *key, const uint8_t *iv,
                             const EVP_CIPHER *algorithm,
                             aes_direction_t direction) {
    aes_ctx_t *ctx = (aes_ctx_t *) calloc(1, sizeof(aes_ctx_t));
    if (!ctx) {
        crypto_fail("aes_create/alloc");
    }
    ctx->cipher = EVP_CIPHER_CTX_new();
    if (!ctx->cipher) {
        free(ctx);
        crypto_fail("aes_create/ctx");
    }
    ctx->mode = direction;
    ctx->partial = 0;
    memcpy(ctx->stored_key, key, AES_128_BLOCK_SIZE);
    memcpy(ctx->stored_iv, iv, AES_128_BLOCK_SIZE);

    int ok;
    if (direction == AES_ENCRYPT) {
        ok = EVP_EncryptInit_ex(ctx->cipher, algorithm, NULL, key, iv);
    } else {
        ok = EVP_DecryptInit_ex(ctx->cipher, algorithm, NULL, key, iv);
    }
    if (!ok) {
        EVP_CIPHER_CTX_free(ctx->cipher);
        free(ctx);
        crypto_fail("aes_create/init");
    }
    EVP_CIPHER_CTX_set_padding(ctx->cipher, 0);
    return ctx;
}

static void aes_apply(aes_ctx_t *ctx, const uint8_t *in, uint8_t *out, int len) {
    int produced = 0;
    if (!EVP_EncryptUpdate(ctx->cipher, out, &produced, in, len)) {
        crypto_fail("aes_apply");
    }
}

static void aes_decrypt_apply(aes_ctx_t *ctx, const uint8_t *in, uint8_t *out, int len) {
    int produced = 0;
    if (!EVP_DecryptUpdate(ctx->cipher, out, &produced, in, len)) {
        crypto_fail("aes_decrypt_apply");
    }
}

static void aes_reinit(aes_ctx_t *ctx, const EVP_CIPHER *algorithm,
                       aes_direction_t direction) {
    if (!EVP_CIPHER_CTX_reset(ctx->cipher)) {
        crypto_fail("aes_reinit/reset");
    }
    int ok;
    if (direction == AES_ENCRYPT) {
        ok = EVP_EncryptInit_ex(ctx->cipher, algorithm, NULL,
                                ctx->stored_key, ctx->stored_iv);
    } else {
        ok = EVP_DecryptInit_ex(ctx->cipher, algorithm, NULL,
                                ctx->stored_key, ctx->stored_iv);
    }
    if (!ok) {
        crypto_fail("aes_reinit/init");
    }
    EVP_CIPHER_CTX_set_padding(ctx->cipher, 0);
}

static void aes_release(aes_ctx_t *ctx) {
    if (ctx) {
        EVP_CIPHER_CTX_free(ctx->cipher);
        free(ctx);
    }
}

/* AES-CTR: keystream mode, so both directions use the encrypt pipeline. */

aes_ctx_t *aes_ctr_init(const uint8_t *key, const uint8_t *iv) {
    return aes_create(key, iv, EVP_aes_128_ctr(), AES_ENCRYPT);
}

void aes_ctr_encrypt(aes_ctx_t *ctx, const uint8_t *in, uint8_t *out, int len) {
    aes_apply(ctx, in, out, len);
    ctx->partial = (ctx->partial + len) % AES_128_BLOCK_SIZE;
}

void aes_ctr_decrypt(aes_ctx_t *ctx, const uint8_t *in, uint8_t *out, int len) {
    /* CTR is symmetric; decryption deliberately does not touch the partial
     * block counter (callers handle partial blocks out of band). */
    aes_apply(ctx, in, out, len);
}

void aes_ctr_start_fresh_block(aes_ctx_t *ctx) {
    if (ctx->partial == 0) {
        return;
    }
    uint8_t scratch[AES_128_BLOCK_SIZE] = {0};
    aes_ctr_encrypt(ctx, scratch, scratch, AES_128_BLOCK_SIZE - ctx->partial);
}

void aes_ctr_reset(aes_ctx_t *ctx) {
    aes_reinit(ctx, EVP_aes_128_ctr(), AES_ENCRYPT);
}

void aes_ctr_destroy(aes_ctx_t *ctx) {
    aes_release(ctx);
}

/* AES-CBC, no padding; inputs are always block aligned. */

aes_ctx_t *aes_cbc_init(const uint8_t *key, const uint8_t *iv, aes_direction_t direction) {
    return aes_create(key, iv, EVP_aes_128_cbc(), direction);
}

void aes_cbc_encrypt(aes_ctx_t *ctx, const uint8_t *in, uint8_t *out, int len) {
    assert(ctx->mode == AES_ENCRYPT);
    aes_apply(ctx, in, out, len);
}

void aes_cbc_decrypt(aes_ctx_t *ctx, const uint8_t *in, uint8_t *out, int len) {
    assert(ctx->mode == AES_DECRYPT);
    aes_decrypt_apply(ctx, in, out, len);
}

void aes_cbc_reset(aes_ctx_t *ctx) {
    aes_reinit(ctx, EVP_aes_128_cbc(), ctx->mode);
}

void aes_cbc_destroy(aes_ctx_t *ctx) {
    aes_release(ctx);
}

/* ---------------------------------------------------------------- X25519 */

struct x25519_key_s {
    EVP_PKEY *pkey;
};

x25519_key_t *x25519_key_generate(void) {
    x25519_key_t *key = (x25519_key_t *) calloc(1, sizeof(x25519_key_t));
    if (!key) {
        crypto_fail("x25519_key_generate/alloc");
    }
    EVP_PKEY_CTX *gen = EVP_PKEY_CTX_new_id(EVP_PKEY_X25519, NULL);
    if (!gen) {
        free(key);
        crypto_fail("x25519_key_generate/ctx");
    }
    if (EVP_PKEY_keygen_init(gen) != 1 ||
        EVP_PKEY_keygen(gen, &key->pkey) != 1) {
        EVP_PKEY_CTX_free(gen);
        free(key);
        crypto_fail("x25519_key_generate/keygen");
    }
    EVP_PKEY_CTX_free(gen);
    return key;
}

x25519_key_t *x25519_key_from_raw(const unsigned char data[X25519_KEY_SIZE]) {
    x25519_key_t *key = (x25519_key_t *) calloc(1, sizeof(x25519_key_t));
    if (!key) {
        crypto_fail("x25519_key_from_raw/alloc");
    }
    key->pkey = EVP_PKEY_new_raw_public_key(EVP_PKEY_X25519, NULL, data,
                                            X25519_KEY_SIZE);
    if (!key->pkey) {
        free(key);
        crypto_fail("x25519_key_from_raw/pkey");
    }
    return key;
}

void x25519_key_get_raw(unsigned char data[X25519_KEY_SIZE], const x25519_key_t *key) {
    assert(key);
    size_t out_len = X25519_KEY_SIZE;
    if (EVP_PKEY_get_raw_public_key(key->pkey, data, &out_len) != 1) {
        crypto_fail("x25519_key_get_raw");
    }
}

void x25519_key_destroy(x25519_key_t *key) {
    if (key) {
        EVP_PKEY_free(key->pkey);
        free(key);
    }
}

void x25519_derive_secret(unsigned char secret[X25519_KEY_SIZE],
                          const x25519_key_t *ours, const x25519_key_t *theirs) {
    assert(ours);
    assert(theirs);
    EVP_PKEY_CTX *dh = EVP_PKEY_CTX_new(ours->pkey, NULL);
    if (!dh) {
        crypto_fail("x25519_derive_secret/ctx");
    }
    size_t out_len = X25519_KEY_SIZE;
    if (EVP_PKEY_derive_init(dh) != 1 ||
        EVP_PKEY_derive_set_peer(dh, theirs->pkey) != 1 ||
        EVP_PKEY_derive(dh, secret, &out_len) != 1) {
        EVP_PKEY_CTX_free(dh);
        crypto_fail("x25519_derive_secret/derive");
    }
    EVP_PKEY_CTX_free(dh);
}

int get_random_bytes(unsigned char *buf, int num) {
    return RAND_bytes(buf, num);
}

void pk_to_base64(const unsigned char *pk, int pk_len, char *pk_base64, int len) {
    static const char digits[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int encoded_len = (pk_len / 3) * 4 + (pk_len % 3 ? 4 : 0);
    memset(pk_base64, 0, len);
    assert(len > encoded_len);

    int pos = 0;
    int i = 0;
    for (; i + 3 <= pk_len; i += 3) {
        unsigned int triple = ((unsigned int) pk[i] << 16) |
                              ((unsigned int) pk[i + 1] << 8) |
                              (unsigned int) pk[i + 2];
        pk_base64[pos++] = digits[(triple >> 18) & 0x3f];
        pk_base64[pos++] = digits[(triple >> 12) & 0x3f];
        pk_base64[pos++] = digits[(triple >> 6) & 0x3f];
        pk_base64[pos++] = digits[triple & 0x3f];
    }
    if (pk_len - i == 1) {
        unsigned int tail = (unsigned int) pk[i] << 16;
        pk_base64[pos++] = digits[(tail >> 18) & 0x3f];
        pk_base64[pos++] = digits[(tail >> 12) & 0x3f];
        pk_base64[pos++] = '=';
        pk_base64[pos++] = '=';
    } else if (pk_len - i == 2) {
        unsigned int tail = ((unsigned int) pk[i] << 16) |
                            ((unsigned int) pk[i + 1] << 8);
        pk_base64[pos++] = digits[(tail >> 18) & 0x3f];
        pk_base64[pos++] = digits[(tail >> 12) & 0x3f];
        pk_base64[pos++] = digits[(tail >> 6) & 0x3f];
        pk_base64[pos++] = '=';
    }
}

/* -------------------------------------------------------------- AES-GCM */

int gcm_encrypt(const unsigned char *plaintext, int plaintext_len,
                unsigned char *ciphertext,
                unsigned char *key, unsigned char *iv, unsigned char *tag) {
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    if (!ctx) {
        crypto_fail("gcm_encrypt/ctx");
    }
    int produced = 0;
    int total = 0;
    if (EVP_EncryptInit_ex(ctx, EVP_aes_128_gcm(), NULL, NULL, NULL) != 1 ||
        EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, 16, NULL) != 1 ||
        EVP_EncryptInit_ex(ctx, NULL, NULL, key, iv) != 1 ||
        EVP_EncryptUpdate(ctx, ciphertext, &produced, plaintext,
                          plaintext_len) != 1) {
        EVP_CIPHER_CTX_free(ctx);
        crypto_fail("gcm_encrypt/update");
    }
    total = produced;
    if (EVP_EncryptFinal_ex(ctx, ciphertext + produced, &produced) != 1 ||
        EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, 16, tag) != 1) {
        EVP_CIPHER_CTX_free(ctx);
        crypto_fail("gcm_encrypt/final");
    }
    total += produced;
    EVP_CIPHER_CTX_free(ctx);
    return total;
}

int gcm_decrypt(unsigned char *ciphertext, int ciphertext_len,
                unsigned char *plaintext,
                unsigned char *key, unsigned char *iv, unsigned char *tag) {
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    if (!ctx) {
        crypto_fail("gcm_decrypt/ctx");
    }
    int produced = 0;
    int total = 0;
    if (EVP_DecryptInit_ex(ctx, EVP_aes_128_gcm(), NULL, NULL, NULL) != 1 ||
        EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, 16, NULL) != 1 ||
        EVP_DecryptInit_ex(ctx, NULL, NULL, key, iv) != 1 ||
        EVP_DecryptUpdate(ctx, plaintext, &produced, ciphertext,
                          ciphertext_len) != 1 ||
        EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, 16, tag) != 1) {
        EVP_CIPHER_CTX_free(ctx);
        crypto_fail("gcm_decrypt/update");
    }
    total = produced;
    int verified = EVP_DecryptFinal_ex(ctx, plaintext + produced, &produced);
    EVP_CIPHER_CTX_free(ctx);
    if (verified == 1) {
        return total + produced;
    }
    return -1;
}

/* ---------------------------------------------------------------- ED25519 */

struct ed25519_key_s {
    EVP_PKEY *pkey;
};

ed25519_key_t *ed25519_key_generate(const char *device_id, const char *keyfile,
                                    int *result) {
    *result = 0;
    int persist = strlen(keyfile) > 0;
    int make_new = 0;

    ed25519_key_t *key = (ed25519_key_t *) calloc(1, sizeof(ed25519_key_t));
    if (!key) {
        crypto_fail("ed25519_key_generate/alloc");
    }

    if (persist) {
        FILE *file = fopen(keyfile, "r");
        if (file) {
            key->pkey = PEM_read_PrivateKey(file, NULL, NULL, NULL);
            fclose(file);
            if (!key->pkey) {
                /* Clear the error queue entry left by the failed parse. */
                ERR_clear_error();
                make_new = 1;
            }
        } else {
            make_new = 1;
        }
    } else {
        /* Deterministic fallback: first 32 bytes of SHA-512(salt||device_id)
         * as the raw private seed. Persistent across runs but insecure. */
        unsigned char digest[SHA512_DIGEST_LENGTH] = {0};
        const char *salt = DEVICE_KEY_SALT;
        sha_ctx_t *hash = sha_init();
        sha_update(hash, (const uint8_t *) salt, (int) strlen(salt));
        sha_update(hash, (const uint8_t *) device_id, (int) strlen(device_id));
        sha_final(hash, digest, NULL);
        sha_destroy(hash);
        key->pkey = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, NULL,
                                                 digest, ED25519_KEY_SIZE);
        if (!key->pkey) {
            free(key);
            crypto_fail("ed25519_key_generate/derive");
        }
    }

    if (make_new) {
        EVP_PKEY_CTX *gen = EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, NULL);
        if (!gen) {
            free(key);
            crypto_fail("ed25519_key_generate/ctx");
        }
        if (EVP_PKEY_keygen_init(gen) != 1 ||
            EVP_PKEY_keygen(gen, &key->pkey) != 1) {
            EVP_PKEY_CTX_free(gen);
            free(key);
            crypto_fail("ed25519_key_generate/keygen");
        }
        EVP_PKEY_CTX_free(gen);

        FILE *file = fopen(keyfile, "w");
        if (file) {
            if (PEM_write_PrivateKey(file, key->pkey, NULL, NULL, 0,
                                     NULL, NULL) != 1) {
                fclose(file);
                free(key);
                crypto_fail("ed25519_key_generate/write");
            }
            fclose(file);
            *result = 1;
        }
    }
    return key;
}

ed25519_key_t *ed25519_key_from_raw(const unsigned char data[ED25519_KEY_SIZE]) {
    ed25519_key_t *key = (ed25519_key_t *) calloc(1, sizeof(ed25519_key_t));
    if (!key) {
        crypto_fail("ed25519_key_from_raw/alloc");
    }
    key->pkey = EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, NULL, data,
                                            ED25519_KEY_SIZE);
    if (!key->pkey) {
        free(key);
        crypto_fail("ed25519_key_from_raw/pkey");
    }
    return key;
}

void ed25519_key_get_raw(unsigned char data[ED25519_KEY_SIZE], const ed25519_key_t *key) {
    assert(key);
    size_t out_len = ED25519_KEY_SIZE;
    if (EVP_PKEY_get_raw_public_key(key->pkey, data, &out_len) != 1) {
        crypto_fail("ed25519_key_get_raw");
    }
}

ed25519_key_t *ed25519_key_copy(const ed25519_key_t *key) {
    assert(key);
    ed25519_key_t *copy = (ed25519_key_t *) calloc(1, sizeof(ed25519_key_t));
    if (!copy) {
        crypto_fail("ed25519_key_copy/alloc");
    }
    copy->pkey = key->pkey;
    if (EVP_PKEY_up_ref(copy->pkey) != 1) {
        free(copy);
        crypto_fail("ed25519_key_copy/up_ref");
    }
    return copy;
}

void ed25519_key_destroy(ed25519_key_t *key) {
    if (key) {
        EVP_PKEY_free(key->pkey);
        free(key);
    }
}

void ed25519_sign(unsigned char *signature, size_t signature_len,
                  const unsigned char *data, size_t data_len,
                  const ed25519_key_t *key) {
    EVP_MD_CTX *signer = EVP_MD_CTX_new();
    if (!signer) {
        crypto_fail("ed25519_sign/ctx");
    }
    size_t sig_len = signature_len;
    if (EVP_DigestSignInit(signer, NULL, NULL, NULL, key->pkey) != 1 ||
        EVP_DigestSign(signer, signature, &sig_len, data, data_len) != 1) {
        EVP_MD_CTX_free(signer);
        crypto_fail("ed25519_sign/sign");
    }
    EVP_MD_CTX_free(signer);
}

int ed25519_verify(const unsigned char *signature, size_t signature_len,
                   const unsigned char *data, size_t data_len,
                   const ed25519_key_t *key) {
    EVP_MD_CTX *verifier = EVP_MD_CTX_new();
    if (!verifier) {
        crypto_fail("ed25519_verify/ctx");
    }
    if (EVP_DigestVerifyInit(verifier, NULL, NULL, NULL, key->pkey) != 1) {
        EVP_MD_CTX_free(verifier);
        crypto_fail("ed25519_verify/init");
    }
    int verdict = EVP_DigestVerify(verifier, signature, signature_len,
                                   data, data_len);
    if (verdict < 0) {
        EVP_MD_CTX_free(verifier);
        crypto_fail("ed25519_verify/verify");
    }
    EVP_MD_CTX_free(verifier);
    return verdict;
}

/* ----------------------------------------------------------------- SHA512 */

struct sha_ctx_s {
    EVP_MD_CTX *md;
};

sha_ctx_t *sha_init() {
    sha_ctx_t *ctx = (sha_ctx_t *) calloc(1, sizeof(sha_ctx_t));
    if (!ctx) {
        crypto_fail("sha_init/alloc");
    }
    ctx->md = EVP_MD_CTX_new();
    if (!ctx->md) {
        free(ctx);
        crypto_fail("sha_init/ctx");
    }
    if (EVP_DigestInit_ex(ctx->md, EVP_sha512(), NULL) != 1) {
        EVP_MD_CTX_free(ctx->md);
        free(ctx);
        crypto_fail("sha_init/init");
    }
    return ctx;
}

void sha_update(sha_ctx_t *ctx, const uint8_t *in, int len) {
    if (EVP_DigestUpdate(ctx->md, in, len) != 1) {
        crypto_fail("sha_update");
    }
}

void sha_final(sha_ctx_t *ctx, uint8_t *out, unsigned int *len) {
    if (EVP_DigestFinal_ex(ctx->md, out, len) != 1) {
        crypto_fail("sha_final");
    }
}

void sha_reset(sha_ctx_t *ctx) {
    if (EVP_MD_CTX_reset(ctx->md) != 1 ||
        EVP_DigestInit_ex(ctx->md, EVP_sha512(), NULL) != 1) {
        crypto_fail("sha_reset");
    }
}

void sha_destroy(sha_ctx_t *ctx) {
    if (ctx) {
        EVP_MD_CTX_free(ctx->md);
        free(ctx);
    }
}

/* -------------------------------------------------------------------- MD5 */

struct md5_ctx_s {
    EVP_MD_CTX *md;
};

md5_ctx_t *md5_init() {
    md5_ctx_t *ctx = (md5_ctx_t *) calloc(1, sizeof(md5_ctx_t));
    if (!ctx) {
        crypto_fail("md5_init/alloc");
    }
    ctx->md = EVP_MD_CTX_new();
    if (!ctx->md) {
        free(ctx);
        crypto_fail("md5_init/ctx");
    }
    if (EVP_DigestInit_ex(ctx->md, EVP_md5(), NULL) != 1) {
        EVP_MD_CTX_free(ctx->md);
        free(ctx);
        crypto_fail("md5_init/init");
    }
    return ctx;
}

void md5_update(md5_ctx_t *ctx, const uint8_t *in, int len) {
    if (EVP_DigestUpdate(ctx->md, in, len) != 1) {
        crypto_fail("md5_update");
    }
}

void md5_final(md5_ctx_t *ctx, uint8_t *out, unsigned int *len) {
    if (EVP_DigestFinal_ex(ctx->md, out, len) != 1) {
        crypto_fail("md5_final");
    }
}

void md5_reset(md5_ctx_t *ctx) {
    if (EVP_MD_CTX_reset(ctx->md) != 1 ||
        EVP_DigestInit_ex(ctx->md, EVP_md5(), NULL) != 1) {
        crypto_fail("md5_reset");
    }
}

void md5_destroy(md5_ctx_t *ctx) {
    if (ctx) {
        EVP_MD_CTX_free(ctx->md);
        free(ctx);
    }
}

#define HEX_MD5_SIZE 16

char *get_md5(char *string) {
    unsigned char digest[HEX_MD5_SIZE] = {0};
    md5_ctx_t *ctx = md5_init();
    md5_update(ctx, (const uint8_t *) string, (int) strlen(string));
    md5_final(ctx, digest, NULL);
    md5_destroy(ctx);

    static const char hexdigits[] = "0123456789abcdef";
    char *text = (char *) malloc(2 * HEX_MD5_SIZE + 1);
    if (!text) {
        crypto_fail("get_md5/alloc");
    }
    for (int i = 0; i < HEX_MD5_SIZE; i++) {
        text[2 * i] = hexdigits[digest[i] >> 4];
        text[2 * i + 1] = hexdigits[digest[i] & 0x0f];
    }
    text[2 * HEX_MD5_SIZE] = '\0';
    return text; /* caller frees */
}
