#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: sendsock <cmd>\n"); return 2; }
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) { perror("socket"); return 1; }
    struct sockaddr_un s; memset(&s, 0, sizeof(s));
    s.sun_family = AF_UNIX;
    strncpy(s.sun_path, "/tmp/snap.sock", sizeof(s.sun_path) - 1);
    if (connect(fd, (struct sockaddr *)&s, sizeof(s)) < 0) { perror("connect"); return 1; }
    write(fd, argv[1], strlen(argv[1]));
    write(fd, "\n", 1);
    char buf[256]; int n = read(fd, buf, sizeof(buf) - 1);
    if (n > 0) { buf[n] = 0; printf("%s", buf); }
    close(fd);
    return 0;
}
