#include "willos/wcode/elf.h"
#include <string.h>
#ifdef ESP_PLATFORM
#include "mbedtls/sha256.h"
#else
#include <openssl/sha.h>
#endif

bool will_wcode_matches_digest(const will_code_unit_t *unit, const void *bytes,
                               size_t size) {
    if (!unit || !bytes || !size || size != unit->byte_size)
        return false;
    uint8_t digest[WILL_WCODE_DIGEST_BYTES];
#ifdef ESP_PLATFORM
    if (mbedtls_sha256(bytes, size, digest, 0))
        return false;
#else
    if (!SHA256(bytes, size, digest))
        return false;
#endif
    return memcmp(digest, unit->sha256, sizeof(digest)) == 0;
}
