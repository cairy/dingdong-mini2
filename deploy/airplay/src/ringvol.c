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
 * O key (independent ambient lighting):
 *   short press = toggle light on/off (persisted in lighting.conf)
 *   long press  = cycle light effect and turn light on
 *   Light effects (full ring): nightlight, breathe, rainbow, comet, candle,
 *   music (3-band reactive ring driven by shairport's audio meter file).
 *   When the light is on it keeps running while sleeping/muted; state
 *   feedback temporarily overlays it instead of replacing it for good.
 *   Optional light_only_when_playing=1 turns the whole ring completely off
 *   while AirPlay is idle/paused (overrides all effects incl. music base).
 *
 * Feedback has two independent settings groups in ringvol.conf:
 *   volume feedback  - amber 12-LED volume bar (enabled, brightness, hold)
 *   status feedback  - mute/sleep single LED (enabled, brightness)
 * Old combined feedback_enabled/feedback_brightness keys are still read as
 * fallback when the split keys are absent.
 *
 * A local Unix socket (run/ringvol.sock) lets webctl read status and change
 * light/feedback settings while ringvol remains the only LED controller.
 *
 * Usage:
 *   ringvol            run daemon
 *   ringvol test L     set level L (1..12), show bar, turn off
 *   ringvol testidx N  show single sleep LED at index N
 *   ringvol testmode MODE [MS] [BRIGHTNESS]   preview a light effect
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
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define LED_DEV "/dev/leds_control"
#define RUN_DIR "/data/opt/shairport/run"
#define VOLUME_LEVEL_FILE RUN_DIR "/volume.level"
#define MUTED_FILE RUN_DIR "/muted"
#define SLEEPING_FILE RUN_DIR "/sleeping"
#define PLAYBACK_STATE_FILE RUN_DIR "/playback.state"
#define AUDIO_METER_FILE "/tmp/dingdong.audio.meter"
#define CONTROL_SOCKET RUN_DIR "/ringvol.sock"
#define RINGVOL_CONFIG_FILE "/data/etc/ringvol.conf"
#define LIGHTING_CONFIG_FILE "/data/etc/lighting.conf"
#define AIRPLAY_HOOK "/data/etc/boot.d/90-airplay.sh"

#define VOL_LEVELS 12
#define VOL_DEFAULT VOL_LEVELS
#define BAR_HOLD_MS 2000
#define DEDUP_MS 150
#define TICK_MS 200
#define FRAME_MS 50
#define STATE_POLL_MS 150
#define STATE_FLASH_MS 1500
#define LIGHT_MODE_MAX 24
#define LIGHT_MODE_COUNT 6
#define LIGHT_DEFAULT_MODE "nightlight"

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
    int volume_feedback_enabled;
    int volume_feedback_brightness; /* 0..100 percent */
    int status_feedback_enabled;
    int status_feedback_brightness; /* 0..100 percent */
    int legacy_feedback_enabled;    /* old combined keys, fallback only */
    int legacy_feedback_brightness;
    int bar_hold_ms;
    int light_enabled;
    int light_only_when_playing; /* 1 = ring fully off unless playing */
    int light_brightness;      /* 1..100 percent */
    int light_speed;           /* 25..200 percent */
    int light_color[LIGHT_MODE_COUNT][3]; /* per-effect main RGB 0..255 */
    char light_mode[LIGHT_MODE_MAX];
} ringvol_config;

static const char *const light_modes[LIGHT_MODE_COUNT] = {
    "nightlight", "breathe", "rainbow", "comet", "candle", "music"
};

/* Per-effect main color defaults. Single-color effects emit this directly;
 * rainbow/music use it as an overall channel tint (255,255,255 = neutral). */
static const int light_color_defaults[LIGHT_MODE_COUNT][3] = {
    { 255, 140, 45 },   /* nightlight: warm low glow */
    { 255, 150, 55 },   /* breathe: warm glow */
    { 255, 255, 255 },  /* rainbow: neutral tint */
    { 255, 155, 60 },   /* comet: base + whitened head */
    { 255, 220, 0 },    /* candle: saturated warm yellow */
    { 255, 255, 255 }   /* music: neutral tint over 3 fixed bands */
};

static ringvol_config cfg;

static volatile sig_atomic_t stop_flag = 0;
static volatile sig_atomic_t reload_flag = 0;
static int playing = 0;
static int muted = 0;
static int sleeping = 0;
static time_t sleep_start_epoch = 0;
static long bar_deadline = 0;
static int bar_level = VOL_DEFAULT;
static long state_flash_deadline = 0;
static long sleep_grace_deadline = 0;
static long moon_down_ms = 0;
static int moon_down_tracking = 0;
static int moon_long_fired = 0;
static long o_down_ms = 0;
static int o_down_tracking = 0;
static int o_long_fired = 0;
static long next_state_poll_ms = 0;
static int pending_helper_action = 0; /* 1 = stop, 2 = start, 3 = restart AirPlay */

static void on_signal(int sig) {
    (void)sig;
    stop_flag = 1;
}

static void on_reload_signal(int sig) {
    (void)sig;
    reload_flag = 1;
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

static void config_defaults(void) {
    int i;
    memset(&cfg, 0, sizeof(cfg));
    cfg.night_start_min = 22 * 60;
    cfg.night_end_min = 7 * 60;
    cfg.night_off_minutes = 10;
    cfg.mute_sleep_delay_seconds = 5;
    cfg.long_press_ms = 1500;
    cfg.moon_key = 249;
    cfg.o_key = 237;
    cfg.sleep_led_r = 3;
    cfg.sleep_led_g = 3;
    cfg.sleep_led_b = 3;
    cfg.sleep_led_index = 8;
    cfg.volume_feedback_enabled = -1;      /* -1 = not set yet */
    cfg.volume_feedback_brightness = -1;
    cfg.status_feedback_enabled = -1;
    cfg.status_feedback_brightness = -1;
    cfg.legacy_feedback_enabled = -1;
    cfg.legacy_feedback_brightness = -1;
    cfg.bar_hold_ms = BAR_HOLD_MS;
    cfg.light_enabled = 0;
    cfg.light_only_when_playing = 0;
    cfg.light_brightness = 20;
    cfg.light_speed = 100;
    for (i = 0; i < LIGHT_MODE_COUNT; i++) {
        cfg.light_color[i][0] = light_color_defaults[i][0];
        cfg.light_color[i][1] = light_color_defaults[i][1];
        cfg.light_color[i][2] = light_color_defaults[i][2];
    }
    snprintf(cfg.light_mode, sizeof(cfg.light_mode), "%s", LIGHT_DEFAULT_MODE);
}

static int light_mode_index(const char *name) {
    int i;
    for (i = 0; i < LIGHT_MODE_COUNT; i++) {
        if (strcmp(name, light_modes[i]) == 0)
            return i;
    }
    return -1;
}

static int parse_int_strict(const char *s, int *out) {
    char *end = NULL;
    long v;
    if (!s || !*s)
        return -1;
    errno = 0;
    v = strtol(s, &end, 10);
    if (errno != 0 || !end || *end != '\0')
        return -1;
    if (v < -1000000 || v > 1000000)
        return -1;
    *out = (int)v;
    return 0;
}

static void parse_config_file(const char *path) {
    FILE *f = fopen(path, "r");
    char line[256];

    if (!f) {
        logmsg("config %s not found, skipping", path);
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
        } else if (!strcmp(k, "volume_feedback_enabled")) {
            cfg.volume_feedback_enabled = atoi(v) ? 1 : 0;
        } else if (!strcmp(k, "volume_feedback_brightness")) {
            cfg.volume_feedback_brightness = atoi(v);
        } else if (!strcmp(k, "status_feedback_enabled")) {
            cfg.status_feedback_enabled = atoi(v) ? 1 : 0;
        } else if (!strcmp(k, "status_feedback_brightness")) {
            cfg.status_feedback_brightness = atoi(v);
        } else if (!strcmp(k, "feedback_enabled")) {
            cfg.legacy_feedback_enabled = atoi(v) ? 1 : 0;
        } else if (!strcmp(k, "feedback_brightness")) {
            cfg.legacy_feedback_brightness = atoi(v);
        } else if (!strcmp(k, "bar_hold_ms")) {
            cfg.bar_hold_ms = atoi(v);
        } else if (!strcmp(k, "light_enabled")) {
            cfg.light_enabled = atoi(v) ? 1 : 0;
        } else if (!strcmp(k, "light_only_when_playing")) {
            cfg.light_only_when_playing = atoi(v) ? 1 : 0;
        } else if (!strncmp(k, "light_color_", 12)) {
            int r, g, b, idx;
            char extra;
            idx = light_mode_index(k + 12);
            if (idx >= 0 && sscanf(v, "%d,%d,%d%c", &r, &g, &b, &extra) == 3) {
                if (r < 0) r = 0;
                if (r > 255) r = 255;
                if (g < 0) g = 0;
                if (g > 255) g = 255;
                if (b < 0) b = 0;
                if (b > 255) b = 255;
                cfg.light_color[idx][0] = r;
                cfg.light_color[idx][1] = g;
                cfg.light_color[idx][2] = b;
            } else {
                logmsg("bad light color '%s', keeping default", v);
            }
        } else if (!strcmp(k, "light_brightness")) {
            cfg.light_brightness = atoi(v);
        } else if (!strcmp(k, "light_speed")) {
            cfg.light_speed = atoi(v);
        } else if (!strcmp(k, "mode") || !strcmp(k, "light_mode")) {
            if (light_mode_index(v) >= 0)
                snprintf(cfg.light_mode, sizeof(cfg.light_mode), "%s", v);
            else
                logmsg("bad light mode '%s', keeping %s", v, cfg.light_mode);
        }
    }
    fclose(f);
}

static void load_config(void) {
    config_defaults();
    parse_config_file(RINGVOL_CONFIG_FILE);
    parse_config_file(LIGHTING_CONFIG_FILE);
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
    if (cfg.volume_feedback_enabled < 0)
        cfg.volume_feedback_enabled = cfg.legacy_feedback_enabled >= 0
            ? (cfg.legacy_feedback_enabled ? 1 : 0) : 1;
    if (cfg.status_feedback_enabled < 0)
        cfg.status_feedback_enabled = cfg.legacy_feedback_enabled >= 0
            ? (cfg.legacy_feedback_enabled ? 1 : 0) : 1;
    if (cfg.volume_feedback_brightness < 0)
        cfg.volume_feedback_brightness = cfg.legacy_feedback_brightness >= 0
            ? cfg.legacy_feedback_brightness : 100;
    if (cfg.status_feedback_brightness < 0)
        cfg.status_feedback_brightness = cfg.legacy_feedback_brightness >= 0
            ? cfg.legacy_feedback_brightness : 100;
    cfg.volume_feedback_enabled = cfg.volume_feedback_enabled ? 1 : 0;
    cfg.status_feedback_enabled = cfg.status_feedback_enabled ? 1 : 0;
    if (cfg.volume_feedback_brightness < 0) cfg.volume_feedback_brightness = 0;
    if (cfg.volume_feedback_brightness > 100) cfg.volume_feedback_brightness = 100;
    if (cfg.status_feedback_brightness < 0) cfg.status_feedback_brightness = 0;
    if (cfg.status_feedback_brightness > 100) cfg.status_feedback_brightness = 100;
    if (cfg.bar_hold_ms < 300) cfg.bar_hold_ms = 300;
    if (cfg.bar_hold_ms > 10000) cfg.bar_hold_ms = 10000;
    cfg.light_enabled = cfg.light_enabled ? 1 : 0;
    cfg.light_only_when_playing = cfg.light_only_when_playing ? 1 : 0;
    if (cfg.light_brightness < 1) cfg.light_brightness = 1;
    if (cfg.light_brightness > 100) cfg.light_brightness = 100;
    if (cfg.light_speed < 25) cfg.light_speed = 25;
    if (cfg.light_speed > 200) cfg.light_speed = 200;
    {
        int ci;
        for (ci = 0; ci < LIGHT_MODE_COUNT; ci++) {
            int cc;
            for (cc = 0; cc < 3; cc++) {
                if (cfg.light_color[ci][cc] < 0)
                    cfg.light_color[ci][cc] = 0;
                if (cfg.light_color[ci][cc] > 255)
                    cfg.light_color[ci][cc] = 255;
            }
        }
    }
    if (light_mode_index(cfg.light_mode) < 0)
        snprintf(cfg.light_mode, sizeof(cfg.light_mode), "%s", LIGHT_DEFAULT_MODE);
}

/* Replace one key in a key=value config while preserving comments and other
 * lines. Written atomically so a crash/restart never leaves a half file. */
static int config_update_file(const char *path, const char *key, const char *value) {
    FILE *in = fopen(path, "r");
    FILE *out;
    char tmp[512];
    char line[512];
    int replaced = 0;
    int last_nl = 1;
    struct stat st;
    mode_t mode = 0644;

    snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, (int)getpid());
    out = fopen(tmp, "w");
    if (!out) {
        logmsg("config write failed for %s: %s", path, strerror(errno));
        if (in)
            fclose(in);
        return -1;
    }
    if (in) {
        if (fstat(fileno(in), &st) == 0)
            mode = st.st_mode & 0777;
        while (fgets(line, sizeof(line), in)) {
            char *p = line;
            size_t len = strlen(line);
            char *eq;
            last_nl = (len > 0 && line[len - 1] == '\n');
            while (*p == ' ' || *p == '\t')
                p++;
            eq = (*p && *p != '#') ? strchr(p, '=') : NULL;
            if (eq) {
                char *end = eq;
                while (end > p && (end[-1] == ' ' || end[-1] == '\t'))
                    end--;
                if ((size_t)(end - p) == strlen(key) &&
                    strncmp(p, key, strlen(key)) == 0) {
                    fprintf(out, "%s = %s\n", key, value);
                    replaced = 1;
                    continue;
                }
            }
            fputs(line, out);
        }
        fclose(in);
    }
    if (!replaced) {
        if (!last_nl)
            fputc('\n', out);
        fprintf(out, "%s = %s\n", key, value);
    }
    fflush(out);
    fchmod(fileno(out), mode);
    if (fclose(out) != 0 || rename(tmp, path) != 0) {
        logmsg("config update failed for %s: %s", path, strerror(errno));
        remove(tmp);
        return -1;
    }
    return 0;
}

static void persist_light_int(const char *key, int value) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%d", value);
    config_update_file(LIGHTING_CONFIG_FILE, key, buf);
}

static void persist_feedback_int(const char *key, int value) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%d", value);
    config_update_file(RINGVOL_CONFIG_FILE, key, buf);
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

static unsigned char last_pkt[48];
static int last_pkt_valid = 0;

/* Frames hold until replaced (repeat=0). Skip identical frames so static
 * modes do not hammer /dev/leds_control. */
static void led_present(const unsigned char *pkt) {
    if (last_pkt_valid && memcmp(last_pkt, pkt, sizeof(last_pkt)) == 0)
        return;
    led_write(pkt, sizeof(last_pkt));
    memcpy(last_pkt, pkt, sizeof(last_pkt));
    last_pkt_valid = 1;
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
    last_pkt_valid = 0;
}

static unsigned char scale_channel(int v, int pct) {
    int val;
    if (v < 0)
        v = 0;
    if (v > 255)
        v = 255;
    if (pct < 0)
        pct = 0;
    if (pct > 100)
        pct = 100;
    val = v * pct / 100;
    if (val < 0)
        val = 0;
    if (val > 255)
        val = 255;
    return (unsigned char)val;
}

/* sRGB (0..255, same space as web preview CSS colours) -> linear PWM duty.
 * Hardware mixes LED channels in linear light, so feeding sRGB values
 * directly makes warm/mixed colours look washed out (e.g. sRGB 255,162,42
 * would emit 1:0.64:0.17 linear instead of 1:0.36:0.02). Light effects use
 * this table so the ring's light matches the colour shown on the web page;
 * indicator/volume-bar LEDs keep raw scaling. */
static const unsigned char srgb_linear[256] = {
      0,   0,   0,   0,   0,   0,   0,   1,   1,   1,   1,   1,   1,   1,   1,   1,
      1,   1,   2,   2,   2,   2,   2,   2,   2,   2,   3,   3,   3,   3,   3,   3,
      4,   4,   4,   4,   4,   5,   5,   5,   5,   6,   6,   6,   6,   7,   7,   7,
      8,   8,   8,   8,   9,   9,   9,  10,  10,  10,  11,  11,  12,  12,  12,  13,
     13,  13,  14,  14,  15,  15,  16,  16,  17,  17,  17,  18,  18,  19,  19,  20,
     20,  21,  22,  22,  23,  23,  24,  24,  25,  25,  26,  27,  27,  28,  29,  29,
     30,  30,  31,  32,  32,  33,  34,  35,  35,  36,  37,  37,  38,  39,  40,  41,
     41,  42,  43,  44,  45,  45,  46,  47,  48,  49,  50,  51,  51,  52,  53,  54,
     55,  56,  57,  58,  59,  60,  61,  62,  63,  64,  65,  66,  67,  68,  69,  70,
     71,  72,  73,  74,  76,  77,  78,  79,  80,  81,  82,  84,  85,  86,  87,  88,
     90,  91,  92,  93,  95,  96,  97,  99, 100, 101, 103, 104, 105, 107, 108, 109,
    111, 112, 114, 115, 116, 118, 119, 121, 122, 124, 125, 127, 128, 130, 131, 133,
    134, 136, 138, 139, 141, 142, 144, 146, 147, 149, 151, 152, 154, 156, 157, 159,
    161, 163, 164, 166, 168, 170, 171, 173, 175, 177, 179, 181, 183, 184, 186, 188,
    190, 192, 194, 196, 198, 200, 202, 204, 206, 208, 210, 212, 214, 216, 218, 220,
    222, 224, 226, 229, 231, 233, 235, 237, 239, 242, 244, 246, 248, 250, 253, 255
};

/* Scale a light-effect colour (sRGB values 0..255) by pct in linear light so
 * hue stays constant while brightness/animations change. */
static unsigned char scale_channel_linear(int v, int pct) {
    int val;
    if (v < 0)
        v = 0;
    if (v > 255)
        v = 255;
    if (pct < 0)
        pct = 0;
    if (pct > 100)
        pct = 100;
    val = ((int)srgb_linear[v] * pct + 50) / 100;
    if (val > 255)
        val = 255;
    return (unsigned char)val;
}

static void pkt_init(unsigned char *pkt) {
    memset(pkt, 0, 48);
    pkt[0] = 35; /* delay in 10 ms units */
    pkt[1] = 0;  /* repeat 0 = stay until replaced */
    pkt[2] = 1;  /* frames */
    pkt[3] = 0;  /* mode: play */
}

/* Hardware order is BGR; callers pass RGB. */
static void pkt_set_rgb(unsigned char *pkt, int idx, int r, int g, int b, int pct) {
    if (idx < 0 || idx >= VOL_LEVELS)
        return;
    pkt[12 + idx * 3 + 0] = scale_channel(b, pct);
    pkt[12 + idx * 3 + 1] = scale_channel(g, pct);
    pkt[12 + idx * 3 + 2] = scale_channel(r, pct);
}

/* Same packet layout, but callers pass web-preview sRGB colours that are
 * converted to linear LED duty and scaled there (hue preserved). */
static void pkt_set_rgb_linear(unsigned char *pkt, int idx, int r, int g, int b, int pct) {
    if (idx < 0 || idx >= VOL_LEVELS)
        return;
    pkt[12 + idx * 3 + 0] = scale_channel_linear(b, pct);
    pkt[12 + idx * 3 + 1] = scale_channel_linear(g, pct);
    pkt[12 + idx * 3 + 2] = scale_channel_linear(r, pct);
}

static void render_indicator_packet(unsigned char *pkt) {
    pkt_init(pkt);
    pkt_set_rgb(pkt, cfg.sleep_led_index, cfg.sleep_led_r, cfg.sleep_led_g,
                cfg.sleep_led_b, cfg.status_feedback_brightness);
}

static void render_volume_bar_packet(unsigned char *pkt, int level) {
    int i;
    if (level < 0)
        level = 0;
    if (level > VOL_LEVELS)
        level = VOL_LEVELS;
    if (level == 0) {
        /* Muted-level hint uses the single status LED settings. */
        render_indicator_packet(pkt);
        return;
    }
    pkt_init(pkt);
    /* One solid colour (amber) so unlit LEDs stay clearly dark. */
    for (i = 0; i < level; i++)
        pkt_set_rgb(pkt, i, 255, 140, 0, cfg.volume_feedback_brightness);
}

static void render_black_packet(unsigned char *pkt) {
    pkt_init(pkt);
}

/* Show the unfiltered debug sleep LED (used by testidx/test). */
static void led_show_single_at(int idx) {
    unsigned char pkt[48];
    if (idx < 0)
        idx = 0;
    if (idx >= VOL_LEVELS)
        idx = VOL_LEVELS - 1;
    pkt_init(pkt);
    pkt[12 + idx * 3 + 0] = (unsigned char)cfg.sleep_led_b;
    pkt[12 + idx * 3 + 1] = (unsigned char)cfg.sleep_led_g;
    pkt[12 + idx * 3 + 2] = (unsigned char)cfg.sleep_led_r;
    led_present(pkt);
}

static void led_show_volume(int level) {
    unsigned char pkt[48];
    if (level < 0)
        level = 0;
    if (level > VOL_LEVELS)
        level = VOL_LEVELS;
    render_volume_bar_packet(pkt, level);
    led_present(pkt);
    printf("level=%d bar=%d/12\n", level, level);
    fflush(stdout);
}

static void hsv_to_rgb(int h, int s, int v, int *r, int *g, int *b) {
    int region, rem;
    int p, q, t;
    h %= 360;
    if (h < 0)
        h += 360;
    if (s < 0) s = 0;
    if (s > 100) s = 100;
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    region = h / 60;
    rem = (h % 60) * 255 / 60;
    p = v * (100 - s) * 255 / 10000;
    q = v * (100 - (s * rem / 255)) * 255 / 10000;
    t = v * (100 - (s * (255 - rem) / 255)) * 255 / 10000;
    p = v * (100 - s) * 255 / 10000;
    v = v * 255 / 100;
    switch (region) {
    case 0: *r = v; *g = t; *b = p; break;
    case 1: *r = q; *g = v; *b = p; break;
    case 2: *r = p; *g = v; *b = t; break;
    case 3: *r = p; *g = q; *b = v; break;
    case 4: *r = t; *g = p; *b = v; break;
    default: *r = v; *g = p; *b = q; break;
    }
    (void)q;
}

static uint32_t realtime_ms_u32(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000ULL +
                      (uint64_t)ts.tv_nsec / 1000000ULL);
}

static void read_audio_meter(float out[3]) {
    unsigned char buf[8];
    uint32_t ts, now;
    FILE *f = fopen(AUDIO_METER_FILE, "rb");

    out[0] = out[1] = out[2] = 0.0f;
    if (!f)
        return;
    if (fread(buf, 1, sizeof(buf), f) != sizeof(buf)) {
        fclose(f);
        return;
    }
    fclose(f);
    memcpy(&ts, buf + 4, 4);
    now = realtime_ms_u32();
    if ((uint32_t)(now - ts) > 400u)
        return;
    out[0] = (float)buf[0];
    out[1] = (float)buf[1];
    out[2] = (float)buf[2];
}

/* Cheap smooth bipolar wave (-1000..1000) for ring-coherent animations.
 * No libm dependency: a rounded parabola gives a sine-like shape. */
static int sinlike1000(long long phase, long long period) {
    long long p = phase % period;
    long long x;
    int v;
    if (p < 0)
        p += period;
    x = p * 512 / period;
    v = (int)(4000LL * x * (512 - x) / (512LL * 512LL));
    return v * 2 - 1000;
}

static void render_light_packet(unsigned char *pkt, long now) {
    int mode = light_mode_index(cfg.light_mode);
    int brightness = cfg.light_brightness;
    int i;

    if (mode < 0)
        mode = 0;
    {
    const int *col = cfg.light_color[mode];
    /* aarch64 LP64: long is 64-bit, so now_ms() (CLOCK_MONOTONIC) does not
     * wrap in any realistic uptime. Keep all phase maths in 64-bit. */
    long long u = (long long)now;
    pkt_init(pkt);

    if (mode == 0) {
        /* nightlight: full ring, steady low glow in this effect's color */
        for (i = 0; i < VOL_LEVELS; i++)
            pkt_set_rgb_linear(pkt, i, col[0], col[1], col[2], brightness);
    } else if (mode == 1) {
        /* breathe: whole-ring warm glow, 3 s cycle at speed=100 with a
         * deep dip (~4%) to peak (100%) so the pulse is obvious */
        long period = 300000L / cfg.light_speed;
        long phase, tri;
        int amp, pct;
        if (period < 400)
            period = 400;
        phase = (long)(u % period) * 1000 / period;
        tri = phase < 500 ? phase * 2 : (1000 - phase) * 2;
        amp = 4 + (int)((tri * tri * (3000 - 2 * tri)) / 5000000L);
        if (amp > 100)
            amp = 100;
        pct = brightness * amp / 100;
        if (brightness > 0 && pct < 1)
            pct = 1;
        for (i = 0; i < VOL_LEVELS; i++)
            pkt_set_rgb_linear(pkt, i, col[0], col[1], col[2], pct);
    } else if (mode == 2) {
        /* rainbow: rotating HSV hue wheel + one smooth brightness wave
         * travelling around the ring (8%..100%). Phase advances 1/12 cycle
         * per LED so optical bleed between LEDs keeps the wave visible
         * instead of averaging away several spatial cycles. The wave moves
         * in the same direction as the hue pattern. Speed 100: hue 3.2 s
         * per revolution, brightness wave 1.2 s per circuit. */
        long long t = u * cfg.light_speed / 100;
        int base = (int)(((t % 3200) * 360) / 3200);
        for (i = 0; i < VOL_LEVELS; i++) {
            int r, g, b;
            int wave = sinlike1000(t + (long long)i * 100, 1200); /* -1000..1000 */
            int pct = brightness * (8 + 92 * (wave + 1000) / 2000) / 100;
            if (pct < 1)
                pct = 1;
            hsv_to_rgb((base + i * 30) % 360, 100, 100, &r, &g, &b);
            /* overall tint: channel scale from this effect's RGB (255=neutral) */
            pkt_set_rgb_linear(pkt, i, r * col[0] / 255, g * col[1] / 255,
                        b * col[2] / 255, pct);
        }
    } else if (mode == 3) {
        /* comet: dim base ring + a wide comet arc that survives optical
         * bleed: ~2.5-LED bright head followed by a smooth ~5-LED tail
         * (profile in half-LED steps, d=-2..13), rotating faster while
         * playing. Speed 100: 1.6 s/turn idle, 1.1 s/turn playing. */
        long period = (playing ? 1100 : 1600) * 100 / cfg.light_speed;
        static const int comet_lvl[16] = {
            30, 65, 100, 100, 98, 90, 80, 70, 60, 51, 42, 34, 27, 20, 14, 9
        };
        int base_pct = brightness * 5 / 100;
        int hr = col[0] + (255 - col[0]) * 40 / 100;
        int hg = col[1] + (255 - col[1]) * 40 / 100;
        int hb = col[2] + (255 - col[2]) * 40 / 100;
        long pos;
        if (period < 350)
            period = 350;
        pos = (long)(u % period) * 24 / period;
        if (brightness > 0 && base_pct < 1)
            base_pct = 1;
        for (i = 0; i < VOL_LEVELS; i++) {
            int d = (int)pos - i * 2;
            while (d < -12)
                d += 24;
            while (d > 13)
                d -= 24;
            if (d >= -2 && d <= 13) {
                int pct = brightness * comet_lvl[d + 2] / 100;
                if (brightness > 0 && pct < 1)
                    pct = 1;
                if (d <= 2) /* bright head only: 40% white lift */
                    pkt_set_rgb_linear(pkt, i, hr, hg, hb, pct);
                else /* tail keeps the pure effect colour */
                    pkt_set_rgb_linear(pkt, i, col[0], col[1], col[2], pct);
            } else {
                pkt_set_rgb_linear(pkt, i, col[0], col[1], col[2], base_pct);
            }
        }
    } else if (mode == 4) {
        /* candle: flame-like flicker tuned for an unisolated LED ring.
         * Adjacent LEDs bleed into each other, so the large swings are
         * shared across the whole ring: an irregular multi-frequency
         * common flicker (fast components dominate so it reads as flame,
         * not slow breathing), plus a warm highlight wave circling the
         * ring and a little per-LED shimmer. Speed scales the flicker rate. */
        long long t = u * cfg.light_speed / 100;
        int common = 600
            + 170 * sinlike1000(t, 520) / 1000
            + 140 * sinlike1000(t + 300, 310) / 1000
            + 90 * sinlike1000(t + 700, 170) / 1000
            + 100 * sinlike1000(t + 150, 1100) / 1000;

        for (i = 0; i < VOL_LEVELS; i++) {
            int wave = 210 * sinlike1000(t - (long long)i * 100, 1200) / 1000
                     + 70 * sinlike1000(t - (long long)i * 50, 600) / 1000;
            int shimmer = 45 * sinlike1000(t + (long long)i * 137, 260) / 1000;
            int level = common + wave + shimmer;
            int pct;
            if (level < 12)
                level = 12;
            if (level > 1000)
                level = 1000;
            pct = brightness * level / 1000;
            if (brightness > 0 && pct < 1)
                pct = 1;
            pkt_set_rgb_linear(pkt, i, col[0], col[1], col[2], pct);
        }
    } else {
        /* music: 3-band arcs driven by shairport's meter. Meter RMS values
         * sit high and tightly compressed for mastered music, so drive the
         * ring from beat transients relative to a slow per-band follower
         * with an adaptive range, blended into a whole-ring flash. Each arc
         * keeps its vivid base colour (same sRGB values as the web preview)
         * and only changes brightness; quiet/stopped keeps a 15% base so the
         * hues stay recognisable instead of being crushed at 8-bit low PWM. */
        static float meter_fast[3];
        static float meter_slow[3];
        static float meter_range[3];
        static int meter_init = 0;
        static const int meter_rgb[3][3] = {
            { 255, 70, 24 }, { 55, 220, 130 }, { 75, 145, 255 }
        };
        float target[3], hits[3], energy[3];
        float release = 0.28f * (float)cfg.light_speed / 100.0f;
        float flash = 0.0f;
        int b, j;

        if (release < 0.10f)
            release = 0.10f;
        if (release > 0.60f)
            release = 0.60f;
        read_audio_meter(target);
        if (!meter_init) {
            for (b = 0; b < 3; b++) {
                meter_fast[b] = target[b];
                meter_slow[b] = target[b];
                meter_range[b] = 8.0f;
            }
            meter_init = 1;
        }
        for (b = 0; b < 3; b++) {
            float e = target[b];
            float a = e > meter_fast[b] ? 0.85f : release;
            float dev;
            meter_fast[b] += (e - meter_fast[b]) * a;
            meter_slow[b] += (meter_fast[b] - meter_slow[b]) * 0.05f;
            dev = meter_fast[b] - meter_slow[b];
            if (dev > meter_range[b])
                meter_range[b] = dev;
            else
                meter_range[b] *= 0.993f;
            if (meter_range[b] < 6.0f)
                meter_range[b] = 6.0f;
            hits[b] = dev > 0.0f ? dev / meter_range[b] : 0.0f;
            if (hits[b] > 1.0f)
                hits[b] = 1.0f;
            energy[b] = (meter_fast[b] - 55.0f) / 45.0f;
            if (energy[b] < 0.0f)
                energy[b] = 0.0f;
            if (energy[b] > 1.0f)
                energy[b] = 1.0f;
            if (hits[b] > flash)
                flash = hits[b];
        }
        for (b = 0; b < 3; b++) {
            float drive = energy[b] * 0.30f + hits[b] * 0.70f;
            float out;
            int pct;
            int r = meter_rgb[b][0] * col[0] / 255;
            int g = meter_rgb[b][1] * col[1] / 255;
            int bl = meter_rgb[b][2] * col[2] / 255;
            if (drive > 1.0f)
                drive = 1.0f;
            out = drive * 0.55f + flash * 0.45f;
            if (out > 1.0f)
                out = 1.0f;
            {
                int level = 15 + (int)(85.0f * out + 0.5f);
                pct = (brightness * level + 50) / 100;
            }
            if (brightness > 0 && pct < 1)
                pct = 1;
            for (j = 0; j < 4; j++)
                pkt_set_rgb_linear(pkt, b * 4 + j, r, g, bl, pct);
        }
    }
    }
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

static int proc_cmdline_matches(pid_t pid, const char *needle) {
    char path[64], buf[256];
    int fd;
    ssize_t n, i;

    if (pid <= 1)
        return 0;
    snprintf(path, sizeof(path), "/proc/%d/cmdline", (int)pid);
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return 0;
    for (i = 0; i < n; i++)
        if (buf[i] == '\0')
            buf[i] = ' ';
    buf[n] = '\0';
    return strstr(buf, needle) != NULL;
}

/* playback.state can survive a reboot or a shairport-sync crash, which left
 * the ring lit as if music were still playing. The hook therefore records
 * the pid of the shairport-sync process that reported playing; the state is
 * only trusted while that same process is still alive. */
static int read_playback_playing(void) {
    FILE *f = fopen(PLAYBACK_STATE_FILE, "r");
    char buf[64];
    int pid = 0;

    if (!f)
        return 0;
    buf[0] = '\0';
    if (!fgets(buf, sizeof(buf), f)) {
        fclose(f);
        return 0;
    }
    fclose(f);
    if (strncmp(buf, "playing", 7) != 0)
        return 0;
    if (sscanf(buf + 7, "%d", &pid) != 1)
        return 0;
    return proc_cmdline_matches(pid, "shairport-sync");
}

static int read_shairport_pid(void) {
    FILE *f = fopen(RUN_DIR "/shairport-sync.pid", "r");
    int pid = 0;

    if (!f)
        return 0;
    if (fscanf(f, "%d", &pid) != 1)
        pid = 0;
    fclose(f);
    return pid > 1 ? pid : 0;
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

static void flash_state_feedback(void) {
    if (cfg.light_enabled && cfg.status_feedback_enabled)
        state_flash_deadline = now_ms() + STATE_FLASH_MS;
}

/* Light actually emits now: master switch on, and either unrestricted or
 * AirPlay is currently playing. */
static int light_effectively_on(void) {
    return cfg.light_enabled &&
           (!cfg.light_only_when_playing || playing);
}

static void render_output(long now) {
    unsigned char pkt[48];
    int state_on;
    int show_indicator;
    int light_on;

    if (cfg.volume_feedback_enabled && bar_deadline > now) {
        render_volume_bar_packet(pkt, bar_level);
        led_present(pkt);
        return;
    }

    light_on = light_effectively_on();
    state_on = sleeping ? !night_sleep_light_due(time(NULL)) : muted;
    show_indicator = cfg.status_feedback_enabled && state_on &&
                     (!light_on || state_flash_deadline > now);
    if (show_indicator) {
        render_indicator_packet(pkt);
        led_present(pkt);
        return;
    }

    if (light_on) {
        render_light_packet(pkt, now);
        led_present(pkt);
        return;
    }

    render_black_packet(pkt);
    led_present(pkt);
}

static void show_bar(int level) {
    bar_level = level;
    bar_deadline = now_ms() + cfg.bar_hold_ms;
    printf("level=%d bar=%d/12\n", level, level);
    fflush(stdout);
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

static void enter_sleep_state(void) {
    char buf[32];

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
    flash_state_feedback();
}

static void enter_sleep(void) {
    if (sleeping)
        return;
    enter_sleep_state();
    run_airplay_helper("stop");
}

static void wake_state_only(void) {
    if (!sleeping)
        return;
    sleeping = 0;
    sleep_start_epoch = 0;
    state_flash_deadline = 0;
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
        flash_state_feedback();
    } else {
        set_muted_file(0);
        muted = 0;
        sleep_grace_deadline = 0;
        state_flash_deadline = 0;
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

static void do_o_short(void) {
    cfg.light_enabled = !cfg.light_enabled;
    state_flash_deadline = 0;
    persist_light_int("light_enabled", cfg.light_enabled);
    logmsg("O short: light %s (mode=%s)", cfg.light_enabled ? "on" : "off",
           cfg.light_mode);
}

static void do_o_long(void) {
    int idx = light_mode_index(cfg.light_mode);
    int next, was_off = !cfg.light_enabled;

    if (idx < 0)
        idx = 0;
    next = (idx + 1) % LIGHT_MODE_COUNT;
    snprintf(cfg.light_mode, sizeof(cfg.light_mode), "%s", light_modes[next]);
    cfg.light_enabled = 1;
    state_flash_deadline = 0;
    config_update_file(LIGHTING_CONFIG_FILE, "light_mode", cfg.light_mode);
    if (was_off)
        persist_light_int("light_enabled", 1);
    logmsg("O long: light on, mode=%s", cfg.light_mode);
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
            state_flash_deadline = 0;
            logmsg("new stream: unmute");
            show_bar(read_level());
        }
    } else {
        if (!sleeping && muted) {
            sleep_grace_deadline = now + (long)cfg.mute_sleep_delay_seconds * 1000;
            bar_deadline = 0;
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
    bar_level = level;
    bar_deadline = 0;
    state_flash_deadline = 0;
    logmsg("started: level=%d playing=%d muted=%d sleeping=%d light=%s(%d play_only=%d) bright=%d vol_fb=%d/%d status_fb=%d/%d bar=%d",
           level, playing, muted, sleeping, cfg.light_mode, cfg.light_enabled,
           cfg.light_only_when_playing, cfg.light_brightness,
           cfg.volume_feedback_enabled, cfg.volume_feedback_brightness,
           cfg.status_feedback_enabled, cfg.status_feedback_brightness,
           cfg.bar_hold_ms);
    render_output(now_ms());
}

static int open_input(const char *path) {
    return open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
}

static void run_test(int level) {
    load_config();
    if (level < 0)
        level = 0;
    if (level > VOL_LEVELS)
        level = VOL_LEVELS;
    if (level > 0 && write_level(level) < 0) {
        fprintf(stderr, "failed to write level\n");
        return;
    }
    if (level == 0) {
        unsigned char pkt[48];
        render_indicator_packet(pkt);
        led_present(pkt);
    } else {
        led_show_volume(level);
    }
    usleep(cfg.bar_hold_ms * 1000);
    led_off();
}

static void run_testmode(const char *mode, int ms, int brightness) {
    unsigned char pkt[48];
    long end;

    load_config();
    if (light_mode_index(mode) < 0) {
        fprintf(stderr, "unknown light mode '%s'\n", mode);
        return;
    }
    snprintf(cfg.light_mode, sizeof(cfg.light_mode), "%s", mode);
    if (brightness >= 1 && brightness <= 100)
        cfg.light_brightness = brightness;
    if (ms <= 0)
        ms = 2000;
    end = now_ms() + ms;
    while (now_ms() < end) {
        long now = now_ms();
        render_light_packet(pkt, now);
        led_present(pkt);
        usleep(FRAME_MS * 1000);
    }
    led_off();
}

static int status_json(char *buf, size_t sz) {
    int idx = light_mode_index(cfg.light_mode);
    if (idx < 0)
        idx = 0;
    return snprintf(buf, sz,
        "{\"ok\":true,\"volume\":%d,\"playing\":%s,\"muted\":%s,\"sleeping\":%s,"
        "\"light\":{\"enabled\":%s,\"mode\":\"%s\",\"brightness\":%d,\"speed\":%d,"
        "\"only_when_playing\":%s,"
        "\"colors\":{"
        "\"nightlight\":[%d,%d,%d],"
        "\"breathe\":[%d,%d,%d],"
        "\"rainbow\":[%d,%d,%d],"
        "\"comet\":[%d,%d,%d],"
        "\"candle\":[%d,%d,%d],"
        "\"music\":[%d,%d,%d]},"
        "\"modes\":[\"nightlight\",\"breathe\",\"rainbow\",\"comet\",\"candle\",\"music\"]},"
        "\"feedback\":{\"volume\":{\"enabled\":%s,\"brightness\":%d,"
        "\"bar_hold_ms\":%d},\"status\":{\"enabled\":%s,\"brightness\":%d,"
        "\"r\":%d,\"g\":%d,\"b\":%d,\"index\":%d}},"
        "\"system\":{\"night_start\":\"%02d:%02d\",\"night_end\":\"%02d:%02d\","
        "\"night_off_minutes\":%d,\"mute_sleep_delay_seconds\":%d,"
        "\"long_press_ms\":%d}}",
        read_level(),
        playing ? "true" : "false",
        muted ? "true" : "false",
        sleeping ? "true" : "false",
        cfg.light_enabled ? "true" : "false",
        light_modes[idx],
        cfg.light_brightness,
        cfg.light_speed,
        cfg.light_only_when_playing ? "true" : "false",
        cfg.light_color[0][0], cfg.light_color[0][1], cfg.light_color[0][2],
        cfg.light_color[1][0], cfg.light_color[1][1], cfg.light_color[1][2],
        cfg.light_color[2][0], cfg.light_color[2][1], cfg.light_color[2][2],
        cfg.light_color[3][0], cfg.light_color[3][1], cfg.light_color[3][2],
        cfg.light_color[4][0], cfg.light_color[4][1], cfg.light_color[4][2],
        cfg.light_color[5][0], cfg.light_color[5][1], cfg.light_color[5][2],
        cfg.volume_feedback_enabled ? "true" : "false",
        cfg.volume_feedback_brightness,
        cfg.bar_hold_ms,
        cfg.status_feedback_enabled ? "true" : "false",
        cfg.status_feedback_brightness,
        cfg.sleep_led_r, cfg.sleep_led_g, cfg.sleep_led_b, cfg.sleep_led_index,
        cfg.night_start_min / 60, cfg.night_start_min % 60,
        cfg.night_end_min / 60, cfg.night_end_min % 60,
        cfg.night_off_minutes, cfg.mute_sleep_delay_seconds, cfg.long_press_ms);
}

static int parse_hhmm_strict(const char *s, int *out_min) {
    int h, m;
    char extra;
    if (!s || sscanf(s, "%d:%d%c", &h, &m, &extra) != 2)
        return -1;
    if (h < 0 || h > 23 || m < 0 || m > 59)
        return -1;
    *out_min = h * 60 + m;
    return 0;
}

static int apply_setting(const char *key, const char *val) {
    int v;

    if (!strcmp(key, "sleeping")) {
        if (parse_int_strict(val, &v) != 0 || (v != 0 && v != 1))
            return -1;
        if (v && !sleeping) {
            /* Flip state now so the reply already reports sleeping=true;
             * starting/stopping AirPlay runs right after the reply is sent
             * (the helper takes ~1 s, equal to webctl's socket timeout). */
            enter_sleep_state();
            pending_helper_action = 1;
        } else if (!v && sleeping) {
            wake_state_only();
            show_bar(read_level());
            pending_helper_action = 2;
        }
        return 0;
    }
    if (!strcmp(key, "airplay_restart")) {
        if (parse_int_strict(val, &v) != 0 || v != 1)
            return -1;
        if (sleeping)
            return 0;
        /* Restart AirPlay/NQPTP with the edited config; response is sent
         * before the helper runs (see pending_helper_action in main loop). */
        playing = 0;
        sleep_grace_deadline = 0;
        write_text_atomic(PLAYBACK_STATE_FILE, "stopped\n", 0);
        bar_deadline = 0;
        pending_helper_action = 3;
        return 0;
    }
    if (!strcmp(key, "night_start") || !strcmp(key, "night_end")) {
        int mins;
        char vbuf[16];
        if (parse_hhmm_strict(val, &mins) != 0)
            return -1;
        if (!strcmp(key, "night_start"))
            cfg.night_start_min = mins;
        else
            cfg.night_end_min = mins;
        snprintf(vbuf, sizeof(vbuf), "\"%02d:%02d\"", mins / 60, mins % 60);
        config_update_file(RINGVOL_CONFIG_FILE, key, vbuf);
        return 0;
    }
    if (!strcmp(key, "night_off_minutes")) {
        if (parse_int_strict(val, &v) != 0 || v < 0 || v > 1440)
            return -1;
        cfg.night_off_minutes = v;
        persist_feedback_int("night_off_minutes", v);
        return 0;
    }
    if (!strcmp(key, "mute_sleep_delay_seconds")) {
        if (parse_int_strict(val, &v) != 0 || v < 0 || v > 120)
            return -1;
        cfg.mute_sleep_delay_seconds = v;
        persist_feedback_int("mute_sleep_delay_seconds", v);
        return 0;
    }
    if (!strcmp(key, "long_press_ms")) {
        if (parse_int_strict(val, &v) != 0 || v < 300 || v > 5000)
            return -1;
        cfg.long_press_ms = v;
        persist_feedback_int("long_press_ms", v);
        return 0;
    }
    if (!strcmp(key, "sleep_led_r") || !strcmp(key, "sleep_led_g") ||
        !strcmp(key, "sleep_led_b")) {
        if (parse_int_strict(val, &v) != 0 || v < 0 || v > 255)
            return -1;
        if (key[10] == 'r')
            cfg.sleep_led_r = v;
        else if (key[10] == 'g')
            cfg.sleep_led_g = v;
        else
            cfg.sleep_led_b = v;
        persist_feedback_int(key, v);
        return 0;
    }
    if (!strcmp(key, "sleep_led_index")) {
        if (parse_int_strict(val, &v) != 0 || v < 0 || v >= VOL_LEVELS)
            return -1;
        cfg.sleep_led_index = v;
        persist_feedback_int("sleep_led_index", v);
        return 0;
    }
    if (!strcmp(key, "light_enabled")) {
        if (parse_int_strict(val, &v) != 0 || (v != 0 && v != 1))
            return -1;
        cfg.light_enabled = v;
        state_flash_deadline = 0;
        persist_light_int("light_enabled", v);
        return 0;
    }
    if (!strcmp(key, "light_mode")) {
        if (light_mode_index(val) < 0)
            return -1;
        snprintf(cfg.light_mode, sizeof(cfg.light_mode), "%s", val);
        state_flash_deadline = 0;
        config_update_file(LIGHTING_CONFIG_FILE, "light_mode", cfg.light_mode);
        return 0;
    }
    if (!strcmp(key, "light_only_when_playing")) {
        if (parse_int_strict(val, &v) != 0 || (v != 0 && v != 1))
            return -1;
        cfg.light_only_when_playing = v;
        state_flash_deadline = 0;
        persist_light_int("light_only_when_playing", v);
        return 0;
    }
    if (!strcmp(key, "light_color_reset")) {
        int idx = light_mode_index(cfg.light_mode);
        char ckey[64], cval[32];
        if (idx < 0)
            return -1;
        cfg.light_color[idx][0] = light_color_defaults[idx][0];
        cfg.light_color[idx][1] = light_color_defaults[idx][1];
        cfg.light_color[idx][2] = light_color_defaults[idx][2];
        snprintf(ckey, sizeof(ckey), "light_color_%s", light_modes[idx]);
        snprintf(cval, sizeof(cval), "%d,%d,%d",
                 cfg.light_color[idx][0], cfg.light_color[idx][1],
                 cfg.light_color[idx][2]);
        config_update_file(LIGHTING_CONFIG_FILE, ckey, cval);
        return 0;
    }
    if (!strcmp(key, "light_color") || !strcmp(key, "light_color_current")) {
        int r, g, b, idx;
        char extra;
        char ckey[64], cval[32];
        if (sscanf(val, "%d,%d,%d%c", &r, &g, &b, &extra) != 3 ||
            r < 0 || r > 255 || g < 0 || g > 255 || b < 0 || b > 255)
            return -1;
        idx = light_mode_index(cfg.light_mode);
        if (idx < 0)
            return -1;
        cfg.light_color[idx][0] = r;
        cfg.light_color[idx][1] = g;
        cfg.light_color[idx][2] = b;
        snprintf(ckey, sizeof(ckey), "light_color_%s", light_modes[idx]);
        snprintf(cval, sizeof(cval), "%d,%d,%d", r, g, b);
        config_update_file(LIGHTING_CONFIG_FILE, ckey, cval);
        return 0;
    }
    if (!strcmp(key, "light_brightness")) {
        if (parse_int_strict(val, &v) != 0 || v < 1 || v > 100)
            return -1;
        cfg.light_brightness = v;
        persist_light_int("light_brightness", v);
        return 0;
    }
    if (!strcmp(key, "light_speed")) {
        if (parse_int_strict(val, &v) != 0 || v < 25 || v > 200)
            return -1;
        cfg.light_speed = v;
        persist_light_int("light_speed", v);
        return 0;
    }
    if (!strcmp(key, "volume_feedback_enabled")) {
        if (parse_int_strict(val, &v) != 0 || (v != 0 && v != 1))
            return -1;
        cfg.volume_feedback_enabled = v;
        if (!v)
            bar_deadline = 0;
        persist_feedback_int("volume_feedback_enabled", v);
        return 0;
    }
    if (!strcmp(key, "volume_feedback_brightness")) {
        if (parse_int_strict(val, &v) != 0 || v < 0 || v > 100)
            return -1;
        cfg.volume_feedback_brightness = v;
        persist_feedback_int("volume_feedback_brightness", v);
        return 0;
    }
    if (!strcmp(key, "status_feedback_enabled")) {
        if (parse_int_strict(val, &v) != 0 || (v != 0 && v != 1))
            return -1;
        cfg.status_feedback_enabled = v;
        if (!v)
            state_flash_deadline = 0;
        persist_feedback_int("status_feedback_enabled", v);
        return 0;
    }
    if (!strcmp(key, "status_feedback_brightness")) {
        if (parse_int_strict(val, &v) != 0 || v < 0 || v > 100)
            return -1;
        cfg.status_feedback_brightness = v;
        persist_feedback_int("status_feedback_brightness", v);
        return 0;
    }
    if (!strcmp(key, "feedback_bar_hold_ms")) {
        if (parse_int_strict(val, &v) != 0 || v < 300 || v > 10000)
            return -1;
        cfg.bar_hold_ms = v;
        persist_feedback_int("bar_hold_ms", v);
        return 0;
    }
    return -1;
}

static void handle_command(char *line, char *resp, size_t rsz) {
    char *p = trim(line);

    if (!strcmp(p, "STATUS")) {
        status_json(resp, rsz);
        return;
    }
    if (!strncmp(p, "SET ", 4)) {
        char key[48], val[64], extra[4];
        int n = sscanf(p + 4, "%47s %63s %3s", key, val, extra);
        if (n == 2 && apply_setting(key, val) == 0) {
            logmsg("control: %s = %s", key, val);
            status_json(resp, rsz);
            return;
        }
    }
    snprintf(resp, rsz, "{\"ok\":false,\"error\":\"invalid command or value\"}");
}

static void sock_write_all(int fd, const char *buf, size_t len) {
    while (len > 0) {
        ssize_t n = write(fd, buf, len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        buf += n;
        len -= (size_t)n;
    }
}

static int control_server_init(void) {
    struct sockaddr_un sa;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    int flags;

    if (fd < 0) {
        logmsg("control socket create failed: %s", strerror(errno));
        return -1;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", CONTROL_SOCKET);
    unlink(CONTROL_SOCKET);
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0 ||
        listen(fd, 8) < 0) {
        logmsg("control socket bind/listen failed: %s", strerror(errno));
        close(fd);
        return -1;
    }
    chmod(CONTROL_SOCKET, 0600);
    flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0)
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    return fd;
}

static void control_accept(int lfd) {
    for (;;) {
        int c = accept(lfd, NULL, NULL);
        struct timeval tv;
        char buf[768];
        size_t total = 0;
        ssize_t r;
        char resp[2048];
        size_t len;

        if (c < 0) {
            if (errno == EINTR)
                continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK)
                logmsg("control accept failed: %s", strerror(errno));
            break;
        }
        tv.tv_sec = 0;
        tv.tv_usec = 200000;
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        while (total < sizeof(buf) - 1) {
            r = read(c, buf + total, sizeof(buf) - 1 - total);
            if (r <= 0)
                break;
            total += (size_t)r;
            if (memchr(buf, '\n', total))
                break;
        }
        buf[total] = '\0';
        {
            char *nl = strchr(buf, '\n');
            if (nl)
                *nl = '\0';
        }
        handle_command(buf, resp, sizeof(resp));
        len = strlen(resp);
        if (len + 1 < sizeof(resp)) {
            resp[len++] = '\n';
            sock_write_all(c, resp, len);
        }
        close(c);
    }
}

int main(int argc, char **argv) {
    int fds[2] = { -1, -1 };
    struct pollfd pfd[3];
    int control_fd = -1;
    int npfd = 2;
    int last_code = -1;
    long last_time = 0;
    int i;

    if (argc >= 3 && strcmp(argv[1], "hook") == 0) {
        if (strcmp(argv[2], "playing") == 0) {
            char text[48];
            snprintf(text, sizeof(text), "playing %d\n",
                     read_shairport_pid());
            write_text_atomic(PLAYBACK_STATE_FILE, text, 1);
        } else if (strcmp(argv[2], "stopped") == 0) {
            write_text_atomic(PLAYBACK_STATE_FILE, "stopped\n", 1);
        }
        return 0;
    }

    if (argc >= 3 && strcmp(argv[1], "test") == 0) {
        run_test(atoi(argv[2]));
        return 0;
    }

    if (argc >= 3 && strcmp(argv[1], "testidx") == 0) {
        load_config();
        led_show_single_at(atoi(argv[2]));
        usleep(cfg.bar_hold_ms * 1000);
        led_off();
        return 0;
    }

    if (argc >= 3 && strcmp(argv[1], "testmode") == 0) {
        int ms = argc >= 4 ? atoi(argv[3]) : 2000;
        int brightness = argc >= 5 ? atoi(argv[4]) : 0;
        run_testmode(argv[2], ms, brightness);
        return 0;
    }

    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGHUP, on_reload_signal);
    signal(SIGPIPE, SIG_IGN);

    init_state();
    control_fd = control_server_init();

    fds[0] = open_input("/dev/input/event0");
    fds[1] = open_input("/dev/input/event1");
    for (i = 0; i < 2; i++) {
        pfd[i].fd = fds[i];
        pfd[i].events = POLLIN;
        pfd[i].revents = 0;
    }
    if (control_fd >= 0) {
        pfd[2].fd = control_fd;
        pfd[2].events = POLLIN;
        pfd[2].revents = 0;
        npfd = 3;
    }

    while (!stop_flag) {
        long now = now_ms();
        long next = now + (light_effectively_on() ? FRAME_MS : TICK_MS);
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
        if (o_down_tracking && !o_long_fired) {
            long due = o_down_ms + cfg.long_press_ms;
            if (due < next)
                next = due;
        }
        timeout = (next > now) ? (int)(next - now) : 0;
        if (timeout > TICK_MS)
            timeout = TICK_MS;

        n = poll(pfd, (nfds_t)npfd, timeout);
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
                    cnt = (int)(rd / (ssize_t)sizeof(struct input_event));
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
                        if (code == cfg.o_key) {
                            if (ev->value == 1) {
                                o_down_ms = t;
                                o_down_tracking = 1;
                                o_long_fired = 0;
                            } else if (ev->value == 0) {
                                if (o_down_tracking && !o_long_fired)
                                    do_o_short();
                                o_down_tracking = 0;
                                o_long_fired = 0;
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
            if (control_fd >= 0 && (pfd[2].revents & POLLIN))
                control_accept(control_fd);
        }

        if (pending_helper_action) {
            int act = pending_helper_action;
            pending_helper_action = 0;
            if (act == 3) {
                run_airplay_helper("stop");
                run_airplay_helper("start");
            } else {
                run_airplay_helper(act == 1 ? "stop" : "start");
            }
        }

        now = now_ms();
        if (moon_down_tracking && !moon_long_fired &&
            (now - moon_down_ms) >= cfg.long_press_ms) {
            moon_long_fired = 1;
            do_moon_long();
        }
        if (o_down_tracking && !o_long_fired &&
            (now - o_down_ms) >= cfg.long_press_ms) {
            o_long_fired = 1;
            do_o_long();
        }
        if (bar_deadline > 0 && now >= bar_deadline)
            bar_deadline = 0;
        if (sleep_grace_deadline > 0 && now >= sleep_grace_deadline) {
            sleep_grace_deadline = 0;
            if (!playing && muted && !sleeping)
                enter_sleep();
        }
        if (reload_flag) {
            reload_flag = 0;
            load_config();
            logmsg("config reloaded: light=%s(%d play_only=%d) bright=%d speed=%d vol_fb=%d/%d status_fb=%d/%d bar=%dms",
                   cfg.light_mode, cfg.light_enabled,
                   cfg.light_only_when_playing, cfg.light_brightness,
                   cfg.light_speed, cfg.volume_feedback_enabled,
                   cfg.volume_feedback_brightness, cfg.status_feedback_enabled,
                   cfg.status_feedback_brightness, cfg.bar_hold_ms);
        }
        poll_playback_state();
        render_output(now_ms());
    }

    led_off();
    for (i = 0; i < 2; i++) {
        if (fds[i] >= 0)
            close(fds[i]);
    }
    if (control_fd >= 0) {
        close(control_fd);
        unlink(CONTROL_SOCKET);
    }
    return 0;
}
