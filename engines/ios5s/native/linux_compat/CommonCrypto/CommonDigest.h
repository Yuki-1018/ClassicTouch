#pragma once
#include <cstdint>
#include <openssl/sha.h>
typedef uint32_t CC_LONG;
#define CC_SHA1_DIGEST_LENGTH SHA_DIGEST_LENGTH
#define CC_SHA256_DIGEST_LENGTH SHA256_DIGEST_LENGTH
#define CC_SHA384_DIGEST_LENGTH SHA384_DIGEST_LENGTH
inline unsigned char* CC_SHA1(const void* data, CC_LONG len, unsigned char* md) {
    return SHA1((const unsigned char*)data, len, md);
}
inline unsigned char* CC_SHA256(const void* data, CC_LONG len, unsigned char* md) {
    return SHA256((const unsigned char*)data, len, md);
}
inline unsigned char* CC_SHA384(const void* data, CC_LONG len, unsigned char* md) {
    return SHA384((const unsigned char*)data, len, md);
}
