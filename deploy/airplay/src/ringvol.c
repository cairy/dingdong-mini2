/* ringvol - volume keys + LED ring volume bar for DingDong mini2.
 *
 * Reads /dev/input/event0 (mtk-kpd) and event1 (gpio-keys), adjusts the
 * device-side software volume and shows a 12-LED bar on /dev/leds_control
 * for two seconds.
 *
 * Volume is stored as 12 discrete levels matching the 12 ring LEDs, so
 * every key press adds or removes exactly one lit LED (stock-style bar):
 *   level 0      = mute (single dim blue LED as feedback)
 *   level 1..12  = -22 dB .. 0 dB in 2 dB steps
 * The level is written to VOLUME_LEVEL_FILE and applied by shairport-sync's
 * patched loudness stage (DINGDONG_EQ_DEVICE_VOLUME).
 *
 * Note: the mixer's "DAC Master Volume" (numid 15) belongs to the TAS5751
 * driver and does nothing on this board (chip absent, measured no level
 * change); "Audio Amp Playback Volume" (numid 16) only has 8 coarse 2 dB
 * steps, so software gain gives a clean 12-step bar.
 *
 * The kernel driver leaves the ring's enable GPIO high from probe, so we
 * only write frames and never touch leds_en (writing that sysfs node makes
 * the driver pulse the enable GPIO low for 100 ms, blanking the whole ring).
 *
 * Usage:
 *   ringvol            run daemon
 *   ringvol test L     set level L (0..12), show bar for 2 s, turn off
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <poll.h>
#include <linux/input.h>

#define LED_DEV "/dev/leds_control"
#define VOLUME_LEVEL_FILE "/data/opt/shairport/run/volume.level"
#define VOL_LEVELS 12
#define VOL_DEFAULT VOL_LEVELS
#define BAR_HOLD_MS 2000
#define DEDUP_MS 150

static volatile sig_atomic_t stop_flag = 0;

static void on_signal(int sig) {
    (void)sig;
    stop_flag = 1;
}

static long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void led_write(const unsigned char *buf, size_t len) {
    int fd = open(LED_DEV, O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        if (write(fd, buf, len) < 0) {
            /* best effort */
        }
        close(fd);
    }
}

static void led_off(void) {
    unsigned char black[48];
    unsigned char stop[12];

    memset(black, 0, sizeof(black));
    black[0] = 35; /* delay in 10 ms units */
    black[1] = 1;  /* repeat */
    black[2] = 1;  /* frames */
    black[3] = 0;  /* mode: play frame */
    led_write(black, sizeof(black));

    memset(stop, 0, sizeof(stop));
    stop[0] = 1;
    stop[1] = 0;
    stop[2] = 0;
    stop[3] = 1; /* mode: stop animation */
    led_write(stop, sizeof(stop));
}

static void led_show_volume(int level) {
    unsigned char pkt[48];
    int i;

    if (level < 0)
        level = 0;
    if (level > VOL_LEVELS)
        level = VOL_LEVELS;

    memset(pkt, 0, sizeof(pkt));
    pkt[0] = 35; /* delay */
    pkt[1] = 0;  /* repeat 0 = stay until replaced */
    pkt[2] = 1;  /* frames */
    pkt[3] = 0;  /* mode: play */
    if (level == 0) {
        /* Single dim blue LED so mute is visibly different from "off". */
        pkt[12 + 0] = 120; /* B, hardware order BGR */
        pkt[12 + 1] = 0;   /* G */
        pkt[12 + 2] = 0;   /* R */
    } else {
        /* One solid colour (amber) so unlit LEDs stay clearly dark. */
        for (i = 0; i < level; i++) {
            unsigned char *px = &pkt[12 + i * 3];
            px[0] = 0;   /* B */
            px[1] = 140; /* G */
            px[2] = 255; /* R */
        }
    }
    led_write(pkt, sizeof(pkt));
    printf("level=%d bar=%d/12\n", level, level);
    fflush(stdout);
}

static int read_level(void) {
    FILE *f = fopen(VOLUME_LEVEL_FILE, "r");
    int level = VOL_DEFAULT;

    if (f) {
        if (fscanf(f, "%d", &level) != 1)
            level = VOL_DEFAULT;
        fclose(f);
    }
    if (level < 0)
        level = 0;
    if (level > VOL_LEVELS)
        level = VOL_LEVELS;
    return level;
}

static int write_level(int level) {
    char tmp[256];
    FILE *f;

    if (level < 0)
        level = 0;
    if (level > VOL_LEVELS)
        level = VOL_LEVELS;

    snprintf(tmp, sizeof(tmp), "%s.tmp", VOLUME_LEVEL_FILE);
    f = fopen(tmp, "w");
    if (!f)
        return -1;
    if (fprintf(f, "%d\n", level) < 0) {
        fclose(f);
        remove(tmp);
        return -1;
    }
    fflush(f);
    fclose(f);
    if (rename(tmp, VOLUME_LEVEL_FILE) != 0) {
        remove(tmp);
        return -1;
    }
    return level;
}

static void handle_key(int code, long *deadline) {
    int level = read_level();

    if (code == KEY_VOLUMEUP) {
        if (level < VOL_LEVELS)
            level++;
    } else {
        if (level > 0)
            level--;
    }
    if (write_level(level) >= 0) {
        led_show_volume(level);
        *deadline = now_ms() + BAR_HOLD_MS;
    }
}

static int open_input(const char *path) {
    return open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
}

static void run_test(int level) {
    if (level < 0)
        level = 0;
    if (level > VOL_LEVELS)
        level = VOL_LEVELS;
    if (write_level(level) < 0) {
        fprintf(stderr, "failed to write level\n");
        return;
    }
    led_show_volume(level);
    usleep(BAR_HOLD_MS * 1000);
    led_off();
}

int main(int argc, char **argv) {
    int fds[2];
    struct pollfd pfd[2];
    long deadline = 0;
    int last_code = -1;
    long last_time = 0;
    int i;

    if (argc >= 3 && strcmp(argv[1], "test") == 0) {
        run_test(atoi(argv[2]));
        return 0;
    }

    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGHUP, SIG_IGN);

    if (access(VOLUME_LEVEL_FILE, F_OK) != 0)
        write_level(VOL_DEFAULT);

    led_off();

    fds[0] = open_input("/dev/input/event0");
    fds[1] = open_input("/dev/input/event1");
    for (i = 0; i < 2; i++) {
        pfd[i].fd = fds[i];
        pfd[i].events = POLLIN;
        pfd[i].revents = 0;
    }

    while (!stop_flag) {
        int timeout = -1;
        int n;

        if (deadline > 0) {
            long rem = deadline - now_ms();
            if (rem <= 0) {
                led_off();
                deadline = 0;
                continue;
            }
            timeout = (int)rem;
        }
        n = poll(pfd, 2, timeout);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (n == 0) {
            if (deadline > 0 && now_ms() >= deadline) {
                led_off();
                deadline = 0;
            }
            continue;
        }
        for (i = 0; i < 2; i++) {
            if (!(pfd[i].revents & POLLIN))
                continue;
            for (;;) {
                struct input_event evs[16];
                ssize_t rd = read(pfd[i].fd, evs, sizeof(evs));
                int cnt, k;

                if (rd <= 0)
                    break;
                cnt = (int)(rd / sizeof(struct input_event));
                for (k = 0; k < cnt; k++) {
                    struct input_event *ev = &evs[k];
                    int code;
                    long t;

                    if (ev->type != EV_KEY || ev->value != 1)
                        continue;
                    code = ev->code;
                    if (code != KEY_VOLUMEUP && code != KEY_MUTE &&
                        code != KEY_VOLUMEDOWN)
                        continue;
                    t = now_ms();
                    if (code == last_code && (t - last_time) < DEDUP_MS)
                        continue;
                    last_code = code;
                    last_time = t;
                    handle_key(code, &deadline);
                }
            }
        }
    }

    led_off();
    for (i = 0; i < 2; i++) {
        if (fds[i] >= 0)
            close(fds[i]);
    }
    return 0;
}
