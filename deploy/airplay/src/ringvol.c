/* ringvol - volume keys + LED ring volume bar for DingDong mini2.
 *
 * Reads /dev/input/event0 (mtk-kpd) and event1 (gpio-keys), adjusts the
 * codec DAC Master Volume (numid 15, 0..34) on the volume keys and shows
 * a 12-LED bar on /dev/leds_control for two seconds.
 *
 * Volume has 12 discrete levels matching the 12 ring LEDs, so every key
 * press adds or removes exactly one lit LED (stock-style bar). Each level
 * maps onto the codec's 0..34 DAC range.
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
#define LEDS_EN "/sys/bus/i2c/devices/1-003f/leds_en"
#define VOL_NUMID 15
#define VOL_MAX 34
#define VOL_LEVELS 12
#define BAR_HOLD_MS 2000
#define DEDUP_MS 150

/* Map the 12 bar levels onto the DAC's 0..34 steps (0 = silent, 12 = max). */
static int level_to_dac(int level) {
    if (level <= 0)
        return 0;
    if (level >= VOL_LEVELS)
        return VOL_MAX;
    return (level * VOL_MAX + VOL_LEVELS / 2) / VOL_LEVELS;
}

static int dac_to_level(int vol) {
    if (vol <= 0)
        return 0;
    if (vol >= VOL_MAX)
        return VOL_LEVELS;
    return (vol * VOL_LEVELS + VOL_MAX / 2) / VOL_MAX;
}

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

static void write_str(const char *path, const char *s) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        if (write(fd, s, strlen(s)) < 0) {
            /* best effort */
        }
        close(fd);
    }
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

    write_str(LEDS_EN, "0");
}

static void led_show_volume(int level) {
    unsigned char pkt[48];
    int lit = level;
    int i;

    if (lit < 0)
        lit = 0;
    if (lit > VOL_LEVELS)
        lit = VOL_LEVELS;

    memset(pkt, 0, sizeof(pkt));
    pkt[0] = 35; /* delay */
    pkt[1] = 0;  /* repeat 0 = stay until replaced */
    pkt[2] = 1;  /* frames */
    pkt[3] = 0;  /* mode: play */
    /* One solid colour (amber) so unlit LEDs stay clearly dark. */
    for (i = 0; i < lit; i++) {
        unsigned char *px = &pkt[12 + i * 3];
        px[0] = 0;   /* B, hardware order BGR */
        px[1] = 140; /* G */
        px[2] = 255; /* R */
    }
    write_str(LEDS_EN, "1");
    led_write(pkt, sizeof(pkt));
    printf("level=%d dac=%d bar=%d/12\n", level, level_to_dac(level), lit);
    fflush(stdout);
}

static int read_volume(void) {
    FILE *p = popen("amixer -c 0 cget numid=15 2>/dev/null", "r");
    char line[512];
    int val = -1;

    if (!p)
        return -1;
    while (fgets(line, sizeof(line), p)) {
        char *s = strstr(line, ": values=");
        if (s) {
            int v;
            if (sscanf(s, ": values=%d", &v) == 1)
                val = v;
        }
    }
    pclose(p);
    return val;
}

static int set_volume(int vol) {
    char cmd[128];
    int rc;

    if (vol < 0)
        vol = 0;
    if (vol > VOL_MAX)
        vol = VOL_MAX;
    snprintf(cmd, sizeof(cmd),
             "amixer -c 0 cset numid=%d %d >/dev/null 2>&1", VOL_NUMID, vol);
    rc = system(cmd);
    return rc == 0 ? vol : -1;
}

static void handle_key(int code, long *deadline) {
    int vol = read_volume();
    int level;

    if (vol < 0)
        vol = 30;
    level = dac_to_level(vol);
    if (code == KEY_VOLUMEUP) {
        if (level < VOL_LEVELS)
            level++;
    } else {
        if (level > 0)
            level--;
    }
    vol = set_volume(level_to_dac(level));
    if (vol >= 0) {
        led_show_volume(level);
        *deadline = now_ms() + BAR_HOLD_MS;
    }
}

static int open_input(const char *path) {
    return open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
}

static void run_test(int level) {
    int vol;

    if (level < 0)
        level = 0;
    if (level > VOL_LEVELS)
        level = VOL_LEVELS;
    vol = set_volume(level_to_dac(level));
    if (vol < 0) {
        fprintf(stderr, "failed to set volume\n");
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
