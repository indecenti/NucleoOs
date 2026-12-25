// libssh2 over nucleo_tcp: the calls libssh2_config.h renames. One SSH connection at a time.
#include "libssh2_config.h"
#include <stdarg.h>
#include <stdbool.h>
#include <string.h>

// nucleo_app/include/nucleo_tcp.h, declared here so libssh2 does not depend on nucleo_app.
extern int  nucleo_tcp_send(int h, const void *buf, int len, int timeout_ms);
extern int  nucleo_tcp_recv(int h, void *buf, int cap, int timeout_ms);
extern bool nucleo_tcp_readable(int h, int timeout_ms);
enum { TCP_TIMEOUT = -1, TCP_CLOSED = -2 };

int nssh_errno;
static int s_h;                    // the open connection (0 = none): what select() waits on
static volatile bool s_abort;      // the app is closing: every wait ends within a slice

// The app's side (app_ssh.cpp declares them): the nucleo_tcp handle given to libssh2_session_handshake(), and the
// switch that makes every wait of the session fail within 100 ms (any task may flip it).
void nssh_open(int handle) { s_h = handle; }
void nssh_abort(bool on) { s_abort = on; }

// Never waits: libssh2 waits in select().
ssize_t nssh_recv(int h, void *buf, size_t len, int flags)
{
    (void)flags;
    if (s_abort) { nssh_errno = ECONNRESET; return -1; }
    const int n = nucleo_tcp_recv(h, buf, len > 0x7fff ? 0x7fff : (int)len, 0);
    if (n > 0) return n;
    if (n == TCP_CLOSED) return 0;
    nssh_errno = n == TCP_TIMEOUT ? EAGAIN : ECONNRESET;
    return -1;
}

// nucleo_tcp_send sends all of it or fails: a packet is never left half sent.
ssize_t nssh_send(int h, const void *buf, size_t len, int flags)
{
    (void)flags;
    if (!s_abort && nucleo_tcp_send(h, buf, (int)len, 10000) == (int)len) return (ssize_t)len;
    nssh_errno = ECONNRESET;
    return -1;
}

int nssh_select(int n, fd_set *r, fd_set *w, fd_set *e, struct timeval *tv)
{
    (void)n; (void)e;
    if (w) return 1;               // sends wait by themselves
    if (!r) return 0;
    long left = tv ? tv->tv_sec * 1000L + tv->tv_usec / 1000 : 30000;
    for (;;) {
        if (s_abort) { nssh_errno = ECONNRESET; return -1; }
        const int slice = left > 100 ? 100 : (int)left;
        if (nucleo_tcp_readable(s_h, slice)) return 1;
        if ((left -= slice) <= 0) return 0;
    }
}

int nssh_fcntl(int h, int cmd, ...) { (void)h; (void)cmd; return 0; }

#ifdef NAP_MODULE
#include "mbedtls/build_info.h"
#include "mbedtls/entropy.h"
extern uint32_t esp_random(void);
extern int64_t esp_timer_get_time(void);

int nssh_gettimeofday(struct timeval *tv, void *tz)    // libssh2 only measures intervals with it
{
    (void)tz;
    const int64_t us = esp_timer_get_time();
    tv->tv_sec = (time_t)(us / 1000000); tv->tv_usec = (suseconds_t)(us % 1000000);
    return 0;
}

uint64_t __bswapdi2(uint64_t v)                         // a compiler helper the native ABI does not have
{
    return ((uint64_t)__builtin_bswap32((uint32_t)v) << 32) | __builtin_bswap32((uint32_t)(v >> 32));
}

// The chip's generator is a true random source while Wi-Fi is on, which it is for the whole session.
int mbedtls_hardware_poll(void *data, unsigned char *out, size_t len, size_t *olen)
{
    (void)data;
    for (size_t i = 0; i < len; i += 4) {
        const uint32_t v = esp_random();
        memcpy(out + i, &v, len - i < 4 ? len - i : 4);
    }
    *olen = len;
    return 0;
}

void mbedtls_strerror(int err, char *buf, size_t len)   // the code, without the 10 KB of messages
{
    if (len) snprintf(buf, len, "mbedtls -0x%04x", (unsigned)-err);
}
#endif
