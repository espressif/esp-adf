// Copyright (2025) Beijing Volcano Engine Technology Ltd.
// SPDX-License-Identifier: Apache-2.0

#include "util/volc_auth.h"

#include <stdlib.h>
#include <string.h>

#include "volc_mbedtls_compat.h"
#include <mbedtls/error.h>
#include <mbedtls/base64.h>
#include <mbedtls/md.h>
#if VOLC_MBEDTLS_V4
#include "psa/crypto.h"
#else
#include <mbedtls/aes.h>
#endif

#include "volc_osal.h"
#include "util/volc_base64.h"
#include "util/volc_list.h"
#include "util/volc_log.h"

typedef bool(predicate_func)(unsigned char c);

static bool _url_trim_pred(unsigned char ch) {
    if (ch < 32) {
        return true;
    }
    switch (ch) {
        case 0x20: /* ' ' - space */
        case 0x09: /* '\t' - horizontal tab */
        case 0x0A: /* '\n' - line feed */
        case 0x0B: /* '\v' - vertical tab */
        case 0x0C: /* '\f' - form feed */
        case 0x0D: /* '\r' - carriage return */
        case '\a': /* '\r' - carriage return */
            return true;
        default:
            return false;
    }
}
static int _right_trim_pred(unsigned char* str, predicate_func* pred) {
    int len = strlen((const char*)str);

    while(len > 0 && pred(str[len - 1])) {
        --len;
    }

    str[len] = '\0';
    return len;
}

static int __aes_cbc(bool encrypt, const unsigned char* key, unsigned char* iv, const unsigned char* input, uint32_t ilen, int key_bits, unsigned char* output) {
#if VOLC_MBEDTLS_V4
    psa_status_t status;
    psa_key_id_t key_id = PSA_KEY_ID_NULL;
    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_cipher_operation_t operation = PSA_CIPHER_OPERATION_INIT;
    size_t output_len = 0;
    size_t finish_len = 0;

    if (encrypt) {
        return -1;
    }

    status = psa_crypto_init();
    if (status != PSA_SUCCESS) {
        return -1;
    }

    psa_set_key_type(&attributes, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&attributes, (size_t)key_bits);
    psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_DECRYPT);
    psa_set_key_algorithm(&attributes, PSA_ALG_CBC_NO_PADDING);

    status = psa_import_key(&attributes, key, (size_t)key_bits / 8, &key_id);
    if (status != PSA_SUCCESS) {
        return -1;
    }

    status = psa_cipher_decrypt_setup(&operation, key_id, PSA_ALG_CBC_NO_PADDING);
    if (status != PSA_SUCCESS) {
        psa_destroy_key(key_id);
        return -1;
    }

    status = psa_cipher_set_iv(&operation, iv, 16);
    if (status != PSA_SUCCESS) {
        psa_cipher_abort(&operation);
        psa_destroy_key(key_id);
        return -1;
    }

    status = psa_cipher_update(&operation, input, ilen, output, ilen, &output_len);
    if (status != PSA_SUCCESS) {
        psa_cipher_abort(&operation);
        psa_destroy_key(key_id);
        return -1;
    }

    status = psa_cipher_finish(&operation, output + output_len, ilen - output_len, &finish_len);
    psa_destroy_key(key_id);
    return (status == PSA_SUCCESS) ? 0 : -1;
#else
    int ret = 0;
    int mode = encrypt ? MBEDTLS_AES_ENCRYPT : MBEDTLS_AES_DECRYPT;
    mbedtls_aes_context aes_ctx;
    mbedtls_aes_init(&aes_ctx);
    ret = mbedtls_aes_setkey_dec(&aes_ctx, key, key_bits);
    if (ret == 0) {
        ret = mbedtls_aes_crypt_cbc(&aes_ctx, mode, ilen, iv, (const unsigned char *)input, output);
    }
    mbedtls_aes_free(&aes_ctx);

    return ret == 0 ? 0 : -1;
#endif  /* VOLC_MBEDTLS_V4 */
}

#define AES_KEY_SIZE     16  // AES key size in bytes
#define AES_KEY_SIZE_24  24
#define AES_BLOCK_SIZE   16

char *volc_aes_decode(const char *secret, const char *input, const bool partial_secret)
{
    size_t decoded_len = 0;
    size_t buf_len = 0;
    size_t secret_len = 0;
    size_t key_len = 0;
    int key_bits = 0;
    unsigned char key[AES_KEY_SIZE_24] = {0};
    unsigned char iv[AES_BLOCK_SIZE] = {0};
    unsigned char *decoded_payload = NULL;
    uint8_t *output = NULL;
    if (input == NULL || strlen(input) == 0) {
        LOGE("Input is NULL or empty");
        return NULL;
    }
    if (secret == NULL) {
        LOGE("Secret is NULL");
        return NULL;
    }

    secret_len = strlen(secret);
    // partial secret: AES-128 with the first 16 bytes; otherwise AES-192 with the first 24 bytes
    key_len = partial_secret ? AES_KEY_SIZE : AES_KEY_SIZE_24;
    key_bits = partial_secret ? 128 : 192;
    if (secret_len < key_len) {
        LOGE("Secret length is less than %d: %d", (int)key_len, (int)secret_len);
        return NULL;
    }
    memcpy(key, secret, key_len);
    memcpy(iv, secret, AES_BLOCK_SIZE);  // Use the same secret for IV

    size_t input_len = strlen(input);
    int expected_len = volc_base64_decoded_length((const uint8_t *)input, (int)input_len);
    if (expected_len <= 0) {
        LOGE("Invalid base64 payload length: %d", expected_len);
        goto err_out_label;
    }
    buf_len = (size_t)expected_len;
    decoded_payload = (unsigned char *)volc_osal_calloc(buf_len + 1, 1);
    if (!decoded_payload) {
        LOGE("Failed to allocate memory for decoded payload");
        goto err_out_label;
    }
    if (volc_base64_decode((unsigned char *)decoded_payload, buf_len, &decoded_len, (const unsigned char *)input, input_len) != 0) {
        LOGE("Failed to base64 decode payload");
        goto err_out_label;
    }
    LOGV("decoded payload len: %zu", decoded_len);
    if (decoded_len == 0 || decoded_len % AES_BLOCK_SIZE != 0) {
        LOGE("Invalid encrypted payload length: %zu", decoded_len);
        goto err_out_label;
    }

    output = volc_osal_calloc(decoded_len + AES_BLOCK_SIZE, 1);  // room for the terminator
    if (!output) {
        LOGE("Failed to allocate memory for decrypted payload");
        goto err_out_label;
    }

    if (__aes_cbc(false, key, iv, decoded_payload, decoded_len, key_bits, output) != 0) {
        LOGE("Failed to decrypt payload");
        volc_osal_secure_zero(output, decoded_len + AES_BLOCK_SIZE);
        HAL_SAFE_FREE(output);
        goto err_out_label;
    }

    _right_trim_pred(output, _url_trim_pred);

    /* The plaintext is the device secret: never log its content. */
    LOGV("trimmed decrypted payload len: %d", (int)strlen((const char *)output));
err_out_label:
    if (decoded_payload) {
        volc_osal_secure_zero(decoded_payload, buf_len + 1);
        HAL_SAFE_FREE(decoded_payload);
    }
    volc_osal_secure_zero(key, sizeof(key));
    volc_osal_secure_zero(iv, sizeof(iv));
    return (char *)output;
}

void volc_sha256_hmac(const unsigned char* key, int keylen, const unsigned char* input, int ilen, unsigned char* output, int* plen) {
    mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), key, keylen, input, ilen, output);
    *(plen) = mbedtls_md_get_size(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256));
}
