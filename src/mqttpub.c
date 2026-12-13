/* Minimal MQTT publisher daemon for the LSC camera.
 * Config via env (set by autorun from cam.conf):
 *   MQTT_BROKER (required, else exits), MQTT_PORT (1883), MQTT_TOPIC (lsccam),
 *   MQTT_USER, MQTT_PASS (optional).
 * Publishes:  <topic>/status = online (retained, periodic) + LWT "offline" (retained)
 *             <topic>/motion = ON / OFF  (retained, edge-triggered)
 *
 * Motion = freshness of /tmp/motion_active mtime (<= MOTION_WINDOW s => ON),
 * matching camweb /api/status (now - mtime <= 6). The earlier version used file
 * EXISTENCE, which latched ON forever because the motion marker is rewritten on
 * each motion but never deleted -> it never published OFF.
 *
 * MQTT 3.1.1, QoS0, no TLS. Reconnects on failure.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netdb.h>
#include <sys/time.h>
#include <arpa/inet.h>

#define MOTION_WINDOW 6   /* seconds; matches camweb /api/status */

static int sock_connect(const char *host, int port) {
    struct hostent *he = gethostbyname(host);
    if (!he) return -1;
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    struct sockaddr_in a; memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET; a.sin_port = htons(port);
    memcpy(&a.sin_addr, he->h_addr, he->h_length);
    struct timeval tv = { 5, 0 };
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (connect(s, (struct sockaddr *)&a, sizeof(a)) < 0) { close(s); return -1; }
    return s;
}

/* append a length-prefixed (2-byte) MQTT string */
static int put_str(unsigned char *p, const char *s) {
    int l = strlen(s);
    *p++ = l >> 8; *p++ = l & 0xff;
    memcpy(p, s, l);
    return l + 2;
}

/* write fixed header (control byte + varint remaining length) then body */
static int send_packet(int s, unsigned char ctrl, const unsigned char *body, int len) {
    unsigned char hdr[5]; int hl = 0;
    hdr[hl++] = ctrl;
    int x = len;
    do { unsigned char b = x & 0x7f; x >>= 7; if (x) b |= 0x80; hdr[hl++] = b; } while (x);
    if (write(s, hdr, hl) != hl) return -1;
    if (len && write(s, body, len) != len) return -1;
    return 0;
}

static int mqtt_connect(int s, const char *cid, const char *user, const char *pass,
                        const char *will_topic, const char *will_msg) {
    unsigned char b[512]; unsigned char *p = b;
    p += put_str(p, "MQTT");
    *p++ = 4;                       /* protocol level 3.1.1 */
    unsigned char flags = 0x02;     /* clean session */
    if (will_topic && *will_topic) flags |= 0x04 | 0x20; /* will flag + will retain, QoS0 */
    if (user && *user) flags |= 0x80;
    if (pass && *pass) flags |= 0x40;
    *p++ = flags;
    *p++ = 0; *p++ = 60;            /* keepalive 60s */
    p += put_str(p, cid);
    if (will_topic && *will_topic) { p += put_str(p, will_topic); p += put_str(p, will_msg); }
    if (user && *user) p += put_str(p, user);
    if (pass && *pass) p += put_str(p, pass);
    return send_packet(s, 0x10, b, p - b);   /* CONNECT */
}

static int mqtt_publish(int s, const char *topic, const char *payload, int retain) {
    unsigned char b[512]; unsigned char *p = b;
    p += put_str(p, topic);
    int pl = strlen(payload);
    memcpy(p, payload, pl); p += pl;
    return send_packet(s, 0x30 | (retain ? 1 : 0), b, p - b); /* PUBLISH QoS0 */
}

static int motion_now(void) {
    struct stat st;
    if (stat("/tmp/motion_active", &st) != 0) return 0;
    return (time(NULL) - st.st_mtime <= MOTION_WINDOW) ? 1 : 0;
}

int main(void) {
    const char *broker = getenv("MQTT_BROKER");
    if (!broker || !*broker) return 0; /* disabled */
    int port = getenv("MQTT_PORT") ? atoi(getenv("MQTT_PORT")) : 1883;
    const char *topic = getenv("MQTT_TOPIC"); if (!topic || !*topic) topic = "lsccam";
    const char *user = getenv("MQTT_USER");
    const char *pass = getenv("MQTT_PASS");

    char t_status[160], t_motion[160];
    snprintf(t_status, sizeof(t_status), "%s/status", topic);
    snprintf(t_motion, sizeof(t_motion), "%s/motion", topic);

    while (1) {
        int s = sock_connect(broker, port);
        if (s < 0) { sleep(10); continue; }
        /* LWT: broker publishes "offline" (retained) to status on unexpected drop */
        if (mqtt_connect(s, topic, user, pass, t_status, "offline") != 0) { close(s); sleep(10); continue; }
        unsigned char ack[8];
        if (read(s, ack, sizeof(ack)) < 4 || ack[0] != 0x20 || ack[3] != 0) { close(s); sleep(10); continue; }

        mqtt_publish(s, t_status, "online", 1);  /* clear any retained "offline" */
        int last_motion = -1; time_t last_status = time(NULL);
        while (1) {
            int m = motion_now();
            if (m != last_motion) {
                last_motion = m;
                if (mqtt_publish(s, t_motion, m ? "ON" : "OFF", 1) != 0) break;
            }
            time_t now = time(NULL);
            if (now - last_status >= 30) {
                last_status = now;
                if (mqtt_publish(s, t_status, "online", 1) != 0) break;
                unsigned char ping[2] = { 0xC0, 0x00 }; /* PINGREQ */
                if (write(s, ping, 2) != 2) break;
            }
            sleep(1);
        }
        close(s);
        sleep(5);
    }
    return 0;
}
