/* ringvol - volume keys, moon key, LED ring and sleep control for DingDong mini2.
 *
 * Reads /dev/input/event0 (mtk-kpd) and event1 (gpio-keys), adjusts the
 * device-side software volume and shows a 12-LED bar on /dev/leds_control
 * for two seconds.
 *
 * Volume is stored as 12 discrete levels matching the 12 ring LEDs, so
 * every key press adds or removes exactly one lit LED (stock-style bar):
 *   level 1..12  = -22 dB .. 0 dB in 2 dB steps
 *   muted        = separate "muted" flag file, single low-bright LED
 * The level is written to VOLUME_LEVEL_FILE and applied by shairport-sync's
 * patched loudness stage. The mute flag and sleeping flag are read by the
 * patched ALSA backend / boot script.
 *
 * Moon key (default key code in /data/etc/ringvol.conf):
 *   short press while playing   = mute / unmute
 *   short press while idle      = enter sleep (stop AirPlay) + sleep LED
 *   short press while sleeping  = wake (start AirPlay) + volume bar
 *   long press                  = reset volume to 12 (and wake/unmute)
 * If a muted stream ends, sleep is entered after mute_sleep_delay_seconds.
 *
 * Sleep LED: single low-bright LED at sleep_led_index (default 8, the LED
 * next to the moon key), RGB default 3/3/3. During the configured night
 * window (default 22:00-07:00) it turns completely off after
 * night_off_minutes (default 10) of sleep.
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
 *   ringvol test L     set level L (1..12), show bar for 2 s, turn off
 *   ringvol hook playing|stopped   playback state hook (run by shairport-sync)
 */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define LED_DEV "/dev/leds_control"
#define RUN_DIR "/data/opt/shairport/run"
#define VOLUME_LEVEL_FILE RUN_DIR "/volume.level"
#define MUTED_FILE RUN_DIR "/muted"
#define SLEEPING_FILE RUN_DIR "/sleeping"
#define PLAYBACK_STATE_FILE RUN_DIR "/playback.state"
#define RINGVOL_CONFIG_FILE "/data/etc/ringvol.conf"
#define AIRPLAY_HOOK "/data/etc/boot.d/90-airplay.sh"

#define VOL_LEVELS 12
#define VOL_DEFAULT VOL_LEVELS
#define BAR_HOLD_MS 2000
#define DEDUP_MS 150
#define TICK_MS 200
#define STATE_POLL_MS 150

typedef struct {
    int night_start_min; /* minutes after midnight */
    int night_end_min;
    int night_off_minutes;
    int mute_sleep_delay_seconds;
    int long_press_ms;
    int moon_key;
    int o_key;
    int sleep_led_r;
    int sleep_led_g;
    int sleep_led_b;
    int sleep_led_index;       /* LED ring position 0..11; 8 = next to moon key */
} ringvol_config;

static ringvol_config cfg = {
    22 * 60, 7 * 60, 10, 5, 1500, 248, 249, 3, 3, 3, 8
};

static volatile sig_atomic_t stop_flag = 0;
static int playing = 0;
static int muted = 0;
static int sleeping = 0;
static time_t sleep_start_epoch = 0;
static long bar_deadline = 0;
static long sleep_grace_deadline = 0;
static long moon_down_ms = 0;
static int moon_down_tracking = 0;
static int moon_long_fired = 0;
static int steady_shown = -1; /* -1 unknown, 0 off, 1 single blue */
static long next_state_poll_ms = 0;

static void on_signal(int sig) {
    (void)sig;
    stop_flag = 1;
}

static long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void logmsg(const char *fmt, ...) {
    va_list ap;
    printf("[ringvol] ");
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
}

static char *trim(char *s) {
    char *e;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')
        s++;
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n'))
        *--e = '\0';
    return s;
}

static int parse_hhmm(const char *v, int *out_min) {
    int h, m;
    if (sscanf(v, "%d:%d", &h, &m) != 2)
        return -1;
    if (h < 0 || h > 23 || m < 0 || m > 59)
        return -1;
    *out_min = h * 60 + m;
    return 0;
}

static void load_config(void) {
    FILE *f = fopen(RINGVOL_CONFIG_FILE, "r");
    char line[256];

    if (!f) {
        logmsg("config %s not found, using defaults", RINGVOL_CONFIG_FILE);
        return;
    }
    while (fgets(line, sizeof(line), f)) {
        char *eq, *k, *v;
        char *hash = strchr(line, '#');
        if (hash)
            *hash = '\0';
        eq = strchr(line, '=');
        if (!eq)
            continue;
        *eq = '\0';
        k = trim(line);
        v = trim(eq + 1);
        if (*v == '"') {
            size_t n = strlen(v);
            if (n >= 2 && v[n - 1] == '"') {
                v[n - 1] = '\0';
                v++;
            }
        }
        if (!strcmp(k, "night_start")) {
            int m;
            if (parse_hhmm(v, &m) == 0)
                cfg.night_start_min = m;
            else
                logmsg("bad night_start '%s', keeping default", v);
        } else if (!strcmp(k, "night_end")) {
            int m;
            if (parse_hhmm(v, &m) == 0)
                cfg.night_end_min = m;
            else
                logmsg("bad night_end '%s', keeping default", v);
        } else if (!strcmp(k, "night_off_minutes")) {
            cfg.night_off_minutes = atoi(v);
        } else if (!strcmp(k, "mute_sleep_delay_seconds")) {
            cfg.mute_sleep_delay_seconds = atoi(v);
        } else if (!strcmp(k, "long_press_ms")) {
            cfg.long_press_ms = atoi(v);
        } else if (!strcmp(k, "moon_key")) {
            cfg.moon_key = atoi(v);
        } else if (!strcmp(k, "o_key")) {
            cfg.o_key = atoi(v);
        } else if (!strcmp(k, "sleep_led_index")) {
            cfg.sleep_led_index = atoi(v);
        } else if (!strcmp(k, "sleep_led_r")) {
            cfg.sleep_led_r = atoi(v);
        } else if (!strcmp(k, "sleep_led_g")) {
            cfg.sleep_led_g = atoi(v);
        } else if (!strcmp(k, "sleep_led_b")) {
            cfg.sleep_led_b = atoi(v);
        }
    }
    fclose(f);
    if (cfg.night_off_minutes < 0)
        cfg.night_off_minutes = 0;
    if (cfg.mute_sleep_delay_seconds < 0)
        cfg.mute_sleep_delay_seconds = 0;
    if (cfg.long_press_ms < 200)
        cfg.long_press_ms = 200;
    if (cfg.sleep_led_r < 0) cfg.sleep_led_r = 0;
    if (cfg.sleep_led_r > 255) cfg.sleep_led_r = 255;
    if (cfg.sleep_led_g < 0) cfg.sleep_led_g = 0;
    if (cfg.sleep_led_g > 255) cfg.sleep_led_g = 255;
    if (cfg.sleep_led_b < 0) cfg.sleep_led_b = 0;
    if (cfg.sleep_led_b > 255) cfg.sleep_led_b = 255;
    if (cfg.sleep_led_index < 0) cfg.sleep_led_index = 0;
    if (cfg.sleep_led_index >= VOL_LEVELS) cfg.sleep_led_index = VOL_LEVELS - 1;
}

static void led_write(const unsigned char *buf, size_t len) {
    int fd = open(LED_DEV, O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        if (write(fd, buf, len) < 0)
            logmsg("led write failed: %s", strerror(errno));
        close(fd);
    } else {
        logmsg("led open failed: %s", strerror(errno));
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

static void led_show_single_at(int idx) {
    unsigned char pkt[48];

    if (idx < 0)
        idx = 0;
    if (idx >= VOL_LEVELS)
        idx = VOL_LEVELS - 1;
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = 35;
    pkt[1] = 0;
    pkt[2] = 1;
    pkt[3] = 0;
    /* Hardware order is BGR; config uses RGB. */
    pkt[12 + idx * 3 + 0] = (unsigned char)cfg.sleep_led_b;
    pkt[12 + idx * 3 + 1] = (unsigned char)cfg.sleep_led_g;
    pkt[12 + idx * 3 + 2] = (unsigned char)cfg.sleep_led_r;
    led_write(pkt, sizeof(pkt));
}

static void led_show_single_blue(void) {
    led_show_single_at(cfg.sleep_led_index);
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
        pkt[12 + 0] = (unsigned char)cfg.sleep_led_b;
        pkt[12 + 1] = (unsigned char)cfg.sleep_led_g;
        pkt[12 + 2] = (unsigned char)cfg.sleep_led_r;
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
    if (level <= 0)
        level = 1;
    if (level > VOL_LEVELS)
        level = VOL_LEVELS;
    return level;
}

static int write_level(int level) {
    char tmp[256];
    FILE *f;

    if (level <= 0)
        level = 1;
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

static void write_text_atomic(const char *path, const char *text, int unique_tmp) {
    char tmp[512];
    FILE *f;

    if (unique_tmp)
        snprintf(tmp, sizeof(tmp), "%s.%d.tmp", path, (int)getpid());
    else
        snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    f = fopen(tmp, "w");
    if (!f)
        return;
    fputs(text, f);
    fflush(f);
    fclose(f);
    if (rename(tmp, path) != 0)
        unlink(tmp);
}

static int read_playback_playing(void) {
    FILE *f = fopen(PLAYBACK_STATE_FILE, "r");
    char buf[32];

    if (!f)
        return 0;
    buf[0] = '\0';
    if (!fgets(buf, sizeof(buf), f)) {
        fclose(f);
        return 0;
    }
    fclose(f);
    return strncmp(buf, "playing", 7) == 0;
}

static int read_sleep_flag(time_t *start) {
    FILE *f = fopen(SLEEPING_FILE, "r");
    long v = 0;

    if (!f)
        return 0;
    if (fscanf(f, "%ld", &v) != 1 || v <= 0) {
        struct stat st;
        fclose(f);
        if (stat(SLEEPING_FILE, &st) == 0)
            v = (long)st.st_mtime;
        else
            v = (long)time(NULL);
    } else {
        fclose(f);
    }
    if (start)
        *start = (time_t)v;
    return 1;
}

static void set_muted_file(int on) {
    if (on) {
        int fd = open(MUTED_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd >= 0)
            close(fd);
    } else {
        unlink(MUTED_FILE);
    }
}

static int in_night_window(time_t t) {
    struct tm tmv;
    int mins;

    if (cfg.night_start_min == cfg.night_end_min)
        return 0;
    localtime_r(&t, &tmv);
    mins = tmv.tm_hour * 60 + tmv.tm_min;
    if (cfg.night_start_min < cfg.night_end_min)
        return mins >= cfg.night_start_min && mins < cfg.night_end_min;
    return mins >= cfg.night_start_min || mins < cfg.night_end_min;
}

static int night_sleep_light_due(time_t t) {
    if (sleep_start_epoch <= 0)
        return 0;
    if ((t - sleep_start_epoch) < (time_t)cfg.night_off_minutes * 60)
        return 0;
    /* Turn off if the sleep overlaps the night window (also covers a sleep
     * started just before the window ends, e.g. 06:55 -> off at 07:05). */
    return in_night_window(t) || in_night_window(sleep_start_epoch);
}

static void show_steady(int force) {
    int want;

    if (sleeping)
        want = night_sleep_light_due(time(NULL)) ? 0 : 1;
    else if (muted)
        want = 1;
    else
        want = 0;

    if (!force && want == steady_shown)
        return;
    if (want == 1) {
        led_show_single_blue();
    } else {
        led_off();
        if (sleeping && steady_shown == 1)
            logmsg("sleep light off (night window)");
    }
    steady_shown = want;
}

static void show_bar(int level) {
    led_show_volume(level);
    steady_shown = -1;
    bar_deadline = now_ms() + BAR_HOLD_MS;
}

static void run_airplay_helper(const char *action) {
    pid_t pid = fork();

    if (pid == 0) {
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > 2)
                close(devnull);
        }
        execl("/bin/sh", "sh", AIRPLAY_HOOK, action, (char *)NULL);
        _exit(127);
    } else if (pid < 0) {
        logmsg("fork for airplay helper failed: %s", strerror(errno));
    } else {
        int status = 0;
        logmsg("airplay helper: %s", action);
        /* Wait for the helper so stop cannot race with a quick wake. */
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
            ;
        logmsg("airplay helper done: %s", action);
    }
}

static void enter_sleep(void) {
    char buf[32];

    if (sleeping)
        return;
    sleeping = 1;
    sleep_start_epoch = time(NULL);
    snprintf(buf, sizeof(buf), "%ld\n", (long)sleep_start_epoch);
    write_text_atomic(SLEEPING_FILE, buf, 0);
    if (muted) {
        muted = 0;
        set_muted_file(0);
    }
    playing = 0;
    sleep_grace_deadline = 0;
    write_text_atomic(PLAYBACK_STATE_FILE, "stopped\n", 0);
    bar_deadline = 0;
    logmsg("enter sleep");
    show_steady(1);
    run_airplay_helper("stop");
}

static void wake_state_only(void) {
    if (!sleeping)
        return;
    sleeping = 0;
    sleep_start_epoch = 0;
    unlink(SLEEPING_FILE);
    logmsg("wake from sleep");
}

static void set_muted(int on) {
    if (on == muted)
        return;
    if (on) {
        set_muted_file(1);
        muted = 1;
        sleep_grace_deadline = 0;
        bar_deadline = 0;
        logmsg("mute on");
        show_steady(1);
    } else {
        set_muted_file(0);
        muted = 0;
        sleep_grace_deadline = 0;
        logmsg("mute off");
        show_bar(read_level());
    }
}

static void change_volume(int delta) {
    int level = read_level();

    if (sleeping) {
        level += delta;
        if (level < 1) level = 1;
        if (level > VOL_LEVELS) level = VOL_LEVELS;
        if (write_level(level) >= 0)
            show_bar(level);
        return;
    }
    if (muted) {
        set_muted_file(0);
        muted = 0;
        sleep_grace_deadline = 0;
        logmsg("volume key: unmute");
    }
    level += delta;
    if (level < 1) level = 1;
    if (level > VOL_LEVELS) level = VOL_LEVELS;
    if (write_level(level) >= 0)
        show_bar(level);
}

static void do_moon_short(void) {
    if (sleeping) {
        wake_state_only();
        show_bar(read_level());
        run_airplay_helper("start");
        return;
    }
    if (playing) {
        if (muted)
            set_muted(0);
        else
            set_muted(1);
        return;
    }
    enter_sleep();
}

static void do_moon_long(void) {
    int was_sleeping = sleeping;

    if (muted) {
        set_muted_file(0);
        muted = 0;
        logmsg("long press: unmute");
    }
    if (sleeping)
        wake_state_only();
    sleep_grace_deadline = 0;
    bar_deadline = 0;
    if (write_level(VOL_DEFAULT) >= 0)
        logmsg("long press: volume reset to %d", VOL_DEFAULT);
    show_bar(VOL_DEFAULT);
    if (was_sleeping)
        run_airplay_helper("start");
}

static void poll_playback_state(void) {
    int now_playing = read_playback_playing();
    long now = now_ms();

    if (now < next_state_poll_ms)
        return;
    next_state_poll_ms = now + STATE_POLL_MS;
    if (now_playing == playing)
        return;

    playing = now_playing;
    logmsg("playback %s", playing ? "playing" : "stopped");
    if (playing) {
        sleep_grace_deadline = 0;
        if (sleeping) {
            sleeping = 0;
            sleep_start_epoch = 0;
            unlink(SLEEPING_FILE);
            logmsg("playback while sleeping: waking");
        }
        if (muted) {
            set_muted_file(0);
            muted = 0;
            logmsg("new stream: unmute");
            show_bar(read_level());
        } else if (bar_deadline == 0) {
            show_steady(0);
        }
    } else {
        if (!sleeping && muted) {
            sleep_grace_deadline = now + (long)cfg.mute_sleep_delay_seconds * 1000;
            bar_deadline = 0;
            show_steady(1);
        } else if (!sleeping && bar_deadline == 0) {
            show_steady(0);
        }
    }
}

static void init_state(void) {
    int level;
    time_t start = 0;

    load_config();
    level = read_level();
    write_level(level);

    sleeping = read_sleep_flag(&start) ? 1 : 0;
    sleep_start_epoch = sleeping ? start : 0;
    playing = read_playback_playing();
    muted = (access(MUTED_FILE, F_OK) == 0);

    if (sleeping) {
        playing = 0;
        if (muted) {
            muted = 0;
            set_muted_file(0);
        }
        write_text_atomic(PLAYBACK_STATE_FILE, "stopped\n", 0);
    } else if (!playing && muted) {
        /* Stale mute flag from before a reboot or restart while idle. */
        muted = 0;
        set_muted_file(0);
    }
    logmsg("started: level=%d playing=%d muted=%d sleeping=%d",
           level, playing, muted, sleeping);
    if (bar_deadline == 0)
        show_steady(1);
}

static int open_input(const char *path) {
    return open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
}

static void run_test(int level) {
    if (level < 0)
        level = 0;
    if (level > VOL_LEVELS)
        level = VOL_LEVELS;
    if (level > 0 && write_level(level) < 0) {
        fprintf(stderr, "failed to write level\n");
        return;
    }
    if (level == 0)
        led_show_single_blue();
    else
        led_show_volume(level);
    usleep(BAR_HOLD_MS * 1000);
    led_off();
}

int main(int argc, char **argv) {
    int fds[2];
    struct pollfd pfd[2];
    int last_code = -1;
    long last_time = 0;
    int i;

    if (argc >= 3 && strcmp(argv[1], "hook") == 0) {
        if (strcmp(argv[2], "playing") == 0)
            write_text_atomic(PLAYBACK_STATE_FILE, "playing\n", 1);
        else if (strcmp(argv[2], "stopped") == 0)
            write_text_atomic(PLAYBACK_STATE_FILE, "stopped\n", 1);
        return 0;
    }

    if (argc >= 3 && strcmp(argv[1], "test") == 0) {
        run_test(atoi(argv[2]));
        return 0;
    }

    if (argc >= 3 && strcmp(argv[1], "testidx") == 0) {
        load_config();
        led_show_single_at(atoi(argv[2]));
        usleep(BAR_HOLD_MS * 1000);
        led_off();
        return 0;
    }

    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGHUP, SIG_IGN);

    init_state();

    fds[0] = open_input("/dev/input/event0");
    fds[1] = open_input("/dev/input/event1");
    for (i = 0; i < 2; i++) {
        pfd[i].fd = fds[i];
        pfd[i].events = POLLIN;
        pfd[i].revents = 0;
    }

    while (!stop_flag) {
        long now = now_ms();
        long next = now + TICK_MS;
        int timeout;
        int n;

        if (bar_deadline > 0 && bar_deadline < next)
            next = bar_deadline;
        if (sleep_grace_deadline > 0 && sleep_grace_deadline < next)
            next = sleep_grace_deadline;
        if (moon_down_tracking && !moon_long_fired) {
            long due = moon_down_ms + cfg.long_press_ms;
            if (due < next)
                next = due;
        }
        timeout = (next > now) ? (int)(next - now) : 0;
        if (timeout > TICK_MS)
            timeout = TICK_MS;

        n = poll(pfd, 2, timeout);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            logmsg("poll failed: %s", strerror(errno));
            break;
        }
        if (n > 0) {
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

                        if (ev->type != EV_KEY)
                            continue;
                        code = ev->code;
                        t = now_ms();

                        if (code == cfg.moon_key) {
                            if (ev->value == 1) {
                                moon_down_ms = t;
                                moon_down_tracking = 1;
                                moon_long_fired = 0;
                            } else if (ev->value == 0) {
                                if (moon_down_tracking && !moon_long_fired)
                                    do_moon_short();
                                moon_down_tracking = 0;
                                moon_long_fired = 0;
                            }
                            continue;
                        }
                        if (ev->value != 1)
                            continue;
                        if (code == KEY_VOLUMEUP || code == KEY_MUTE ||
                            code == KEY_VOLUMEDOWN) {
                            if (code == last_code && (t - last_time) < DEDUP_MS)
                                continue;
                            last_code = code;
                            last_time = t;
                            change_volume(code == KEY_VOLUMEUP ? 1 : -1);
                        } else {
                            logmsg("key code=%d down (unhandled)", code);
                        }
                    }
                }
            }
        }

        now = now_ms();
        if (moon_down_tracking && !moon_long_fired &&
            (now - moon_down_ms) >= cfg.long_press_ms) {
            moon_long_fired = 1;
            do_moon_long();
        }
        if (bar_deadline > 0 && now >= bar_deadline) {
            bar_deadline = 0;
            show_steady(1);
        }
        if (sleep_grace_deadline > 0 && now >= sleep_grace_deadline) {
            sleep_grace_deadline = 0;
            if (!playing && muted && !sleeping)
                enter_sleep();
        }
        poll_playback_state();
        if (bar_deadline == 0)
            show_steady(0);
    }

    led_off();
    for (i = 0; i < 2; i++) {
        if (fds[i] >= 0)
            close(fds[i]);
    }
    return 0;
}
