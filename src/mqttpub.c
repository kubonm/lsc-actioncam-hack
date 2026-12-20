/* MQTT client of the LSC camera, with Home Assistant discovery.
 *
 * Environment (services.sh takes it from cam.conf):
 *   MQTT_BROKER (required, else exits), MQTT_PORT (1883), MQTT_TOPIC (lsccam),
 *   MQTT_USER, MQTT_PASS (optional), MQTT_HA=0 switches discovery off.
 *
 * Publishes, all retained:          Accepts (never retained messages):
 *   <topic>/status     online, offline (last will)
 *   <topic>/motion     ON, OFF
 *   <topic>/recording  ON, OFF        <topic>/recording/set  ON, OFF
 *   <topic>/light      ON, OFF        <topic>/light/set      ON, OFF
 *   <topic>/night      Auto, Off, On  <topic>/night/set      Auto, Off, On
 *   <topic>/wifi       dBm            <topic>/chime/set      PRESS
 *   <topic>/sd_free    MB             <topic>/restart/set    PRESS
 *
 * Motion = age of /tmp/motion_active: the marker is rewritten on each motion and never deleted,
 * so its existence alone would mean ON forever.
 *
 * MQTT 3.1.1, QoS 0, no TLS. Reconnects on failure. Nothing received ever reaches a shell.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <signal.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/syscall.h>
#include <netinet/in.h>
#include <netdb.h>
#include <arpa/inet.h>

#ifndef ROOT                     /* host test: another directory instead of / */
#define ROOT ""
#endif
#define MOTION_WINDOW 6          /* seconds; matches camweb /api/status */
#define SW_INI ROOT "/etc/config/_ht_sw_settings.ini"
#define REC_ON ROOT "/etc/config/rec_on"

static char base[110], id[24] = "lsc_camera", host[64] = "lscactioncam", fw[32] = "?";
static int sock = -1;

/* Seconds since boot. Not clock_gettime(): musl asks with the time64 system call first, and this
   vendor kernel answers "success" for CLOCK_MONOTONIC without filling in the time. */
static long uptime_s(void) {
    long t[2] = { 0, 0 };
#ifdef SYS_clock_gettime32
    syscall(SYS_clock_gettime32, 1, t);
#else
    syscall(SYS_clock_gettime, 1, t);            /* host test */
#endif
    return t[0];
}

/* ---------- protocol ---------- */

static int sock_connect(const char *name, int port) {
    struct hostent *he = gethostbyname(name);
    if (!he) return -1;
    int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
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

/* fixed header (control byte + varint remaining length) and body in one write */
static int send_packet(unsigned char ctrl, const unsigned char *body, int len) {
    unsigned char b[2600]; int n = 0, x = len;
    if (len > 2560) return -1;
    b[n++] = ctrl;
    do { unsigned char c = x & 0x7f; x >>= 7; if (x) c |= 0x80; b[n++] = c; } while (x);
    memcpy(b + n, body, len); n += len;
    return send(sock, b, n, MSG_NOSIGNAL) == n ? 0 : -1;
}

static int mqtt_connect(const char *cid, const char *user, const char *pass, const char *will_topic) {
    unsigned char b[900]; unsigned char *p = b;
    p += put_str(p, "MQTT");
    *p++ = 4;                                    /* protocol level 3.1.1 */
    unsigned char flags = 0x02 | 0x04 | 0x20;    /* clean session, retained will */
    if (user && *user) flags |= 0x80;
    if (user && *user && pass && *pass) flags |= 0x40;
    *p++ = flags;
    *p++ = 0; *p++ = 60;                         /* keepalive 60 s */
    p += put_str(p, cid);
    p += put_str(p, will_topic); p += put_str(p, "offline");
    if (flags & 0x80) p += put_str(p, user);
    if (flags & 0x40) p += put_str(p, pass);
    return send_packet(0x10, b, p - b);
}

static int publish(const char *topic, const char *payload) {          /* QoS 0, retained */
    unsigned char b[2560]; int tl = strlen(topic), pl = strlen(payload);
    if (tl + pl + 2 > (int)sizeof(b)) return -1;
    int n = put_str(b, topic);
    memcpy(b + n, payload, pl);
    return send_packet(0x31, b, n + pl);
}

static int pub(const char *name, const char *payload) {
    char t[160]; snprintf(t, sizeof(t), "%s/%s", base, name);
    return publish(t, payload);
}

static int subscribe(const char *topic) {
    static int pid = 1;
    unsigned char b[200]; int n = 0;
    b[n++] = pid >> 8; b[n++] = pid & 0xff; pid++;
    n += put_str(b + n, topic);
    b[n++] = 0;                                  /* QoS 0 */
    return send_packet(0x82, b, n);
}

static int read_full(unsigned char *b, int n) {
    int got = 0;
    while (got < n) { int r = recv(sock, b + got, n - got, 0); if (r <= 0) return -1; got += r; }
    return 0;
}

/* ---------- camera ---------- */

static void read_line(const char *path, char *out, int max) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    char b[128];
    if (fgets(b, sizeof(b), f)) { b[strcspn(b, "\r\n")] = 0; if (*b) snprintf(out, max, "%s", b); }
    fclose(f);
}

static int ini_int(const char *key, int def) {
    FILE *f = fopen(SW_INI, "r");
    char l[160], fmt[48]; int v = def;
    if (!f) return def;
    snprintf(fmt, sizeof(fmt), " %s = %%d", key);
    while (fgets(l, sizeof(l), f)) if (sscanf(l, fmt, &v) == 1) break;
    fclose(f);
    return v;
}

static int motion_now(void) {
    struct stat st;
    if (stat(ROOT "/tmp/motion_active", &st) != 0) return 0;
    return time(NULL) - st.st_mtime <= MOTION_WINDOW;
}

static int recording_on(void) { char v[8] = "0"; read_line(REC_ON, v, sizeof(v)); return atoi(v) == 1; }

static int wifi_dbm(void) {
    char l[200]; int v = 0;
    FILE *f = fopen(ROOT "/proc/net/wireless", "r");
    if (!f) return 0;
    while (fgets(l, sizeof(l), f)) { char *w = strstr(l, "wlan0:"); if (w) sscanf(w + 6, "%*s %*s %d", &v); }
    fclose(f);
    return v;
}

static long sd_free_mb(void) {
    struct statvfs s; struct stat dev;
    if (stat(ROOT "/tmp/sd_ready", &dev) != 0 || statvfs(ROOT "/mnt", &s) != 0) return -1;
    return (long)((unsigned long long)s.f_bavail * s.f_frsize / 1048576);
}

/* one command line to the hook in anyka_ipc */
static void hook(const char *cmd) {
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return;
    struct sockaddr_un a; memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX; strcpy(a.sun_path, ROOT "/tmp/snap.sock");
    struct timeval tv = { 3, 0 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (connect(s, (struct sockaddr *)&a, sizeof(a)) == 0) {
        char b[64]; int n = snprintf(b, sizeof(b), "%s\n", cmd);
        if (send(s, b, n, MSG_NOSIGNAL) == n) recv(s, b, sizeof(b), 0);
    }
    close(s);
}

static void restart_camera(void) {
    FILE *w = fopen(ROOT "/etc/config/.reboot_why", "w"); if (w) { fputs("restart from Home Assistant", w); fclose(w); }
    sync();
    if (fork() == 0) { execl(ROOT "/sbin/reboot", "reboot", (char *)NULL); _exit(1); }
}

static const char *const NIGHT[3] = { "Auto", "Off", "On" };     /* = values of ir_mode */

static void command(const char *name, const char *val) {
    if (!strcmp(name, "recording/set") && (!strcmp(val, "ON") || !strcmp(val, "OFF"))) {
        FILE *f = fopen(REC_ON, "w");
        if (f) { fputs(val[1] == 'N' ? "1\n" : "0\n", f); fclose(f); }
    } else if (!strcmp(name, "light/set") && (!strcmp(val, "ON") || !strcmp(val, "OFF"))) {
        hook(val[1] == 'N' ? "LED 1" : "LED 0");
    } else if (!strcmp(name, "night/set")) {
        for (int i = 0; i < 3; i++) if (!strcmp(val, NIGHT[i])) { char c[8]; snprintf(c, sizeof(c), "IR %d", i); hook(c); }
    } else if (!strcmp(name, "chime/set") && !strcmp(val, "PRESS")) hook("PING");
    else if (!strcmp(name, "restart/set") && !strcmp(val, "PRESS")) restart_camera();
}

/* ---------- Home Assistant ---------- */

static const struct { const char *comp, *obj, *name, *extra; } HA[] = {
    /* %s is the base topic */
    { "binary_sensor", "motion", "Motion", "\"stat_t\":\"%s/motion\",\"dev_cla\":\"motion\"" },
    { "switch", "recording", "Motion recording", "\"stat_t\":\"%s/recording\",\"cmd_t\":\"%s/recording/set\",\"ic\":\"mdi:record-rec\"" },
    { "switch", "light", "Status light", "\"stat_t\":\"%s/light\",\"cmd_t\":\"%s/light/set\",\"ent_cat\":\"config\",\"ic\":\"mdi:led-on\"" },
    { "select", "night", "Night vision", "\"stat_t\":\"%s/night\",\"cmd_t\":\"%s/night/set\",\"options\":[\"Auto\",\"Off\",\"On\"],\"ic\":\"mdi:weather-night\"" },
    { "button", "chime", "Chime", "\"cmd_t\":\"%s/chime/set\",\"ic\":\"mdi:bell\"" },
    { "button", "restart", "Restart", "\"cmd_t\":\"%s/restart/set\",\"dev_cla\":\"restart\",\"ent_cat\":\"config\"" },
    { "sensor", "wifi", "WiFi signal", "\"stat_t\":\"%s/wifi\",\"dev_cla\":\"signal_strength\",\"unit_of_meas\":\"dBm\",\"stat_cla\":\"measurement\",\"ent_cat\":\"diagnostic\"" },
    { "sensor", "last_restart", "Last restart", "\"stat_t\":\"%s/last_restart\",\"ent_cat\":\"diagnostic\",\"ic\":\"mdi:restart-alert\"" },
    { "sensor", "sd_free", "SD card free", "\"stat_t\":\"%s/sd_free\",\"dev_cla\":\"data_size\",\"unit_of_meas\":\"MB\",\"ent_cat\":\"diagnostic\"" },
};

static int discovery(int on) {
    char t[120], extra[700], p[1600];
    struct sockaddr_in a; socklen_t l = sizeof(a);
    char ip[32] = "";
    if (getsockname(sock, (struct sockaddr *)&a, &l) == 0) snprintf(ip, sizeof(ip), "%s", inet_ntoa(a.sin_addr));
    for (unsigned i = 0; i < sizeof(HA) / sizeof(HA[0]); i++) {
        snprintf(t, sizeof(t), "homeassistant/%s/%s/%s/config", HA[i].comp, id, HA[i].obj);
        p[0] = 0;                                /* an empty retained message removes the entity */
        if (on) {
            snprintf(extra, sizeof(extra), HA[i].extra, base, base);
            snprintf(p, sizeof(p), "{\"name\":\"%s\",\"uniq_id\":\"%s_%s\",\"obj_id\":\"%s_%s\",%s,\"avty_t\":\"%s/status\","
                     "\"dev\":{\"ids\":[\"%s\"],\"name\":\"%s\",\"mf\":\"LSC\",\"mdl\":\"Indoor camera 1080p (local firmware)\","
                     "\"sw\":\"%s\",\"cu\":\"http://%s:81\"},\"o\":{\"name\":\"lsc-actioncam-hack\",\"url\":\"https://github.com/kubonm/lsc-actioncam-hack\"}}",
                     HA[i].name, id, HA[i].obj, host, HA[i].obj, extra, base, id, host, fw, ip);
        }
        if (publish(t, p) != 0) return -1;
    }
    return 0;
}

/* ---------- main ---------- */

/* publish what changed; force = everything */
static int state(int force) {
    static int motion, rec, light, night, dbm; static long sd; static time_t slow;
    char v[24]; int x; time_t now = time(NULL);
    if ((x = motion_now()) != motion || force) { motion = x; if (pub("motion", x ? "ON" : "OFF")) return -1; }
    if ((x = recording_on()) != rec || force) { rec = x; if (pub("recording", x ? "ON" : "OFF")) return -1; }
    if (force) {                                  /* why and how often the camera restarted: changes only at boot */
        char w[160] = "", r[200]; int b = 0; FILE *f;
        if ((f = fopen(ROOT "/tmp/last_reboot", "r"))) { if (fgets(w, sizeof(w), f)) w[strcspn(w, "\r\n")] = 0; fclose(f); }
        if ((f = fopen(ROOT "/etc/config/boot_count", "r"))) { if (fscanf(f, "%d", &b) != 1) b = 0; fclose(f); }
        snprintf(r, sizeof(r), "%s (boot %d)", *w ? w : "unknown", b);
        if (pub("last_restart", r)) return -1;
    }
    if (force || now - slow >= 5 || now < slow) {
        slow = now;
        if ((x = ini_int("state_led_switch", 1) != 0) != light || force) { light = x; if (pub("light", x ? "ON" : "OFF")) return -1; }
        if ((x = ini_int("ir_mode", 0)) != night || force) { night = x; if (x >= 0 && x < 3 && pub("night", NIGHT[x])) return -1; }
        x = wifi_dbm();
        if (force || x - dbm > 3 || dbm - x > 3) { dbm = x; snprintf(v, sizeof(v), "%d", x); if (pub("wifi", v)) return -1; }
        long s = sd_free_mb();
        if (force || s - sd > 20 || sd - s > 20) { sd = s; if (s < 0) strcpy(v, "None"); else snprintf(v, sizeof(v), "%ld", s); if (pub("sd_free", v)) return -1; }
    }
    return 0;
}

/* one packet from the broker: 0 = fine, 1 = Home Assistant has started, -1 = connection is useless */
static int incoming(void) {
    unsigned char h, c, b[1024]; int len = 0, shift = 0;
    if (read_full(&h, 1)) return -1;
    do { if (shift > 21 || read_full(&c, 1)) return -1; len |= (c & 0x7f) << shift; shift += 7; } while (c & 0x80);
    if (len > (int)sizeof(b) - 1) return -1;     /* nobody has a reason to send us that much */
    if (len && read_full(b, len)) return -1;
    if ((h >> 4) != 3 || len < 2) return 0;      /* only PUBLISH is interesting */
    int tl = b[0] << 8 | b[1], qos = (h >> 1) & 3, off = 2 + tl + (qos ? 2 : 0);
    if (off > len) return -1;
    char topic[200], val[32];
    if (tl >= (int)sizeof(topic) || len - off >= (int)sizeof(val)) return 0;
    memcpy(topic, b + 2, tl); topic[tl] = 0;
    memcpy(val, b + off, len - off); val[len - off] = 0;
    if (!strcmp(topic, "homeassistant/status")) return !strcmp(val, "online");
    if (h & 1) return 0;                         /* a retained "restart" would restart us forever */
    int bl = strlen(base);
    if (!strncmp(topic, base, bl) && topic[bl] == '/') command(topic + bl + 1, val);
    return 0;
}

static int session(const char *user, const char *pass, int ha) {
    char t[160]; unsigned char ack[4];
    static const char *const CMDS[] = { "recording/set", "light/set", "night/set", "chime/set", "restart/set" };
    snprintf(t, sizeof(t), "%s/status", base);
    if (mqtt_connect(id, user, pass, t)) return -1;
    if (read_full(ack, 4) || ack[0] != 0x20 || ack[3] != 0) return -1;
    for (int i = 0; i < 5; i++) { snprintf(t, sizeof(t), "%s/%s", base, CMDS[i]); if (subscribe(t)) return -1; }
    if (ha && subscribe("homeassistant/status")) return -1;
    if (discovery(ha) || pub("status", "online") || state(1)) return -1;

    long now = uptime_s(), heard = now, pinged = now;
    for (;;) {
        struct pollfd p = { sock, POLLIN, 0 };
        int r = poll(&p, 1, 1000);
        now = uptime_s();
        if (r > 0) {
            int k = incoming();
            if (k < 0) return 0;
            heard = now;
            if (k == 1 && (discovery(ha) || pub("status", "online") || state(1))) return 0;
        }
        if (state(0)) return 0;
        if (now - pinged >= 25) { pinged = now; if (send_packet(0xC0, (const unsigned char *)"", 0)) return 0; }
        if (now - heard >= 90) return 0;   /* the answers to our pings stopped */
        while (waitpid(-1, NULL, WNOHANG) > 0) {}
    }
}

int main(void) {
    const char *broker = getenv("MQTT_BROKER");
    if (!broker || !*broker) return 0;           /* disabled */
    int port = getenv("MQTT_PORT") ? atoi(getenv("MQTT_PORT")) : 1883;
    const char *topic = getenv("MQTT_TOPIC"), *ha = getenv("MQTT_HA");
    snprintf(base, sizeof(base), "%s", topic && *topic ? topic : "lsccam");
    if (strpbrk(base, "#+\"\\")) return 1;
    signal(SIGPIPE, SIG_IGN);

    char mac[32] = "";
    read_line(ROOT "/sys/class/net/wlan0/address", mac, sizeof(mac));
    if (*mac) { int o = snprintf(id, sizeof(id), "lsc_"); for (char *c = mac; *c && o < (int)sizeof(id) - 1; c++) if (*c != ':') id[o++] = *c; id[o] = 0; }
    read_line(ROOT "/usr/local/fw_version", fw, sizeof(fw));

    for (;;) {
        read_line(ROOT "/etc/config/hostname", host, sizeof(host));
        sock = sock_connect(broker, port);
        if (sock >= 0) { session(getenv("MQTT_USER"), getenv("MQTT_PASS"), !(ha && *ha == '0')); close(sock); sock = -1; }
        sleep(sock < 0 ? 10 : 5);
    }
}
