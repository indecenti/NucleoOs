/* NucleoOS — libssh2 build config for ESP-IDF (newlib + lwip, mbedTLS crypto backend).
   Pulled in by src/libssh2_setup.h when HAVE_CONFIG_H is defined (set in CMakeLists). Only the
   platform features actually present on the ESP32-S3 toolchain are enabled; the rest stay off and
   libssh2 falls back gracefully. No zlib (compression omitted to save RAM/flash). */
#ifndef LIBSSH2_CONFIG_H
#define LIBSSH2_CONFIG_H

#include <stdio.h>
#include <sys/types.h>

/* Headers available in ESP-IDF (newlib + lwip BSD sockets) */
#define HAVE_UNISTD_H 1
#define HAVE_INTTYPES_H 1
#define HAVE_SYS_SELECT_H 1
#define HAVE_SYS_SOCKET_H 1
#define HAVE_SYS_IOCTL_H 1
#define HAVE_SYS_TIME_H 1
#define HAVE_ARPA_INET_H 1
#define HAVE_NETINET_IN_H 1

/* Functions */
#define HAVE_GETTIMEOFDAY 1
#define HAVE_STRTOLL 1
#define HAVE_SNPRINTF 1
#define HAVE_SELECT 1

/* Non-blocking sockets via fcntl(O_NONBLOCK) (lwip/VFS) */
#define HAVE_O_NONBLOCK 1

/* Crypto backend: mbedTLS (ships with ESP-IDF) */
#ifndef LIBSSH2_MBEDTLS
#define LIBSSH2_MBEDTLS 1
#endif

/* 3DES is obsolete (and slow): never offered. */
#define LIBSSH2_NO_3DES 1

/* The transport is nucleo_tcp, not a socket (nap_shim.c): the "file descriptor" libssh2 holds is a nucleo_tcp
   handle, so the app works the same inside the firmware and as a store module, which has no sockets. The system
   headers come first: only libssh2's own calls are renamed. */
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include <sys/time.h>
#include <sys/select.h>
#include <sys/socket.h>
#ifdef __cplusplus
extern "C" {
#endif
extern int nssh_errno;
ssize_t nssh_recv(int h, void *buf, size_t len, int flags);
ssize_t nssh_send(int h, const void *buf, size_t len, int flags);
int nssh_select(int n, fd_set *r, fd_set *w, fd_set *e, struct timeval *tv);
int nssh_fcntl(int h, int cmd, ...);
#ifdef __cplusplus
}
#endif
#undef errno
#undef recv
#undef send
#undef select
#undef fcntl
#define errno  nssh_errno
#define recv   nssh_recv
#define send   nssh_send
#define select nssh_select
#define fcntl  nssh_fcntl

#ifdef NAP_MODULE
/* A store module: its own mbedTLS (nap_mbedtls_config.h) and the few libc names the native ABI does not have. */
#undef  MBEDTLS_CONFIG_FILE
#define MBEDTLS_CONFIG_FILE "nap_mbedtls_config.h"
int nssh_gettimeofday(struct timeval *tv, void *tz);
#undef  gettimeofday
#define gettimeofday nssh_gettimeofday
#undef  difftime
#define difftime(a, b) ((double)((a) - (b)))
#undef  feof
#define feof(f) __sfeof(f)
#undef  strtoll
#define strtoll(s, e, b) ((long long)strtol((s), (e), (b)))
#undef  fprintf
#define fprintf(f, ...) ((void)0)           /* libssh2 only prints debugging to stderr, which a module does not have */
#undef  setbuf
#define setbuf(f, b) ((void)0)              /* mbedTLS reads key files unbuffered: here buffered, then freed */
#endif

#endif /* LIBSSH2_CONFIG_H */
