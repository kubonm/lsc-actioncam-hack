/* Factory button handler: reads gpiokeys input events and runs shell actions.
 * Short press (< 3s) -> /etc/config/btn_short.sh
 * Long  press (3-6s) -> /etc/config/btn_long.sh  (7s and 15s: button_daemon)
 * Falls back to built-in actions if the scripts are absent.
 * Usage: buttond [/dev/input/eventN]  (default /dev/input/event0)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <linux/input.h>

static void run(const char *script, const char *builtin) {
    if (access(script, X_OK) == 0) {
        char c[160]; snprintf(c, sizeof(c), "sh %s &", script); system(c);
    } else if (builtin) {
        system(builtin);
    }
}

int main(int argc, char **argv) {
    const char *dev = (argc > 1) ? argv[1] : "/dev/input/event0";
    int fd = open(dev, O_RDONLY);
    if (fd < 0) { /* try event1 */ fd = open("/dev/input/event1", O_RDONLY); }
    if (fd < 0) return 1;

    struct input_event ev;
    time_t press_ts = 0;
    while (read(fd, &ev, sizeof(ev)) == (int)sizeof(ev)) {
        if (ev.type != EV_KEY) continue;
        if (ev.value == 1) {            /* key down */
            press_ts = time(NULL);
        } else if (ev.value == 0 && press_ts) {   /* key up */
            long held = (long)(time(NULL) - press_ts);
            press_ts = 0;
            if (held >= 7) {
                /* 7 s (telnet until restart) and 15 s (password reset) belong to button_daemon */
            } else if (held >= 3) {
                run("/etc/config/btn_long.sh", "echo 'button held 3 s' > /etc/config/.reboot_why; snapcmd PING; sync; sleep 1; reboot");
            } else {
                run("/etc/config/btn_short.sh", "snapcmd PING");
            }
        }
    }
    close(fd);
    return 0;
}
