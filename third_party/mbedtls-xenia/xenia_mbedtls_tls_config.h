// Game Vault (Xbox app): mbedTLS with TLS for curl (Xbox Live services).
// The default mbedTLS config, without the hardware AES paths: the kernel's
// XeCrypt AES code reads the round keys from the start of the context.
#ifndef XENIA_MBEDTLS_TLS_CONFIG_H_
#define XENIA_MBEDTLS_TLS_CONFIG_H_

#include "mbedtls/mbedtls_config.h"

#undef MBEDTLS_AESNI_C
#undef MBEDTLS_AESCE_C
#undef MBEDTLS_PADLOCK_C

#endif  // XENIA_MBEDTLS_TLS_CONFIG_H_
