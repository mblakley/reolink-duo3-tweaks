/*
 * rootshell_gate -- the key check in front of the tcp/2323 root shell.
 *
 *   tcpsvd -vE -c 4 <addr> 2323 /usr/bin/rootshell_gate /etc/soccercam_rootshell.sha256
 *
 * Until 2026-12-09 the listener ran /bin/sh directly: no login. On the release
 * build it binds 192.168.0.3 only, the address the camera keeps when its main
 * application fails to start, but anyone who can reach that address (a direct
 * cable, a neighbour on a 192.168.0.0/24 network during boot, or any LAN whose
 * DHCP hands the camera 192.168.0.3) got root without a password, and with it the
 * camera login baked into S99_NetState.
 *
 * Protocol (unchanged for clients apart from the first line):
 *   1. the client sends the key and a newline (CR LF accepted);
 *   2. if SHA-256(key) equals the digest in KEYFILE, the rest of the connection
 *      is handed to /bin/sh exactly as before (read to EOF, run, exit);
 *   3. otherwise it prints "denied", discards what follows and closes after
 *      two seconds.
 *
 * The key is read one byte at a time so nothing after the newline is consumed:
 * the shell sees the command bytes untouched. A client that sends nothing is cut
 * off after 15 s. Everything that is not a clean match is a refusal, including a
 * missing or malformed KEYFILE. Only the digest is on the camera; the key itself
 * is a 256-bit random value kept by the operator (see the builder).
 */
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/socket.h>

#include "../../recover/sha256.h"

#define KEY_MAX 256
#define READ_TIMEOUT_S 15
#define DENY_DELAY_S 2
/* A wrong-key upload (camsh put_file) is read and discarded up to this size or
 * DENY_DELAY_S, whichever comes first, so the client sees "denied", not a reset. */
#define DRAIN_MAX (8u << 20)

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

/* Exactly 64 lowercase hex digits, optionally followed by one newline. */
static int load_digest(const char *path, uint8_t out[32])
{
    char buf[80];
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, sizeof buf);
    close(fd);
    if (n != 64 && !(n == 65 && buf[64] == '\n')) return -1;
    for (int i = 0; i < 32; i++) {
        int hi = hexval((unsigned char)buf[2 * i]);
        int lo = hexval((unsigned char)buf[2 * i + 1]);
        if (hi < 0 || lo < 0) return -1;
        out[i] = (uint8_t)(hi << 4 | lo);
    }
    return 0;
}

/* One line from fd 0, byte by byte. Returns its length without the line end,
 * or -1 on EOF/error before a newline or a line longer than KEY_MAX. */
static int read_key(char *key)
{
    int len = 0;
    for (;;) {
        char c;
        ssize_t n = read(0, &c, 1);
        if (n != 1) return -1;
        if (c == '\n') break;
        if (len == KEY_MAX) return -1;
        key[len++] = c;
    }
    if (len > 0 && key[len - 1] == '\r') len--;
    return len;
}

static void deny_timer(int sig)
{
    (void)sig;
    _exit(1);
}

/* Refuse: say so, half-close, then swallow (and ignore) up to 64 KiB of what
 * the client already sent, and exit after DENY_DELAY_S. Closing with unread
 * bytes in the socket would make the kernel send a reset, and the client would
 * see "connection reset" instead of "denied". Nothing read here is executed. */
static void deny(void)
{
    static const char msg[] = "denied\n";
    char sink[4096];
    size_t total = 0;
    ssize_t ignored = write(1, msg, sizeof msg - 1);
    (void)ignored;
    shutdown(1, SHUT_WR);
    signal(SIGALRM, deny_timer);
    alarm(DENY_DELAY_S);
    for (;;) {
        ssize_t n = read(0, sink, sizeof sink);
        if (n <= 0 || (total += (size_t)n) >= DRAIN_MAX) break;
    }
    for (;;) pause();
}

int main(int argc, char **argv)
{
    uint8_t want[32], got[32];
    char key[KEY_MAX];

    if (argc != 2) {
        static const char usage[] = "usage: rootshell_gate KEYFILE\n";
        ssize_t ignored = write(2, usage, sizeof usage - 1);
        (void)ignored;
        return 2;
    }
    signal(SIGALRM, SIG_DFL);
    alarm(READ_TIMEOUT_S);

    int have_digest = load_digest(argv[1], want) == 0;
    int len = read_key(key);
    if (!have_digest || len <= 0) deny();

    struct sha256 s = sha256_start();
    sha256_feed(&s, (const uint8_t *)key, (size_t)len);
    sha256_end(&s, got);
    memset(key, 0, sizeof key);

    uint8_t diff = 0;
    for (int i = 0; i < 32; i++) diff |= (uint8_t)(got[i] ^ want[i]);
    if (diff) deny();

    alarm(0);
    execl("/bin/sh", "sh", (char *)NULL);
    _exit(127);
}
