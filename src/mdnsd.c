/* Minimal mDNS responder: advertises <hostname>.local -> wlan0 IPv4.
 * Responds to A-record queries and sends periodic announcements.
 * Hostname read from /etc/config/hostname (fallback gethostname()).
 * Usage: mdnsd [interface]   (default wlan0)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <net/if.h>

static char g_host[64] = "lsccam";
static const char *g_if = "wlan0";

static unsigned int local_ip(void) {
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return 0;
    struct ifreq ifr; memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, g_if, IFNAMSIZ - 1);
    unsigned int ip = 0;
    if (ioctl(s, SIOCGIFADDR, &ifr) == 0)
        ip = ((struct sockaddr_in *)&ifr.ifr_addr)->sin_addr.s_addr;
    close(s);
    return ip;
}

static void load_hostname(void) {
    FILE *f = fopen("/etc/config/hostname", "r");
    if (f) { if (fgets(g_host, sizeof(g_host), f)) {
        char *n = strchr(g_host, '\n'); if (n) *n = 0;
        char *r = strchr(g_host, '\r'); if (r) *r = 0;
    } fclose(f); }
    if (!g_host[0]) gethostname(g_host, sizeof(g_host));
}

/* Build an A-record answer for <hostname>.local into buf. Returns length. */
static int build_answer(unsigned char *buf, unsigned short id, unsigned int ip) {
    unsigned char *p = buf;
    /* header */
    *p++ = id >> 8; *p++ = id & 0xff;      /* id (0 for announce) */
    *p++ = 0x84; *p++ = 0x00;              /* flags: QR=1 AA=1 */
    *p++ = 0; *p++ = 0;                    /* qdcount */
    *p++ = 0; *p++ = 1;                    /* ancount = 1 */
    *p++ = 0; *p++ = 0;                    /* nscount */
    *p++ = 0; *p++ = 0;                    /* arcount */
    /* name: <host>.local */
    int hl = strlen(g_host);
    *p++ = hl; memcpy(p, g_host, hl); p += hl;
    *p++ = 5; memcpy(p, "local", 5); p += 5;
    *p++ = 0;
    /* type A, class IN + cache-flush bit */
    *p++ = 0; *p++ = 1;
    *p++ = 0x80; *p++ = 1;
    /* TTL 120s */
    *p++ = 0; *p++ = 0; *p++ = 0; *p++ = 120;
    /* rdlength 4 */
    *p++ = 0; *p++ = 4;
    memcpy(p, &ip, 4); p += 4;
    return p - buf;
}

/* Case-insensitive check that the question name equals <host>.local */
static int name_matches(const unsigned char *q, int qlen) {
    char name[128]; int ni = 0;
    int i = 0;
    while (i < qlen && q[i]) {
        int len = q[i++];
        if (len > 63 || i + len > qlen) return 0;
        for (int j = 0; j < len && ni < 120; j++) name[ni++] = q[i++];
        name[ni++] = '.';
    }
    if (ni > 0) name[ni - 1] = 0; else name[0] = 0;
    char want[128];
    snprintf(want, sizeof(want), "%s.local", g_host);
    return strcasecmp(name, want) == 0;
}

int main(int argc, char **argv) {
    if (argc > 1) g_if = argv[1];
    load_hostname();

    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return 1;
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in a; memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET; a.sin_port = htons(5353); a.sin_addr.s_addr = INADDR_ANY;
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) < 0) { close(s); return 2; }

    struct ip_mreq mr; memset(&mr, 0, sizeof(mr));
    mr.imr_multiaddr.s_addr = inet_addr("224.0.0.251");
    mr.imr_interface.s_addr = INADDR_ANY;
    setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mr, sizeof(mr));

    struct sockaddr_in mdns; memset(&mdns, 0, sizeof(mdns));
    mdns.sin_family = AF_INET; mdns.sin_port = htons(5353);
    mdns.sin_addr.s_addr = inet_addr("224.0.0.251");

    fcntl(s, F_SETFL, O_NONBLOCK);
    unsigned char buf[1500], out[256];
    time_t last_announce = 0;

    while (1) {
        struct sockaddr_in from; socklen_t fl = sizeof(from);
        int n = recvfrom(s, buf, sizeof(buf), 0, (struct sockaddr *)&from, &fl);
        if (n > 12) {
            int qd = (buf[4] << 8) | buf[5];
            int flags = (buf[2] << 8) | buf[3];
            if (!(flags & 0x8000) && qd > 0) { /* a query */
                /* walk first question */
                const unsigned char *q = buf + 12;
                int qlen = n - 12;
                if (name_matches(q, qlen)) {
                    unsigned int ip = local_ip();
                    if (ip) {
                        int ol = build_answer(out, 0, ip);
                        sendto(s, out, ol, 0, (struct sockaddr *)&mdns, sizeof(mdns));
                    }
                }
            }
        }
        time_t now = time(NULL);
        if (now - last_announce >= 30) {
            last_announce = now;
            unsigned int ip = local_ip();
            if (ip) {
                int ol = build_answer(out, 0, ip);
                sendto(s, out, ol, 0, (struct sockaddr *)&mdns, sizeof(mdns));
            }
            load_hostname(); /* pick up hostname changes */
        }
        usleep(200000);
    }
    return 0;
}
