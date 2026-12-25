// mbedTLS inside the SSH store module: see nap_mbedtls_config.h. Empty in the firmware.
#ifdef NAP_MODULE
#include "libssh2_config.h"
#include "../library/pkparse.c"
#include "../library/pem.c"
#include "../library/base64.c"
#include "../library/pkcs5.c"
#endif
