// mbedTLS inside the SSH store module: see nap_mbedtls_config.h. Empty in the firmware.
#ifdef NAP_MODULE
#include "libssh2_config.h"
#include "../library/entropy.c"
#include "../library/ctr_drbg.c"
#endif
