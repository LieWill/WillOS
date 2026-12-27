#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_idf_version.h"

#if ESP_IDF_VERSION_MAJOR >= 6
#include "psa/crypto.h"

static inline bool will_sha256(const void *data, size_t n, uint8_t out[32]) {
    size_t written;
    return psa_crypto_init() == PSA_SUCCESS &&
           psa_hash_compute(PSA_ALG_SHA_256, data, n, out, 32, &written) ==
               PSA_SUCCESS && written == 32;
}

static inline bool will_hmac_sha256(const uint8_t *key, size_t len,
                                    const uint8_t *data, size_t n,
                                    uint8_t out[32]) {
    if (psa_crypto_init() != PSA_SUCCESS)
        return false;
    const psa_algorithm_t alg = PSA_ALG_HMAC(PSA_ALG_SHA_256);
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    /* WCP authentication keys are session material; never persist an imported
     * HMAC key in the IDF PSA/NVS trusted-storage backend. */
    psa_set_key_lifetime(&attr, PSA_KEY_LIFETIME_VOLATILE);
    psa_set_key_type(&attr, PSA_KEY_TYPE_HMAC);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&attr, alg);
    mbedtls_svc_key_id_t id;
    psa_status_t status = psa_import_key(&attr, key, len, &id);
    psa_reset_key_attributes(&attr);
    if (status != PSA_SUCCESS)
        return false;
    size_t written;
    status = psa_mac_compute(id, alg, data, n, out, 32, &written);
    return psa_destroy_key(id) == PSA_SUCCESS && status == PSA_SUCCESS &&
           written == 32;
}
#else
#include "mbedtls/md.h"
#include "mbedtls/sha256.h"

static inline bool will_sha256(const void *data, size_t n, uint8_t out[32]) {
    return mbedtls_sha256(data, n, out, 0) == 0;
}
static inline bool will_hmac_sha256(const uint8_t *key, size_t len,
                                    const uint8_t *data, size_t n,
                                    uint8_t out[32]) {
    return mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), key,
                           len, data, n, out) == 0;
}
#endif
