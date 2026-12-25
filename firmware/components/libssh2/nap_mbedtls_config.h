// The crypto the SSH app's store module carries inside itself (NAP_MODULE, docs/native-apps.md "SSH").
//
// The firmware does not export mbedTLS: its context structures would become part of the native ABI for good. The
// module compiles the few pieces libssh2 needs from ESP-IDF's own mbedTLS sources (nap_crypto_*.c), in software:
// no hardware AES/SHA/MPI drivers, so nothing here is shared with the firmware or contends with its TLS.
#pragma once

#define MBEDTLS_HAVE_ASM
#define MBEDTLS_FS_IO                       // private keys and known_hosts are files on the card

// ciphers: aes-ctr / aes-cbc sessions, and AES-encrypted private keys. No 3DES, no RC4, no Blowfish.
#define MBEDTLS_AES_C
#define MBEDTLS_AES_ROM_TABLES              // constant tables: in the mapped flash, not in the app's RAM
#define MBEDTLS_AES_FEWER_TABLES
#define MBEDTLS_CIPHER_C
#define MBEDTLS_CIPHER_MODE_CBC
#define MBEDTLS_CIPHER_MODE_CTR
#define MBEDTLS_CIPHER_PADDING_PKCS7

// hashes (MD5: only the legacy PEM key encryption and hmac-md5 of old servers)
#define MBEDTLS_MD_C
#define MBEDTLS_MD5_C
#define MBEDTLS_SHA1_C
#define MBEDTLS_SHA224_C
#define MBEDTLS_SHA256_C
#define MBEDTLS_SHA384_C
#define MBEDTLS_SHA512_C

// key exchange and signatures: DH groups, ECDH and ECDSA on the NIST curves, RSA PKCS#1 v1.5
#define MBEDTLS_BIGNUM_C
#define MBEDTLS_MPI_WINDOW_SIZE 3           // RAM against speed: a big exponentiation keeps 2^(n-1) numbers
#define MBEDTLS_ECP_C
#define MBEDTLS_ECP_DP_SECP256R1_ENABLED
#define MBEDTLS_ECP_DP_SECP384R1_ENABLED
#define MBEDTLS_ECP_DP_SECP521R1_ENABLED
#define MBEDTLS_ECP_NIST_OPTIM
#define MBEDTLS_ECP_WINDOW_SIZE 4
#define MBEDTLS_ECP_FIXED_POINT_OPTIM 0
#define MBEDTLS_ECDH_C
#define MBEDTLS_ECDSA_C
#define MBEDTLS_RSA_C
#define MBEDTLS_PKCS1_V15

// private key files: PEM / DER, PKCS#1, SEC1, PKCS#8, with or without a passphrase
#define MBEDTLS_PK_C
#define MBEDTLS_PK_PARSE_C
#define MBEDTLS_PK_PARSE_EC_EXTENDED
#define MBEDTLS_PK_PARSE_EC_COMPRESSED
#define MBEDTLS_PEM_PARSE_C
#define MBEDTLS_BASE64_C
#define MBEDTLS_ASN1_PARSE_C
#define MBEDTLS_ASN1_WRITE_C
#define MBEDTLS_OID_C
#define MBEDTLS_PKCS5_C

// randomness: CTR-DRBG seeded from the chip's generator (mbedtls_hardware_poll in nap_shim.c)
#define MBEDTLS_ENTROPY_C
#define MBEDTLS_NO_PLATFORM_ENTROPY
#define MBEDTLS_ENTROPY_HARDWARE_ALT
#define MBEDTLS_CTR_DRBG_C
