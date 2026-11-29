/* Emulator-only stand-in for the control socket that libwcp-carplay.so serves inside the radio's
 * carplayservice (/tmp/run/wcp/carplay.sock). Used by run.sh --bt, which boots without the radio's
 * services: wcpd waits for this socket before it starts Bluetooth. Every request gets "err dra7-emu", so
 * Bluetooth, pairing, RFCOMM and the iAP2 link run as on the radio and setup stops at the MFi certificate.
 * One client at a time; a restarted wcpd is accepted after the previous one disconnects. */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#define SOCK "/tmp/run/wcp/carplay.sock"

/* fake-carplay -c 'REQUEST': instead, act as a client of the real socket (libwcp-carplay.so inside the
 * radio's carplayservice, run.sh --hmi): send one request line, as wcpd does, and print the reply. */
static int client(const char *req)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    char buf[4096];
    ssize_t n;
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    strncpy(a.sun_path, SOCK, sizeof a.sun_path - 1);
    if (s < 0 || connect(s, (struct sockaddr *)&a, sizeof a) < 0) {
        perror("fake-carplay -c: " SOCK);
        return 1;
    }
    if (write(s, req, strlen(req)) < 0 || write(s, "\n", 1) != 1)
        return 1;
    n = read(s, buf, sizeof buf - 1);
    if (n > 0) {
        buf[n] = 0;
        fputs(buf, stdout);
    }
    close(s);
    return n > 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    int l;
    if (argc == 3 && !strcmp(argv[1], "-c"))
        return client(argv[2]);
    l = socket(AF_UNIX, SOCK_STREAM, 0);
    mkdir("/tmp/run", 0755);
    mkdir("/tmp/run/wcp", 0755);
    strncpy(a.sun_path, SOCK, sizeof a.sun_path - 1);
    unlink(SOCK);
    if (l < 0 || bind(l, (struct sockaddr *)&a, sizeof a) < 0 || listen(l, 4) < 0) {
        perror("fake-carplay: " SOCK);
        return 1;
    }
    fprintf(stderr, "fake-carplay: serving " SOCK " (every request answered: err dra7-emu)\n");
    for (;;) {
        int c = accept(l, NULL, NULL);
        char ch;
        if (c < 0)
            continue;
        while (read(c, &ch, 1) == 1)
            if (ch == '\n' && write(c, "err dra7-emu\n", 13) != 13)
                break;
        close(c);
    }
}
