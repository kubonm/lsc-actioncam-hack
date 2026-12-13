#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/file.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>

#define PORT 81
#define BUFFER_SIZE 16384
#define DEFAULT_USER "root"
#define DEFAULT_PASS "LSCActionCam"
#define PASS_FILE "/etc/config/master_pass"
#define HOSTNAME_FILE "/etc/config/hostname"
#define SETTINGS_INI "/etc/config/_ht_sw_settings.ini"
#define HW_SETTINGS_INI "/etc/config/_ht_hw_settings.ini"
#define SNAPSHOT_FILE "/tmp/snapshot.jpg"
#define SNAP_SOCK "/tmp/snap.sock"

/* Global Privacy Flag */
static int g_privacy_mode = 0;

/* URL-decode in place (handles %XX and +) - for form fields like Wi-Fi SSID/password */
static void url_decode(char *s) {
    char *d = s;
    while (*s) {
        if (*s == '%' && s[1] && s[2]) {
            char hex[3] = { s[1], s[2], 0 };
            *d++ = (char)strtol(hex, NULL, 16);
            s += 3;
        } else if (*s == '+') {
            *d++ = ' ';
            s++;
        } else {
            *d++ = *s++;
        }
    }
    *d = '\0';
}

/* Write /etc/config/wpa_supplicant.conf from SSID/pass and reload Wi-Fi (STA) */
static void apply_wifi_sta(const char *ssid, const char *pass) {
    FILE *f = fopen("/etc/config/wpa_supplicant.conf", "w");
    if (f) {
        fprintf(f, "ctrl_interface=/var/run/wpa_supplicant\nupdate_config=1\nnetwork={\n    ssid=\"%s\"\n    scan_ssid=1\n", ssid);
        if (pass && strlen(pass) > 0)
            fprintf(f, "    key_mgmt=WPA-PSK\n    psk=\"%s\"\n}\n", pass);
        else
            fprintf(f, "    key_mgmt=NONE\n}\n");
        fclose(f);
    }
    /* Reload: try live reconfigure, else restart wpa_supplicant, then renew DHCP */
    system("wpa_cli -i wlan0 reconfigure >/dev/null 2>&1 || "
           "(killall wpa_supplicant 2>/dev/null; sleep 1; "
           "wpa_supplicant -Dnl80211 -i wlan0 -c /etc/config/wpa_supplicant.conf -B); "
           "(sleep 3; udhcpc -i wlan0 -b -R >/dev/null 2>&1) &");
}

/* One master password: sync Linux root (telnet/FTP) shadow with the WebUI password */
extern char *crypt(const char *key, const char *salt);
static void update_shadow(const char *pass) {
    char salt[24];
    snprintf(salt, sizeof(salt), "$1$%08lx$", (unsigned long)(time(NULL) ^ (getpid() << 8)));
    char *h = crypt(pass, salt);
    if (!h) return;
    FILE *f = fopen("/etc/config/shadow", "w");
    if (f) {
        fprintf(f,
            "root:%s:18943:0:99999:7:::\n"
            "bin:*:10933:0:99999:7:::\n"
            "daemon:*:10933:0:99999:7:::\n"
            "nobody:*:10933:0:99999:7:::\n", h);
        fclose(f);
    }
    /* keep the live /etc/shadow in sync for telnet/FTP login right now */
    system("cp -f /etc/config/shadow /etc/shadow 2>/dev/null");
}

/* Base64 decode for Basic Auth */
static int b64_decode(const char *in, char *out, int max_out) {
    static const unsigned char pr2six[256] = {
        64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,
        64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,
        64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,
        52,53,54,55,56,57,58,59,60,61,64,64,64,64,64,64,
        64, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
        15,16,17,18,19,20,21,22,23,24,25,64,64,64,64,64,
        64,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
        41,42,43,44,45,46,47,48,49,50,51,64,64,64,64,64,
        64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,
        64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,
        64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,
        64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,
        64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,
        64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,
        64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,
        64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,64
    };
    const unsigned char *p = (const unsigned char *)in;
    unsigned char *o = (unsigned char *)out;
    int len = 0;
    while (*p && (*p == ' ' || *p == '\r' || *p == '\n' || *p == '\t')) p++;
    while (*p && len < max_out - 4) {
        if (pr2six[p[0]] > 63 || pr2six[p[1]] > 63) break;
        o[len++] = (pr2six[p[0]] << 2) | (pr2six[p[1]] >> 4);
        if (p[2] == '=' || pr2six[p[2]] > 63) break;
        o[len++] = (pr2six[p[1]] << 4) | (pr2six[p[2]] >> 2);
        if (p[3] == '=' || pr2six[p[3]] > 63) break;
        o[len++] = (pr2six[p[2]] << 6) | pr2six[p[3]];
        p += 4;
        while (*p && (*p == ' ' || *p == '\r' || *p == '\n' || *p == '\t')) p++;
    }
    o[len] = '\0';
    return len;
}

static void send_unauthorized(int fd) {
    const char *resp = 
        "HTTP/1.1 401 Unauthorized\r\n"
        "WWW-Authenticate: Basic realm=\"LCS-IndoorCam-Hack\"\r\n"
        "Content-Type: application/json\r\n"
        "Connection: close\r\n\r\n"
        "{\"error\":\"Unauthorized\",\"message\":\"Please provide master credentials (default: root / LSCActionCam)\"}\n";
    write(fd, resp, strlen(resp));
}

static void send_response(int fd, int code, const char *status, const char *type, const char *body) {
    char header[512];
    int len = body ? strlen(body) : 0;
    snprintf(header, sizeof(header),
             "HTTP/1.1 %d %s\r\n"
             "Content-Type: %s\r\n"
             "Content-Length: %d\r\n"
             "Access-Control-Allow-Origin: *\r\n"
             "Access-Control-Allow-Headers: Authorization, Content-Type\r\n"
             "Connection: close\r\n\r\n",
             code, status, type, len);
    write(fd, header, strlen(header));
    if (len > 0) write(fd, body, len);
}

static int verify_auth(const char *headers) {
    const char *auth_hdr = strstr(headers, "Authorization: Basic ");
    if (!auth_hdr) auth_hdr = strstr(headers, "authorization: basic ");
    if (!auth_hdr) return 0;

    auth_hdr += 21;
    char creds[128] = {0};
    b64_decode(auth_hdr, creds, sizeof(creds));

    char *pass = strchr(creds, ':');
    if (!pass) return 0;
    *pass = '\0';
    pass++;

    char valid_pass[64] = DEFAULT_PASS;
    FILE *f = fopen(PASS_FILE, "r");
    if (f) {
        if (fgets(valid_pass, sizeof(valid_pass), f)) {
            valid_pass[strcspn(valid_pass, "\r\n")] = 0;
        }
        fclose(f);
    }
    return (strcmp(pass, valid_pass) == 0);
}

/* Hostname Helper */
static void get_camera_hostname(char *out, int max_len) {
    out[0] = 0;
    FILE *f = fopen(HOSTNAME_FILE, "r");
    if (f) {
        if (fgets(out, max_len, f)) {
            out[strcspn(out, "\r\n")] = 0;
        }
        fclose(f);
    }
    if (strlen(out) == 0) {
        if (gethostname(out, max_len) != 0 || strlen(out) == 0) {
            strncpy(out, "lscactioncam", max_len - 1);
        }
    }
    out[max_len - 1] = 0;
}

static void set_camera_hostname(const char *name) {
    FILE *f = fopen(HOSTNAME_FILE, "w");
    if (f) {
        fprintf(f, "%s\n", name);
        fclose(f);
    }
    sethostname(name, strlen(name));

    /* Update /tmp/hosts */
    f = fopen("/tmp/hosts", "w");
    if (f) {
        fprintf(f, "127.0.0.1 localhost\n127.0.0.1 %s\n", name);
        fclose(f);
    }
}

/* Helper to send live IPC command to libsnap_hook socket */
static void send_snap_cmd(const char *cmd) {
    int sfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sfd < 0) return;

    struct sockaddr_un sun;
    memset(&sun, 0, sizeof(sun));
    sun.sun_family = AF_UNIX;
    strncpy(sun.sun_path, SNAP_SOCK, sizeof(sun.sun_path) - 1);

    struct timeval tv;
    tv.tv_sec = 2;
    tv.tv_usec = 0; /* 2.0s */
    setsockopt(sfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (connect(sfd, (struct sockaddr *)&sun, sizeof(sun)) == 0) {
        char buf[128];
        int len = snprintf(buf, sizeof(buf), "%s\n", cmd);
        write(sfd, buf, len);
        char resp[32];
        read(sfd, resp, sizeof(resp));
    }
    close(sfd);
}

/* Request snapshot from libsnap_hook */
static void trigger_snapshot(void) {
    send_snap_cmd("SNAP");
}

/* Serve /snapshot.jpg */
static void handle_snapshot(int fd) {
    struct stat st;
    int img_fd = open(SNAPSHOT_FILE, O_RDONLY);
    if (img_fd < 0 || stat(SNAPSHOT_FILE, &st) != 0 || st.st_size < 1000) {
        if (img_fd >= 0) close(img_fd);
        trigger_snapshot();
        usleep(100000); /* wait 100ms if not ready yet */
        img_fd = open(SNAPSHOT_FILE, O_RDONLY);
    }

    if (img_fd >= 0 && stat(SNAPSHOT_FILE, &st) == 0 && st.st_size > 1000) {
        char header[256];
        snprintf(header, sizeof(header),
                 "HTTP/1.1 200 OK\r\n"
                 "Content-Type: image/jpeg\r\n"
                 "Content-Length: %ld\r\n"
                 "Access-Control-Allow-Origin: *\r\n"
                 "Cache-Control: no-cache, no-store, must-revalidate\r\n"
                 "Connection: close\r\n\r\n",
                 (long)st.st_size);
        write(fd, header, strlen(header));

        char buf[8192];
        int r;
        while ((r = read(img_fd, buf, sizeof(buf))) > 0) {
            if (write(fd, buf, r) <= 0) break;
        }
        close(img_fd);
    } else {
        if (img_fd >= 0) close(img_fd);
        send_response(fd, 503, "Service Unavailable", "application/json", "{\"error\":\"Snapshot initializing...\"}");
    }
}

/* Serve /live.mjpg - Browser live MJPEG stream */
static void handle_mjpeg(int fd) {
    const char *mime_hdr =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: multipart/x-mixed-replace; boundary=--myboundary\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Cache-Control: no-cache, no-store, must-revalidate\r\n"
        "Connection: close\r\n\r\n";

    if (write(fd, mime_hdr, strlen(mime_hdr)) <= 0) return;

    for (int frame = 0; frame < 600; frame++) { /* stream up to ~3-5 mins per connection */
        trigger_snapshot();
        usleep(150000); /* wait 150ms for snapshot */

        int img_fd = open(SNAPSHOT_FILE, O_RDONLY);
        if (img_fd >= 0) {
            struct stat st;
            fstat(img_fd, &st);

            char part_hdr[160];
            snprintf(part_hdr, sizeof(part_hdr),
                     "--myboundary\r\n"
                     "Content-Type: image/jpeg\r\n"
                     "Content-Length: %ld\r\n\r\n",
                     (long)st.st_size);

            if (write(fd, part_hdr, strlen(part_hdr)) <= 0) { close(img_fd); break; }

            char buf[8192];
            int r;
            int err = 0;
            while ((r = read(img_fd, buf, sizeof(buf))) > 0) {
                if (write(fd, buf, r) <= 0) { err = 1; break; }
            }
            close(img_fd);
            if (err) break;
            if (write(fd, "\r\n", 2) <= 0) break;
        }
        usleep(100000); /* ~3.5 fps */
    }
}

/* GET /api/status */
static void handle_status(int fd) {
    long mem_total = 0, mem_free = 0, mem_avail = 0;
    FILE *f = fopen("/proc/meminfo", "r");
    if (f) {
        char key[32];
        long val;
        while (fscanf(f, "%31s %ld kB", key, &val) == 2) {
            if (!strcmp(key, "MemTotal:")) mem_total = val;
            else if (!strcmp(key, "MemFree:")) mem_free = val;
            else if (!strcmp(key, "MemAvailable:")) mem_avail = val;
        }
        fclose(f);
    }
    long mem_used = mem_total - mem_avail;
    int mem_pct = mem_total > 0 ? (int)((mem_used * 100) / mem_total) : 0;

    double load1 = 0.0, load5 = 0.0, load15 = 0.0, uptime = 0.0;
    f = fopen("/proc/loadavg", "r");
    if (f) { fscanf(f, "%lf %lf %lf", &load1, &load5, &load15); fclose(f); }
    f = fopen("/proc/uptime", "r");
    if (f) { fscanf(f, "%lf", &uptime); fclose(f); }

    int telnet_running = 0;
    FILE *ps = popen("pidof telnetd", "r");
    if (ps) {
        char pid[32] = {0};
        if (fgets(pid, sizeof(pid), ps) && strlen(pid) > 0) telnet_running = 1;
        pclose(ps);
    }

    int rtsp_clients = 0;
    FILE *net = popen("netstat -tn 2>/dev/null | grep :554 | grep ESTABLISHED | wc -l", "r");
    if (net) {
        fscanf(net, "%d", &rtsp_clients);
        pclose(net);
    }

    char ssid[64] = "";
    int signal_dbm = -55;
    FILE *wcli = popen("wpa_cli -i wlan0 status 2>/dev/null", "r");
    if (wcli) {
        char line[128];
        while (fgets(line, sizeof(line), wcli)) {
            if (strncmp(line, "ssid=", 5) == 0) {
                line[strcspn(line, "\r\n")] = 0;
                snprintf(ssid, sizeof(ssid), "%s", line + 5);
            }
        }
        pclose(wcli);
    }
    /* Real RSSI (dBm) from /proc/net/wireless 'level' column; keeps -55 if unavailable */
    FILE *wl = fopen("/proc/net/wireless", "r");
    if (wl) {
        char line[160];
        while (fgets(line, sizeof(line), wl)) {
            char *w = strstr(line, "wlan0:");
            if (w) { int v; if (sscanf(w + 6, "%*s %*s %d", &v) == 1) signal_dbm = v; break; }
        }
        fclose(wl);
    }

    char wifi_mac[32] = "unknown";
    f = fopen("/sys/class/net/wlan0/address", "r");
    if (f) {
        if (fgets(wifi_mac, sizeof(wifi_mac), f)) wifi_mac[strcspn(wifi_mac, "\r\n")] = 0;
        fclose(f);
    }

    char wifi_ip[32] = "";
    FILE *pip = popen("ip -4 addr show wlan0 2>/dev/null | grep inet | awk '{print $2}' | cut -d/ -f1", "r");
    if (pip) {
        if (fgets(wifi_ip, sizeof(wifi_ip), pip)) wifi_ip[strcspn(wifi_ip, "\r\n")] = 0;
        pclose(pip);
    }

    /* Hostname */
    char hostname[64];
    get_camera_hostname(hostname, sizeof(hostname));

    /* MicroSD check */
    int sd_detected = (access("/dev/mmcblk0", F_OK) == 0 || access("/dev/mmcblk0p1", F_OK) == 0);
    int sd_mounted = 0;
    long sd_total_mb = 0, sd_free_mb = 0, sd_used_mb = 0;
    f = fopen("/proc/mounts", "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            if (strstr(line, " /mnt ")) { sd_mounted = 1; break; }
        }
        fclose(f);
    }
    if (sd_mounted) {
        struct statvfs st;
        if (statvfs("/mnt", &st) == 0) {
            sd_total_mb = (long)(((unsigned long long)st.f_blocks * st.f_frsize) / (1024 * 1024));
            sd_free_mb = (long)(((unsigned long long)st.f_bavail * st.f_frsize) / (1024 * 1024));
            sd_used_mb = sd_total_mb - sd_free_mb;
        }
    }

    /* Ambient Light Sensor ADC */
    int light_adc = 1800;
    f = fopen("/sys/bus/iio/devices/iio:device0/in_voltage0_raw", "r");
    if (f) {
        fscanf(f, "%d", &light_adc);
        fclose(f);
    }

    /* Motion detection active status */
    int motion_detected = 0;
    struct stat mst;
    if (stat("/tmp/motion_active", &mst) == 0) {
        time_t now = time(NULL);
        if (now - mst.st_mtime <= 6) {
            motion_detected = 1;
        }
    }

    char timestr[64] = {0};
    time_t now = time(NULL);
    struct tm *tm_info = localtime(&now);
    strftime(timestr, sizeof(timestr), "%Y-%m-%d %H:%M:%S", tm_info);

    /* Formatted uptime */
    long up_secs = (long)uptime;
    long up_h = up_secs / 3600;
    long up_m = (up_secs % 3600) / 60;
    long up_s = up_secs % 60;
    char up_str[64];
    if (up_h > 0) snprintf(up_str, sizeof(up_str), "%ldh %ldm %lds", up_h, up_m, up_s);
    else snprintf(up_str, sizeof(up_str), "%ldm %lds", up_m, up_s);

    char fwver[80] = "unknown";
    { FILE *vf = fopen("/usr/local/fw_version", "r");
      if (!vf) vf = fopen("/etc/config/fw_version", "r");
      if (vf) { if (fgets(fwver, sizeof(fwver), vf)) { char *nl = strchr(fwver, '\n'); if (nl) *nl = 0; } fclose(vf); } }
    char json[2048];
    snprintf(json, sizeof(json),
             "{"
             "\"project\":\"LCS-IndoorCam-Hack\","
             "\"author\":\"Kubo Rosypal (https://kjubounmedia.com) & AI\","
             "\"fw_version\":\"%s\","
             "\"hostname\":\"%s\","
             "\"datetime\":\"%s\","
             "\"uptime_sec\":%ld,"
             "\"uptime_str\":\"%s\","
             "\"load\":%.2f,"
             "\"cpu\":{\"load_1m\":%.2f,\"load_5m\":%.2f,\"load_15m\":%.2f,\"usage_pct\":%d},"
             "\"ram\":{\"total_kb\":%ld,\"used_kb\":%ld,\"free_kb\":%ld,\"avail_kb\":%ld,\"usage_pct\":%d},"
             "\"wifi\":{\"ssid\":\"%s\",\"signal_dbm\":%d,\"ip\":\"%s\",\"mac\":\"%s\"},"
             "\"sdcard\":{\"detected\":%s,\"mounted\":%s,\"total_mb\":%ld,\"used_mb\":%ld,\"free_mb\":%ld},"
             "\"light\":{\"adc_raw\":%d,\"is_dark\":%s},"
             "\"motion\":{\"detected\":%s},"
             "\"privacy\":%s,"
             "\"services\":{\"telnet\":%s,\"rtsp_clients\":%d}"
             "}",
             fwver, hostname, timestr, up_secs, up_str, load1,
             load1, load5, load15, (int)(load1 * 25.0 > 100.0 ? 100.0 : load1 * 25.0),
             mem_total, mem_used, mem_free, mem_avail, mem_pct,
             ssid, signal_dbm, wifi_ip, wifi_mac,
             sd_detected ? "true" : "false", sd_mounted ? "true" : "false",
             sd_total_mb, sd_used_mb, sd_free_mb,
             light_adc, (light_adc >= 2000) ? "true" : "false",
             motion_detected ? "true" : "false",
             g_privacy_mode ? "true" : "false",
             telnet_running ? "true" : "false", rtsp_clients);

    send_response(fd, 200, "OK", "application/json", json);
}

/* Hostname API */
static void handle_api_hostname(int fd, const char *method, const char *body) {
    if (strcmp(method, "POST") == 0) {
        char name[64] = {0};
        const char *p = strstr(body, "hostname=");
        if (p) sscanf(p + 9, "%63[^& \r\n]", name);
        if (strlen(name) >= 2) {
            set_camera_hostname(name);
            send_snap_cmd("PING");
            char json[128];
            snprintf(json, sizeof(json), "{\"status\":\"ok\",\"hostname\":\"%s\"}", name);
            send_response(fd, 200, "OK", "application/json", json);
        } else {
            send_response(fd, 400, "Bad Request", "application/json", "{\"error\":\"Hostname must be at least 2 characters\"}");
        }
    } else {
        char name[64] = {0};
        get_camera_hostname(name, sizeof(name));
        char json[128];
        snprintf(json, sizeof(json), "{\"status\":\"ok\",\"hostname\":\"%s\"}", name);
        send_response(fd, 200, "OK", "application/json", json);
    }
}

/* SD Card API */
static void handle_api_sd_status(int fd) {
    int detected = (access("/dev/mmcblk0", F_OK) == 0 || access("/dev/mmcblk0p1", F_OK) == 0);
    int mounted = 0;
    long total_mb = 0, used_mb = 0, free_mb = 0;

    FILE *f = fopen("/proc/mounts", "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            if (strstr(line, " /mnt ")) { mounted = 1; break; }
        }
        fclose(f);
    }

    if (mounted) {
        struct statvfs st;
        if (statvfs("/mnt", &st) == 0) {
            total_mb = (long)(((unsigned long long)st.f_blocks * st.f_frsize) / (1024 * 1024));
            free_mb = (long)(((unsigned long long)st.f_bavail * st.f_frsize) / (1024 * 1024));
            used_mb = total_mb - free_mb;
        }
    }

    char json[256];
    snprintf(json, sizeof(json),
        "{\"status\":\"ok\",\"detected\":%s,\"mounted\":%s,\"total_mb\":%ld,\"used_mb\":%ld,\"free_mb\":%ld}",
        detected ? "true" : "false",
        mounted ? "true" : "false",
        total_mb, used_mb, free_mb);
    send_response(fd, 200, "OK", "application/json", json);
}

static void handle_api_sd_format(int fd) {
    int detected = (access("/dev/mmcblk0", F_OK) == 0 || access("/dev/mmcblk0p1", F_OK) == 0);
    if (!detected) {
        send_response(fd, 400, "Bad Request", "application/json", "{\"error\":\"No MicroSD card detected in slot\"}");
        return;
    }

    system("umount -l /mnt 2>/dev/null");
    usleep(300000);

    int ret = system("/sbin/mkfs.vfat -F 32 /dev/mmcblk0p1 2>/dev/null || /sbin/mkfs.vfat -F 32 /dev/mmcblk0 2>/dev/null");
    system("sh /usr/sbin/tf_mount.sh; mkdir -p /mnt/DCIM");

    send_snap_cmd("FORMAT_SD");

    if (ret == 0) {
        send_response(fd, 200, "OK", "application/json", "{\"status\":\"ok\",\"message\":\"MicroSD card successfully formatted to FAT32!\"}");
    } else {
        send_response(fd, 500, "Internal Server Error", "application/json", "{\"error\":\"Formatting failed\"}");
    }
}

/* GET /api/wifi/scan */
static void handle_api_wifi_scan(int fd) {
    system("iwlist wlan0 scan > /tmp/scan.txt 2>/dev/null");
    FILE *f = fopen("/tmp/scan.txt", "r");
    if (!f) {
        send_response(fd, 200, "OK", "application/json", "{\"networks\":[]}");
        return;
    }
    char line[256];
    char json[4096] = "{\"networks\":[";
    int count = 0;
    char current_ssid[64] = {0};
    int current_signal = -90;

    while (fgets(line, sizeof(line), f)) {
        char *sig = strstr(line, "Signal level=");
        if (sig) sscanf(sig + 13, "%d", &current_signal);
        char *essid = strstr(line, "ESSID:\"");
        if (essid) {
            char ssid_val[64] = {0};
            sscanf(essid + 7, "%63[^\"]", ssid_val);
            if (strlen(ssid_val) > 0) {
                if (count > 0) strncat(json, ",", sizeof(json) - strlen(json) - 1);
                char item[160];
                snprintf(item, sizeof(item), "{\"ssid\":\"%s\",\"signal\":%d}", ssid_val, current_signal);
                strncat(json, item, sizeof(json) - strlen(json) - 1);
                count++;
            }
        }
    }
    fclose(f);
    strncat(json, "]}", sizeof(json) - strlen(json) - 1);
    send_response(fd, 200, "OK", "application/json", json);
}

/* Robust INI parser */
static void get_ini_val(const char *ini, const char *key, char *out, int max_len) {
    const char *p = ini;
    int klen = strlen(key);
    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '[' || *p == ';' || *p == '#') {
            while (*p && *p != '\n') p++;
            if (*p == '\n') p++;
            continue;
        }
        if (strncasecmp(p, key, klen) == 0) {
            const char *eq = p + klen;
            while (*eq == ' ' || *eq == '\t') eq++;
            if (*eq == '=') {
                eq++;
                while (*eq == ' ' || *eq == '\t') eq++;
                int i = 0;
                while (*eq && *eq != '\r' && *eq != '\n' && *eq != ';' && i < max_len - 1) {
                    out[i++] = *eq++;
                }
                while (i > 0 && (out[i-1] == ' ' || out[i-1] == '\t')) i--;
                out[i] = '\0';
                return;
            }
        }
        while (*p && *p != '\n') p++;
        if (*p == '\n') p++;
    }
    out[0] = '\0';
}

static void update_ini_key(char *ini, int max_len, const char *key, const char *new_val) {
    char *p = ini;
    int klen = strlen(key);
    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '[' || *p == ';' || *p == '#') {
            while (*p && *p != '\n') p++;
            if (*p == '\n') p++;
            continue;
        }
        if (strncasecmp(p, key, klen) == 0) {
            char *eq = p + klen;
            while (*eq == ' ' || *eq == '\t') eq++;
            if (*eq == '=') {
                eq++;
                while (*eq == ' ' || *eq == '\t') eq++;
                char *val_end = eq;
                while (*val_end && *val_end != '\r' && *val_end != '\n') val_end++;
                int old_val_len = val_end - eq;
                int new_val_len = strlen(new_val);
                int diff = new_val_len - old_val_len;
                if ((int)strlen(ini) + diff < max_len) {
                    memmove(val_end + diff, val_end, strlen(val_end) + 1);
                    memcpy(eq, new_val, new_val_len);
                }
                return;
            }
        }
        while (*p && *p != '\n') p++;
        if (*p == '\n') p++;
    }
}

/* GET /api/settings */
static void handle_api_get_settings(int fd) {
    char ini[BUFFER_SIZE] = {0};
    FILE *f = fopen(SETTINGS_INI, "r");
    if (f) {
        fread(ini, 1, sizeof(ini) - 1, f);
        fclose(f);
    }

    char flip[16], mirror[16], osd[16], wdr[16], freq[16], bright[16], contrast[16], sharp[16];
    char mic[16], spk[16], vision[16], ir[16], led[16];
    char md[16], md_sens[16], hd[16], sd[16], siren[16], rec[16], rec_mode[16], clip_time[16];

    get_ini_val(ini, "flip", flip, sizeof(flip));
    get_ini_val(ini, "mirror", mirror, sizeof(mirror));
    get_ini_val(ini, "osd_time", osd, sizeof(osd));
    get_ini_val(ini, "wdr_switch", wdr, sizeof(wdr));
    get_ini_val(ini, "light_frequency", freq, sizeof(freq));
    get_ini_val(ini, "brightness", bright, sizeof(bright));
    get_ini_val(ini, "contrast", contrast, sizeof(contrast));
    get_ini_val(ini, "sharp", sharp, sizeof(sharp));

    get_ini_val(ini, "mic_vol", mic, sizeof(mic));
    get_ini_val(ini, "speak_vol", spk, sizeof(spk));
    get_ini_val(ini, "vision_mode", vision, sizeof(vision));
    get_ini_val(ini, "ir_mode", ir, sizeof(ir));
    get_ini_val(ini, "state_led_switch", led, sizeof(led));

    get_ini_val(ini, "md_switch", md, sizeof(md));
    get_ini_val(ini, "md_sensitivity", md_sens, sizeof(md_sens));
    get_ini_val(ini, "hd_switch", hd, sizeof(hd));
    get_ini_val(ini, "sd_switch", sd, sizeof(sd));
    get_ini_val(ini, "siren_switch", siren, sizeof(siren));

    get_ini_val(ini, "record_switch", rec, sizeof(rec));
    get_ini_val(ini, "record_mode", rec_mode, sizeof(rec_mode));
    get_ini_val(ini, "alarm_record_time", clip_time, sizeof(clip_time));

    char json[1024];
    snprintf(json, sizeof(json),
        "{"
        "\"video\":{\"flip\":%d,\"mirror\":%d,\"osd_time\":%d,\"wdr\":%d,\"frequency\":%d,\"brightness\":%d,\"contrast\":%d,\"sharpness\":%d},"
        "\"audio\":{\"mic_vol\":%d,\"speaker_vol\":%d},"
        "\"night\":{\"vision_mode\":%d,\"ir_mode\":%d,\"led\":%d},"
        "\"alarm\":{\"md_switch\":%d,\"md_sensitivity\":%d,\"hd_switch\":%d,\"sd_switch\":%d,\"siren\":%d},"
        "\"record\":{\"record_switch\":%d,\"record_mode\":%d,\"clip_time\":%d}"
        "}",
        atoi(flip), atoi(mirror), atoi(osd), atoi(wdr), atoi(freq),
        bright[0] ? atoi(bright) : 50, contrast[0] ? atoi(contrast) : 50, sharp[0] ? atoi(sharp) : 50,
        atoi(mic), atoi(spk), atoi(vision), atoi(ir), atoi(led),
        atoi(md), atoi(md_sens), atoi(hd), atoi(sd), atoi(siren),
        atoi(rec), atoi(rec_mode), clip_time[0] ? atoi(clip_time) : 60);

    send_response(fd, 200, "OK", "application/json", json);
}

/* POST /api/settings - Apply LIVE without reboot */
static void handle_api_post_settings(int fd, const char *body) {
    char ini[BUFFER_SIZE] = {0};
    FILE *f = fopen(SETTINGS_INI, "r");
    if (f) {
        fread(ini, 1, sizeof(ini) - 1, f);
        fclose(f);
    }

    char body_copy[4096];
    strncpy(body_copy, body, sizeof(body_copy) - 1);
    body_copy[sizeof(body_copy) - 1] = 0;

    char *pair = strtok(body_copy, "&");
    while (pair) {
        char *eq = strchr(pair, '=');
        if (eq) {
            *eq = 0;
            char *k = pair;
            char *v = eq + 1;
            char cmd[64];

            if (strcmp(k, "flip") == 0) {
                update_ini_key(ini, sizeof(ini), "flip", v);
                snprintf(cmd, sizeof(cmd), "FLIP %s", v);
                send_snap_cmd(cmd);
            } else if (strcmp(k, "mirror") == 0) {
                update_ini_key(ini, sizeof(ini), "mirror", v);
                snprintf(cmd, sizeof(cmd), "MIRROR %s", v);
                send_snap_cmd(cmd);
            } else if (strcmp(k, "osd_time") == 0) {
                update_ini_key(ini, sizeof(ini), "osd_time", v);
                snprintf(cmd, sizeof(cmd), "OSD %s", v);
                send_snap_cmd(cmd);
            } else if (strcmp(k, "wdr") == 0) {
                update_ini_key(ini, sizeof(ini), "wdr_switch", v);
                snprintf(cmd, sizeof(cmd), "WDR %s", v);
                send_snap_cmd(cmd);
            } else if (strcmp(k, "frequency") == 0) {
                update_ini_key(ini, sizeof(ini), "light_frequency", v);
                snprintf(cmd, sizeof(cmd), "FREQ %s", v);
                send_snap_cmd(cmd);
            } else if (strcmp(k, "brightness") == 0) {
                update_ini_key(ini, sizeof(ini), "brightness", v);
                snprintf(cmd, sizeof(cmd), "BRIGHT %s", v);
                send_snap_cmd(cmd);
            } else if (strcmp(k, "contrast") == 0) {
                update_ini_key(ini, sizeof(ini), "contrast", v);
                snprintf(cmd, sizeof(cmd), "CONTRAST %s", v);
                send_snap_cmd(cmd);
            } else if (strcmp(k, "sharpness") == 0) {
                update_ini_key(ini, sizeof(ini), "sharp", v);
                snprintf(cmd, sizeof(cmd), "SHARP %s", v);
                send_snap_cmd(cmd);
            } else if (strcmp(k, "mic_vol") == 0) {
                update_ini_key(ini, sizeof(ini), "mic_vol", v);
                snprintf(cmd, sizeof(cmd), "MICVOL %s", v);
                send_snap_cmd(cmd);
            } else if (strcmp(k, "speaker_vol") == 0) {
                update_ini_key(ini, sizeof(ini), "speak_vol", v);
                snprintf(cmd, sizeof(cmd), "SPKVOL %s", v);
                send_snap_cmd(cmd);
            } else if (strcmp(k, "vision_mode") == 0) {
                update_ini_key(ini, sizeof(ini), "vision_mode", v);
                snprintf(cmd, sizeof(cmd), "VISION %s", v);
                send_snap_cmd(cmd);
            } else if (strcmp(k, "ir_mode") == 0) {
                update_ini_key(ini, sizeof(ini), "ir_mode", v);
                snprintf(cmd, sizeof(cmd), "IR %s", v);
                send_snap_cmd(cmd);
            } else if (strcmp(k, "state_led") == 0) {
                update_ini_key(ini, sizeof(ini), "state_led_switch", v);
                snprintf(cmd, sizeof(cmd), "LED %s", v);
                send_snap_cmd(cmd);
            } else if (strcmp(k, "md_switch") == 0) {
                update_ini_key(ini, sizeof(ini), "md_switch", v);
                snprintf(cmd, sizeof(cmd), "MD %s", v);
                send_snap_cmd(cmd);
            } else if (strcmp(k, "md_sensitivity") == 0) {
                update_ini_key(ini, sizeof(ini), "md_sensitivity", v);
                snprintf(cmd, sizeof(cmd), "MDSENS %s", v);
                send_snap_cmd(cmd);
            } else if (strcmp(k, "hd_switch") == 0) {
                update_ini_key(ini, sizeof(ini), "hd_switch", v);
                snprintf(cmd, sizeof(cmd), "HUMAN %s", v);
                send_snap_cmd(cmd);
            } else if (strcmp(k, "sd_switch") == 0) {
                update_ini_key(ini, sizeof(ini), "sd_switch", v);
                snprintf(cmd, sizeof(cmd), "SOUND %s", v);
                send_snap_cmd(cmd);
            } else if (strcmp(k, "siren") == 0) {
                update_ini_key(ini, sizeof(ini), "siren_switch", v);
                snprintf(cmd, sizeof(cmd), "SIREN %s", v);
                send_snap_cmd(cmd);
            } else if (strcmp(k, "record_switch") == 0) {
                update_ini_key(ini, sizeof(ini), "record_switch", v);
                snprintf(cmd, sizeof(cmd), "RECORD %s", v);
                send_snap_cmd(cmd);
            } else if (strcmp(k, "record_mode") == 0) {
                update_ini_key(ini, sizeof(ini), "record_mode", v);
                snprintf(cmd, sizeof(cmd), "RECMODE %s", v);
                send_snap_cmd(cmd);
            } else if (strcmp(k, "clip_time") == 0) {
                update_ini_key(ini, sizeof(ini), "alarm_record_time", v);
            } else if (strcmp(k, "cmd") == 0) {
                send_snap_cmd(v);
            }
        }
        pair = strtok(NULL, "&");
    }

    f = fopen(SETTINGS_INI, "w");
    if (f) {
        fwrite(ini, 1, strlen(ini), f);
        fclose(f);
    }

    trigger_snapshot();
    send_response(fd, 200, "OK", "application/json", "{\"status\":\"ok\",\"message\":\"Settings applied instantly!\"}");
}

static void handle_api_password(int fd, const char *body) {
    char newpass[64] = {0};
    char *p = strstr(body, "password=");
    if (p) sscanf(p + 9, "%63[^&\r\n]", newpass);
    url_decode(newpass);
    if (strlen(newpass) >= 6) {
        FILE *f = fopen(PASS_FILE, "w");
        if (f) {
            fprintf(f, "%s\n", newpass);
            fclose(f);
            /* One master password for everything: also update Linux root (telnet/FTP) */
            update_shadow(newpass);
            send_response(fd, 200, "OK", "application/json", "{\"status\":\"ok\",\"message\":\"Master password changed (WebUI + telnet + FTP)\"}");
        } else {
            send_response(fd, 500, "Internal Server Error", "application/json", "{\"error\":\"Failed to save password\"}");
        }
    } else {
        send_response(fd, 400, "Bad Request", "application/json", "{\"error\":\"Password must be at least 6 characters\"}");
    }
}

static void handle_api_telnet(int fd, const char *body) {
    if (strstr(body, "state=off")) {
        system("killall telnetd 2>/dev/null");
        send_response(fd, 200, "OK", "application/json", "{\"status\":\"ok\",\"telnet\":false}");
    } else {
        system("pidof telnetd >/dev/null || telnetd &");
        send_response(fd, 200, "OK", "application/json", "{\"status\":\"ok\",\"telnet\":true}");
    }
}

/* Interactive Web Shell Execution */
static void handle_api_shell(int fd, const char *body) {
    char cmd_buf[512] = {0};
    char *p = strstr(body, "cmd=");
    if (p) {
        p += 4;
        int ci = 0;
        while (*p && *p != '&' && *p != '\r' && *p != '\n' && ci < (int)sizeof(cmd_buf) - 1) {
            if (*p == '%' && p[1] && p[2]) {
                char hex[3] = {p[1], p[2], 0};
                cmd_buf[ci++] = (char)strtol(hex, NULL, 16);
                p += 3;
            } else if (*p == '+') {
                cmd_buf[ci++] = ' ';
                p++;
            } else {
                cmd_buf[ci++] = *p++;
            }
        }
        cmd_buf[ci] = '\0';
    } else {
        strncpy(cmd_buf, body, sizeof(cmd_buf) - 1);
    }

    int clen = strlen(cmd_buf);
    while (clen > 0 && (cmd_buf[clen - 1] == ' ' || cmd_buf[clen - 1] == '\r' || cmd_buf[clen - 1] == '\n')) {
        cmd_buf[--clen] = '\0';
    }

    if (clen == 0) {
        send_response(fd, 400, "Bad Request", "application/json", "{\"error\":\"Empty command\"}");
        return;
    }

    char sys_cmd[600];
    snprintf(sys_cmd, sizeof(sys_cmd), "%s > /tmp/shell_out.txt 2>&1", cmd_buf);
    system(sys_cmd);

    int out_fd = open("/tmp/shell_out.txt", O_RDONLY);
    char *out_buf = malloc(32768);
    int out_len = 0;
    if (out_buf) {
        if (out_fd >= 0) {
            out_len = read(out_fd, out_buf, 32767);
            close(out_fd);
            if (out_len < 0) out_len = 0;
        }
        out_buf[out_len] = '\0';
        unlink("/tmp/shell_out.txt");

        char *json_resp = malloc(65536);
        if (json_resp) {
            strcpy(json_resp, "{\"status\":\"ok\",\"output\":");
            int ji = strlen(json_resp);
            json_resp[ji++] = '"';
            for (int i = 0; i < out_len && ji < 65500; i++) {
                unsigned char c = out_buf[i];
                if (c == '"') { json_resp[ji++] = '\\'; json_resp[ji++] = '"'; }
                else if (c == '\\') { json_resp[ji++] = '\\'; json_resp[ji++] = '\\'; }
                else if (c == '\n') { json_resp[ji++] = '\\'; json_resp[ji++] = 'n'; }
                else if (c == '\r') { json_resp[ji++] = '\\'; json_resp[ji++] = 'r'; }
                else if (c == '\t') { json_resp[ji++] = '\\'; json_resp[ji++] = 't'; }
                else if (c < 32) { }
                else { json_resp[ji++] = c; }
            }
            json_resp[ji++] = '"';
            json_resp[ji++] = '}';
            json_resp[ji] = '\0';
            send_response(fd, 200, "OK", "application/json", json_resp);
            free(json_resp);
        } else {
            send_response(fd, 500, "Internal Server Error", "application/json", "{\"error\":\"OOM\"}");
        }
        free(out_buf);
    } else {
        if (out_fd >= 0) close(out_fd);
        send_response(fd, 500, "Internal Server Error", "application/json", "{\"error\":\"OOM\"}");
    }
}

/* POST /api/firmware : raw body = 5MB mtd7 image, written by mtd_update. That tool stops the
   rest of the system first (it runs from the very flash being rewritten), verifies every byte
   and reboots by itself; camweb only reports the result. See dev/mtd_update.c. */
static void handle_api_firmware(int client_fd, char *buffer, int n) {
    long clen = 0;
    char *cl = strcasestr(buffer, "Content-Length:");
    if (cl) clen = atol(cl + 15);
    if (clen != 5242880) {
        char e[128];
        snprintf(e, sizeof(e), "{\"error\":\"bad image size %ld bytes (expected 5242880)\"}", clen);
        send_response(client_fd, 400, "Bad Request", "application/json", e);
        return;
    }
    char *bstart = strstr(buffer, "\r\n\r\n");
    int have = 0;
    if (bstart) { bstart += 4; have = n - (int)(bstart - buffer); }
    /* one update at a time: a second upload would overwrite the image of the first */
    int lk = open("/tmp/.fw_upload.lock", O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (lk < 0 || flock(lk, LOCK_EX | LOCK_NB) != 0) {
        send_response(client_fd, 409, "Conflict", "application/json", "{\"error\":\"another firmware update is running\"}");
        return;
    }
    int fd = open("/tmp/fw_upload.bin", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) { send_response(client_fd, 500, "Error", "application/json", "{\"error\":\"cannot open /tmp\"}"); return; }
    long total = 0;
    if (have > 0) { if (write(fd, bstart, have) != have) {} total += have; }
    char buf[16384];
    while (total < clen) {
        int r = read(client_fd, buf, sizeof(buf));
        if (r <= 0) break;
        if (write(fd, buf, r) != r) break; /* /tmp full -> reported as a short upload */
        total += r;
    }
    close(fd);
    if (total != clen) {
        unlink("/tmp/fw_upload.bin");
        char e[128]; snprintf(e, sizeof(e), "{\"error\":\"short upload %ld/%ld\"}", total, clen);
        send_response(client_fd, 400, "Bad Request", "application/json", e);
        return;
    }
    const char *mu = "/usr/local/mtd_update"; /* never one from the SD card: older ones do not stop the system */
    if (access(mu, X_OK) != 0) {
        unlink("/tmp/fw_upload.bin");
        send_response(client_fd, 500, "Error", "application/json", "{\"error\":\"mtd_update flasher not found\"}");
        return;
    }
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "%s /tmp/fw_upload.bin /dev/mtd7 2>&1", mu);
    FILE *pp = popen(cmd, "r");
    char out[1024]; int ok = 0, untouched = (pp == NULL); out[0] = 0;
    if (pp) {
        char line[256];
        while (fgets(line, sizeof(line), pp)) {
            if (strstr(line, "VERIFY OK")) ok = 1;
            if (strstr(line, "NOT STARTED")) untouched = 1;
            if (strstr(line, "  stop ") == line) continue; /* list of stopped processes */
            if (strlen(out) < sizeof(out) - 260) strncat(out, line, sizeof(out) - strlen(out) - 1);
        }
        pclose(pp); /* camweb reaps forks via SIGCHLD -> pclose status unreliable; trust VERIFY OK string */
    }
    unlink("/tmp/fw_upload.bin");
    if (ok) {
        send_response(client_fd, 200, "OK", "application/json",
            "{\"status\":\"ok\",\"message\":\"Firmware verified byte-for-byte & flashed. Rebooting now...\"}");
        /* mtd_update reboots the camera a few seconds from now */
    } else {
        for (char *q = out; *q; q++) { if (*q == '"' || *q == '\n' || *q == '\r' || *q == '\\') *q = ' '; }
        char e[1300];
        snprintf(e, sizeof(e), "{\"error\":\"%s\",\"detail\":\"%s\"}", untouched
            ? "Update not started, the old firmware is untouched"
            : "Flash INCOMPLETE - do NOT power off or reboot the camera, upload the firmware again", out);
        send_response(client_fd, 500, "Internal Server Error", "application/json", e);
    }
}

static void handle_client(int client_fd) {
    char buffer[BUFFER_SIZE];
    int n = read(client_fd, buffer, sizeof(buffer) - 1);
    if (n <= 0) return;
    buffer[n] = '\0';

    char method[16] = {0}, uri[256] = {0};
    sscanf(buffer, "%15s %255s", method, uri);

    char *query = strchr(uri, '?');
    if (query) *query = '\0';

    /* Public Snapshot / Live Stream */
    if (strncmp(uri, "/snapshot.jpg", 13) == 0) {
        handle_snapshot(client_fd);
        return;
    }
    if (strncmp(uri, "/live.mjpg", 10) == 0 || strncmp(uri, "/mjpeg", 6) == 0) {
        handle_mjpeg(client_fd);
        return;
    }

    /* All other endpoints require authentication */
    if (!verify_auth(buffer)) {
        send_unauthorized(client_fd);
        return;
    }

    if (strcmp(uri, "/api/firmware") == 0 && strcmp(method, "POST") == 0) {
        handle_api_firmware(client_fd, buffer, n);
        return;
    }

    char *body = strstr(buffer, "\r\n\r\n");
    if (body) body += 4;
    else body = "";

    if (strncmp(uri, "/api/", 5) == 0) {
        if (strcmp(uri, "/api/status") == 0) {
            handle_status(client_fd);
        } else if (strcmp(uri, "/api/settings") == 0) {
            if (strcmp(method, "POST") == 0) handle_api_post_settings(client_fd, body);
            else handle_api_get_settings(client_fd);
        } else if (strcmp(uri, "/api/hostname") == 0) {
            handle_api_hostname(client_fd, method, body);
        } else if (strcmp(uri, "/api/sd") == 0) {
            handle_api_sd_status(client_fd);
        } else if (strcmp(uri, "/api/sd/format") == 0) {
            handle_api_sd_format(client_fd);
        } else if (strcmp(uri, "/api/wifi/scan") == 0) {
            handle_api_wifi_scan(client_fd);
        } else if (strcmp(uri, "/api/wifi/save") == 0) {
            char ssid[64] = {0}, pass[64] = {0};
            char *ps = strstr(body, "ssid=");
            char *pp = strstr(body, "password=");
            if (ps) sscanf(ps + 5, "%63[^&\r\n]", ssid);
            if (pp) sscanf(pp + 9, "%63[^&\r\n]", pass);
            url_decode(ssid);
            url_decode(pass);
            if (strlen(ssid) > 0) {
                /* Write the file that boot actually reads (wpa_supplicant.conf) and reload STA */
                apply_wifi_sta(ssid, pass);
                send_response(client_fd, 200, "OK", "application/json", "{\"status\":\"ok\",\"message\":\"Wi-Fi saved, reconnecting...\"}");
            } else {
                send_response(client_fd, 400, "Bad Request", "application/json", "{\"error\":\"Missing SSID\"}");
            }
        } else if (strcmp(uri, "/api/alarm/test") == 0) {
            int afd = open("/tmp/motion_active", O_WRONLY | O_CREAT | O_TRUNC, 0666);
            if (afd >= 0) {
                char tbuf[32];
                snprintf(tbuf, sizeof(tbuf), "%ld\n", (long)time(NULL));
                write(afd, tbuf, strlen(tbuf));
                close(afd);
            }
            send_snap_cmd("PING");
            send_response(client_fd, 200, "OK", "application/json", "{\"status\":\"ok\",\"message\":\"Motion alarm test triggered!\"}");
        } else if (strcmp(uri, "/api/ping") == 0) {
            send_snap_cmd("PING");
            send_response(client_fd, 200, "OK", "application/json", "{\"status\":\"ok\",\"message\":\"Chime played\"}");
        } else if (strcmp(uri, "/api/shell") == 0 || strcmp(uri, "/api/exec") == 0) {
            handle_api_shell(client_fd, body);
        } else if (strncmp(uri, "/api/cmd", 8) == 0) {
            char cmd_val[64] = {0};
            char *p = strstr(body, "cmd=");
            if (p) sscanf(p + 4, "%63[^& \r\n]", cmd_val);
            if (strlen(cmd_val) > 0) send_snap_cmd(cmd_val);
            else send_snap_cmd("PING");
            send_response(client_fd, 200, "OK", "application/json", "{\"status\":\"ok\"}");
        } else if (strncmp(uri, "/api/password", 13) == 0) {
            handle_api_password(client_fd, body);
        } else if (strncmp(uri, "/api/telnet", 11) == 0) {
            handle_api_telnet(client_fd, body);
        } else if (strncmp(uri, "/api/led", 8) == 0) {
            if (strstr(body, "state=off")) system("sh /usr/sbin/state_led.sh off");
            else system("sh /usr/sbin/state_led.sh on");
            send_response(client_fd, 200, "OK", "application/json", "{\"status\":\"ok\"}");
        } else if (strncmp(uri, "/api/ntp", 8) == 0) {
            system("ntpd -p pool.ntp.org -p time.google.com -p time.cloudflare.com &");
            send_response(client_fd, 200, "OK", "application/json", "{\"status\":\"ok\",\"message\":\"NTP triggered\"}");
        } else if (strncmp(uri, "/api/privacy", 12) == 0) {
            if (strstr(body, "enable=1") || strstr(body, "enable=true")) {
                g_privacy_mode = 1;
                send_snap_cmd("PRIVACY 1");
                send_response(client_fd, 200, "OK", "application/json", "{\"status\":\"ok\",\"privacy\":true}");
            } else {
                g_privacy_mode = 0;
                send_snap_cmd("PRIVACY 0");
                send_response(client_fd, 200, "OK", "application/json", "{\"status\":\"ok\",\"privacy\":false}");
            }
        } else if (strncmp(uri, "/api/play", 9) == 0) {
            char snd[32] = {0};
            char *p = strstr(body, "sound=");
            if (p) sscanf(p + 6, "%31[^&\r\n]", snd);
            if (strcmp(snd, "chime") == 0 || strcmp(snd, "cink_cink") == 0)
                send_snap_cmd("PLAY /usr/share/cink_cink.mp3");
            else
                send_snap_cmd("PLAY /usr/share/cink.mp3");
            send_response(client_fd, 200, "OK", "application/json", "{\"status\":\"ok\",\"message\":\"Chime played\"}");
        } else if (strncmp(uri, "/api/siren", 10) == 0) {
            int on = (strstr(body, "state=1") || strstr(body, "state=on")) ? 1 : 0;
            send_snap_cmd(on ? "SIREN 1" : "SIREN 0");
            send_response(client_fd, 200, "OK", "application/json",
                on ? "{\"status\":\"ok\",\"siren\":true}" : "{\"status\":\"ok\",\"siren\":false}");
        } else if (strncmp(uri, "/api/recordings", 15) == 0) {
            int mounted = 0;
            FILE *mf = fopen("/proc/mounts", "r");
            if (mf) {
                char mline[256];
                while (fgets(mline, sizeof(mline), mf)) {
                    if (strstr(mline, " /mnt ")) { mounted = 1; break; }
                }
                fclose(mf);
            }
            char *json = malloc(65536);
            if (!json) {
                send_response(client_fd, 500, "Error", "application/json", "{\"error\":\"oom\"}");
            } else {
            int jl = snprintf(json, 64000, "{\"status\":\"ok\",\"sd_mounted\":%s,\"recordings\":[", mounted ? "true" : "false");
            if (mounted) {
                FILE *pp = popen("find /mnt/DCIM /mnt -maxdepth 4 -type f \\( -iname '*.mp4' -o -iname '*.avi' \\) ! -path '*/.record_tmp/*' 2>/dev/null | sort -u | sort -r | head -200", "r");
                if (pp) {
                    char path[512]; int first = 1;
                    while (fgets(path, sizeof(path), pp)) {
                        path[strcspn(path, "\r\n")] = 0;
                        if (path[0] == 0) continue;
                        struct stat st; long sz = 0;
                        if (stat(path, &st) == 0) sz = (long)st.st_size;
                        const char *rel = path + 5; /* strip "/mnt/" */
                        if (jl > 63000) break;
                        jl += snprintf(json + jl, 64000 - jl,
                            "%s{\"name\":\"%s\",\"size\":%ld,\"url\":\"/recordings/%s\"}",
                            first ? "" : ",", rel, sz, rel);
                        first = 0;
                    }
                    pclose(pp);
                }
            }
            jl += snprintf(json + jl, 64000 - jl, "]}");
            send_response(client_fd, 200, "OK", "application/json", json);
            free(json);
            }
        } else if (strncmp(uri, "/api/reboot", 11) == 0) {
            int lk = open("/tmp/.fw_upload.lock", O_RDWR | O_CREAT | O_CLOEXEC, 0600);
            if (lk >= 0 && flock(lk, LOCK_EX | LOCK_NB) != 0) { /* a reboot in the middle of the write = dead camera */
                close(lk);
                send_response(client_fd, 409, "Conflict", "application/json", "{\"error\":\"firmware update is running, do not reboot\"}");
                return;
            }
            if (lk >= 0) close(lk);
            send_response(client_fd, 200, "OK", "application/json", "{\"status\":\"ok\",\"message\":\"Rebooting camera...\"}");
            close(client_fd);
            system("sleep 1; reboot &");
            exit(0);
        } else {
            send_response(client_fd, 404, "Not Found", "application/json", "{\"error\":\"Unknown API endpoint\"}");
        }
        return;
    }

    /* Serve recorded clips / snapshots directly from the SD card */
    if (strncmp(uri, "/recordings/", 12) == 0 && !strstr(uri, "..")) {
        char rpath[600];
        snprintf(rpath, sizeof(rpath), "/mnt/%s", uri + 12);
        int rfd = open(rpath, O_RDONLY);
        if (rfd >= 0) {
            const char *type = "application/octet-stream";
            if (strstr(rpath, ".mp4")) type = "video/mp4";
            else if (strstr(rpath, ".avi")) type = "video/x-msvideo";
            else if (strstr(rpath, ".jpg")) type = "image/jpeg";
            char hdr[256];
            snprintf(hdr, sizeof(hdr), "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nConnection: close\r\n\r\n", type);
            write(client_fd, hdr, strlen(hdr));
            int r;
            while ((r = read(rfd, buffer, sizeof(buffer))) > 0) write(client_fd, buffer, r);
            close(rfd);
        } else {
            send_response(client_fd, 404, "Not Found", "text/plain", "404 Not Found");
        }
        return;
    }

    /* Serve WebUI static files */
    char filepath[512];
    if (strcmp(uri, "/") == 0) snprintf(filepath, sizeof(filepath), "/etc/config/www/index.html");
    else snprintf(filepath, sizeof(filepath), "/etc/config/www%s", uri);

    int ffd = open(filepath, O_RDONLY);
    if (ffd < 0) {
        if (strcmp(uri, "/") == 0) snprintf(filepath, sizeof(filepath), "/usr/share/www/index.html");
        else snprintf(filepath, sizeof(filepath), "/usr/share/www%s", uri);
        ffd = open(filepath, O_RDONLY);
    }
    if (ffd < 0) {
        if (strcmp(uri, "/") == 0) snprintf(filepath, sizeof(filepath), "/tmp/www/index.html");
        else snprintf(filepath, sizeof(filepath), "/tmp/www%s", uri);
        ffd = open(filepath, O_RDONLY);
    }

    if (ffd >= 0) {
        const char *type = "text/plain";
        if (strstr(filepath, ".html")) type = "text/html; charset=utf-8";
        else if (strstr(filepath, ".css")) type = "text/css";
        else if (strstr(filepath, ".js")) type = "application/javascript";
        else if (strstr(filepath, ".json")) type = "application/json";
        else if (strstr(filepath, ".png")) type = "image/png";
        else if (strstr(filepath, ".jpg")) type = "image/jpeg";
        else if (strstr(filepath, ".svg")) type = "image/svg+xml";

        char hdr[256];
        snprintf(hdr, sizeof(hdr), "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nConnection: close\r\n\r\n", type);
        write(client_fd, hdr, strlen(hdr));
        int r;
        while ((r = read(ffd, buffer, sizeof(buffer))) > 0) {
            write(client_fd, buffer, r);
        }
        close(ffd);
    } else {
        send_response(client_fd, 404, "Not Found", "text/plain", "404 Not Found");
    }
}

int main(int argc, char **argv) {
    int port = PORT;
    if (argc > 1) port = atoi(argv[1]);

    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_IGN);

    char initial_host[64] = {0};
    get_camera_hostname(initial_host, sizeof(initial_host));
    if (strlen(initial_host) > 0) {
        sethostname(initial_host, strlen(initial_host));
    }

    int sfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sfd < 0) { perror("socket"); return 1; }

    int opt = 1;
    setsockopt(sfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port);

    if (bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) < 0) { perror("bind"); return 1; }
    if (listen(sfd, 10) < 0) { perror("listen"); return 1; }

    printf("[camweb] LCS-IndoorCam-Hack API Server listening on port %d...\n", port);

    while (1) {
        struct sockaddr_in caddr;
        socklen_t clen = sizeof(caddr);
        int cfd = accept(sfd, (struct sockaddr *)&caddr, &clen);
        if (cfd < 0) continue;

        struct timeval tv;
        tv.tv_sec = 4;
        tv.tv_usec = 0;
        setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        /* Fork client handler so large downloads or streams do not block API */
        pid_t pid = fork();
        if (pid == 0) {
            close(sfd);
            handle_client(cfd);
            close(cfd);
            exit(0);
        }
        close(cfd);
    }
    return 0;
}
