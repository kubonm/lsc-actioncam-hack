/* Safe MTD flasher for Anyka SPI NOR.
 *
 * Usage: mtd_update [--dry-run] [--no-reboot] [--hold SECONDS] <image_file> <mtd_char_dev>
 *
 * Every erase block is compared first and only rewritten if it differs (erase + write + read
 * back through the char device, no page cache, with retries). A whole pass without a single
 * rewrite is what prints "VERIFY OK", so every byte has been read back at the end.
 *
 * Target /dev/mtd7 is special: it is the squashfs mounted on /usr, i.e. the running system
 * lives in the flash being rewritten, including this program, anyka_ipc and the app watchdog.
 * A process that faults in a page after that page was rewritten gets garbage and dies. If the
 * app watchdog dies (it feeds the hardware watchdog), or a script decides to reboot, the camera
 * resets in the middle of the write and no longer boots. So for mtd7, before the first erase:
 *   1. read and check the whole image, lock this program and the image in RAM (mlockall)
 *   2. kill every other process except our ancestors (camweb) and the network ones
 *   3. take over /dev/watchdog and feed it ourselves
 * If any of that fails nothing is written. After success this program reboots the camera itself.
 * If a block cannot be written it keeps feeding the watchdog and does NOT reboot: the camera
 * stays reachable, so the upload can simply be repeated.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <linux/watchdog.h>
#include <mtd/mtd-user.h>

#define APP_DEV   "/dev/mtd7"
#define APP_SIZE  5242880L
#define ATTEMPTS  8
#define PASSES    4

static int wdt = -1;
static int lock_fd = -1;
static unsigned char *img;

static void feed(void) { if (wdt >= 0) ioctl(wdt, WDIOC_KEEPALIVE, 0); }

static void feed_for(int seconds) {
    for (int i = 0; i < seconds * 2; i++) { feed(); usleep(500000); }
}

#ifdef FLASH_SIM   /* host test: the "flash" is a plain file; SIM_BAD=n makes every nth write fail */
static int sim_writes;
static int flash_geometry(int fd, unsigned *size, unsigned *es) {
    *size = (unsigned)lseek(fd, 0, SEEK_END); *es = 4096; return 0;
}
static int flash_erase(int fd, unsigned off, unsigned es) {
    unsigned char ff[4096]; memset(ff, 0xff, sizeof(ff));
    return pwrite(fd, ff, es, off) == (ssize_t)es ? 0 : -1;
}
static ssize_t flash_write(int fd, const void *b, size_t n, off_t off) {
    const char *bad = getenv("SIM_BAD"), *die = getenv("SIM_DIE");
    sim_writes++;
    if (die && sim_writes == atoi(die)) _exit(99);             /* power cut after the erase */
    if (bad && sim_writes % atoi(bad) == 0) return pwrite(fd, "garbage", 7, off) == 7 ? (ssize_t)n : -1;
    return pwrite(fd, b, n, off);
}
#else
static int flash_geometry(int fd, unsigned *size, unsigned *es) {
    struct mtd_info_user mi;
    if (ioctl(fd, MEMGETINFO, &mi) != 0) return -1;
    *size = mi.size; *es = mi.erasesize ? mi.erasesize : 4096; return 0;
}
static int flash_erase(int fd, unsigned off, unsigned es) {
    struct erase_info_user e; e.start = off; e.length = es;
    return ioctl(fd, MEMERASE, &e);
}
static ssize_t flash_write(int fd, const void *b, size_t n, off_t off) { return pwrite(fd, b, n, off); }
#endif

/* ---- taking over the system (mtd7 only) ---- */

static int read_file(const char *path, char *buf, int size) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    int n = read(fd, buf, size - 1); close(fd);
    if (n < 0) return -1;
    buf[n] = 0; return n;
}

static int parent_of(int pid) {
    char p[64], b[512];
    snprintf(p, sizeof(p), "/proc/%d/stat", pid);
    if (read_file(p, b, sizeof(b)) <= 0) return 0;
    char *e = strrchr(b, ')'); char st; int pp = 0;          /* comm may contain spaces */
    if (e && sscanf(e + 1, " %c %d", &st, &pp) == 2) return pp;
    return 0;
}

static int is_ancestor(int pid) {
    for (int p = getpid(), n = 0; p > 1 && n < 32; p = parent_of(p), n++) if (p == pid) return 1;
    return 0;
}

static int kill_others(int dry_list) {
    static const char *keep[] = { "wpa_supplicant", "udhcpc", "telnetd", "tcpsvd", "ftpd", NULL };
    int killed = 0;
    DIR *d = opendir("/proc");
    if (!d) return -1;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!isdigit((unsigned char)de->d_name[0])) continue;
        int pid = atoi(de->d_name), k = 0;
        char p[64], b[256];
        if (pid <= 2 || is_ancestor(pid)) continue;
        snprintf(p, sizeof(p), "/proc/%d/cmdline", pid);
        if (read_file(p, b, sizeof(b)) <= 0) continue;       /* kernel thread or zombie */
        snprintf(p, sizeof(p), "/proc/%d/comm", pid);
        if (read_file(p, b, sizeof(b)) <= 0) continue;
        b[strcspn(b, "\n")] = 0;
        for (int i = 0; keep[i]; i++) if (strcmp(b, keep[i]) == 0) k = 1;
        if (k) continue;
        if (dry_list) printf("  stop %d %s\n", pid, b);
        if (kill(pid, SIGKILL) == 0) killed++;
    }
    closedir(d);
    return killed;
}

/* 0 = nothing else can interfere any more */
static int take_over(void) {
    if (kill_others(1) < 0) { printf("cannot read /proc\n"); return -1; }
    for (int i = 0; i < 50; i++) {                           /* up to 5 s, well below the hw timeout */
        usleep(100000);
        int left = kill_others(0);                           /* anything respawned in between */
        if (wdt < 0) wdt = open("/dev/watchdog", O_WRONLY | O_CLOEXEC);
        if (wdt >= 0) feed();
        if (wdt >= 0 && left == 0 && i >= 3) {
            int t = 0; ioctl(wdt, WDIOC_GETTIMEOUT, &t);
            printf("System stopped, hardware watchdog taken over (timeout %d s)\n", t);
            return 0;
        }
    }
    if (wdt < 0) printf("cannot open /dev/watchdog: %s\n", strerror(errno));
    else printf("other processes keep coming back\n");
    return -1;
}

/* Return to the caller (camweb must send its answer) while a child feeds the watchdog.
   seconds >= 0: reboot after that. seconds < 0: feed forever, never reboot. */
/* Why the camera restarts: autorun.sh reads this at the next boot (WebUI, Home Assistant, log). */
static void why(const char *w) { FILE *f = fopen("/etc/config/.reboot_why", "w"); if (f) { fputs(w, f); fclose(f); } }

static void leave(int code, int seconds) {
    fflush(stdout); fflush(stderr);
    free(img);                                               /* the child must not copy 5 MB */
    if (fork() != 0) _exit(code);
    mlockall(MCL_CURRENT | MCL_FUTURE);                      /* locks are not inherited */
    setsid();
    if (lock_fd >= 0) close(lock_fd);
    int n = open("/dev/null", O_RDWR); dup2(n, 0); dup2(n, 1); dup2(n, 2);   /* EOF for popen() */
    if (seconds < 0) for (;;) feed_for(60);
    feed_for(seconds);
    sync(); feed();
    reboot(RB_AUTOBOOT);
    for (;;) pause();                                        /* unreachable; the hw watchdog resets us */
}

/* ---- writing ---- */

/* One pass over the image. Returns the number of blocks that differed, or -1 on a block that
   cannot be written. */
static int pass(int fd, long size, unsigned es, unsigned char *src,
                unsigned char *rb, int dry) {
    int changed = 0;
    for (long off = 0; off < size; off += es) {
        long chunk = size - off < (long)es ? size - off : (long)es;
        memset(src, 0xff, es); memcpy(src, img + off, chunk);
        feed();
        if (pread(fd, rb, es, off) == (ssize_t)es && memcmp(src, rb, es) == 0) continue;
        changed++;
        if (dry) continue;
        int ok = 0;
        for (int a = 0; a < ATTEMPTS && !ok; a++) {
            feed();
            if (flash_erase(fd, (unsigned)off, es) != 0) { perror("MEMERASE"); usleep(50000); continue; }
            feed();
            if (flash_write(fd, src, es, off) != (ssize_t)es) { perror("write"); continue; }
            if (pread(fd, rb, es, off) != (ssize_t)es) { perror("read"); continue; }
            if (memcmp(src, rb, es) == 0) ok = 1;
            else fprintf(stderr, "block 0x%lx verify mismatch, attempt %d\n", off, a + 1);
        }
        if (!ok) { fprintf(stderr, "FATAL: block 0x%lx failed after %d attempts\n", off, ATTEMPTS); return -1; }
        if ((changed & 63) == 0) { printf("."); fflush(stdout); }
    }
    return changed;
}

int main(int argc, char **argv) {
    int dry = 0, do_reboot = 1, hold = 0, i = 1;
    for (; i < argc && strncmp(argv[i], "--", 2) == 0; i++) {
        if (strcmp(argv[i], "--dry-run") == 0) dry = 1;
        else if (strcmp(argv[i], "--no-reboot") == 0) do_reboot = 0;
        else if (strcmp(argv[i], "--hold") == 0 && i + 1 < argc) hold = atoi(argv[++i]);
        else { fprintf(stderr, "unknown option %s\n", argv[i]); return 1; }
    }
    if (argc - i != 2) {
        fprintf(stderr, "Usage: %s [--dry-run] [--no-reboot] [--hold SECONDS] <image> <mtd_dev>\n", argv[0]);
        return 1;
    }
    const char *image = argv[i], *dev = argv[i + 1];
    int app = strcmp(dev, APP_DEV) == 0;

    /* ---- checks: until take_over() nothing on the camera is touched ---- */
    FILE *f = fopen(image, "rb");
    if (!f) { perror("NOT STARTED: open image"); return 2; }
    fseek(f, 0, SEEK_END); long size = ftell(f); fseek(f, 0, SEEK_SET);
    if (size <= 0) { printf("NOT STARTED: empty image\n"); return 2; }
    img = malloc(size);
    if (!img || fread(img, 1, size, f) != (size_t)size) { printf("NOT STARTED: cannot load image\n"); return 2; }
    fclose(f);

    int fd = open(dev, (dry ? O_RDONLY : O_RDWR | O_SYNC) | O_CLOEXEC);
    if (fd < 0) { perror("NOT STARTED: open mtd"); return 3; }
    unsigned dsize, es;
    if (flash_geometry(fd, &dsize, &es) != 0) { perror("NOT STARTED: MEMGETINFO"); return 4; }
    printf("Target %s size=%u erase=%u img=%ld%s\n", dev, dsize, es, size, dry ? " DRY RUN" : "");
    if (size > (long)dsize) { printf("NOT STARTED: image too big\n"); return 5; }
    unsigned char *src = malloc(es), *rb = malloc(es);
    if (!src || !rb) { printf("NOT STARTED: out of memory\n"); return 9; }

    if (app) {
        unsigned long long used = 0;
        if (size == APP_SIZE) for (int b = 7; b >= 0; b--) used = used << 8 | img[40 + b];
        if (size != APP_SIZE || memcmp(img, "hsqs", 4) != 0 || used < 1048576 || used > (unsigned long long)size) {
            printf("NOT STARTED: not a valid mtd7 image (size or squashfs header)\n"); return 6;
        }
        lock_fd = open("/tmp/.mtd_update.lock", O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (lock_fd < 0 || flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
            printf("NOT STARTED: another update is running\n"); return 10;
        }
        if (mlockall(MCL_CURRENT | MCL_FUTURE) != 0) { perror("NOT STARTED: mlockall"); return 11; }
        signal(SIGHUP, SIG_IGN); signal(SIGINT, SIG_IGN); signal(SIGTERM, SIG_IGN); signal(SIGPIPE, SIG_IGN);
        if (take_over() != 0) {
            printf("NOT STARTED: nothing was written, rebooting with the old firmware\n");
            why("firmware update did not start, old firmware kept");
            leave(12, 5);
        }
        if (hold) feed_for(hold);
    }

    int n = 0, written = 0;
    for (int p = 0; p < (dry ? 1 : PASSES); p++) {
        n = pass(fd, size, es, src, rb, dry);
        if (n <= 0) break;
        written += n;
    }
    if (n == 0) {
        printf("\nVERIFY OK: %ld bytes byte-for-byte, %d of %ld blocks rewritten.\n", size, written, (size + es - 1) / es);
        if (app && do_reboot) { why("firmware update"); leave(0, 6); }
        if (app) leave(0, -1);
        return 0;
    }
    if (dry) {
        printf("\nDRY RUN: %d blocks differ, nothing was written\n", n);
        if (app) { why("firmware update test run"); leave(0, 6); }
        return 0;
    }
    printf("\nINCOMPLETE: the flash does not match the image. Do NOT power off or reboot, repeat the update.\n");
    if (app) leave(8, -1);
    return 8;
}
