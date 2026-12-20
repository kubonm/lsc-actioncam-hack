#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <linux/input.h>

#define EVENT_DEVICE "/dev/input/event0"
#define LED_SYSFS "/sys/class/leds/state_led/brightness"

static void flash_led(int times, int ms) {
    for (int i = 0; i < times; i++) {
        system("echo 1 > " LED_SYSFS " 2>/dev/null");
        usleep(ms * 1000);
        system("echo 0 > " LED_SYSFS " 2>/dev/null");
        usleep(ms * 1000);
    }
    system("echo 1 > " LED_SYSFS " 2>/dev/null");
}

int main(void) {
    int fd = open(EVENT_DEVICE, O_RDONLY);
    if (fd < 0) {
        perror("Failed to open " EVENT_DEVICE);
        return 1;
    }

    struct input_event ev;
    time_t press_time = 0;

    printf("[button_daemon] Monitoring %s for button events...\n", EVENT_DEVICE);

    while (read(fd, &ev, sizeof(ev)) > 0) {
        if (ev.type == EV_KEY) {
            if (ev.value == 1) {
                /* Button pressed */
                press_time = time(NULL);
                printf("[button_daemon] Button down at %ld\n", press_time);
            } else if (ev.value == 0 && press_time > 0) {
                /* Button released */
                time_t release_time = time(NULL);
                int duration = (int)(release_time - press_time);
                printf("[button_daemon] Button released after %d seconds\n", duration);
                press_time = 0;

                if (duration >= 15) {
                    /* Factory Reset */
                    printf("[button_daemon] Action: Factory Reset (>= 15s)\n");
                    /* Delete first: buttond reboots about a second after the same release.
                       Without master_pass the login is the default one again. */
                    system("rm -f /etc/config/_ak39_factory.ini /etc/config/shadow /etc/config/master_pass; sync");
                    flash_led(10, 80);
                    system("echo 'button held 15 s, password reset' > /etc/config/.reboot_why; sync; sleep 1; reboot &");
                } else if (duration >= 7) {
                    /* Emergency Telnet Enable */
                    printf("[button_daemon] Action: Enable Telnet (>= 7s)\n");
                    system("killall telnetd 2>/dev/null; telnetd &");
                    flash_led(3, 200);
                } else if (duration >= 1) {
                    /* Short press (toggle LED or chime) */
                    printf("[button_daemon] Short press (%d s)\n", duration);
                    flash_led(1, 150);
                }
            }
        }
    }

    close(fd);
    return 0;
}
