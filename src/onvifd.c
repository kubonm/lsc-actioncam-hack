/* Minimal ONVIF Profile-S device for the LSC camera.
 *  - WS-Discovery responder (UDP 239.255.255.250:3702) -> ProbeMatch
 *  - SOAP device/media service over HTTP on port 8081
 * Returns the RTSP main stream rtsp://<ip>:554/main_ch and JPEG snapshot.
 * No auth (open). Hostname from /etc/config/hostname. IP from wlan0.
 * Usage: onvifd [interface]   (default wlan0)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <net/if.h>

static const char *g_if = "wlan0";

static void local_ip(char *out, int n) {
    strncpy(out, "0.0.0.0", n);
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return;
    struct ifreq ifr; memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, g_if, IFNAMSIZ - 1);
    if (ioctl(s, SIOCGIFADDR, &ifr) == 0) {
        struct sockaddr_in *a = (struct sockaddr_in *)&ifr.ifr_addr;
        strncpy(out, inet_ntoa(a->sin_addr), n);
    }
    close(s);
}
static void hostname_get(char *out, int n) {
    strncpy(out, "lsccam", n);
    FILE *f = fopen("/etc/config/hostname", "r");
    if (f) { if (fgets(out, n, f)) { char *e = strpbrk(out, "\r\n"); if (e) *e = 0; } fclose(f); }
}

static void http_send(int c, const char *body) {
    char hdr[256];
    int bl = strlen(body);
    int hl = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 200 OK\r\nContent-Type: application/soap+xml; charset=utf-8\r\n"
        "Content-Length: %d\r\nConnection: close\r\n\r\n", bl);
    write(c, hdr, hl); write(c, body, bl);
}

#define ENV_OPEN "<?xml version=\"1.0\" encoding=\"UTF-8\"?><s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" xmlns:tt=\"http://www.onvif.org/ver10/schema\" xmlns:tds=\"http://www.onvif.org/ver10/device/wsdl\" xmlns:trt=\"http://www.onvif.org/ver10/media/wsdl\"><s:Body>"
#define ENV_CLOSE "</s:Body></s:Envelope>"

static void handle_soap(int c, const char *body) {
    char ip[32], host[64]; local_ip(ip, sizeof(ip)); hostname_get(host, sizeof(host));
    char buf[4096];
    if (strstr(body, "GetDeviceInformation")) {
        snprintf(buf, sizeof(buf), ENV_OPEN
            "<tds:GetDeviceInformationResponse><tds:Manufacturer>LSC</tds:Manufacturer>"
            "<tds:Model>IndoorCam-Hack</tds:Model><tds:FirmwareVersion>cardless-1.0</tds:FirmwareVersion>"
            "<tds:SerialNumber>%s</tds:SerialNumber><tds:HardwareId>AK3918</tds:HardwareId>"
            "</tds:GetDeviceInformationResponse>" ENV_CLOSE, host);
    } else if (strstr(body, "GetSystemDateAndTime")) {
        time_t t = time(NULL); struct tm *g = gmtime(&t);
        snprintf(buf, sizeof(buf), ENV_OPEN
            "<tds:GetSystemDateAndTimeResponse><tds:SystemDateAndTime><tt:DateTimeType>NTP</tt:DateTimeType>"
            "<tt:UTCDateTime><tt:Time><tt:Hour>%d</tt:Hour><tt:Minute>%d</tt:Minute><tt:Second>%d</tt:Second></tt:Time>"
            "<tt:Date><tt:Year>%d</tt:Year><tt:Month>%d</tt:Month><tt:Day>%d</tt:Day></tt:Date></tt:UTCDateTime>"
            "</tds:SystemDateAndTime></tds:GetSystemDateAndTimeResponse>" ENV_CLOSE,
            g->tm_hour, g->tm_min, g->tm_sec, g->tm_year + 1900, g->tm_mon + 1, g->tm_mday);
    } else if (strstr(body, "GetCapabilities") || strstr(body, "GetServices")) {
        snprintf(buf, sizeof(buf), ENV_OPEN
            "<tds:GetCapabilitiesResponse><tds:Capabilities>"
            "<tt:Device><tt:XAddr>http://%s:8081/onvif/device_service</tt:XAddr></tt:Device>"
            "<tt:Media><tt:XAddr>http://%s:8081/onvif/media_service</tt:XAddr>"
            "<tt:StreamingCapabilities><tt:RTPMulticast>false</tt:RTPMulticast><tt:RTP_TCP>true</tt:RTP_TCP>"
            "<tt:RTP_RTSP_TCP>true</tt:RTP_RTSP_TCP></tt:StreamingCapabilities></tt:Media>"
            "</tds:Capabilities></tds:GetCapabilitiesResponse>" ENV_CLOSE, ip, ip);
    } else if (strstr(body, "GetProfiles")) {
        snprintf(buf, sizeof(buf), ENV_OPEN
            "<trt:GetProfilesResponse><trt:Profiles token=\"main\" fixed=\"true\">"
            "<tt:Name>main</tt:Name>"
            "<tt:VideoEncoderConfiguration token=\"venc\"><tt:Name>venc</tt:Name><tt:Encoding>H264</tt:Encoding>"
            "<tt:Resolution><tt:Width>1920</tt:Width><tt:Height>1080</tt:Height></tt:Resolution>"
            "<tt:RateControl><tt:FrameRateLimit>15</tt:FrameRateLimit></tt:RateControl></tt:VideoEncoderConfiguration>"
            "</trt:Profiles></trt:GetProfilesResponse>" ENV_CLOSE);
    } else if (strstr(body, "GetStreamUri")) {
        snprintf(buf, sizeof(buf), ENV_OPEN
            "<trt:GetStreamUriResponse><trt:MediaUri><tt:Uri>rtsp://%s:554/main_ch</tt:Uri>"
            "<tt:InvalidAfterConnect>false</tt:InvalidAfterConnect><tt:InvalidAfterReboot>false</tt:InvalidAfterReboot>"
            "<tt:Timeout>PT0S</tt:Timeout></trt:MediaUri></trt:GetStreamUriResponse>" ENV_CLOSE, ip);
    } else if (strstr(body, "GetSnapshotUri")) {
        snprintf(buf, sizeof(buf), ENV_OPEN
            "<trt:GetSnapshotUriResponse><trt:MediaUri><tt:Uri>http://%s:81/snapshot.jpg</tt:Uri>"
            "</trt:MediaUri></trt:GetSnapshotUriResponse>" ENV_CLOSE, ip);
    } else {
        snprintf(buf, sizeof(buf), ENV_OPEN "<tds:GetServicesResponse/>" ENV_CLOSE);
    }
    http_send(c, buf);
}

static void *http_thread(void *arg) {
    (void)arg;
    int s = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1; setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a; memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET; a.sin_port = htons(8081); a.sin_addr.s_addr = INADDR_ANY;
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) < 0) return NULL;
    listen(s, 8);
    while (1) {
        int c = accept(s, NULL, NULL);
        if (c < 0) continue;
        char req[8192]; int n = read(c, req, sizeof(req) - 1);
        if (n > 0) { req[n] = 0; char *b = strstr(req, "\r\n\r\n"); handle_soap(c, b ? b + 4 : req); }
        close(c);
    }
    return NULL;
}

int main(int argc, char **argv) {
    if (argc > 1) g_if = argv[1];
    pthread_t th; pthread_create(&th, NULL, http_thread, NULL); pthread_detach(th);

    /* WS-Discovery */
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    int one = 1; setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a; memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET; a.sin_port = htons(3702); a.sin_addr.s_addr = INADDR_ANY;
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) < 0) { /* keep http alive */ while(1) sleep(60); }
    struct ip_mreq mr; memset(&mr, 0, sizeof(mr));
    mr.imr_multiaddr.s_addr = inet_addr("239.255.255.250");
    mr.imr_interface.s_addr = INADDR_ANY;
    setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mr, sizeof(mr));

    char buf[4096];
    while (1) {
        struct sockaddr_in from; socklen_t fl = sizeof(from);
        int n = recvfrom(s, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&from, &fl);
        if (n <= 0) continue;
        buf[n] = 0;
        if (!strstr(buf, "Probe")) continue;
        /* extract MessageID for RelatesTo (best effort) */
        char ip[32]; local_ip(ip, sizeof(ip));
        char *mid = strstr(buf, "MessageID>"); char relate[128] = "";
        if (mid) { mid += 10; char *e = strchr(mid, '<'); if (e && e - mid < 110) { int l = e - mid; memcpy(relate, mid, l); relate[l] = 0; } }
        char resp[2048];
        int rl = snprintf(resp, sizeof(resp),
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" "
            "xmlns:a=\"http://schemas.xmlsoap.org/ws/2004/08/addressing\" "
            "xmlns:d=\"http://schemas.xmlsoap.org/ws/2005/04/discovery\" "
            "xmlns:dn=\"http://www.onvif.org/ver10/network/wsdl\">"
            "<s:Header><a:MessageID>urn:uuid:11111111-2222-3333-4444-555555555555</a:MessageID>"
            "<a:RelatesTo>%s</a:RelatesTo>"
            "<a:To>http://schemas.xmlsoap.org/ws/2004/08/addressing/role/anonymous</a:To>"
            "<a:Action>http://schemas.xmlsoap.org/ws/2005/04/discovery/ProbeMatches</a:Action></s:Header>"
            "<s:Body><d:ProbeMatches><d:ProbeMatch>"
            "<a:EndpointReference><a:Address>urn:uuid:aaaaaaaa-bbbb-cccc-dddd-%s</a:Address></a:EndpointReference>"
            "<d:Types>dn:NetworkVideoTransmitter</d:Types>"
            "<d:Scopes>onvif://www.onvif.org/type/video_encoder onvif://www.onvif.org/Profile/Streaming onvif://www.onvif.org/name/LSC</d:Scopes>"
            "<d:XAddrs>http://%s:8081/onvif/device_service</d:XAddrs>"
            "<d:MetadataVersion>1</d:MetadataVersion></d:ProbeMatch></d:ProbeMatches></s:Body></s:Envelope>",
            relate, ip, ip);
        sendto(s, resp, rl, 0, (struct sockaddr *)&from, fl);
    }
    return 0;
}
