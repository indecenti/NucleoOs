// mbedTLS inside the SSH store module: see nap_mbedtls_config.h. Empty in the firmware.
#ifdef NAP_MODULE
#include "libssh2_config.h"
#include "../library/md.c"
#include "../library/md5.c"
#include "../library/sha1.c"
#include "../library/sha256.c"
#define K K512                       // sha256.c and sha512.c both name their table K
#include "../library/sha512.c"
#endif
