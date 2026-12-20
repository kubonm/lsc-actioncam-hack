#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/time.h>

int main(int argc, char **argv) {
    if (argc < 2) return 1;
    signal(SIGPIPE, SIG_IGN);
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    if (s < 0) return 2;

    struct timeval tv;
    tv.tv_sec = 2;
    tv.tv_usec = 0;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, "/tmp/snap.sock", sizeof(addr.sun_path) - 1);
    if (connect(s, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(s);
        return 3;
    }
    /* all arguments, joined by spaces: "snapcmd PLAY /usr/share/x.mp3" sends "PLAY /usr/share/x.mp3"
       (it used to send argv[1] only, so every two-word command answered ERR) */
    char msg[256]; int len = 0;
    for (int i = 1; i < argc && len < (int)sizeof(msg) - 2; i++)
        len += snprintf(msg + len, sizeof(msg) - 1 - len, i > 1 ? " %s" : "%s", argv[i]);
    if (len > (int)sizeof(msg) - 2) len = sizeof(msg) - 2;
    msg[len++] = '\n';
    write(s, msg, len);
    char buf[128] = {0};
    int n = read(s, buf, sizeof(buf) - 1);
    if (n > 0) printf("%s", buf);
    close(s);
    return 0;
}
