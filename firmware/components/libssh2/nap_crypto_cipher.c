// mbedTLS inside the SSH store module: see nap_mbedtls_config.h. Empty in the firmware.
#ifdef NAP_MODULE
#include "libssh2_config.h"
#include "../library/aes.c"
#include "../library/cipher.c"
#include "../library/cipher_wrap.c"
#endif
