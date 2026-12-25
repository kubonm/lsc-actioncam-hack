#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <stdint.h>
#include <time.h>
#include <pthread.h>
#include <signal.h>
#include <errno.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>
#include <sys/ioctl.h>
#include "chime_g711a.h"   /* embedded ding-dong chime: chime_g711a[] (A-law) + chime_g711u[] (u-law), 8kHz mono */

/* Addresses of functions inside anyka_ipc. build.sh looks every A(function) up in the symbol table of
   the anyka_ipc that goes into the image, so the same source fits each vendor version that has
   these functions. (Calling them by name does not work from a preloaded library.) */
#include "anyka_addr.h"
#define A(function) ((uintptr_t)ADDR_##function)

/* Direct dynamic symbol declarations from anyka_ipc */
extern int IPC_APP_get_snapshot(char *out_buf, int *out_len) __attribute__((weak));
extern int ht_video_codec_snap_picture(int channel, char **out_buf) __attribute__((weak));
extern int ht_video_codec_snap_picture_v1(const char *path) __attribute__((weak));
extern int ht_audio_codec_play_audio_file_v1(const char *path) __attribute__((weak));
extern int ht_audio_codec_play_audio_file(const char *path) __attribute__((weak));
extern int ht_audio_codec_start_decode(int channel) __attribute__((weak));

/* Low-level video and audio codec control */
extern int ht_video_codec_set_flip(int val) __attribute__((weak));
extern int ht_video_codec_set_mirror(int val) __attribute__((weak));
extern int ht_video_codec_set_brightness(int val) __attribute__((weak));
extern int ht_video_codec_set_contrast(int val) __attribute__((weak));
extern int ht_video_codec_set_sharp(int val) __attribute__((weak));
/* Real absolute addresses (anyka_ipc 6fe2b740); the weak externs resolved to NULL
   under LD_PRELOAD into the non-PIE exe, so SPKVOL/MICVOL were no-ops. set_ao_volume
   takes a 0..100 speaker volume (-> ak_ao_set_volume + ak_ao_set_gain). */
static int (*ht_audio_codec_set_ai_volume)(int) = (int(*)(int))A(ht_audio_codec_set_ai_volume);
static int (*ht_audio_codec_set_ao_volume)(int) = (int(*)(int))A(ht_audio_codec_set_ao_volume);

/* IPC_APP_set functions taking integer arguments */
extern int IPC_APP_set_siren_onoff(int onoff) __attribute__((weak));
extern int IPC_APP_set_flip_onoff(int onoff) __attribute__((weak));
extern int IPC_APP_set_watermark_onoff(int onoff) __attribute__((weak));
extern int IPC_APP_set_wdr_onoff(int onoff) __attribute__((weak));
extern int IPC_APP_set_light_onoff(int onoff) __attribute__((weak));
extern int IPC_APP_set_alarm_function_onoff(int onoff) __attribute__((weak));
extern int IPC_APP_set_human_filter(int onoff) __attribute__((weak));
extern int IPC_APP_set_sound_detect_onoff(int onoff) __attribute__((weak));
extern int IPC_APP_set_sd_record_onoff(int onoff) __attribute__((weak));
extern int IPC_APP_set_sd_record_mode(int mode) __attribute__((weak));
/* LD_PRELOAD into the non-PIE anyka_ipc does NOT resolve weak symbols against the
   executable's dynsym, so the weak refs above stay NULL. Call the native recorder
   by its absolute address instead. Valid for anyka_ipc md5 6fe2b740...; 0x103c48 =
   IPC_APP_set_sd_record_onoff -> ht_tuya_stream_storage_set_record_onoff (local SD). */
typedef void (*rec_onoff_fn)(int);
/* 0x103c48 = set_sd_record_onoff (arms but needs continuous mode to write).
   0x103dc0 = IPC_APP_set_sd_record_mode: mode 1=continuous(writes) 0=event(stops).
   Toggling record_mode live gives motion-gated clips. */
static rec_onoff_fn native_sd_record  = (rec_onoff_fn)A(IPC_APP_set_sd_record_onoff);
static rec_onoff_fn native_sd_recmode = (rec_onoff_fn)A(IPC_APP_set_sd_record_mode);
/* B = native EVENT recording. ht_record_alarm_start(0)/stop(0) are the proper
   motion-event record path (manage storage correctly; safely return -1 if the
   record subsystem is not initialised, so they cannot crash). Used in event mode
   (ini record_mode=0, record_switch=1, alarm_record_time=60). */
static rec_onoff_fn native_alarm_start = (rec_onoff_fn)A(ht_record_alarm_start);
static rec_onoff_fn native_alarm_stop  = (rec_onoff_fn)A(ht_record_alarm_stop);
static rec_onoff_fn native_manual_start = (rec_onoff_fn)A(ht_record_manual_start);
static rec_onoff_fn native_manual_stop  = (rec_onoff_fn)A(ht_record_manual_stop);
/* Native SD event-storage lifecycle (mirrors native motion handler @0xe664c):
   tuya_ipc_start_storage(2) before alarm_start, tuya_ipc_stop_storage(2) after alarm_stop. */
static rec_onoff_fn tuya_start_storage = (rec_onoff_fn)A(tuya_ipc_start_storage);
static rec_onoff_fn tuya_stop_storage  = (rec_onoff_fn)A(tuya_ipc_stop_storage);

/* Native software-luminance day/night (ps_mode=1, same as original FW). Dynsym addrs. */
static int (*native_is_night)(void) = (int(*)(void))A(ht_night_mode_check_is_night); /* ht_night_mode_check_is_night */
static int (*native_cur_lumi)(void) = (int(*)(void))A(ak_vpss_get_cur_lumi); /* ak_vpss_get_cur_lumi */
/* Native image/codec setters by absolute address (anyka_ipc 6fe2b740). The weak
   externs stay NULL under LD_PRELOAD, so call the real functions directly. These are
   ht_video_codec_* (same family as snap_picture) -> callable from the hook thread. */
typedef int (*img_fn)(int);
static img_fn vc_flip    = (img_fn)A(ht_video_codec_set_flip);  /* ht_video_codec_set_flip */
static img_fn vc_mirror  = (img_fn)A(ht_video_codec_set_mirror);  /* ht_video_codec_set_mirror */
static img_fn vc_bright  = (img_fn)A(ht_video_codec_set_brightness);  /* ht_video_codec_set_brightness */
static img_fn vc_contr   = (img_fn)A(ht_video_codec_set_contrast);  /* ht_video_codec_set_contrast */
static img_fn vc_sharp   = (img_fn)A(ht_video_codec_set_sharp);  /* ht_video_codec_set_sharp */
static img_fn ipc_flip   = (img_fn)A(IPC_APP_set_flip_onoff);  /* IPC_APP_set_flip_onoff */
static img_fn ipc_wdr    = (img_fn)A(IPC_APP_set_wdr_onoff);  /* IPC_APP_set_wdr_onoff */
static int g_want_flip = 0, g_want_mirror = 0;
static void apply_orientation(void);
static img_fn vc_flipmir1 = (img_fn)A(ht_video_codec_set_flip_and_mirror);  /* ht_video_codec_set_flip_and_mirror: ONE arg (0=none, 1=both=180) */
static int g_cur_flip = 0, g_cur_mirror = 0;
/* Canonical orientation apply - mirrors native ht_sw_param_set_flip_mirror(0xe0f18)
   selection (minus the PTZ update). The combined setter takes ONE arg, so flip-only
   and mirror-only MUST use the dedicated setters; set_flip_and_mirror is only for
   both-on (180) or both-off. Passing (flip,mirror) to it was the bug that made
   mirror a no-op and flip behave like 180. */
/* Orientation through the native setters, which exist with the same one-argument form in
   6.2802.61.133 and 6.2802.78.158. Each one sets the whole orientation (effect type 8 bitmask,
   corrected for an inverted sensor), so pick the one that matches: none / flip / mirror / both.
   Do not call ht_video_codec_set_effect directly: 61.133 has set_effect(type, value), 78.158
   set_effect(channel, type, value) for every video channel. Calling it the old way on 78.158
   did nothing, so flip and mirror were broken from 8799ece on. */
static void apply_fm(int flip, int mirror) {
    if (flip && mirror)  vc_flipmir1(1);
    else if (flip)       vc_flip(1);
    else if (mirror)     vc_mirror(1);
    else                 vc_flipmir1(0);
}
extern int IPC_APP_set_sleep_mode(int onoff) __attribute__((weak));
extern int IPC_APP_format_sd(void) __attribute__((weak));

/* Native 2-way-audio talk API (absolute addresses, ARM non-PIE, from .dynsym of
   anyka_ipc md5 6fe2b740). Used by the chime (below, all builds) and by the
   WebSocket talkback server and the RTSP backchannel. The runtime file-player
   ht_audio_codec_play_audio_file_v1 returns BUSY for user-triggered playback, so
   the chime goes through the talk/ADEC path instead (set_talk(1)+talk_open ->
   play_talk_data(G711) -> talk_close+set_talk(0)). */
static int (*ht_set_talk)(int)        = (int(*)(int))A(ht_media_service_set_talk);       /* ht_media_service_set_talk */
static int (*ht_talk_open)(void)      = (int(*)(void))A(ht_audio_codec_talk_open);      /* ht_audio_codec_talk_open  */
static int (*ht_talk_close)(void)     = (int(*)(void))A(ht_audio_codec_talk_close);      /* ht_audio_codec_talk_close */
static int (*ht_play_talk)(void*,int) = (int(*)(void*,int))A(ht_audio_codec_play_talk_data); /* ht_audio_codec_play_talk_data */
/* talk_open/set_talk do NOT open the ADEC decoder — the native talk setup
   (ht_audio_codec_init + start_encode(0/1) + start_decode(0/1)) does, keyed off the
   cloud-negotiated format. In decloud nobody runs it, so the decoder play_talk_data
   feeds (handle slot base+0x120 == start_decode(1)) is never opened -> garbage audio.
   We open it ourselves: codec_init (idempotent) then start_decode(1) before feeding. */
static int (*ht_codec_init)(void)     = (int(*)(void))A(ht_audio_codec_init);      /* ht_audio_codec_init */
static int (*ht_start_decode)(int)    = (int(*)(int))A(ht_audio_codec_start_decode);       /* ht_audio_codec_start_decode(chan): 8kHz/16/mono G711 */
static int (*ht_stop_decode)(int)     = (int(*)(int))A(ht_audio_codec_stop_decode);       /* ht_audio_codec_stop_decode(chan) */
static volatile int g_talk_busy  = 0; /* a talk device session (chime, WS or RTSP) owns AO/ADEC */
static volatile int g_chime_busy = 0; /* a chime is currently playing (de-dupes PING) */
static volatile int g_talk_vol   = 100; /* speaker volume (0..100) for talk+chime; set_talk sets only ~2, we override louder. SPKVOL <n> tunes it live */

/* IPC_APP_set functions taking string arguments */
extern int IPC_APP_set_night_vision_mode(const char *val) __attribute__((weak));
extern int IPC_APP_set_night_mode(const char *val) __attribute__((weak));
extern int IPC_APP_set_alarm_sensitivity(const char *val) __attribute__((weak));
extern int IPC_APP_set_basic_anti_flicker(const char *val) __attribute__((weak));

static pthread_mutex_t g_snap_mutex = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_boot_chime_done = 0;
static volatile int g_ircut_click_count = 0;
static volatile int g_allow_runtime_ircut = 0;
static volatile int g_ir_mode = 0; /* 0: Auto, 1: Day, 2: Night */
/* Frame-diff motion detection + motion-triggered recording state */
static volatile int g_md_on = 1;        /* motion detection enabled */
static volatile int g_md_sens = 3;      /* 0..4 (higher = more sensitive) */
static volatile int g_rec_on = 0;       /* record_switch */
static volatile int g_rec_mode = 0;     /* 0 = event(motion), 1 = continuous */
static volatile int g_rec_gate = 0;     /* 1 = motion-gate the native recorder (stop continuous, record on motion) */
static volatile int g_hook_recording = 0;
static volatile int g_current_is_night = 0;
static volatile int g_ir_mute_frames = 0; /* skip MD for N frames after IR day/night switch */

static void log_hook(const char *msg) {
    int fd = open("/tmp/snap_hook.log", O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd >= 0) {
        write(fd, "[hook] ", 7);
        write(fd, msg, strlen(msg));
        write(fd, "\n", 1);
        close(fd);
    }
}

/* Helper to write directly to sysfs gpio */
static int write_sysfs_gpio(int gpio, int val) {
    char path[64];
    snprintf(path, sizeof(path), "/sys/class/gpio/gpio%d/value", gpio);
    int fd = open(path, O_WRONLY);
    if (fd < 0) {
        int efd = open("/sys/class/gpio/export", O_WRONLY);
        if (efd >= 0) {
            char gbuf[16];
            snprintf(gbuf, sizeof(gbuf), "%d", gpio);
            write(efd, gbuf, strlen(gbuf));
            close(efd);
        }
        snprintf(path, sizeof(path), "/sys/class/gpio/gpio%d/direction", gpio);
        int dfd = open(path, O_WRONLY);
        if (dfd >= 0) {
            write(dfd, "out", 3);
            close(dfd);
        }
        snprintf(path, sizeof(path), "/sys/class/gpio/gpio%d/value", gpio);
        fd = open(path, O_WRONLY);
    }
    if (fd >= 0) {
        write(fd, val ? "1" : "0", 1);
        close(fd);
        return 0;
    }
    return -1;
}

/* Enable hardware audio amplifier chip on GPIO 69 */
static void enable_speaker_hw(void) {
    write_sysfs_gpio(69, 1);
}

/* Helper to switch physical Day / Night filter and IR LED */
static void apply_ir_hardware(int is_night) {
    g_current_is_night = is_night;
    g_ir_mute_frames = 5; /* IR-cut flips the whole frame -> dont let it look like motion */
    if (is_night) {
        /* Night: GPIO 65 pulse (Night coil), GPIO 70 = 1 (IR LEDs ON) */
        write_sysfs_gpio(66, 0);
        write_sysfs_gpio(65, 1);
        usleep(80000);
        write_sysfs_gpio(65, 0);
        write_sysfs_gpio(70, 1);
        log_hook("applied NIGHT mode (IR Cut OFF, IR LED ON)");
    } else {
        /* Day: GPIO 66 pulse (Day coil), GPIO 70 = 0 (IR LEDs OFF) */
        write_sysfs_gpio(65, 0);
        write_sysfs_gpio(66, 1);
        usleep(80000);
        write_sysfs_gpio(66, 0);
        write_sysfs_gpio(70, 0);
        log_hook("applied DAY mode (IR Cut ON, IR LED OFF)");
    }
    apply_orientation(); /* ISP switch resets flip -> re-apply */
}

/* Read ADC photoresistor value */
static int read_light_adc(void) {
    int val = 1800;
    FILE *f = fopen("/sys/bus/iio/devices/iio:device0/in_voltage0_raw", "r");
    if (f) {
        fscanf(f, "%d", &val);
        fclose(f);
    }
    return val;
}

/* Strict 2-click filter for IR-Cut Solenoid (GPIO 65 and 66 only) */
static int my_ht_gpio_write(int gpio, int val) {
    /* ONLY intercept IR-cut solenoid coils (GPIO 65 and 66) */
    if (gpio != 65 && gpio != 66) {
        return write_sysfs_gpio(gpio, val);
    }

    static int last_val_65 = 0;
    static int last_val_66 = 0;

    int is_rising = 0;
    if (gpio == 65 && val == 1 && last_val_65 == 0) is_rising = 1;
    if (gpio == 66 && val == 1 && last_val_66 == 0) is_rising = 1;
    if (gpio == 65) last_val_65 = val;
    if (gpio == 66) last_val_66 = val;

    if (is_rising) {
        g_ircut_click_count++;
        char lbuf[96];
        snprintf(lbuf, sizeof(lbuf), "IR-Cut pulse #%d on GPIO %d (val=%d)", g_ircut_click_count, gpio, val);
        log_hook(lbuf);

        if (g_ircut_click_count == 2) {
            int fd = open("/tmp/camera_calibrated", O_WRONLY | O_CREAT | O_TRUNC, 0666);
            if (fd >= 0) close(fd);
            log_hook("camera sensor calibrated (cvak-cvak completed)");
        }
    }

    /* Clicks 1 and 2 are factory calibration pulses -> ALLOW (cvak-cvak) */
    if (g_ircut_click_count <= 2) {
        return write_sysfs_gpio(gpio, val);
    }

    /* Pulse 3+ during boot settling period is dropped completely */
    if (!g_allow_runtime_ircut) {
        if (is_rising) {
            log_hook("SUPPRESSED 3rd click during boot settling window!");
        }
        return 0;
    }

    /* After boot settling period (16s) or manual trigger, allow normal operation */
    return write_sysfs_gpio(gpio, val);
}

static void install_gpio_hook(void) {
    long pagesize = sysconf(_SC_PAGESIZE);
    if (pagesize <= 0) pagesize = 4096;
    void *page = (void *)((uintptr_t)A(ht_gpio_write) & ~(pagesize - 1));
    if (mprotect(page, pagesize, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        log_hook("mprotect failed on 0xa2ef0");
        return;
    }
    volatile uint32_t *target = (volatile uint32_t *)A(ht_gpio_write);
    target[0] = 0xe51ff004; // ldr pc, [pc, #-4]
    target[1] = (uint32_t)my_ht_gpio_write;
    __builtin___clear_cache((char *)A(ht_gpio_write), (char *)A(ht_gpio_write) + 8);
    log_hook("ht_gpio_write hook installed at 0xa2ef0 (strictly 2 clicks)");
}

/* Motion Alarm Hooks: intercepts IPC_APP_set_motion_status and Tuya alarm */
static volatile uint32_t orig_motion_code[2];
static volatile uint32_t orig_notify_code[2];

static void trigger_motion_flag(const char *source) {
    (void)source;
    /* NO time() here: time(NULL) hangs this thread (like motion_record_kick). The badge
       file /tmp/motion_active is rewritten each motion; its MTIME is the last-motion time
       (read by /api/status). Counter-based debounce for the log only. */
    int fd = open("/tmp/motion_active", O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd >= 0) { write(fd, "1\n", 2); close(fd); }
    { static int _c = 0; if ((_c++ % 4) == 0) log_hook("motion detected (frame-diff badge)"); }
}

static int my_IPC_APP_set_motion_status(int status) {
    if (status != 0) {
        trigger_motion_flag("IPC_APP_set_motion_status");
    }

    volatile uint32_t *target = (volatile uint32_t *)A(IPC_APP_set_motion_status);
    target[0] = orig_motion_code[0];
    target[1] = orig_motion_code[1];
    __builtin___clear_cache((char *)A(IPC_APP_set_motion_status), (char *)A(IPC_APP_set_motion_status) + 8);

    int res = ((int (*)(int))A(IPC_APP_set_motion_status))(status);

    target[0] = 0xe51ff004;
    target[1] = (uint32_t)my_IPC_APP_set_motion_status;
    __builtin___clear_cache((char *)A(IPC_APP_set_motion_status), (char *)A(IPC_APP_set_motion_status) + 8);

    return res;
}

static int my_tuya_ipc_notify_alarm(void *snap, const char *type, int len, const char *secret) {
    trigger_motion_flag("tuya_ipc_notify_alarm");
    /* which kind of alarm? The vendor's person detection reports through here, too */
    { char b[96]; snprintf(b, sizeof(b), "vendor alarm, type %.40s", type ? type : "(none)"); log_hook(b); }

    volatile uint32_t *target = (volatile uint32_t *)A(tuya_ipc_notify_alarm);
    target[0] = orig_notify_code[0];
    target[1] = orig_notify_code[1];
    __builtin___clear_cache((char *)A(tuya_ipc_notify_alarm), (char *)A(tuya_ipc_notify_alarm) + 8);

    int res = ((int (*)(void*, const char*, int, const char*))A(tuya_ipc_notify_alarm))(snap, type, len, secret);

    target[0] = 0xe51ff004;
    target[1] = (uint32_t)my_tuya_ipc_notify_alarm;
    __builtin___clear_cache((char *)A(tuya_ipc_notify_alarm), (char *)A(tuya_ipc_notify_alarm) + 8);

    return res;
}

static void install_alarm_hook(void) {
    long pagesize = sysconf(_SC_PAGESIZE);
    if (pagesize <= 0) pagesize = 4096;

    /* 1. Hook IPC_APP_set_motion_status at 0x0010a0fc */
    void *page0 = (void *)((uintptr_t)A(IPC_APP_set_motion_status) & ~(pagesize - 1));
    if (mprotect(page0, pagesize, PROT_READ | PROT_WRITE | PROT_EXEC) == 0) {
        volatile uint32_t *target0 = (volatile uint32_t *)A(IPC_APP_set_motion_status);
        orig_motion_code[0] = target0[0];
        orig_motion_code[1] = target0[1];
        target0[0] = 0xe51ff004;
        target0[1] = (uint32_t)my_IPC_APP_set_motion_status;
        __builtin___clear_cache((char *)A(IPC_APP_set_motion_status), (char *)A(IPC_APP_set_motion_status) + 8);
        log_hook("IPC_APP_set_motion_status hook installed at 0x0010a0fc");
    }

    /* 2. Hook tuya_ipc_notify_alarm at 0x00275308 */
    void *page1 = (void *)((uintptr_t)A(tuya_ipc_notify_alarm) & ~(pagesize - 1));
    if (mprotect(page1, pagesize, PROT_READ | PROT_WRITE | PROT_EXEC) == 0) {
        volatile uint32_t *target1 = (volatile uint32_t *)A(tuya_ipc_notify_alarm);
        orig_notify_code[0] = target1[0];
        orig_notify_code[1] = target1[1];
        target1[0] = 0xe51ff004;
        target1[1] = (uint32_t)my_tuya_ipc_notify_alarm;
        __builtin___clear_cache((char *)A(tuya_ipc_notify_alarm), (char *)A(tuya_ipc_notify_alarm) + 8);
        log_hook("tuya_ipc_notify_alarm hook installed at 0x00275308");
    }
}

/* Vendor bug: ht_msg_service_th (every 3 s) stops a video encoder after 3 ticks without a
   frame and then "restarts" it, but stop_encode does not clear the active-stream index, so
   start_encode returns early and the encoder stays dead for good. rtsp_do_event only runs
   when a frame arrives, so :554 then listens but never answers. Reproduced on cam2
   2026-12-03. Skip the stop: turn both "fail <= 2 -> skip" branches into always-skip. */
static void install_venc_guard(void) {
    static const struct { uint32_t addr, was, now; } p[2] = {
        { A(ht_msg_service_th) + 0x17c, 0xda000008, 0xea000008 },   /* ch0: ble cdf54 -> b cdf54 */
        { A(ht_msg_service_th) + 0x1ac, 0xda00000a, 0xea00000a },   /* ch1: ble cdf8c -> b cdf8c */
    };
    long pagesize = sysconf(_SC_PAGESIZE);
    if (pagesize <= 0) pagesize = 4096;
    void *page = (void *)((uintptr_t)p[0].addr & ~(pagesize - 1));
    if (*(volatile uint32_t *)(uintptr_t)p[0].addr != p[0].was ||
        *(volatile uint32_t *)(uintptr_t)p[1].addr != p[1].was) {
        log_hook("venc guard: unexpected code, NOT patched");
        return;
    }
    if (mprotect(page, pagesize, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        log_hook("venc guard: mprotect failed");
        return;
    }
    for (int i = 0; i < 2; i++) {
        *(volatile uint32_t *)(uintptr_t)p[i].addr = p[i].now;
        __builtin___clear_cache((char *)(uintptr_t)p[i].addr, (char *)(uintptr_t)p[i].addr + 4);
    }
    log_hook("venc guard: encoder self-stop disabled");
}

/* The vendor factory mode (it gives us RTSP, see the port 8090 note) also starts telnet whenever
   anyka starts: ht_factory_test_enter hands "killall -9 telnetd" and then "telnetd" to
   SystemCall_msg, which has the vendor cmdserver run them. Telnet is switched by services.sh
   (TELNET_ENABLE, off by default), so those two SystemCall_msg calls become "mov r0, #0".
   Found by content, not by fixed offsets: a "ldr rX,[pc,#x]; add rX,pc,rX" that points at exactly
   one of the two commands, then the next bl to SystemCall_msg within 24 instructions. Anything
   unexpected is left alone and logged. */
static uint32_t arm_bl_target(uint32_t at, uint32_t w) {
    int32_t off = (int32_t)(w << 8) >> 6;                    /* imm24, sign-extended, * 4 */
    return at + 8 + off;
}
static void install_telnet_guard(void) {
    uint32_t fn = A(ht_factory_test_enter), sc = A(SystemCall_msg);
    long pagesize = sysconf(_SC_PAGESIZE);
    if (pagesize <= 0) pagesize = 4096;
    int done = 0;
    for (uint32_t a = fn; a < fn + 0x800 && done < 2; a += 4) {
        uint32_t ldr = *(volatile uint32_t *)(uintptr_t)a, add = *(volatile uint32_t *)(uintptr_t)(a + 4);
        if ((ldr & 0xffff0000) != 0xe59f0000) continue;      /* ldr rX, [pc, #+imm] */
        uint32_t rd = (ldr >> 12) & 15;
        if (add != (0xe08f0000 | (rd << 12) | rd)) continue; /* add rX, pc, rX */
        uint32_t lit = *(volatile uint32_t *)(uintptr_t)(a + 8 + (ldr & 0xfff));
        uint32_t str = lit + a + 12;
        if (str < 0x80000 || str > 0x800000) continue;
        const char *cmd = (const char *)(uintptr_t)str;
        if (strncmp(cmd, "killall -9 telnetd", 19) != 0 && strncmp(cmd, "telnetd", 8) != 0) continue;
        for (uint32_t b = a + 8; b < a + 8 + 24 * 4; b += 4) {
            uint32_t w = *(volatile uint32_t *)(uintptr_t)b;
            if ((w & 0xff000000) != 0xeb000000 || arm_bl_target(b, w) != sc) continue;
            void *page = (void *)((uintptr_t)b & ~(pagesize - 1));
            if (mprotect(page, pagesize, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) { log_hook("telnet guard: mprotect failed"); return; }
            *(volatile uint32_t *)(uintptr_t)b = 0xe3a00000;  /* mov r0, #0 */
            __builtin___clear_cache((char *)(uintptr_t)b, (char *)(uintptr_t)(b + 4));
            done++;
            break;
        }
    }
    log_hook(done == 2 ? "telnet guard: vendor telnetd start disabled"
                       : "telnet guard: unexpected code, NOT (fully) patched");
}

/* Vendor bug, fixed in 6.2802.78.158: ht_video_codec_snap_picture opens a JPEG encoder in the
   kernel for every single snapshot and closes it again. We take one every 1.2 s. The encoder driver
   hangs now and then (seen after 10 to 52 hours), once caught right after such an opening: the JPEG
   never got finished and video stopped too. Not proven that the opening itself is at fault. Do what
   the newer version does: open once, keep it. The close is removed at its call, the open is
   answered from here. */
typedef int (*venc_open_ex_fn)(void *param, void *rc, int *handle);
typedef int (*venc_close_fn)(int handle);
#define venc_open_ex ((venc_open_ex_fn)A(ak_venc_open_ex))
#define venc_close   ((venc_close_fn)A(ak_venc_close))
#define SNAP_SIZE 0x64c                       /* of ht_video_codec_snap_picture in 6.2802.61.133 */
static int g_jpeg_handle = -1;                /* both only under g_snap_mutex */
static void *g_jpeg_param;

static int my_venc_open(void *param, int *handle) {
    uintptr_t from = (uintptr_t)__builtin_return_address(0) - A(ht_video_codec_snap_picture);
    if (from >= SNAP_SIZE) return venc_open_ex(param, NULL, handle);      /* the video encoders */
    if (g_jpeg_handle != -1 && param == g_jpeg_param) { *handle = g_jpeg_handle; return 0; }
    if (g_jpeg_handle != -1) { venc_close(g_jpeg_handle); g_jpeg_handle = -1; }
    int r = venc_open_ex(param, NULL, handle);
    if (r == 0) { g_jpeg_handle = *handle; g_jpeg_param = param; log_hook("jpeg encoder opened, stays open"); }
    return r;
}

/* after every snapshot: several failures in a row, then start with a fresh encoder */
static void jpeg_result(int ok) {
    static int bad;
    if (ok) { bad = 0; return; }
    if (++bad < 5 || g_jpeg_handle == -1) return;
    log_hook("jpeg encoder: 5 snapshots failed, reopening it");
    venc_close(g_jpeg_handle); g_jpeg_handle = -1; bad = 0;
}

/* Picture quality of the main stream, VIDEO_QUALITY in cam.conf (WebUI: Camera, Picture).
   ak_venc_set_qp() changes the running encoder: no restart, viewers notice nothing. A higher minqp
   means less detail and smaller frames.
     smooth 36, balanced 32 (as baked), detail 28
     auto (default)  the RTSP front below counts, for each viewer, how many frames find more than
                     QA_LATE_MS of picture still waiting to go out. Often: less detail. Hardly ever
                     for a while: a bit more detail. The best viewer counts, so one viewer with a bad
                     connection of its own does not spoil the picture for the others.
   WiFi signal alone is no measure: a noisy dark room at -51 dBm needed smaller frames than a bright
   one at -50 dBm. */
#define QA_LATE_MS  250
#define QA_MIN      28
#define QA_MAX      40
#define QA_MAXQP    43                        /* as in _ht_hw_settings.ini */
#define QA_VIEWERS  8
#define QA_STATE    "/tmp/video_quality"      /* "<mode> <minqp> <late %> <viewers>", read by camweb */
typedef int (*venc_get_attr_fn)(int handle, void *attr);
typedef int (*venc_set_qp_fn)(int handle, int minqp, int maxqp);
static struct qview { volatile int used, settled; volatile unsigned frames, late; } g_qview[QA_VIEWERS];
static pthread_mutex_t g_qview_mutex = PTHREAD_MUTEX_INITIALIZER;

static struct qview *qview_get(void) {
    struct qview *v = NULL;
    pthread_mutex_lock(&g_qview_mutex);
    for (int i = 0; i < QA_VIEWERS && !v; i++) if (!g_qview[i].used) { v = &g_qview[i]; v->frames = v->late = 0; v->settled = 0; v->used = 1; }
    pthread_mutex_unlock(&g_qview_mutex);
    return v;                                 /* NULL: not counted, still served */
}

/* handle of the running 1920 wide video encoder and its minqp, -1 if there is none yet */
static int venc_main(int *minqp) {
    for (int h = 0; h < 8; h++) {
        uint32_t a[32]; memset(a, 0, sizeof(a));          /* the vendor fills 64 bytes */
        if (h == g_jpeg_handle || ((venc_get_attr_fn)A(ak_venc_get_attr))(h, a) != 0) continue;
        int qp = a[5] >> 16;
        if ((a[0] & 0xffff) == 1920 && (a[1] & 0xffff) <= 30 && qp >= 10 && qp <= 51 && a[6] == QA_MAXQP) { *minqp = qp; return h; }
    }
    return -1;
}

static int quality_mode(void) {               /* minqp of a fixed quality, 0 = auto */
    char line[256]; int m = 0;
    FILE *f = fopen("/etc/config/cam.conf", "r");
    if (!f) return 0;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "VIDEO_QUALITY=", 14) != 0) continue;
        m = strstr(line, "smooth") ? 36 : strstr(line, "balanced") ? 32 : strstr(line, "detail") ? 28 : 0;
    }
    fclose(f);
    return m;
}

static void *quality_worker(void *arg) {
    (void)arg;
    int h = -1, baked = 0, qp = 0, set = 0, mode = -1, good = 0, hold = 4, tick = 0, wentdown = 0, idle = 0;
    while (h < 0) { sleep(3); h = venc_main(&baked); }
    qp = set = baked;
    {   /* the camera app was restarted: go on where auto was */
        char m[16] = ""; int q = 0; FILE *f = fopen(QA_STATE, "r");
        if (f) { if (fscanf(f, "%15s %d", m, &q) == 2 && !strcmp(m, "auto") && q >= QA_MIN && q <= QA_MAX) qp = q; fclose(f); }
    }
    for (;; sleep(5)) {
        int late = -1, viewers = 0, m = quality_mode();
        if (m != mode) { mode = m; good = 0; hold = 4; tick = 0; for (int i = 0; i < QA_VIEWERS; i++) g_qview[i].frames = g_qview[i].late = 0; }
        else tick++;
        int window = tick && tick % 3 == 0;                /* every 15 s */
        if (window) {
            for (int i = 0; i < QA_VIEWERS; i++) {
                if (!g_qview[i].used) continue;
                unsigned fr = g_qview[i].frames, la = g_qview[i].late;
                g_qview[i].frames = g_qview[i].late = 0; viewers++;
                if (!g_qview[i].settled) { g_qview[i].settled = 1; continue; }   /* the start is always a burst */
                if (fr >= 60 && (late < 0 || (int)(la * 100 / fr) < late)) late = la * 100 / fr;
            }
            if (!mode && late >= 8) {
                if (wentdown && hold < 60) hold *= 2;      /* the last step to more detail was too much: wait longer */
                wentdown = 0; good = 0; if (qp < QA_MAX) qp += 2;
            } else if (!mode && late >= 0 && late <= 2) {
                if (++good >= hold && qp > QA_MIN) { qp--; good = 0; if (wentdown && hold > 4) hold /= 2; wentdown = 1; }
            }
            if (qp > QA_MAX) qp = QA_MAX;
            idle = viewers ? 0 : idle + 1;                 /* nobody watches: back to medium, also for the SD card */
            if (!mode && idle >= 4 && qp != baked) { qp += qp > baked ? -1 : 1; good = 0; hold = 4; wentdown = 0; }
        }
        int want = mode ? mode : qp;
        /* now and then also unchanged, in case the vendor opened the encoder again */
        if (want != set || tick % 60 == 59) {
            int b, was = set;
            if (tick % 60 == 59 && (b = venc_main(&baked)) >= 0) h = b;
            if (((venc_set_qp_fn)A(ak_venc_set_qp))(h, want, QA_MAXQP) == 0) {
                set = want;
                static int logs;
                if (was != want && logs < 60) { char l[96]; logs++; snprintf(l, sizeof(l), "quality: %s, minqp %d -> %d (%d %% late)", mode ? "fixed" : "auto", was, want, late); log_hook(l); }
            }
        }
        if (window || want != baked || tick == 0) {
            FILE *f = fopen(QA_STATE ".new", "w");
            if (f) { fprintf(f, "%s %d %d %d\n", mode ? "fixed" : "auto", set, late, viewers); fclose(f); rename(QA_STATE ".new", QA_STATE); }
        }
    }
    return NULL;
}

static int patch_code(uintptr_t addr, const uint32_t *code, int words) {
    long ps = sysconf(_SC_PAGESIZE); if (ps <= 0) ps = 4096;
    uintptr_t first = addr & ~(uintptr_t)(ps - 1), last = (addr + words * 4 - 1) & ~(uintptr_t)(ps - 1);
    if (mprotect((void *)first, last - first + ps, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) return -1;
    for (int i = 0; i < words; i++) ((volatile uint32_t *)addr)[i] = code[i];
    __builtin___clear_cache((char *)addr, (char *)addr + words * 4);
    return 0;
}

static void install_jpeg_keep(void) {
    uintptr_t fn = A(ht_video_codec_snap_picture), call = 0, op = A(ak_venc_open);
    for (uintptr_t a = fn; a < fn + SNAP_SIZE; a += 4) {
        uint32_t w = *(volatile uint32_t *)a;                  /* bl <ak_venc_close> ? */
        if ((w >> 24) == 0xeb && a + 8 + (uintptr_t)((int32_t)(w << 8) >> 6) == A(ak_venc_close)) call = a;
    }
    if (!call) { log_hook("jpeg encoder: this vendor version keeps it open by itself"); return; }
    volatile uint32_t *o = (volatile uint32_t *)op;
    if (o[0] != 0xe1a02001 || o[1] != 0xe3a01000) { log_hook("jpeg encoder: unexpected code, NOT patched"); return; }
    uint32_t jump[2] = { 0xe51ff004, (uint32_t)my_venc_open }, none = 0xe3a00000;   /* mov r0, #0 */
    if (patch_code(op, jump, 2) == 0 && patch_code(call, &none, 1) == 0) log_hook("jpeg encoder: will be opened only once");
}

/* New RTSP viewer: a player can only start showing video at a keyframe, and the main stream
   makes one every 30 frames (2 s by day, 3 s at night). The native RTSP server reads client
   requests with recv() through the PLT, so this preloaded recv() sees them. On PLAY the vendor's
   own ht_video_codec_request_idr(0) asks the main encoder for a keyframe right away.
   LD_PRELOAD also loads this into processes started after anyka_ipc: there g_is_ipc stays 0 and
   recv() only passes the call on. */
#include <sys/syscall.h>
#include <netinet/in.h>
typedef int (*request_idr_fn)(int chn);
static volatile int g_is_ipc;

/* The decloud camera serves RTSP only because anyka runs the vendor factory test (the file
   /tmp/_ak39_factory.ini, baked). That same mode also opens an UNAUTHENTICATED command server on
   port 8090 that can play audio, drive the LEDs and even run commands and flash update.tar. We
   need the factory RTSP but not that server, and they share the mode, so instead of turning the
   mode off we bind port 8090 to localhost: the RTSP socket (another port) is untouched, the
   command server still works for a local tool but is unreachable from the network. bind() goes
   through the PLT, so this preloaded wrapper sees it. */

/* RTSP password gate. The native rtsp_demo has NO authentication (confirmed by RE: its message
   parser has no Authorization accessor and no 401 path). So we add one: when enabled, this bind
   wrapper moves the native RTSP listener to 127.0.0.1:RTSP_BACKEND (loopback only) and our own
   rtsp_auth_thread owns :554, challenging DESCRIBE/SETUP with HTTP Basic (same master password
   as the WebUI). Authed connections are spliced byte-for-byte to the backend, so RTSP-over-TCP
   (interleaved RTP) works unchanged for VLC/ffmpeg/go2rtc/Home Assistant. UDP transport is not
   proxied (backend would send RTP to loopback), so clients must use TCP transport. */
#define RTSP_FRONT_PORT   554
#define RTSP_BACKEND_PORT 8554
static volatile int g_rtsp_auth_on = 0;   /* set at init from /etc/config/rtsp_auth (default on) */

int bind(int fd, const struct sockaddr *addr, socklen_t len) {
    if (g_is_ipc && addr && len >= (socklen_t)sizeof(struct sockaddr_in) && addr->sa_family == AF_INET
        && ((const struct sockaddr_in *)addr)->sin_port == htons(8090)) {
        struct sockaddr_in local = *(const struct sockaddr_in *)addr;
        local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        static int logged;
        if (!logged) { logged = 1; log_hook("factory test server (port 8090): bound to localhost only"); }
        return syscall(SYS_bind, fd, &local, sizeof(local));
    }
    /* RTSP: move the native server to loopback:RTSP_BACKEND_PORT so our auth front can own :554. */
    if (g_is_ipc && g_rtsp_auth_on && addr && len >= (socklen_t)sizeof(struct sockaddr_in)
        && addr->sa_family == AF_INET
        && ((const struct sockaddr_in *)addr)->sin_port == htons(RTSP_FRONT_PORT)) {
        struct sockaddr_in local = *(const struct sockaddr_in *)addr;
        local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        local.sin_port = htons(RTSP_BACKEND_PORT);
        static int logged;
        if (!logged) { logged = 1; log_hook("RTSP: native server moved to 127.0.0.1:8554 (auth front owns :554)"); }
        return syscall(SYS_bind, fd, &local, sizeof(local));
    }
    return syscall(SYS_bind, fd, addr, len);
}

ssize_t recv(int fd, void *buf, size_t len, int flags) {
    ssize_t n = syscall(SYS_recvfrom, fd, buf, len, flags, NULL, NULL);
    if (g_is_ipc && n >= 5 && memcmp(buf, "PLAY ", 5) == 0) {
        static int logged;
        int r = ((request_idr_fn)A(ht_video_codec_request_idr))(0);
        if (logged < 20) {
            char m[64]; logged++;
            snprintf(m, sizeof(m), "RTSP PLAY: keyframe requested (%d)", r);
            log_hook(m);
        }
    }
    return n;
}

struct audio_play_task {
    char path[128];
};

static void *audio_play_worker(void *arg) {
    struct audio_play_task *t = (struct audio_play_task *)arg;
    if (!t) return NULL;

    enable_speaker_hw();
    char buf[160];
    snprintf(buf, sizeof(buf), "audio_worker playing: %s", t->path);
    log_hook(buf);

    if (ht_audio_codec_play_audio_file_v1) {
        int r = 1;
        for (int att = 0; att < 6 && r != 0; att++) {
            r = ht_audio_codec_play_audio_file_v1(t->path);
            if (r != 0) usleep(250000); /* audio busy at runtime - retry */
        }
        snprintf(buf, sizeof(buf), "play_v1 ret: %d", r);
        log_hook(buf);
    } else if (ht_audio_codec_play_audio_file) {
        int r = ht_audio_codec_play_audio_file(t->path);
        snprintf(buf, sizeof(buf), "play ret: %d", r);
        log_hook(buf);
    }

    /* Keep speaker amp enabled for 2.5 seconds while audio plays */
    for (int i = 0; i < 25; i++) {
        write_sysfs_gpio(69, 1);
        usleep(100000);
    }

    free(t);
    return NULL;
}

static void play_audio_file_async(const char *path) {
    struct audio_play_task *t = malloc(sizeof(struct audio_play_task));
    if (!t) return;
    strncpy(t->path, path, sizeof(t->path) - 1);
    t->path[sizeof(t->path) - 1] = 0;

    pthread_t tid;
    if (pthread_create(&tid, NULL, audio_play_worker, t) == 0) {
        pthread_detach(tid);
    } else {
        free(t);
    }
}

/* Play the embedded chime through the native TALK/ADEC path. The file-player
   (play_audio_file_v1) returns BUSY for runtime playback; the talk path is a
   separate entry into ADEC->AO that stays available. Feeds G711 in ~40 ms frames
   paced to realtime so the ADEC/AO queue does not overflow. Runs detached so the
   PING handler returns immediately. A-law by default (matches RTSP); `touch
   /tmp/chime_ulaw` switches to u-law live, no rebuild. */
static void *chime_worker(void *arg) {
    int times = (int)(intptr_t)arg; if (times < 1 || times > 5) times = 1;   /* DONE plays it 3x */
    if (__sync_lock_test_and_set(&g_chime_busy, 1)) return NULL; /* one chime at a time */

    /* u-law is the correct variant for the talk ADEC (confirmed on hardware);
       `touch /tmp/chime_alaw` forces A-law for debugging. */
    const unsigned char *data; int dlen;
    if (access("/tmp/chime_alaw", F_OK) == 0) { data = chime_g711a; dlen = chime_g711a_len; }
    else                                       { data = chime_g711u; dlen = chime_g711u_len; }

    enable_speaker_hw();

    int reopened = 0;
    if (!__sync_lock_test_and_set(&g_talk_busy, 1)) {   /* no live talkback session -> open talk ourselves */
        reopened = 1;
        if (ht_set_talk)  ht_set_talk(1);
        if (ht_codec_init) ht_codec_init();          /* idempotent; ensures talk codec global is set */
        int sd1 = ht_start_decode ? ht_start_decode(1) : -99; /* decoder play_talk_data feeds */
        int sd0 = ht_start_decode ? ht_start_decode(0) : -99; /* mirror native setup */
        char lb[64]; snprintf(lb,sizeof(lb),"CHIME: start_decode ret sd1=%d sd0=%d", sd1, sd0);
        log_hook(lb);
        if (ht_talk_open) ht_talk_open();
        if (ht_audio_codec_set_ao_volume) ht_audio_codec_set_ao_volume(g_talk_vol); /* louder than set_talk's default */
        usleep(120000);                 /* let AI/AO + ADEC settle before the first frame */
    }

    for (int t = 0; t < times; t++) {   /* all repeats in one talk session: no gaps, none dropped */
        if (t) usleep(350000);
        int off = 0;
        while (off < dlen) {
            int n = (dlen - off > 320) ? 320 : (dlen - off);
            if (ht_play_talk) ht_play_talk((void*)(data + off), n);
            off += n;
            usleep(40000);              /* 40 ms/frame -> realtime pacing */
        }
    }
    usleep(150000);                     /* drain the tail through AO */

    if (reopened) {
        if (ht_talk_close)  ht_talk_close();
        if (ht_stop_decode) { ht_stop_decode(1); ht_stop_decode(0); }
        if (ht_set_talk)    ht_set_talk(0);
        g_talk_busy = 0;
    }
    /* keep the speaker amp on a touch longer */
    for (int i = 0; i < 6; i++) { write_sysfs_gpio(69, 1); usleep(50000); }
    log_hook("CHIME: played via talk/ADEC path");
    g_chime_busy = 0;
    return NULL;
}

static void play_chime_n(int times) {
    pthread_t tid;
    if (pthread_create(&tid, NULL, chime_worker, (void *)(intptr_t)times) == 0) pthread_detach(tid);
}
static void play_chime(void) { play_chime_n(1); }

/* Take snapshot: writes atomically to /tmp/snapshot.jpg */
static int do_snapshot(void) {
    if (pthread_mutex_trylock(&g_snap_mutex) != 0) {
        return -2; /* busy */
    }

    int result = -1;
    char *snap_buf = malloc(131072);
    if (!snap_buf) {
        pthread_mutex_unlock(&g_snap_mutex);
        return -1;
    }

    int snap_len = 0;
    if (IPC_APP_get_snapshot) {
        IPC_APP_get_snapshot(snap_buf, &snap_len);
    } else if (ht_video_codec_snap_picture) {
        char *ibuf = NULL;
        int ilen = ht_video_codec_snap_picture(1, &ibuf);
        if (ilen > 0 && ibuf) {
            if (ilen <= 131072) {
                memcpy(snap_buf, ibuf, ilen);
                snap_len = ilen;
            }
            free(ibuf);
        }
    }

    if (snap_len > 1000 && (unsigned char)snap_buf[0] == 0xff && (unsigned char)snap_buf[1] == 0xd8) {
        int fd = open("/tmp/snapshot.jpg.tmp", O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd >= 0) {
            write(fd, snap_buf, snap_len);
            close(fd);
            rename("/tmp/snapshot.jpg.tmp", "/tmp/snapshot.jpg");
            result = snap_len;
        }
    }

    free(snap_buf);
    jpeg_result(snap_len > 1000);
    pthread_mutex_unlock(&g_snap_mutex);
    return result;
}

/* Background continuous snapshot updater: keeps /tmp/snapshot.jpg fresh in RAM */
/* Read md/record settings from the persisted ini so frame-diff respects WebUI toggles at boot */
static void read_sw_settings(void) {
    FILE *f = fopen("/etc/config/_ht_sw_settings.ini", "r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        int v;
        if (sscanf(line, " md_switch = %d", &v) == 1) g_md_on = v;
        else if (sscanf(line, " md_sensitivity = %d", &v) == 1) g_md_sens = v;
        else if (sscanf(line, " record_switch = %d", &v) == 1) g_rec_on = v;
        else if (sscanf(line, " record_mode = %d", &v) == 1) g_rec_mode = v;
    }
    fclose(f);
}

/* Motion-gate intent flag: /etc/config/rec_gate = "1" => stop native continuous and
   let frame-diff motion drive 60s bursts. Absent/0 => continuous (native-driven). */
static int read_rec_gate(void) {
    FILE *f = fopen("/etc/config/rec_gate", "r");
    if (!f) return 0;
    int v = 0; if (fscanf(f, "%d", &v) != 1) v = 0;
    fclose(f);
    return v;
}

/* Lightweight frame signature: 64 buckets of summed bytes over the JPEG payload */
static void frame_signature(const unsigned char *buf, int len, unsigned long sig[64]) {
    int i;
    for (i = 0; i < 64; i++) sig[i] = 0;
    if (len <= 0) return;
    int bucket_sz = len / 64; if (bucket_sz < 1) bucket_sz = 1;
    for (i = 0; i < len; i++) {
        int b = i / bucket_sz; if (b > 63) b = 63;
        sig[b] += buf[i];
    }
}

/* Start or extend a motion-triggered recording burst (60s from last motion) */
/* Motion-retention epoch log. RE conclusion (2026-11-26): the native record funcs
   (ht_record_alarm_start, set_sd_record_onoff) and tuya_ipc_start_storage CANNOT be
   driven from our hook pthread in decloud — they hang on the native record subsystem's
   mutex / chain to dead cloud storage. Native MD is dead too. So we do NOT touch the
   native recorder here. Instead the native CONTINUOUS recorder (record_mode=1) runs in
   its own thread, and on motion we append the epoch to /mnt/DCIM/.motion; a shell janitor
   (rec_janitor.sh) later deletes finalised segments that overlap no motion epoch, leaving
   only motion clips on the SD. This never blocks and never calls native record funcs. */
static int rec_armed(void) {
    FILE *f = fopen("/etc/config/rec_on", "r");
    if (!f) return 0;
    int v = 0; if (fscanf(f, "%d", &v) != 1) v = 0; fclose(f); return v ? 1 : 0;
}

static void motion_record_kick(void) {
    /* NO time() here: time(NULL) hangs this thread. Write a marker; its mtime is the
       motion timestamp, read by rec_daemon via stat. O_TRUNC so mtime = last motion. */
    int fd = open("/tmp/motion_event", O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd >= 0) { write(fd, "1\n", 2); close(fd); }
}

/* Motion-gated recording: the native recorder is initialised at boot (ini record_mode=1),
   so native_sd_record calls are safe. We stop the native's continuous recording here and
   let frame-diff motion drive 60s bursts. */
static void apply_record_state(void) {
    /* No native call at init (recorder may not be ready). Motion drives recording. */
    g_hook_recording = 0;
    log_hook("motion-gated recording armed (idle)");
}

static void *snapshot_worker(void *arg) {
    (void)arg;
    char *snap_buf = malloc(131072);
    if (!snap_buf) return NULL;

    /* Wait until camera sensor finishes calibration */
    while (!g_allow_runtime_ircut) {
        sleep(1);
    }

    log_hook("snapshot_worker background refresh started");

    while (1) {
        int snap_len = 0;
        if (pthread_mutex_trylock(&g_snap_mutex) == 0) {
            if (IPC_APP_get_snapshot) {
                IPC_APP_get_snapshot(snap_buf, &snap_len);
            } else if (ht_video_codec_snap_picture) {
                char *ibuf = NULL;
                int ilen = ht_video_codec_snap_picture(1, &ibuf);
                if (ilen > 0 && ibuf) {
                    if (ilen <= 131072) {
                        memcpy(snap_buf, ibuf, ilen);
                        snap_len = ilen;
                    }
                    free(ibuf);
                }
            }
            jpeg_result(snap_len > 1000);
            pthread_mutex_unlock(&g_snap_mutex);
        }

        if (snap_len > 1000 && (unsigned char)snap_buf[0] == 0xff && (unsigned char)snap_buf[1] == 0xd8) {
            int fd = open("/tmp/snapshot.jpg.tmp", O_WRONLY | O_CREAT | O_TRUNC, 0666);
            if (fd >= 0) {
                write(fd, snap_buf, snap_len);
                close(fd);
                rename("/tmp/snapshot.jpg.tmp", "/tmp/snapshot.jpg");
            }
        }
        usleep(800000); /* Refresh snapshot every 800ms */
    }

    free(snap_buf);
    return NULL;
}

/* Frame-diff motion detection in its OWN thread. It only reads the JPEG file that
   snapshot_worker writes, so it never touches anyka's capture pipeline. On motion it
   starts/extends a 60s SD recording burst. */
static void *motion_worker(void *arg) {
    (void)arg;
    while (!g_allow_runtime_ircut) sleep(1);
    sleep(3);
    read_sw_settings();
    g_rec_gate = read_rec_gate();
    g_hook_recording = 0;

    /* Recording intent (native record funcs can't be driven from our pthread in decloud):
       - OFF                : record_switch=0                      -> nothing
       - CONTINUOUS         : record_switch=1, rec_gate=0, mode=1  -> native records continuously, keep all
       - MOTION (retention) : record_switch=1, rec_gate=1, mode=1  -> native records continuously; hook logs
                              motion epochs to /mnt/DCIM/.motion; rec_janitor.sh deletes finalised segments
                              that overlap no motion epoch -> only motion clips remain. Hook never touches
                              the native recorder (no hang). */
    if (g_rec_on && g_rec_gate) {
        log_hook("recording mode: MOTION-RETENTION (continuous + motion-epoch log + janitor)");
    } else if (g_rec_on) {
        log_hook("recording mode: CONTINUOUS (native-driven, keep all)");
    } else {
        log_hook("recording OFF");
    }

    unsigned char *buf = malloc(131072);
    if (!buf) return NULL;
    unsigned long prev[64];
    int have = 0, warm = 4;
    log_hook("motion_worker (frame-diff MD) started");

    while (1) {
        usleep(1200000);

        /* validation: `touch /tmp/force_rec` simulates one motion event (no physical wave needed) */
        if (access("/tmp/force_rec", 0) == 0) {
            remove("/tmp/force_rec");
            if (rec_armed()) { log_hook("force_rec: simulating motion"); motion_record_kick(); }
        }


        if (!g_md_on && !rec_armed()) { have = 0; continue; }
        if (g_ir_mute_frames > 0) { g_ir_mute_frames--; have = 0; continue; } /* settle after IR switch */

        int fd = open("/tmp/snapshot.jpg", O_RDONLY);
        if (fd < 0) continue;
        int n = read(fd, (char *)buf, 131072);
        close(fd);
        if (n <= 1000 || buf[0] != 0xff || buf[1] != 0xd8) continue;

        unsigned long sig[64];
        frame_signature(buf, n, sig);
        if (have && warm <= 0) {
            unsigned long long diff = 0, total = 0;
            for (int i = 0; i < 64; i++) {
                unsigned long a = sig[i], b = prev[i];
                diff += (a > b) ? (a - b) : (b - a);
                total += b;
            }
            unsigned long score = total ? (unsigned long)((diff * 1000ULL) / total) : 0;
            static const unsigned long thr[5] = {42, 38, 34, 32, 30};
            int s = g_md_sens < 0 ? 0 : (g_md_sens > 4 ? 4 : g_md_sens);
            if ((g_md_on || rec_armed()) && score >= thr[s]) {
                char lb[64]; snprintf(lb, sizeof(lb), "motion detected score=%lu thr=%lu", score, thr[s]);
                log_hook(lb);
                char db[80]; snprintf(db, sizeof(db), "rec check: on=%d mode=%d hookrec=%d", g_rec_on, g_rec_mode, g_hook_recording); log_hook(db);
                trigger_motion_flag("frame-diff");
                if (rec_armed()) motion_record_kick();
            }
        }
        for (int i = 0; i < 64; i++) prev[i] = sig[i];
        have = 1;
        if (warm > 0) warm--;
    }
    free(buf);
    return NULL;
}

/* Settings that anyka_ipc does not know about. After every recording it writes its whole settings
   file again from memory, with the values from its own start, so changes made in the WebUI were
   lost with the next motion. camweb therefore keeps them in WEBUI_INI, which wins over the ini. */
#define SW_INI    "/etc/config/_ht_sw_settings.ini"
#define WEBUI_INI "/etc/config/webui_settings.ini"
struct saved { int flip, mirror, bright, contr, sharp, wdr, spk; };
static int read_saved(struct saved *r) {
    static const char *const files[2] = { SW_INI, WEBUI_INI };
    struct saved d = { 0, 0, -1, -1, -1, 0, -1 };
    int found = 0;
    *r = d;
    for (int i = 0; i < 2; i++) {
        FILE *f = fopen(files[i], "r");
        if (!f) continue;
        found = 1;
        char line[128]; int v;
        while (fgets(line, sizeof(line), f)) {
            if (sscanf(line, " flip = %d", &v)==1) r->flip=v;
            else if (sscanf(line, " mirror = %d", &v)==1) r->mirror=v;
            else if (sscanf(line, " brightness = %d", &v)==1) r->bright=v;
            else if (sscanf(line, " contrast = %d", &v)==1) r->contr=v;
            else if (sscanf(line, " sharp = %d", &v)==1) r->sharp=v;
            else if (sscanf(line, " wdr_switch = %d", &v)==1) r->wdr=v;
            else if (i == 1 && sscanf(line, " speak_vol = %d", &v)==1) r->spk=v;
        }
        fclose(f);
    }
    return found;
}

/* Re-apply saved image settings at boot: the native ignores the flip/mirror/etc. ini
   keys on startup, so the hook reads them and calls the native codec setters directly. */
static void apply_saved_image_settings(void) {
    struct saved r;
    if (!read_saved(&r)) return;
    g_want_flip = r.flip; g_want_mirror = r.mirror;
    apply_fm(r.flip, r.mirror);
    if (r.bright>=0) vc_bright(r.bright);
    if (r.contr>=0) vc_contr(r.contr);
    if (r.sharp>=0) vc_sharp(r.sharp);
    if (r.spk>=0 && r.spk<=100) g_talk_vol = r.spk;
    ipc_wdr(r.wdr);
    log_hook("applied saved image settings at boot (flip/mirror/bright/contrast/sharp/wdr)");
}

/* Read saved flip/mirror from the ini and apply just the orientation (cheap, idempotent). */
static void apply_orientation(void) {
    struct saved r;
    if (!read_saved(&r)) return;
    g_cur_flip = r.flip; g_cur_mirror = r.mirror;
    apply_fm(r.flip, r.mirror);
    static int logn = 0;
    if (logn < 4) { char b[48]; snprintf(b,sizeof(b),"orient apply flip=%d mirror=%d",r.flip,r.mirror); log_hook(b); logn++; }
}
/* The native video pipeline re-inits flip/mirror on boot and on ISP (day/night) switches,
   so re-apply orientation continuously; full image settings a few times after settle. */
static void *image_apply_worker(void *arg) {
    (void)arg;
    while (!g_allow_runtime_ircut) sleep(1);
    sleep(18); apply_saved_image_settings();
    sleep(18); apply_saved_image_settings();
    while (1) { sleep(5); apply_orientation(); }
    return NULL;
}

/* Boot worker: plays single sweet CINK on camera boot and enables runtime IR */
static void *boot_worker(void *arg) {
    (void)arg;
    enable_speaker_hw();

    /* Settling time: let audio DAC initialize (longer = cleaner first chime) */
    sleep(3);

    log_hook("playing single startup chime: CINK");
    enable_speaker_hw();
    if (ht_audio_codec_play_audio_file_v1) {
        ht_audio_codec_play_audio_file_v1("/usr/share/cink.mp3");
    } else if (ht_audio_codec_play_audio_file) {
        ht_audio_codec_play_audio_file("/usr/share/cink.mp3");
    }

    int fd = open("/tmp/boot_cink_done", O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd >= 0) close(fd);
    log_hook("boot chime (CINK) completed");

    /* Settling timer: allow normal IR mode switching after calibration */
    sleep(16);
    g_allow_runtime_ircut = 1;
    log_hook("runtime IR-cut switching enabled");

    /* Initial auto check via native luminance (ps_mode=1 like original FW) */
    { int isn = native_is_night ? native_is_night() : 0; apply_ir_hardware(isn == 1); }

    /* Generate first snapshot */
    do_snapshot();

    return NULL;
}

/* Play a double chime once WiFi (wlan0) obtains an IP address (once per boot) */
static void *wifi_chime_worker(void *arg) {
    (void)arg;
    sleep(5); /* let the audio DAC + boot chime settle */
    int waited = 0;
    while (waited < 240) {
        char ip[64]; ip[0] = 0;
        FILE *f = popen("ifconfig wlan0 2>/dev/null | grep -o 'inet addr:[0-9.]*' | cut -d: -f2", "r");
        if (f) { if (fgets(ip, sizeof(ip), f)) {} pclose(f); }
        if (ip[0] >= '0' && ip[0] <= '9') {
            sleep(1);
            play_audio_file_async("/usr/share/cink.mp3");
            log_hook("WiFi connected - single chime");
            return NULL;
        }
        sleep(2); waited += 2;
    }
    return NULL;
}

/* Background Night Vision Auto Worker */
static void *auto_night_worker(void *arg) {
    (void)arg;
    while (1) {
        sleep(3);
        if (!g_allow_runtime_ircut) continue;
        if (g_ir_mode == 0) { /* Auto: NATIVE software-luminance day/night (like original FW) */
            int isn = native_is_night ? native_is_night() : -1;
            if (isn == 1 && !g_current_is_night) {
                apply_ir_hardware(1); /* dark -> Night (IR ON) */
            } else if (isn == 0 && g_current_is_night) {
                apply_ir_hardware(0); /* bright -> Day (IR OFF) */
            }
        }
    }
    return NULL;
}

/* UNIX Socket IPC Listener on /tmp/snap.sock */
static void *snap_thread(void *arg) {
    (void)arg;
    int sfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sfd < 0) return NULL;

    struct sockaddr_un sun;
    memset(&sun, 0, sizeof(sun));
    sun.sun_family = AF_UNIX;
    strncpy(sun.sun_path, "/tmp/snap.sock", sizeof(sun.sun_path) - 1);
    unlink("/tmp/snap.sock");

    if (bind(sfd, (struct sockaddr *)&sun, sizeof(sun)) < 0) {
        close(sfd);
        return NULL;
    }
    chmod("/tmp/snap.sock", 0666);
    listen(sfd, 10);
    log_hook("snap_thread listening on /tmp/snap.sock (READY)");

    while (1) {
        int cfd = accept(sfd, NULL, NULL);
        if (cfd < 0) continue;

        struct timeval tv;
        tv.tv_sec = 2;
        tv.tv_usec = 0;
        setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        char buf[256] = {0};
        int n = read(cfd, buf, sizeof(buf) - 1);
        if (n <= 0) {
            close(cfd);
            continue;
        }
        buf[n] = 0;

        char *nl = strchr(buf, '\n');
        if (nl) *nl = 0;
        char *cr = strchr(buf, '\r');
        if (cr) *cr = 0;

        char *cmd = buf;
        while (*cmd == ' ' || *cmd == '\t') cmd++;

        if (strncmp(cmd, "PLAY ", 5) == 0) {
            play_audio_file_async(cmd + 5);
            send(cfd, "OK\n", 3, MSG_NOSIGNAL);
        } else if (strcmp(cmd, "DONE") == 0) {
            play_chime_n(3);   /* "finished": three chimes, e.g. at the end of the SD card installation */
            send(cfd, "OK\n", 3, MSG_NOSIGNAL);
        } else if (strcmp(cmd, "PING") == 0 || strcmp(cmd, "CHIME") == 0) {
            play_chime();   /* talk/ADEC path (file-player is BUSY at runtime) */
            send(cfd, "OK\n", 3, MSG_NOSIGNAL);
        } else if (strncmp(cmd, "SIREN ", 6) == 0) {
            if (IPC_APP_set_siren_onoff) IPC_APP_set_siren_onoff(atoi(cmd + 6));
            send(cfd, "OK\n", 3, MSG_NOSIGNAL);
        } else if (strncmp(cmd, "FLIP ", 5) == 0) {
            int v = atoi(cmd + 5);
            g_cur_flip = v; apply_fm(g_cur_flip, g_cur_mirror);
            send(cfd, "OK\n", 3, MSG_NOSIGNAL);
        } else if (strncmp(cmd, "MIRROR ", 7) == 0) {
            int v = atoi(cmd + 7);
            g_cur_mirror = v; apply_fm(g_cur_flip, g_cur_mirror);
            send(cfd, "OK\n", 3, MSG_NOSIGNAL);
        } else if (strncmp(cmd, "EFFECT ", 7) == 0) {
            /* DEBUG: orientation bitmask N=0..3 (bit0 flip, bit1 mirror), until the next re-apply */
            { int n = atoi(cmd + 7); apply_fm(n & 1, n & 2); }
            send(cfd, "OK\n", 3, MSG_NOSIGNAL);
        } else if (strncmp(cmd, "OSD ", 4) == 0) {
            if (IPC_APP_set_watermark_onoff) IPC_APP_set_watermark_onoff(atoi(cmd + 4));
            send(cfd, "OK\n", 3, MSG_NOSIGNAL);
        } else if (strncmp(cmd, "WDR ", 4) == 0) {
            ipc_wdr(atoi(cmd + 4));
            send(cfd, "OK\n", 3, MSG_NOSIGNAL);
        } else if (strncmp(cmd, "FREQ ", 5) == 0) {
            if (IPC_APP_set_basic_anti_flicker) IPC_APP_set_basic_anti_flicker(cmd + 5);
            send(cfd, "OK\n", 3, MSG_NOSIGNAL);
        } else if (strncmp(cmd, "BRIGHT ", 7) == 0) {
            int v = atoi(cmd + 7);
            vc_bright(v);
            send(cfd, "OK\n", 3, MSG_NOSIGNAL);
        } else if (strncmp(cmd, "CONTRAST ", 9) == 0) {
            int v = atoi(cmd + 9);
            vc_contr(v);
            send(cfd, "OK\n", 3, MSG_NOSIGNAL);
        } else if (strncmp(cmd, "SHARP ", 6) == 0) {
            int v = atoi(cmd + 6);
            vc_sharp(v);
            send(cfd, "OK\n", 3, MSG_NOSIGNAL);
        } else if (strncmp(cmd, "MICVOL ", 7) == 0) {
            if (ht_audio_codec_set_ai_volume) ht_audio_codec_set_ai_volume(atoi(cmd + 7));
            send(cfd, "OK\n", 3, MSG_NOSIGNAL);
        } else if (strncmp(cmd, "SPKVOL ", 7) == 0) {
            g_talk_vol = atoi(cmd + 7);                 /* persists into next talk/chime open */
            if (ht_audio_codec_set_ao_volume) ht_audio_codec_set_ao_volume(g_talk_vol);
            send(cfd, "OK\n", 3, MSG_NOSIGNAL);
        } else if (strncmp(cmd, "VISION ", 7) == 0) {
            g_allow_runtime_ircut = 1;
            if (IPC_APP_set_night_vision_mode) IPC_APP_set_night_vision_mode(cmd + 7);
            send(cfd, "OK\n", 3, MSG_NOSIGNAL);
        } else if (strncmp(cmd, "IR ", 3) == 0) {
            g_allow_runtime_ircut = 1;
            int mode = atoi(cmd + 3);
            g_ir_mode = mode;
            if (IPC_APP_set_night_mode) IPC_APP_set_night_mode(cmd + 3);
            if (mode == 0) { /* Auto via native luminance (original FW method) */
                int isn = native_is_night ? native_is_night() : 0;
                apply_ir_hardware(isn == 1);
            } else if (mode == 1) { /* Force Day */
                apply_ir_hardware(0);
            } else if (mode == 2) { /* Force Night */
                apply_ir_hardware(1);
            }
            send(cfd, "OK\n", 3, MSG_NOSIGNAL);
        } else if (strncmp(cmd, "SLEEP ", 6) == 0) {
            if (IPC_APP_set_sleep_mode) IPC_APP_set_sleep_mode(atoi(cmd + 6));
            send(cfd, "OK\n", 3, MSG_NOSIGNAL);
        } else if (strncmp(cmd, "LED ", 4) == 0 || strncmp(cmd, "LIGHT ", 6) == 0) {
            int v = (strncmp(cmd, "LIGHT", 5) == 0) ? atoi(cmd + 6) : atoi(cmd + 4);
            if (IPC_APP_set_light_onoff) IPC_APP_set_light_onoff(v);
            char lcmd[64];
            snprintf(lcmd, sizeof(lcmd), "sh /usr/sbin/state_led.sh %s", v ? "on" : "off");
            system(lcmd);
            send(cfd, "OK\n", 3, MSG_NOSIGNAL);
        } else if (strncmp(cmd, "MD ", 3) == 0) {
            g_md_on = atoi(cmd + 3);
            if (IPC_APP_set_alarm_function_onoff) IPC_APP_set_alarm_function_onoff(g_md_on);
            send(cfd, "OK\n", 3, MSG_NOSIGNAL);
        } else if (strncmp(cmd, "MDSENS ", 7) == 0) {
            g_md_sens = atoi(cmd + 7);
            if (IPC_APP_set_alarm_sensitivity) IPC_APP_set_alarm_sensitivity(cmd + 7);
            send(cfd, "OK\n", 3, MSG_NOSIGNAL);
        } else if (strncmp(cmd, "HUMAN ", 6) == 0) {
            if (IPC_APP_set_human_filter) IPC_APP_set_human_filter(atoi(cmd + 6));
            send(cfd, "OK\n", 3, MSG_NOSIGNAL);
        } else if (strncmp(cmd, "SOUND ", 6) == 0) {
            if (IPC_APP_set_sound_detect_onoff) IPC_APP_set_sound_detect_onoff(atoi(cmd + 6));
            send(cfd, "OK\n", 3, MSG_NOSIGNAL);
        } else if (strncmp(cmd, "RECORD ", 7) == 0) {
            int on = atoi(cmd + 7);
            if (on) { native_sd_recmode(1); native_sd_record(1); log_hook("REC: native start (snap_thread)"); }
            else    { native_sd_record(0); log_hook("REC: native stop (snap_thread)"); }
            send(cfd, "OK\n", 3, MSG_NOSIGNAL);
        } else if (strncmp(cmd, "RECMODE ", 8) == 0) {
            g_rec_mode = atoi(cmd + 8);
            if (IPC_APP_set_sd_record_mode) IPC_APP_set_sd_record_mode(g_rec_mode);
            apply_record_state();
            send(cfd, "OK\n", 3, MSG_NOSIGNAL);
        } else if (strcmp(cmd, "FORMAT_SD") == 0) {
            if (IPC_APP_format_sd) IPC_APP_format_sd();
            send(cfd, "OK\n", 3, MSG_NOSIGNAL);
        } else if (strcmp(cmd, "SNAP") == 0 || strcmp(cmd, "S") == 0) {
            int len = do_snapshot();
            char resp[32];
            snprintf(resp, sizeof(resp), "%d\n", len);
            send(cfd, resp, strlen(resp), MSG_NOSIGNAL);
        } else {
            send(cfd, "ERR\n", 4, MSG_NOSIGNAL);
        }

        close(cfd);
    }
    return NULL;
}

/* ============================================================================
 * 2-WAY AUDIO TALKBACK  (WebSocket server, TCP :8189)
 * Browser mic -> G711a (A-law, 8 kHz, 16-bit mono) -> WS binary frames ->
 * here -> native talk API -> ADEC (G711) -> AO / speaker.
 * Only anyka_ipc can call the talk symbols, so the WS server lives in the hook.
 * RE chain (anyka_ipc 6fe2b740):
 *   TUYA_IPC_APP_rev_audio_cb -> ht_audio_codec_play_talk_data(buf,len)
 *                             -> ak_adec_send_stream -> ADEC -> speaker
 *   enable:  ht_media_service_set_talk(1); ht_audio_codec_talk_open();
 *   disable: ht_audio_codec_talk_close(); ht_media_service_set_talk(0);
 * ============================================================================ */
/* ht_set_talk/ht_talk_open/ht_talk_close/ht_play_talk and g_talk_busy are defined
   above (shared with the chime, which needs them in every build). */

#define TALK_PORT 8189

/* ---- compact SHA-1 (public domain, Steve Reid) for the WS handshake ---- */
#define SHA1ROL(v,b) (((v)<<(b))|((v)>>(32-(b))))
static void sha1_blk(uint32_t st[5], const unsigned char blk[64]) {
    uint32_t w[80], a,b,c,d,e,f,k,t; int i;
    for (i=0;i<16;i++) w[i]=(blk[i*4]<<24)|(blk[i*4+1]<<16)|(blk[i*4+2]<<8)|blk[i*4+3];
    for (i=16;i<80;i++) w[i]=SHA1ROL(w[i-3]^w[i-8]^w[i-14]^w[i-16],1);
    a=st[0];b=st[1];c=st[2];d=st[3];e=st[4];
    for (i=0;i<80;i++) {
        if (i<20){f=(b&c)|((~b)&d);k=0x5A827999;}
        else if (i<40){f=b^c^d;k=0x6ED9EBA1;}
        else if (i<60){f=(b&c)|(b&d)|(c&d);k=0x8F1BBCDC;}
        else {f=b^c^d;k=0xCA62C1D6;}
        t=SHA1ROL(a,5)+f+e+k+w[i]; e=d;d=c;c=SHA1ROL(b,30);b=a;a=t;
    }
    st[0]+=a;st[1]+=b;st[2]+=c;st[3]+=d;st[4]+=e;
}
static void sha1(const unsigned char *data, int len, unsigned char out[20]) {
    uint32_t st[5]={0x67452301,0xEFCDAB89,0x98BADCFE,0x10325476,0xC3D2E1F0};
    unsigned char blk[64]; int full=len/64, rem=len-full*64, i;
    uint64_t bits=(uint64_t)len*8;
    for (i=0;i<full;i++) sha1_blk(st, data+i*64);
    memset(blk,0,64); memcpy(blk, data+full*64, rem); blk[rem]=0x80;
    if (rem>=56){ sha1_blk(st,blk); memset(blk,0,64); }
    for (i=0;i<8;i++) blk[56+i]=(unsigned char)(bits>>(56-8*i));
    sha1_blk(st,blk);
    for (i=0;i<5;i++){ out[i*4]=st[i]>>24; out[i*4+1]=st[i]>>16; out[i*4+2]=st[i]>>8; out[i*4+3]=st[i]; }
}
static void b64enc(const unsigned char *in, int n, char *out) {
    static const char T[]="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int i,o=0;
    for (i=0;i<n;i+=3) {
        uint32_t v=in[i]<<16;
        if (i+1<n) v|=in[i+1]<<8;
        if (i+2<n) v|=in[i+2];
        out[o++]=T[(v>>18)&63]; out[o++]=T[(v>>12)&63];
        out[o++]=(i+1<n)?T[(v>>6)&63]:'='; out[o++]=(i+2<n)?T[v&63]:'=';
    }
    out[o]=0;
}
/* case-insensitive header value finder */
static int hdr_find(const char *req, const char *name, char *val, int vlen) {
    const char *p=req; int nl=strlen(name);
    while (*p) {
        int i; for (i=0;i<nl && p[i];i++){ char a=p[i],b=name[i]; if(a>='A'&&a<='Z')a+=32; if(b>='A'&&b<='Z')b+=32; if(a!=b)break; }
        if (i==nl) { p+=nl; while(*p==' '||*p==':')p++; int o=0; while(*p&&*p!='\r'&&*p!='\n'&&o<vlen-1) val[o++]=*p++; val[o]=0; return o; }
        while(*p && *p!='\n') p++; if(*p)p++;
    }
    return 0;
}
static int recv_full(int fd, void *buf, int n) {
    int got=0; while (got<n){ int r=recv(fd,(char*)buf+got,n-got,0); if(r<=0) return r; got+=r; } return got;
}

/* Only who knows the WebUI password may use the speaker: camweb (POST /api/talk) writes a
   one-time ticket, the browser opens ws://camera:8189/?t=<ticket>. Used once; camweb deletes it
   after 30 s. No time() or fstat() here: the musl headers turn them into *_time64 symbols, which
   uClibc on the camera does not have, and the first call kills the thread. */
#define TALK_TICKET "/tmp/talk_ticket"
static int talk_allowed(const char *req) {
    char t[40] = {0}; int i, diff = 0;
    const char *p = strstr(req, "/?t=");
    const char *eol = strstr(req, "\r\n");
    if (!p || !eol || p > eol || strlen(p + 4) < 32) return 0;
    int fd = open(TALK_TICKET, O_RDONLY);
    if (fd < 0) return 0;
    int n = read(fd, t, 32);
    close(fd);
    if (n != 32) return 0;
    for (i = 0; i < 32; i++) diff |= t[i] ^ p[4 + i];
    if (diff) return 0;
    unlink(TALK_TICKET);
    return 1;
}

/* Speaker on and off for talking. The caller has set g_talk_busy; closing clears it. */
static void talk_dev_open(const char *who) {
    if (ht_set_talk) ht_set_talk(1);
    if (ht_codec_init) ht_codec_init();
    int tsd1 = ht_start_decode ? ht_start_decode(1) : -99;
    int tsd0 = ht_start_decode ? ht_start_decode(0) : -99;
    { char lb[80]; snprintf(lb,sizeof(lb),"%s: session start, start_decode ret sd1=%d sd0=%d", who, tsd1, tsd0); log_hook(lb); }
    if (ht_talk_open) ht_talk_open();
    if (ht_audio_codec_set_ao_volume) ht_audio_codec_set_ao_volume(g_talk_vol); /* louder speaker for talkback */
}
static void talk_dev_close(const char *who) {
    if (ht_talk_close) ht_talk_close();
    if (ht_stop_decode) { ht_stop_decode(1); ht_stop_decode(0); }
    if (ht_set_talk)  ht_set_talk(0);
    g_talk_busy = 0;
    { char lb[64]; snprintf(lb,sizeof(lb),"%s: session end", who); log_hook(lb); }
}

static void talk_session(int cfd) {
    char req[1536]; int rn=0, r;
    struct timeval t0 = { 5, 0 };                       /* one client at a time: nobody may block the rest */
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &t0, sizeof(t0));
    while (rn < (int)sizeof(req)-1) {
        r = recv(cfd, req+rn, sizeof(req)-1-rn, 0);
        if (r<=0) return;
        rn+=r; req[rn]=0;
        if (strstr(req, "\r\n\r\n")) break;
    }
    char key[128];
    if (!hdr_find(req, "Sec-WebSocket-Key", key, sizeof(key))) return;
    if (!talk_allowed(req)) {
        static const char no[] = "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        send(cfd, no, sizeof(no) - 1, MSG_NOSIGNAL);
        log_hook("TALK: refused, no valid ticket");
        return;
    }

    char cat[192]; snprintf(cat,sizeof(cat),"%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key);
    unsigned char dig[20]; sha1((unsigned char*)cat, strlen(cat), dig);
    char acc[40]; b64enc(dig,20,acc);
    char resp[256];
    int rl=snprintf(resp,sizeof(resp),
        "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        "Sec-WebSocket-Accept: %s\r\n\r\n", acc);
    if (send(cfd,resp,rl,MSG_NOSIGNAL)!=rl) return;

    if (__sync_lock_test_and_set(&g_talk_busy, 1)) { unsigned char cf[2]={0x88,0x00}; send(cfd,cf,2,MSG_NOSIGNAL); return; }
    talk_dev_open("TALK");

    struct timeval tv; tv.tv_sec=15; tv.tv_usec=0;
    setsockopt(cfd,SOL_SOCKET,SO_RCVTIMEO,&tv,sizeof(tv));

    unsigned char pl[8192];
    for (;;) {
        unsigned char h[2];
        if (recv_full(cfd,h,2)<=0) break;
        int op=h[0]&0x0f, masked=h[1]&0x80;
        uint64_t len=h[1]&0x7f;
        if (len==126){ unsigned char e[2]; if(recv_full(cfd,e,2)<=0)break; len=(e[0]<<8)|e[1]; }
        else if (len==127){ break; }                 /* audio frames are tiny; refuse huge */
        unsigned char mk[4]={0,0,0,0};
        if (masked && recv_full(cfd,mk,4)<=0) break;
        if (len>sizeof(pl)) break;
        if (len>0 && recv_full(cfd,pl,(int)len)<=0) break;
        if (masked){ uint64_t i; for(i=0;i<len;i++) pl[i]^=mk[i&3]; }
        if (op==0x8) break;                           /* close  */
        if (op==0x9){ unsigned char pg[2]={0x8A,0x00}; send(cfd,pg,2,MSG_NOSIGNAL); continue; } /* ping->pong */
        if ((op==0x2 || op==0x1) && len>0 && ht_play_talk) ht_play_talk(pl,(int)len);
    }

    talk_dev_close("TALK");
}

static void *talk_thread(void *arg) {
    (void)arg;
    int sfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sfd<0) return NULL;
    int one=1; setsockopt(sfd,SOL_SOCKET,SO_REUSEADDR,&one,sizeof(one));
    struct sockaddr_in a; memset(&a,0,sizeof(a));
    a.sin_family=AF_INET; a.sin_port=htons(TALK_PORT); a.sin_addr.s_addr=INADDR_ANY;
    if (bind(sfd,(struct sockaddr*)&a,sizeof(a))<0){ close(sfd); log_hook("TALK: bind :8189 failed"); return NULL; }
    listen(sfd,2);
    log_hook("TALK: WebSocket server listening on :8189 (READY)");
    for (;;) {
        int cfd = accept(sfd, NULL, NULL);
        if (cfd<0) continue;
        talk_session(cfd);
        close(cfd);
    }
    return NULL;
}

/* ===================================================================== *
 *  RTSP password front (HTTP Basic). Owns :554, splices to 127.0.0.1:8554.
 * ===================================================================== */
static int rtsp_b64val(int c){
    if(c>='A'&&c<='Z')return c-'A';
    if(c>='a'&&c<='z')return c-'a'+26;
    if(c>='0'&&c<='9')return c-'0'+52;
    if(c=='+')return 62; if(c=='/')return 63; return -1;
}
static void rtsp_b64decode(const char*in,int inlen,char*out,int cap){
    int o=0,bits=0,acc=0;
    for(int i=0;i<inlen;i++){ int v=rtsp_b64val((unsigned char)in[i]); if(v<0)continue;
        acc=(acc<<6)|v; bits+=6; if(bits>=8){ bits-=8; if(o<cap-1) out[o++]=(char)((acc>>bits)&0xFF); } }
    out[o]=0;
}
static void rtsp_master_pass(char*out,int cap){
    strncpy(out,"LSCActionCam",cap-1); out[cap-1]=0;
    FILE*f=fopen("/etc/config/master_pass","r");
    if(f){ if(fgets(out,cap,f)) out[strcspn(out,"\r\n")]=0; fclose(f); }
}
static void rtsp_hostname(char*out,int cap){
    out[0]=0;
    FILE*f=fopen("/etc/config/hostname","r");
    if(f){ if(fgets(out,cap,f)) out[strcspn(out,"\r\n")]=0; fclose(f); }
    if(!out[0]) { if(gethostname(out,cap)!=0) out[0]=0; out[cap-1]=0; }
}
static int rtsp_streq_ci(const char*a,const char*b){
    for(;*a&&*b;a++,b++){ int ca=*a,cb=*b; if(ca>='A'&&ca<='Z')ca+=32; if(cb>='A'&&cb<='Z')cb+=32; if(ca!=cb)return 0; }
    return *a==0 && *b==0;
}
/* valid "Authorization: Basic <b64(user:pass)>": password = master password, and
   username = "root" OR the camera hostname (both case-insensitive). */
static int rtsp_req_authed(const char*req){
    const char*h=strstr(req,"Authorization: Basic ");
    if(!h) h=strstr(req,"authorization: basic ");
    if(!h) return 0;
    h+=21;
    const char*e=h; while(*e && *e!='\r' && *e!='\n' && *e!=' ') e++;
    char dec[160]={0};
    rtsp_b64decode(h,(int)(e-h),dec,sizeof(dec));
    char*p=strchr(dec,':'); if(!p) return 0; *p++=0;          /* dec=user, p=pass */
    char valid[64]; rtsp_master_pass(valid,sizeof(valid));
    if(!valid[0] || strcmp(p,valid)!=0) return 0;
    char host[64]; rtsp_hostname(host,sizeof(host));
    return rtsp_streq_ci(dec,"root") || (host[0] && rtsp_streq_ci(dec,host));
}
static void rtsp_get_cseq(const char*req,char*out,int cap){
    out[0]='0'; out[1]=0;
    const char*h=strstr(req,"CSeq:"); if(!h) h=strstr(req,"Cseq:"); if(!h) h=strstr(req,"cseq:");
    if(!h) return; h+=5; while(*h==' ')h++;
    int i=0; while(*h && *h!='\r' && *h!='\n' && i<cap-1) out[i++]=*h++; out[i]=0;
}
static int rtsp_write_all(int fd,const char*b,int n){ int o=0; while(o<n){ int w=write(fd,b+o,n-o); if(w<=0)return -1; o+=w; } return 0; }

/* Live, not late. The vendor RTSP server never drops a frame: when a viewer (or the WiFi) cannot
   keep up for a moment, every frame waits and the picture stays seconds behind until the backlog is
   slowly worked off (measured: a viewer at half the stream rate was 39 s behind after 45 s). So the
   front always reads the vendor server at full speed and, when more than RTSP_LAG_MS of picture is
   still waiting to go out to this viewer, drops RTP packets up to the next keyframe (and asks the
   encoder for one). The viewer sees a short freeze and then live picture, as with any NVR camera.
   The waiting time is measured, not guessed from bytes (the stream is 7 kB/s on a still scene and
   190 kB/s with motion): every video frame sent is noted with its byte position and RTP time, the
   unsent bytes in the socket (TIOCOUTQ) point at the oldest frame still waiting. RTSP replies and
   RTCP always pass.
   The vendor server never waits on one slow viewer: the viewer socket is non-blocking, what it
   cannot take yet waits in our own queue (r->o), and the vendor socket is always read. */
#define RTSP_LAG_MS    2000          /* start skipping (a short WiFi stall drains by itself) */
#define RTSP_LIVE_MS   500           /* resume at a keyframe once the queue is this short */
#define RTSP_RELAY_CAP (256 * 1024)
#define RTSP_OUT_CAP   (768 * 1024)  /* our queue to one viewer; full = skip like a lag */
#define RTSP_RING      128
struct rtsp_relay {
    unsigned char *b; int n, drop, vpt, h265; unsigned long dropped;
    unsigned char *o; int on, ooff;          /* queue to the viewer: bytes [ooff, on) not yet written */
    unsigned long fixed;                     /* split vendor packets put back together */
    struct qview *q; uint32_t qts;           /* late frames for the automatic picture quality */
    unsigned long long sent;                 /* bytes written to the viewer socket */
    uint32_t newts, lastts; int have, rh, cnt; /* newest video RTP time read; last frame noted; ring fill */
    struct { unsigned long long at; uint32_t ts; } ring[RTSP_RING];
    /* client side: requests and '$' frames, looked at because of the backchannel (see below) */
    unsigned char *c; int cn;
    int id, vsetup, talk;                    /* talk: channel of the client's sound, -1 = not set up */
    char sess[16], vsess[64];                /* our own session, the vendor's session */
    char sdp_cseq[32];                       /* DESCRIBE that asked for the backchannel, "" = none */
};
static int rtsp_outq(int fd){ int q = 0; if (ioctl(fd, TIOCOUTQ, &q) < 0) return 0; return q; }
/* queue bytes for the viewer; 1 = no room */
static int rtsp_out(struct rtsp_relay *r, const unsigned char *d, int len){
    if (r->on + len > RTSP_OUT_CAP && r->ooff > 0) {
        memmove(r->o, r->o + r->ooff, r->on - r->ooff); r->on -= r->ooff; r->ooff = 0;
    }
    if (r->on + len > RTSP_OUT_CAP) return 1;
    memcpy(r->o + r->on, d, len); r->on += len; r->sent += len;
    return 0;
}
/* write what the viewer socket takes now, never wait; -1 = viewer gone */
static int rtsp_out_pump(struct rtsp_relay *r, int cfd){
    while (r->ooff < r->on) {
        int w = write(cfd, r->o + r->ooff, r->on - r->ooff);
        if (w < 0) { if (errno == EAGAIN || errno == EWOULDBLOCK) return 0; if (errno == EINTR) continue; return -1; }
        if (w == 0) return -1;
        r->ooff += w;
    }
    r->on = r->ooff = 0;
    return 0;
}
/* milliseconds of picture still waiting (our queue + the socket) to go out to this viewer */
static int rtsp_queue_ms(const struct rtsp_relay *r, int cfd){
    if (!r->have) return 0;
    long long q = rtsp_outq(cfd) + (r->on - r->ooff);
    if (q <= 0) return 0;
    unsigned long long pos = r->sent > (unsigned long long)q ? r->sent - q : 0;   /* oldest unsent byte */
    for (int k = 0; k < r->cnt; k++) {                  /* newest frame first */
        int i = (r->rh - 1 - k + RTSP_RING) % RTSP_RING;
        if (r->ring[i].at <= pos) return (int)((uint32_t)(r->newts - r->ring[i].ts) / 90);
    }
    if (r->cnt < RTSP_RING) {                /* queue starts before the first frame (the RTSP replies) */
        int i = (r->rh - r->cnt + RTSP_RING) % RTSP_RING;
        return (int)((uint32_t)(r->newts - r->ring[i].ts) / 90);
    }
    return 60000;                            /* older than the whole ring: far behind */
}
static int rtsp_is_keyframe(const struct rtsp_relay *r, const unsigned char *p, int len){
    if (len < 13 || (p[0] >> 6) != 2 || (p[1] & 0x7f) != r->vpt) return 0;
    int off = 12 + 4 * (p[0] & 0x0f);
    if (p[0] & 0x10) { if (len < off + 4) return 0; off += 4 + 4 * ((p[off + 2] << 8) | p[off + 3]); }
    if (len < off + 3) return 0;
    const unsigned char *q = p + off;
    if (r->h265) {
        int t = (q[0] >> 1) & 0x3f;
        if (t == 32 || t == 33 || t == 19 || t == 20) return 1;
        if (t == 49 && (q[2] & 0x80)) { int f = q[2] & 0x3f; return f == 19 || f == 20 || f == 32 || f == 33; }
        return 0;
    }
    int t = q[0] & 0x1f;
    if (t == 5 || t == 7) return 1;
    if (t == 28 && (q[1] & 0x80)) { int f = q[1] & 0x1f; return f == 5 || f == 7; }
    if (t == 24 && len >= off + 4) { int f = q[3] & 0x1f; return f == 5 || f == 7; }
    return 0;
}
static int rtsp_find(const unsigned char *m, int len, const char *pat){
    int pl = strlen(pat);
    for (int i = 0; i + pl <= len; i++) if (!memcmp(m + i, pat, pl)) return i;
    return -1;
}
static void rtsp_sniff_sdp(struct rtsp_relay *r, const unsigned char *m, int len){
    for (int i = 0; i + 14 < len; i++) {
        if (memcmp(m + i, "a=rtpmap:", 9)) continue;
        int pt = atoi((const char *)m + i + 9), j = i + 9;
        while (j < len && m[j] != ' ' && m[j] != '\r') j++;
        if (j + 5 > len || m[j] != ' ') continue;
        if (!memcmp(m + j + 1, "H264", 4)) { r->vpt = pt; r->h265 = 0; }
        else if (!memcmp(m + j + 1, "H265", 4)) { r->vpt = pt; r->h265 = 1; }
    }
}
/* Two-way audio the standard way (ONVIF Streaming Specification, 5.3 "Back channel connection"):
   whoever sends "Require: www.onvif.org/ver20/backchannel" with DESCRIBE gets one more track in the
   SDP and may send G.711 u-law sound to it. go2rtc, and so Home Assistant and Frigate, does this for
   every viewer, also when nobody talks. The vendor server knows nothing about it, so the front
     - adds the track to the SDP and answers its SETUP,
     - answers everything itself in a session that has only this track (go2rtc talks over a second
       connection, not to disturb the picture),
     - takes the sound out of the client's data; the vendor server never sees it.
   The speaker is taken with the first sound packet and given back 2 s after the last one, so a
   viewer who only could talk does not block the WebUI, the chime or another viewer. While somebody
   else has it, the sound is thrown away and the picture goes on.
   A thread of its own feeds the speaker: opening it takes a while and must not hold up the picture. */
#define BT_TRACK   "backchannel"
#define BT_CAP     4000              /* bytes = 1/8 ms: at most 0.5 s waits, live, not late */
#define BT_KEEP    1600              /* what stays of it when more comes */
#define BT_LEAD_MS 160               /* how far ahead of real time the speaker is fed */
#define BT_IDLE_MS 2000
#define RTSP_CLIENT_CAP (96 * 1024)  /* the longest '$' frame or request with its body */
static struct { pthread_mutex_t mx; int owner, stop, closing, n; unsigned char b[BT_CAP]; } g_bt = { PTHREAD_MUTEX_INITIALIZER };

static uint32_t mono_ms(void){       /* Not clock_gettime(): see uptime_s() in mqttpub.c */
    long t[2] = {0, 0};
#ifdef SYS_clock_gettime32
    syscall(SYS_clock_gettime32, 1, t);
#else
    syscall(SYS_clock_gettime, 1, t);
#endif
    return (uint32_t)t[0] * 1000u + (uint32_t)(t[1] / 1000000);
}
static void *bt_worker(void *arg){
    (void)arg;
    talk_dev_open("RTSP talk");
    uint32_t end = mono_ms(), last = end;     /* when the sound fed so far ends; last sound */
    for (;;) {
        unsigned char f[320]; int n = 0, quit = 0;
        uint32_t now = mono_ms();
        pthread_mutex_lock(&g_bt.mx);
        if (g_bt.n > 0) {
            last = now;
            if ((int32_t)(end - now) < BT_LEAD_MS) {
                n = g_bt.n < (int)sizeof(f) ? g_bt.n : (int)sizeof(f);
                memcpy(f, g_bt.b, n); g_bt.n -= n; memmove(g_bt.b, g_bt.b + n, g_bt.n);
            }
        } else if (g_bt.stop || now - last > BT_IDLE_MS) quit = g_bt.closing = 1;
        pthread_mutex_unlock(&g_bt.mx);
        if (quit) break;
        if (!n) { usleep(10000); continue; }
        if ((int32_t)(end - now) < 0) end = now;
        end += n / 8;
        if (ht_play_talk) ht_play_talk(f, n);
    }
    usleep(BT_LEAD_MS * 1000 + 150000);       /* let the end of it play */
    talk_dev_close("RTSP talk");
    pthread_mutex_lock(&g_bt.mx);
    g_bt.owner = g_bt.closing = 0;
    pthread_mutex_unlock(&g_bt.mx);
    return NULL;
}
static void bt_stop(int id){
    pthread_mutex_lock(&g_bt.mx);
    if (g_bt.owner == id) g_bt.stop = 1;
    pthread_mutex_unlock(&g_bt.mx);
}
/* one RTP packet of sound from connection id */
static void bt_rtp(int id, const unsigned char *p, int len){
    if (len < 12 || (p[0] >> 6) != 2 || (p[1] & 0x7f) != 0) return;     /* only PCMU, as offered */
    int off = 12 + 4 * (p[0] & 0x0f);
    if (p[0] & 0x10) { if (len < off + 4) return; off += 4 + 4 * ((p[off + 2] << 8) | p[off + 3]); }
    if (p[0] & 0x20) len -= p[len - 1];
    p += off; len -= off;
    if (len <= 0) return;
    if (len > BT_CAP) { p += len - BT_CAP; len = BT_CAP; }
    pthread_mutex_lock(&g_bt.mx);
    if (!g_bt.owner && !__sync_lock_test_and_set(&g_talk_busy, 1)) {
        pthread_t t;
        g_bt.owner = id; g_bt.stop = g_bt.n = 0;
        if (pthread_create(&t, NULL, bt_worker, NULL) == 0) pthread_detach(t);
        else g_bt.owner = g_talk_busy = 0;
    }
    if (g_bt.owner == id && !g_bt.stop && !g_bt.closing) {
        if (g_bt.n + len > BT_CAP) {          /* too much waits: go on with the newest */
            int keep = BT_CAP - len < BT_KEEP ? BT_CAP - len : BT_KEEP;
            if (g_bt.n > keep) { memmove(g_bt.b, g_bt.b + g_bt.n - keep, keep); g_bt.n = keep; }
        }
        memcpy(g_bt.b + g_bt.n, p, len); g_bt.n += len;
    }
    pthread_mutex_unlock(&g_bt.mx);
}

/* A reply of the vendor server: remember its session and add our track to the SDP that asked for it.
   h = length of the header without the empty line, cl = length of the body. 1 = sent here. */
static int rtsp_reply_seen(struct rtsp_relay *r, const unsigned char *m, int h, int cl){
    char head[2048], out[2048 + 4096 + 512], base[256] = "", cs[32], ct[64];
    if (h + 2 >= (int)sizeof(head)) return 0;
    memcpy(head, m, h + 2); head[h + 2] = 0;                    /* with the \r\n of the last line */
    if (!r->vsess[0] && hdr_find(head, "Session:", r->vsess, sizeof(r->vsess))) r->vsess[strcspn(r->vsess, "; ")] = 0;
    if (!r->sdp_cseq[0]) return 0;
    rtsp_get_cseq(head, cs, sizeof(cs));
    if (strcmp(cs, r->sdp_cseq)) return 0;
    r->sdp_cseq[0] = 0;
    char *l = strstr(head, "Content-Length:");
    if (!l || cl <= 0 || cl > 4096 || strncmp(head, "RTSP/1.0 200", 12) ||
        !hdr_find(head, "Content-Type:", ct, sizeof(ct)) || strncmp(ct, "application/sdp", 15)) return 0;
    const unsigned char *sdp = m + h + 4;
    int media = rtsp_find(sdp, cl, "\nm="), c = rtsp_find(sdp, media > 0 ? media : cl, "a=control:");
    if (c >= 0) {                                               /* the same kind of address as the other tracks */
        int i = 0; c += 10;
        while (c < cl && sdp[c] > ' ' && i < (int)sizeof(base) - 2) base[i++] = sdp[c++];
        base[i] = 0;
        if (!strstr(base, "://")) base[0] = 0; else if (base[i - 1] != '/') strcat(base, "/");
    }
    char add[512];
    int al = snprintf(add, sizeof(add), "%sm=audio 0 RTP/AVP 0\r\nc=IN IP4 0.0.0.0\r\na=rtpmap:0 PCMU/8000\r\n"
                      "a=control:%s" BT_TRACK "\r\na=sendonly\r\n", sdp[cl - 1] == '\n' ? "" : "\r\n", base);
    char *rest = strstr(l, "\r\n");
    int n = snprintf(out, sizeof(out), "%.*sContent-Length: %d%s\r\n", (int)(l - head), head, cl + al, rest);
    memcpy(out + n, sdp, cl); n += cl;
    memcpy(out + n, add, al); n += al;
    return rtsp_out(r, (unsigned char *)out, n) ? -1 : 1;
}

/* our own answer to a request about the backchannel */
static int rtsp_answer(struct rtsp_relay *r, const char *req, const char *status, const char *more){
    char cs[32], a[384]; rtsp_get_cseq(req, cs, sizeof(cs));
    int n = snprintf(a, sizeof(a), "RTSP/1.0 %s\r\nCSeq: %s\r\nSession: %s\r\n%s\r\n", status, cs,
                     r->vsetup && r->vsess[0] ? r->vsess : r->sess, more);
    return rtsp_out(r, (unsigned char *)a, n) ? -1 : 0;
}
static int rtsp_is(const char *req, const char *method){ int n = strlen(method); return !strncmp(req, method, n) && req[n] == ' '; }

/* one request; m/len = as received, req = its header as text. -1 = give up */
static int rtsp_request(struct rtsp_relay *r, int bfd, const unsigned char *m, int len, char *req){
    char val[256];
    int ul = strcspn(req, "\r\n"); const char *url = memchr(req, ' ', ul); int ours = 0;
    if (url) {                                                  /* address of our track? */
        int n = strcspn(++url, " \r\n"), t = strlen(BT_TRACK);
        while (n > 0 && url[n - 1] == '/') n--;
        ours = n > t && url[n - t - 1] == '/' && !strncmp(url + n - t, BT_TRACK, t);
    }
    if (ours && rtsp_is(req, "SETUP")) {
        char *i; int ch = 4;
        if (!hdr_find(req, "Transport:", val, sizeof(val)) || !strstr(val, "TCP")) return rtsp_answer(r, req, "461 Unsupported Transport", "");
        if ((i = strstr(val, "interleaved="))) ch = atoi(i + 12);
        if (ch < 0 || ch > 254) return rtsp_answer(r, req, "461 Unsupported Transport", "");
        r->talk = ch;
        if (!r->vsetup && r->q) { r->q->used = 0; r->q = NULL; }   /* only talks: not a viewer */
        snprintf(val, sizeof(val), "Transport: RTP/AVP/TCP;unicast;interleaved=%d-%d\r\n", ch, ch + 1);
        return rtsp_answer(r, req, "200 OK", val);
    }
    if (rtsp_is(req, "TEARDOWN")) bt_stop(r->id);
    if (ours || (r->talk >= 0 && !r->vsetup && !rtsp_is(req, "SETUP") && !rtsp_is(req, "DESCRIBE")))
        return rtsp_answer(r, req, "200 OK", rtsp_is(req, "OPTIONS") ? "Public: OPTIONS, DESCRIBE, SETUP, PLAY, PAUSE, TEARDOWN\r\n" : "");
    if (bfd < 0) return -1;
    if (rtsp_is(req, "SETUP")) { r->vsetup = 1; if (!r->q) r->q = qview_get(); }
    if (rtsp_is(req, "DESCRIBE") && hdr_find(req, "Require:", val, sizeof(val)) && strstr(val, "backchannel"))
        rtsp_get_cseq(req, r->sdp_cseq, sizeof(r->sdp_cseq));
    /* our track was set up first: the client uses our session, the vendor server must see its own */
    if (hdr_find(req, "Session:", val, sizeof(val)) && !strncmp(val, r->sess, strlen(r->sess))) {
        int a = rtsp_find(m, len, r->sess), e = a + strlen(r->sess), n = 0;
        while (a > 0 && m[a - 1] != '\n') a--;
        while (e < len && m[e] != '\n') e++;
        if (r->vsess[0]) n = snprintf(val, sizeof(val), "Session: %s\r\n", r->vsess);
        if (rtsp_write_all(bfd, (const char *)m, a) < 0 || rtsp_write_all(bfd, val, n) < 0) return -1;
        m += e + 1; len -= e + 1;
    }
    return rtsp_write_all(bfd, (const char *)m, len);
}
/* everything complete that the client sent: its sound to the speaker, the rest to the vendor server */
static int rtsp_client_flush(struct rtsp_relay *r, int bfd){
    int pos = 0, res = 0;
    while (pos < r->cn && !res) {
        unsigned char *u = r->c + pos; int left = r->cn - pos, ulen;
        if (u[0] == '$') {
            if (left < 4 || left < (ulen = 4 + ((u[2] << 8) | u[3]))) break;
            if (r->talk >= 0 && (u[1] == r->talk || u[1] == r->talk + 1)) { if (u[1] == r->talk) bt_rtp(r->id, u + 4, ulen - 4); }
            else if (bfd >= 0) res = rtsp_write_all(bfd, (const char *)u, ulen);
        } else if (u[0] == '\r' || u[0] == '\n') ulen = 1;      /* allowed between requests */
        else {
            char req[2048]; int h = rtsp_find(u, left, "\r\n\r\n"), cl = 0;
            if (h < 0) { if (left > 16384) return -1; break; }
            int n = h + 2 < (int)sizeof(req) ? h + 2 : (int)sizeof(req) - 1;
            memcpy(req, u, n); req[n] = 0;
            char v[16]; if (hdr_find(req, "Content-Length:", v, sizeof(v))) cl = atoi(v);
            if (cl < 0 || cl > 65536) return -1;
            if (left < (ulen = h + 4 + cl)) break;
            res = rtsp_request(r, bfd, u, ulen, req);
        }
        pos += ulen;
    }
    if (pos) { memmove(r->c, r->c + pos, r->cn - pos); r->cn -= pos; }
    return res;
}

/* send every complete unit in r->b to the viewer: '$'-framed RTP/RTCP or an RTSP message */
static int rtsp_relay_flush(struct rtsp_relay *r, int cfd){
    static int logs;
    int pos = 0, swaps = 0;
    while (pos < r->n) {
        unsigned char *u = r->b + pos; int left = r->n - pos, ulen;
        if (u[0] == '$') {
            if (left < 4) break;
            if (left >= 5 && u[4] == '$' && swaps < 4) {
                /* Vendor bug: it writes a packet's '$' header and its body with two calls, and the
                   audio/video threads share the socket, so another whole packet sometimes lands in
                   between: [header A][packet B][body A]. An RTP/RTCP body never starts with '$'
                   (version 2 = 0x80..0xbf). Put B first and A back together, or the viewer loses
                   track of the stream (go2rtc: broken frames, stutter, falling behind). */
                if (left < 8) break;
                int il = 4 + ((u[6] << 8) | u[7]);
                if (left < 4 + il) break;
                unsigned char h[4]; memcpy(h, u, 4); memmove(u, u + 4, il); memcpy(u + il, h, 4);
                swaps++; r->fixed++;
                if (r->fixed == 1 || r->fixed % 1000 == 0) {
                    char m[80]; snprintf(m, sizeof(m), "RTSP: %lu split packets put back together", r->fixed); log_hook(m);
                }
                continue;
            }
            swaps = 0;
            ulen = 4 + ((u[2] << 8) | u[3]);
            if (left < ulen) break;
            int send_it = 1, video = 0; uint32_t ts = 0;
            if (!(u[1] & 1) && ulen >= 16 && (u[5] & 0x7f) == r->vpt) {
                video = 1; ts = ((uint32_t)u[8] << 24) | (u[9] << 16) | (u[10] << 8) | u[11];
                r->newts = ts;                                   /* newest picture the camera made */
            }
            if (!(u[1] & 1)) {                                   /* RTP; RTCP (odd channel) always goes */
                int ms = rtsp_queue_ms(r, cfd);
                if (video && r->q && ts != r->qts) { r->qts = ts; r->q->frames++; if (ms > QA_LATE_MS || r->drop) r->q->late++; }
                if (r->drop) {
                    if (video && ms < RTSP_LIVE_MS && rtsp_is_keyframe(r, u + 4, ulen - 4)) {
                        r->drop = 0;
                        if (logs < 40) { char m[96]; logs++; snprintf(m, sizeof(m), "RTSP: viewer live again, %lu kB skipped", r->dropped / 1024); log_hook(m); }
                    } else send_it = 0;
                } else if (ms > RTSP_LAG_MS || r->on - r->ooff + ulen > RTSP_OUT_CAP) {
                    r->drop = 1; send_it = 0; r->dropped = 0;
                    ((request_idr_fn)A(ht_video_codec_request_idr))(0);
                    if (logs < 40) { char m[96]; logs++; snprintf(m, sizeof(m), "RTSP: viewer %d ms behind, skipping to the next keyframe", ms); log_hook(m); }
                }
            }
            if (send_it) {
                uint64_t at = r->sent;
                if (rtsp_out(r, u, ulen)) {
                    if (u[1] & 1) return -1;                     /* not even room for RTCP: give up */
                    r->drop = 1; r->dropped = ulen;              /* full: skip to the next keyframe */
                    ((request_idr_fn)A(ht_video_codec_request_idr))(0);
                } else if (video && (!r->have || ts != r->lastts)) {   /* first packet of a frame: note where it starts */
                    r->ring[r->rh].at = at; r->ring[r->rh].ts = ts;
                    r->rh = (r->rh + 1) % RTSP_RING; r->lastts = ts; r->have = 1;
                    if (r->cnt < RTSP_RING) r->cnt++;
                }
            } else r->dropped += ulen;
        } else {
            int h = rtsp_find(u, left, "\r\n\r\n");
            if (h < 0) {
                if (left > 16384) { if (rtsp_out(r, u, left)) return -1; pos += left; }
                break;                                           /* wait for the rest of the header */
            }
            int cl = 0, c = rtsp_find(u, h, "Content-Length:");
            if (c >= 0) cl = atoi((const char *)u + c + 15);
            if (cl < 0 || cl > 65536) cl = 0;
            ulen = h + 4 + cl;
            if (left < ulen) break;
            rtsp_sniff_sdp(r, u, ulen);
            int a = rtsp_reply_seen(r, u, h, cl);
            if (a < 0 || (!a && rtsp_out(r, u, ulen))) return -1;
        }
        pos += ulen;
    }
    if (pos) { memmove(r->b, r->b + pos, r->n - pos); r->n -= pos; }
    return rtsp_out_pump(r, cfd);
}

/* One client: connect to the loopback backend, gate the control channel until Basic auth
   succeeds (challenging DESCRIBE/SETUP/PLAY/... with 401), then relay both ways. */
static void rtsp_proxy_conn(int cfd){
    int bfd=socket(AF_INET,SOCK_STREAM,0); if(bfd<0) return;
    { int rb=256*1024; setsockopt(bfd,SOL_SOCKET,SO_RCVBUF,&rb,sizeof(rb)); }  /* slack for the vendor server */
    struct sockaddr_in b; memset(&b,0,sizeof(b));
    b.sin_family=AF_INET; b.sin_port=htons(RTSP_BACKEND_PORT); b.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    if(connect(bfd,(struct sockaddr*)&b,sizeof(b))<0){ close(bfd); return; }
    struct rtsp_relay R; memset(&R,0,sizeof(R)); R.vpt=96;
    static int ids; R.id=__sync_add_and_fetch(&ids,1); R.talk=-1; snprintf(R.sess,sizeof(R.sess),"79%08d",R.id);
    R.b=malloc(RTSP_RELAY_CAP); R.o=malloc(RTSP_OUT_CAP); R.c=malloc(RTSP_CLIENT_CAP);
    if(!R.b||!R.o||!R.c){ free(R.b); free(R.o); free(R.c); close(bfd); return; }
    { int sb=192*1024; setsockopt(cfd,SOL_SOCKET,SO_SNDBUF,&sb,sizeof(sb)); }
    fcntl(cfd,F_SETFL,fcntl(cfd,F_GETFL)|O_NONBLOCK);   /* never wait on the viewer (see rtsp_relay) */
    int authed=0, cdone=0;   /* cdone: client half-closed its write side; keep relaying backend->client */
    char acc[8192]; int accn=0; char buf[16384];
    for(;;){
        struct pollfd pf[2];
        pf[0].fd=bfd; pf[0].events=POLLIN; pf[0].revents=0;
        int pend=R.on>R.ooff;
        pf[1].fd=(cdone&&!pend)?-1:cfd; pf[1].events=(cdone?0:POLLIN)|(pend?POLLOUT:0); pf[1].revents=0;
        if(poll(pf,2,-1)<0){ if(errno==EINTR) continue; break; }
        if(pf[0].revents & (POLLIN|POLLHUP|POLLERR)){
            if(R.n>=RTSP_RELAY_CAP){ if(rtsp_out(&R,R.b,R.n)) break; R.n=0; }  /* unparsable: pass raw */
            int n=read(bfd,R.b+R.n,RTSP_RELAY_CAP-R.n);
            if(n<=0){
                if(R.talk<0||R.vsetup||cdone) break;
                close(bfd); bfd=-1; continue;          /* only talks: the vendor server is not needed */
            }
            R.n+=n;
            if(rtsp_relay_flush(&R,cfd)<0) break;
        }
        if(pf[1].revents & POLLOUT){ if(rtsp_out_pump(&R,cfd)<0) break; }
        if(cdone && (pf[1].revents & (POLLERR|POLLHUP|POLLNVAL))) break;   /* viewer gone for good */
        if(!cdone && (pf[1].revents & (POLLIN|POLLHUP|POLLERR))){
            int n=read(cfd,buf,sizeof(buf));
            if(n<0 && (errno==EAGAIN||errno==EWOULDBLOCK||errno==EINTR)) continue;
            if(n<=0){ cdone=1; bt_stop(R.id); if(bfd<0) break; shutdown(bfd,SHUT_WR); continue; }   /* client done sending; drain backend */
            if(authed){
                if(R.cn+n>RTSP_CLIENT_CAP) break;
                memcpy(R.c+R.cn,buf,n); R.cn+=n;
                if(rtsp_client_flush(&R,bfd)<0 || rtsp_out_pump(&R,cfd)<0) break;
                continue;
            }
            if(accn+n > (int)sizeof(acc)-1) break;                 /* oversized pre-auth -> drop */
            memcpy(acc+accn,buf,n); accn+=n; acc[accn]=0;
            for(;;){
                char*end=strstr(acc,"\r\n\r\n"); if(!end) break;
                int rlen=(int)(end-acc)+4;
                char req[2048]; int cp=rlen<(int)sizeof(req)?rlen:(int)sizeof(req)-1; memcpy(req,acc,cp); req[cp]=0;
                if(rtsp_req_authed(req)){
                    authed=1; log_hook("RTSP: client authenticated");
                    if(!R.q) R.q=qview_get();
                    memcpy(R.c,acc,accn); R.cn=accn;
                    if(rtsp_client_flush(&R,bfd)<0 || rtsp_out_pump(&R,cfd)<0){ authed=-1; }
                    accn=0; break;
                } else if(strncmp(req,"OPTIONS",7)==0 || strncmp(req,"TEARDOWN",8)==0){
                    if(rtsp_write_all(bfd,acc,rlen)<0){ accn=0; break; }
                    memmove(acc,acc+rlen,accn-rlen); accn-=rlen; acc[accn]=0; continue;
                } else {
                    char cseq[32]; rtsp_get_cseq(req,cseq,sizeof(cseq));
                    char resp[256]; int rn=snprintf(resp,sizeof(resp),
                        "RTSP/1.0 401 Unauthorized\r\nCSeq: %s\r\nWWW-Authenticate: Basic realm=\"LSC-IndoorCam\"\r\n\r\n",cseq);
                    rtsp_write_all(cfd,resp,rn);
                    memmove(acc,acc+rlen,accn-rlen); accn-=rlen; acc[accn]=0; continue;
                }
            }
            if(authed<0) break;
        }
    }
    bt_stop(R.id);
    if(R.q) R.q->used=0;
    free(R.b); free(R.o); free(R.c);
    if(bfd>=0) close(bfd);
}
static void *rtsp_conn_thread(void*p){ int cfd=(int)(intptr_t)p; rtsp_proxy_conn(cfd); close(cfd); return NULL; }

static void *rtsp_auth_thread(void *arg){
    (void)arg;
    signal(SIGPIPE,SIG_IGN);
    int sfd=socket(AF_INET,SOCK_STREAM,0); if(sfd<0) return NULL;
    int one=1; setsockopt(sfd,SOL_SOCKET,SO_REUSEADDR,&one,sizeof(one));
    struct sockaddr_in a; memset(&a,0,sizeof(a));
    a.sin_family=AF_INET; a.sin_port=htons(RTSP_FRONT_PORT); a.sin_addr.s_addr=INADDR_ANY;
    int ok=0;
    for(int i=0;i<60;i++){ if(syscall(SYS_bind,sfd,(struct sockaddr*)&a,sizeof(a))==0){ ok=1; break; } sleep(1); }
    if(!ok){ close(sfd); log_hook("RTSP: auth front bind :554 failed"); return NULL; }
    listen(sfd,4);
    log_hook("RTSP: password front listening on :554 (Basic auth -> 127.0.0.1:8554)");
    for(;;){
        int cfd=accept(sfd,NULL,NULL); if(cfd<0) continue;
        pthread_t t; pthread_attr_t at; pthread_attr_init(&at);
        pthread_attr_setstacksize(&at,128*1024);
        if(pthread_create(&t,&at,rtsp_conn_thread,(void*)(intptr_t)cfd)==0) pthread_detach(t);
        else close(cfd);
        pthread_attr_destroy(&at);
    }
    return NULL;
}

__attribute__((constructor))
void init_snap_hook(void) {
    char comm[64] = {0};
    int fd = open("/proc/self/comm", O_RDONLY);
    if (fd >= 0) {
        read(fd, comm, sizeof(comm) - 1);
        close(fd);
    }
    if (strstr(comm, "anyka_ipc")) {
        g_is_ipc = 1;
        /* RTSP password gate: on by default; /etc/config/rtsp_auth starting with '0' disables it.
           Set BEFORE the native server binds :554 so the bind() wrapper can redirect it. */
        g_rtsp_auth_on = 1;
        { FILE *f = fopen("/etc/config/rtsp_auth", "r"); if (f) { int c = fgetc(f); if (c == '0') g_rtsp_auth_on = 0; fclose(f); } }
        install_gpio_hook();
        install_alarm_hook();
        install_venc_guard();
        install_jpeg_keep();
        install_telnet_guard();

        pthread_t tid1, tid3, tid4, tid5;
        pthread_create(&tid1, NULL, snap_thread, NULL);
        pthread_detach(tid1);
        pthread_create(&tid3, NULL, boot_worker, NULL);
        pthread_detach(tid3);
        pthread_create(&tid4, NULL, auto_night_worker, NULL);
        pthread_detach(tid4);
        pthread_create(&tid5, NULL, snapshot_worker, NULL);
        pthread_detach(tid5);
        pthread_t tid6;
        pthread_attr_t a6; pthread_attr_init(&a6);
        pthread_attr_setstacksize(&a6, 1024 * 1024);   /* big stack: native record fns need it */
        pthread_create(&tid6, &a6, motion_worker, NULL);
        pthread_detach(tid6);
        pthread_attr_destroy(&a6);
        pthread_t tid7;
        pthread_create(&tid7, NULL, wifi_chime_worker, NULL);
        pthread_detach(tid7);
        pthread_t tid8; pthread_attr_t a8; pthread_attr_init(&a8);
        pthread_attr_setstacksize(&a8, 512 * 1024);
        pthread_create(&tid8, &a8, image_apply_worker, NULL);
        pthread_detach(tid8); pthread_attr_destroy(&a8);
        pthread_t tid9;
        pthread_create(&tid9, NULL, talk_thread, NULL);
        pthread_detach(tid9);
        pthread_t tidq;
        if (pthread_create(&tidq, NULL, quality_worker, NULL) == 0) pthread_detach(tidq);
        if (g_rtsp_auth_on) {
            pthread_t tidr;
            pthread_create(&tidr, NULL, rtsp_auth_thread, NULL);
            pthread_detach(tidr);
        }
    }
}
