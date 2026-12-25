// The SSH store module's libssh2 + crypto (components/libssh2, built with NAP_MODULE) on the PC, driven with the
// calls app_ssh.cpp makes, against a real server. See test.py.
//   client <port> <user> pw <password> | client <port> <user> key <file> <passphrase or ->
// "Connecting" is accepting: test.py runs on Windows and bridges this WSL port to the server.
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <libssh2.h>

void nssh_open(int h);
void nssh_abort(bool on);

// nucleo_tcp and the two firmware calls the shim uses
static int s_fd = -1, s_last;
bool nucleo_tcp_readable(int h, int ms) { struct pollfd p = { s_fd, POLLIN, 0 }; return poll(&p, 1, ms) > 0; }
int nucleo_tcp_recv(int h, void *b, int cap, int ms)
{
    if (!nucleo_tcp_readable(h, ms)) return -1;
    const int n = recv(s_fd, b, cap, 0);
    if (n <= 0) s_last = n < 0 ? errno : -1;
    return n > 0 ? n : n == 0 ? -2 : -3;
}
int nucleo_tcp_send(int h, const void *b, int len, int ms)
{
    for (int o = 0; o < len; ) { const int n = send(s_fd, (const char *)b + o, len - o, MSG_NOSIGNAL); if (n <= 0) return -3; o += n; }
    return len;
}
uint32_t esp_random(void) { uint32_t v; if (getrandom(&v, 4, 0) != 4) abort(); return v; }
int64_t esp_timer_get_time(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000LL + t.tv_nsec / 1000; }

static int fail(LIBSSH2_SESSION *s, const char *what)
{
    char *m = NULL; const int e = s ? libssh2_session_last_error(s, &m, NULL, 0) : 0;
    printf("FAIL %s (%d %s)\n", what, e, m ? m : "");
    fflush(stdout); _exit(1);      // no cleanup here, so no leak report either: a session that works is what is checked for leaks
}

int main(int argc, char **argv)
{
    if (argc < 5) return 2;
    int l = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(atoi(argv[1])), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    if (bind(l, (struct sockaddr *)&a, sizeof a) || listen(l, 1)) return fail(NULL, "listen");
    printf("ready\n"); fflush(stdout);
    s_fd = accept(l, NULL, NULL);
    if (libssh2_init(0)) return fail(NULL, "init");
    LIBSSH2_SESSION *s = libssh2_session_init();
    nssh_open(1); nssh_abort(false);
    libssh2_session_set_blocking(s, 1); libssh2_session_set_timeout(s, 20000);
    const int64_t t0 = esp_timer_get_time();
    if (libssh2_session_handshake(s, 1)) return fail(s, "handshake");
    size_t kl; int kt;
    if (!libssh2_session_hostkey(s, &kl, &kt) || !libssh2_hostkey_hash(s, LIBSSH2_HOSTKEY_HASH_SHA256)) return fail(s, "hostkey");
    const char *kex = libssh2_session_methods(s, LIBSSH2_METHOD_KEX), *hk = libssh2_session_methods(s, LIBSSH2_METHOD_HOSTKEY),
               *ci = libssh2_session_methods(s, LIBSSH2_METHOD_CRYPT_CS), *mac = libssh2_session_methods(s, LIBSSH2_METHOD_MAC_CS);
    printf("%s / %s / %s / %s, %d ms\n", kex, hk, ci, mac, (int)((esp_timer_get_time() - t0) / 1000));
    char pub[512]; snprintf(pub, sizeof pub, "%s.pub", argv[4]);   // as app_ssh.cpp: the .pub beside the key, when there is one
    int rc = !strcmp(argv[3], "pw") ? libssh2_userauth_password(s, argv[2], argv[4])
           : libssh2_userauth_publickey_fromfile_ex(s, argv[2], strlen(argv[2]), access(pub, R_OK) ? NULL : pub, argv[4], argc > 5 && strcmp(argv[5], "-") ? argv[5] : NULL);
    if (rc) return fail(s, "auth");
    LIBSSH2_CHANNEL *c = libssh2_channel_open_session(s);
    if (!c) return fail(s, "channel");
    if (libssh2_channel_exec(c, "nucleo-test")) return fail(s, "exec");
    // the server answers with a line per number, then "end": enough to need window adjustments
    libssh2_session_set_blocking(s, 0);
    long bytes = 0; unsigned sum = 0; char b[512]; const int64_t until = esp_timer_get_time() + 20000000;
    while (esp_timer_get_time() < until) {
        const int n = libssh2_channel_read(c, b, sizeof b);
        if (n > 0) { bytes += n; for (int i = 0; i < n; i++) sum = sum * 31 + (unsigned char)b[i]; }
        else if (n == 0 && libssh2_channel_eof(c)) break;
        else if (n < 0 && n != LIBSSH2_ERROR_EAGAIN) { printf("after %ld bytes, h_err %d\n", bytes, s_last); return fail(s, "read"); }
        else usleep(1000);
    }
    libssh2_session_set_blocking(s, 1);
    libssh2_channel_close(c); libssh2_channel_free(c);
    libssh2_session_disconnect(s, "bye"); libssh2_session_free(s); libssh2_exit();
    printf("OK %ld bytes sum %08x\n", bytes, sum);
    return 0;
}
