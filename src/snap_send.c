/* snap_send: send one command line to the hook's UNIX control socket /tmp/snap.sock.
   Usage: snap_send "RECORD 0"   (busybox nc has no -U, so we need this helper). */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return 1;
    struct sockaddr_un a;
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    strncpy(a.sun_path, "/tmp/snap.sock", sizeof(a.sun_path) - 1);
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) < 0) { close(fd); return 1; }
    char buf[256];
    int n = snprintf(buf, sizeof(buf), "%s\n", argv[1]);
    if (n > 0) { ssize_t w = write(fd, buf, n); (void)w; }
    char r[64];
    ssize_t rr = read(fd, r, sizeof(r));  /* give the hook a moment to act */
    (void)rr;
    close(fd);
    return 0;
}
