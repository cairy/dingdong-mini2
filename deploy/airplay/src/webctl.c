/* webctl - tiny LAN HTTP settings server for DingDong mini2.
 *
 * Serves the static settings page (share/web/index.html) and a small JSON
 * API. It never touches /dev/leds_control directly: status/settings are
 * forwarded to ringvol over its local Unix socket, so ringvol remains the
 * single owner of LED state and persistence.
 *
 * Runs independently of AirPlay/NQPTP so the page stays reachable while the
 * speaker is sleeping. It only binds the LAN interface (all IPv4) and has no
 * external dependencies. Port defaults to 80; optional argv[1] overrides it.
 */
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#define HTTP_PORT 80
#define WEB_INDEX_PATH "/data/opt/shairport/share/web/index.html"
#define RINGVOL_SOCKET "/data/opt/shairport/run/ringvol.sock"
#define SHAIRPORT_CONF_PATH "/data/etc/shairport-sync.conf"
#define REQ_BUF 16384
#define MAX_BODY 4096
#define RESP_BUF 2048

static volatile sig_atomic_t stop_flag = 0;

static void on_signal(int sig) {
    (void)sig;
    stop_flag = 1;
}

static void logmsg(const char *fmt, ...) {
    va_list ap;
    printf("[webctl] ");
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
}

static void write_all(int fd, const void *buf, size_t len) {
    const char *p = (const char *)buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, 0);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        p += n;
        len -= (size_t)n;
    }
}

static void send_response(int fd, int code, const char *reason,
                          const char *ctype, const char *body, size_t len,
                          int no_store) {
    char hdr[512];
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %zu\r\n"
                     "Cache-Control: %s\r\n"
                     "X-Content-Type-Options: nosniff\r\n"
                     "Connection: close\r\n"
                     "\r\n",
                     code, reason, ctype, len,
                     no_store ? "no-store" : "no-cache");
    if (n > 0)
        write_all(fd, hdr, (size_t)n);
    if (body && len > 0)
        write_all(fd, body, len);
}

static void send_json(int fd, int code, const char *reason, const char *body) {
    send_response(fd, code, reason, "application/json; charset=utf-8",
                  body, strlen(body), 1);
}

static void send_error(int fd, int code, const char *reason, const char *msg) {
    char body[256];
    snprintf(body, sizeof(body), "{\"ok\":false,\"error\":\"%s\"}", msg);
    send_json(fd, code, reason, body);
}

static int ringvol_request(const char *cmd, char *out, size_t outsz) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un sa;
    struct timeval tv;
    char line[256];
    size_t total = 0;
    ssize_t n;

    if (fd < 0)
        return -1;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", RINGVOL_SOCKET);
    tv.tv_sec = 1;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        close(fd);
        return -1;
    }
    snprintf(line, sizeof(line), "%s\n", cmd);
    if (send(fd, line, strlen(line), 0) < 0) {
        close(fd);
        return -1;
    }
    while (total < outsz - 1) {
        n = recv(fd, out + total, outsz - 1 - total, 0);
        if (n <= 0)
            break;
        total += (size_t)n;
        if (memchr(out, '\n', total))
            break;
    }
    close(fd);
    if (total == 0)
        return -1;
    out[total] = '\0';
    {
        char *nl = strchr(out, '\n');
        if (nl)
            *nl = '\0';
        nl = strchr(out, '\r');
        if (nl)
            *nl = '\0';
    }
    return 0;
}

static int ringvol_set(const char *cmd, char *last, size_t lastsz) {
    if (ringvol_request(cmd, last, lastsz) != 0)
        return -1;
    if (strstr(last, "\"ok\":false"))
        return -1;
    return 0;
}

static int valid_hhmm(const char *s) {
    int h, m;
    if (!s || strlen(s) != 5 || s[2] != ':' ||
        !isdigit((unsigned char)s[0]) || !isdigit((unsigned char)s[1]) ||
        !isdigit((unsigned char)s[3]) || !isdigit((unsigned char)s[4]))
        return 0;
    h = (s[0] - '0') * 10 + (s[1] - '0');
    m = (s[3] - '0') * 10 + (s[4] - '0');
    return h >= 0 && h <= 23 && m >= 0 && m <= 59;
}

static int validate_airplay_name(const char *name, char *err, size_t errsz) {
    size_t n = 0;
    const unsigned char *p;
    if (!name || !*name) {
        snprintf(err, errsz, "name required");
        return -1;
    }
    for (p = (const unsigned char *)name; *p; p++, n++) {
        if (*p < 0x20 || *p == 0x7f || *p == '"' || *p == '\\') {
            snprintf(err, errsz, "name contains unsupported character");
            return -1;
        }
    }
    if (n > 63) {
        snprintf(err, errsz, "name too long (max 63 bytes)");
        return -1;
    }
    /* mDNS advertises the name as UTF-8: reject malformed byte sequences
     * (e.g. a GBK-encoded request body) so the speaker name is never garbled. */
    p = (const unsigned char *)name;
    while (*p) {
        size_t need;
        unsigned int cp, mincp;
        if (*p < 0x80) { p++; continue; }
        if (*p >= 0xc2 && *p <= 0xdf) { need = 1; cp = *p & 0x1f; mincp = 0x80; }
        else if (*p >= 0xe0 && *p <= 0xef) { need = 2; cp = *p & 0x0f; mincp = 0x800; }
        else if (*p >= 0xf0 && *p <= 0xf4) { need = 3; cp = *p & 0x07; mincp = 0x10000; }
        else {
            snprintf(err, errsz, "name must be valid UTF-8");
            return -1;
        }
        p++;
        while (need--) {
            if ((*p & 0xc0) != 0x80) {
                snprintf(err, errsz, "name must be valid UTF-8");
                return -1;
            }
            cp = (cp << 6) | (*p & 0x3f);
            p++;
        }
        if (cp < mincp || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) {
            snprintf(err, errsz, "name must be valid UTF-8");
            return -1;
        }
    }
    return 0;
}

/* Read general.name from shairport-sync.conf (first uncommented name = "..."). */
static int read_airplay_name(char *out, size_t outsz) {
    FILE *f = fopen(SHAIRPORT_CONF_PATH, "r");
    char line[512];
    if (!f)
        return -1;
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        size_t n = 0;
        while (*p == ' ' || *p == '\t')
            p++;
        if (strncmp(p, "name", 4) != 0)
            continue;
        p += 4;
        if (*p != ' ' && *p != '\t')
            continue;
        while (*p == ' ' || *p == '\t')
            p++;
        if (*p != '=')
            continue;
        p++;
        while (*p == ' ' || *p == '\t')
            p++;
        if (*p != '"')
            continue;
        p++;
        while (*p && *p != '"' && *p != '\n' && *p != '\r' && n + 1 < outsz)
            out[n++] = *p++;
        if (*p == '"') {
            out[n] = '\0';
            fclose(f);
            return 0;
        }
    }
    fclose(f);
    return -1;
}

static int set_airplay_name(const char *name, char *err, size_t errsz) {
    FILE *f = fopen(SHAIRPORT_CONF_PATH, "rb");
    long sz;
    char *buf = NULL, *out = NULL;
    size_t cap, used = 0;
    int replaced = 0;
    struct stat st;
    mode_t mode = 0644;
    char tmp[300];
    FILE *of;
    const char *p;

    if (!f) {
        snprintf(err, errsz, "open %s failed", SHAIRPORT_CONF_PATH);
        return -1;
    }
    if (fstat(fileno(f), &st) == 0)
        mode = st.st_mode & 0777;
    if (fseek(f, 0, SEEK_END) != 0 || (sz = ftell(f)) <= 0 || sz > 65536) {
        fclose(f);
        snprintf(err, errsz, "invalid shairport config size");
        return -1;
    }
    rewind(f);
    buf = malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        snprintf(err, errsz, "out of memory");
        return -1;
    }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        fclose(f);
        free(buf);
        snprintf(err, errsz, "read shairport config failed");
        return -1;
    }
    fclose(f);
    buf[sz] = '\0';
    cap = (size_t)sz + strlen(name) * 2 + 256;
    out = malloc(cap);
    if (!out) {
        free(buf);
        snprintf(err, errsz, "out of memory");
        return -1;
    }
    p = buf;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t llen = nl ? (size_t)(nl - p) : strlen(p);
        int is_name = 0;
        if (!replaced) {
            const char *q = p, *end = p + llen;
            while (q < end && (*q == ' ' || *q == '\t'))
                q++;
            if (end - q >= 4 && strncmp(q, "name", 4) == 0) {
                q += 4;
                if (q < end && (*q == ' ' || *q == '\t')) {
                    while (q < end && (*q == ' ' || *q == '\t'))
                        q++;
                    if (q < end && *q == '=')
                        is_name = 1;
                }
            }
        }
        if (is_name) {
            int w = snprintf(out + used, cap - used, "    name = \"%s\";\n", name);
            if (w < 0 || used + (size_t)w >= cap) {
                free(buf);
                free(out);
                snprintf(err, errsz, "config too large");
                return -1;
            }
            used += (size_t)w;
            replaced = 1;
        } else {
            if (used + llen + 2 >= cap) {
                free(buf);
                free(out);
                snprintf(err, errsz, "config too large");
                return -1;
            }
            memcpy(out + used, p, llen);
            used += llen;
            if (nl)
                out[used++] = '\n';
        }
        if (!nl)
            break;
        p = nl + 1;
    }
    free(buf);
    if (!replaced) {
        free(out);
        snprintf(err, errsz, "name line not found in shairport config");
        return -1;
    }
    snprintf(tmp, sizeof(tmp), "%s.tmp.%d", SHAIRPORT_CONF_PATH, (int)getpid());
    of = fopen(tmp, "wb");
    if (!of) {
        free(out);
        snprintf(err, errsz, "cannot write shairport config");
        return -1;
    }
    if (fwrite(out, 1, used, of) != used || fflush(of) != 0 || fclose(of) != 0) {
        remove(tmp);
        free(out);
        snprintf(err, errsz, "write shairport config failed");
        return -1;
    }
    chmod(tmp, mode);
    if (rename(tmp, SHAIRPORT_CONF_PATH) != 0) {
        remove(tmp);
        free(out);
        snprintf(err, errsz, "replace shairport config failed");
        return -1;
    }
    free(out);
    return 0;
}

static void json_escape_str(const char *in, char *out, size_t outsz) {
    size_t j = 0;
    const unsigned char *p;
    for (p = (const unsigned char *)in; *p && j + 8 < outsz; p++) {
        if (*p == '"' || *p == '\\') {
            out[j++] = '\\';
            out[j++] = (char)*p;
        } else if (*p == '\n') {
            out[j++] = '\\';
            out[j++] = 'n';
        } else if (*p == '\r') {
            out[j++] = '\\';
            out[j++] = 'r';
        } else if (*p == '\t') {
            out[j++] = '\\';
            out[j++] = 't';
        } else if (*p < 0x20 || *p == 0x7f) {
            j += (size_t)snprintf(out + j, outsz - j, "\\u%04x", *p);
        } else {
            out[j++] = (char)*p;
        }
    }
    out[j] = '\0';
}

/* Append ,"airplay_name":"<name>" to ringvol's status JSON object. */
static int merge_status_with_name(const char *status_in, char *out, size_t outsz) {
    char name[128], esc[512];
    size_t len = strlen(status_in);
    int n;
    while (len > 0 && (status_in[len - 1] == '\n' || status_in[len - 1] == '\r' ||
                       status_in[len - 1] == ' '))
        len--;
    if (len == 0 || status_in[len - 1] != '}')
        return -1;
    if (read_airplay_name(name, sizeof(name)) != 0)
        name[0] = '\0';
    json_escape_str(name, esc, sizeof(esc));
    n = snprintf(out, outsz, "%.*s,\"airplay_name\":\"%s\"}",
                 (int)(len - 1), status_in, esc);
    if (n < 0 || (size_t)n >= outsz)
        return -1;
    return 0;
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

/* Minimal flat JSON field lookup for the fixed request objects we accept.
 * Returns 0 and copies the raw value (unquoted for strings) into out. */
static int json_get(const char *json, const char *key, char *out, size_t outsz) {
    char needle[64];
    const char *p, *v;
    size_t n = 0;

    snprintf(needle, sizeof(needle), "\"%s\"", key);
    p = strstr(json, needle);
    if (!p)
        return -1;
    p += strlen(needle);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
        p++;
    if (*p != ':')
        return -1;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
        p++;
    v = p;
    if (*v == '"') {
        v++;
        while (v[n] && v[n] != '"' && n + 1 < outsz)
            n++;
        if (v[n] != '"')
            return -1;
    } else {
        while (v[n] && v[n] != ',' && v[n] != '}' &&
               v[n] != ' ' && v[n] != '\t' && v[n] != '\r' && v[n] != '\n' &&
               n + 1 < outsz)
            n++;
    }
    memcpy(out, v, n);
    out[n] = '\0';
    return 0;
}

static int is_light_mode(const char *mode) {
    return !strcmp(mode, "nightlight") || !strcmp(mode, "breathe") ||
           !strcmp(mode, "rainbow") || !strcmp(mode, "comet") ||
           !strcmp(mode, "candle") || !strcmp(mode, "music");
}

static int header_has_token(const char *start, size_t len, const char *token) {
    size_t tl = strlen(token);
    size_t i;
    if (tl == 0 || len < tl)
        return 0;
    for (i = 0; i + tl <= len; i++) {
        if (strncasecmp(start + i, token, tl) == 0)
            return 1;
    }
    return 0;
}

static int handle_api_set(int fd, const char *which, const char *body) {
    char raw[256];
    char rr[16], rg[16], rb[16];
    char cmds[16][128];
    int ncmd = 0;
    int name_seen = 0;
    char last[RESP_BUF];
    int v;
    int i;

    if (!strcmp(which, "sleep")) {
        if (json_get(body, "sleeping", raw, sizeof(raw)) == 0) {
            if (!strcmp(raw, "true") || !strcmp(raw, "1"))
                snprintf(cmds[ncmd++], 128, "SET sleeping 1");
            else if (!strcmp(raw, "false") || !strcmp(raw, "0"))
                snprintf(cmds[ncmd++], 128, "SET sleeping 0");
            else {
                send_error(fd, 400, "Bad Request", "invalid sleeping value");
                return 0;
            }
        }
    } else if (!strcmp(which, "light")) {
        if (json_get(body, "enabled", raw, sizeof(raw)) == 0) {
            if (!strcmp(raw, "true") || !strcmp(raw, "1"))
                snprintf(cmds[ncmd++], 128, "SET light_enabled 1");
            else if (!strcmp(raw, "false") || !strcmp(raw, "0"))
                snprintf(cmds[ncmd++], 128, "SET light_enabled 0");
            else {
                send_error(fd, 400, "Bad Request", "invalid enabled value");
                return 0;
            }
        }
        if (json_get(body, "only_when_playing", raw, sizeof(raw)) == 0) {
            if (!strcmp(raw, "true") || !strcmp(raw, "1"))
                snprintf(cmds[ncmd++], 128, "SET light_only_when_playing 1");
            else if (!strcmp(raw, "false") || !strcmp(raw, "0"))
                snprintf(cmds[ncmd++], 128, "SET light_only_when_playing 0");
            else {
                send_error(fd, 400, "Bad Request", "invalid only_when_playing value");
                return 0;
            }
        }
        if (json_get(body, "mode", raw, sizeof(raw)) == 0) {
            if (!is_light_mode(raw)) {
                send_error(fd, 400, "Bad Request", "invalid light mode");
                return 0;
            }
            snprintf(cmds[ncmd++], 128, "SET light_mode %s", raw);
        }
        if (json_get(body, "brightness", raw, sizeof(raw)) == 0) {
            if (parse_int_strict(raw, &v) != 0 || v < 1 || v > 100) {
                send_error(fd, 400, "Bad Request", "invalid brightness");
                return 0;
            }
            snprintf(cmds[ncmd++], 128, "SET light_brightness %d", v);
        }
        if (json_get(body, "speed", raw, sizeof(raw)) == 0) {
            if (parse_int_strict(raw, &v) != 0 || v < 25 || v > 200) {
                send_error(fd, 400, "Bad Request", "invalid speed");
                return 0;
            }
            snprintf(cmds[ncmd++], 128, "SET light_speed %d", v);
        }
        {
            int hr = json_get(body, "color_r", rr, sizeof(rr)) == 0;
            int hg = json_get(body, "color_g", rg, sizeof(rg)) == 0;
            int hb = json_get(body, "color_b", rb, sizeof(rb)) == 0;
            int cr = 0, cg = 0, cb = 0;
            if (hr || hg || hb) {
                if (!(hr && hg && hb)) {
                    send_error(fd, 400, "Bad Request",
                               "color_r, color_g, color_b required together");
                    return 0;
                }
                if (parse_int_strict(rr, &cr) != 0 || cr < 0 || cr > 255 ||
                    parse_int_strict(rg, &cg) != 0 || cg < 0 || cg > 255 ||
                    parse_int_strict(rb, &cb) != 0 || cb < 0 || cb > 255) {
                    send_error(fd, 400, "Bad Request", "invalid color (0-255)");
                    return 0;
                }
                snprintf(cmds[ncmd++], 128,
                         "SET light_color_current %d,%d,%d", cr, cg, cb);
            }
        }
        if (json_get(body, "reset_color", raw, sizeof(raw)) == 0) {
            if (!strcmp(raw, "true") || !strcmp(raw, "1"))
                snprintf(cmds[ncmd++], 128, "SET light_color_reset 1");
            else if (strcmp(raw, "false") != 0 && strcmp(raw, "0") != 0) {
                send_error(fd, 400, "Bad Request", "invalid reset_color value");
                return 0;
            }
        }
    } else if (!strcmp(which, "feedback")) {
        if (json_get(body, "volume_enabled", raw, sizeof(raw)) == 0) {
            if (!strcmp(raw, "true") || !strcmp(raw, "1"))
                snprintf(cmds[ncmd++], 128, "SET volume_feedback_enabled 1");
            else if (!strcmp(raw, "false") || !strcmp(raw, "0"))
                snprintf(cmds[ncmd++], 128, "SET volume_feedback_enabled 0");
            else {
                send_error(fd, 400, "Bad Request", "invalid volume_enabled value");
                return 0;
            }
        }
        if (json_get(body, "volume_brightness", raw, sizeof(raw)) == 0) {
            if (parse_int_strict(raw, &v) != 0 || v < 0 || v > 100) {
                send_error(fd, 400, "Bad Request", "invalid volume_brightness");
                return 0;
            }
            snprintf(cmds[ncmd++], 128, "SET volume_feedback_brightness %d", v);
        }
        if (json_get(body, "bar_hold_ms", raw, sizeof(raw)) == 0) {
            if (parse_int_strict(raw, &v) != 0 || v < 300 || v > 10000) {
                send_error(fd, 400, "Bad Request", "invalid bar_hold_ms");
                return 0;
            }
            snprintf(cmds[ncmd++], 128, "SET feedback_bar_hold_ms %d", v);
        }
        if (json_get(body, "status_enabled", raw, sizeof(raw)) == 0) {
            if (!strcmp(raw, "true") || !strcmp(raw, "1"))
                snprintf(cmds[ncmd++], 128, "SET status_feedback_enabled 1");
            else if (!strcmp(raw, "false") || !strcmp(raw, "0"))
                snprintf(cmds[ncmd++], 128, "SET status_feedback_enabled 0");
            else {
                send_error(fd, 400, "Bad Request", "invalid status_enabled value");
                return 0;
            }
        }
        if (json_get(body, "status_brightness", raw, sizeof(raw)) == 0) {
            if (parse_int_strict(raw, &v) != 0 || v < 0 || v > 100) {
                send_error(fd, 400, "Bad Request", "invalid status_brightness");
                return 0;
            }
            snprintf(cmds[ncmd++], 128, "SET status_feedback_brightness %d", v);
        }
        if (json_get(body, "status_r", raw, sizeof(raw)) == 0) {
            if (parse_int_strict(raw, &v) != 0 || v < 0 || v > 255) {
                send_error(fd, 400, "Bad Request", "invalid status_r (0-255)");
                return 0;
            }
            snprintf(cmds[ncmd++], 128, "SET sleep_led_r %d", v);
        }
        if (json_get(body, "status_g", raw, sizeof(raw)) == 0) {
            if (parse_int_strict(raw, &v) != 0 || v < 0 || v > 255) {
                send_error(fd, 400, "Bad Request", "invalid status_g (0-255)");
                return 0;
            }
            snprintf(cmds[ncmd++], 128, "SET sleep_led_g %d", v);
        }
        if (json_get(body, "status_b", raw, sizeof(raw)) == 0) {
            if (parse_int_strict(raw, &v) != 0 || v < 0 || v > 255) {
                send_error(fd, 400, "Bad Request", "invalid status_b (0-255)");
                return 0;
            }
            snprintf(cmds[ncmd++], 128, "SET sleep_led_b %d", v);
        }
        if (json_get(body, "status_index", raw, sizeof(raw)) == 0) {
            if (parse_int_strict(raw, &v) != 0 || v < 0 || v > 11) {
                send_error(fd, 400, "Bad Request", "invalid status_index (0-11)");
                return 0;
            }
            snprintf(cmds[ncmd++], 128, "SET sleep_led_index %d", v);
        }
    } else if (!strcmp(which, "system")) {
        if (json_get(body, "night_start", raw, sizeof(raw)) == 0) {
            if (!valid_hhmm(raw)) {
                send_error(fd, 400, "Bad Request", "invalid night_start (HH:MM)");
                return 0;
            }
            snprintf(cmds[ncmd++], 128, "SET night_start %s", raw);
        }
        if (json_get(body, "night_end", raw, sizeof(raw)) == 0) {
            if (!valid_hhmm(raw)) {
                send_error(fd, 400, "Bad Request", "invalid night_end (HH:MM)");
                return 0;
            }
            snprintf(cmds[ncmd++], 128, "SET night_end %s", raw);
        }
        if (json_get(body, "night_off_minutes", raw, sizeof(raw)) == 0) {
            if (parse_int_strict(raw, &v) != 0 || v < 0 || v > 1440) {
                send_error(fd, 400, "Bad Request", "invalid night_off_minutes (0-1440)");
                return 0;
            }
            snprintf(cmds[ncmd++], 128, "SET night_off_minutes %d", v);
        }
        if (json_get(body, "mute_sleep_delay_seconds", raw, sizeof(raw)) == 0) {
            if (parse_int_strict(raw, &v) != 0 || v < 0 || v > 120) {
                send_error(fd, 400, "Bad Request", "invalid mute_sleep_delay_seconds (0-120)");
                return 0;
            }
            snprintf(cmds[ncmd++], 128, "SET mute_sleep_delay_seconds %d", v);
        }
        if (json_get(body, "long_press_ms", raw, sizeof(raw)) == 0) {
            if (parse_int_strict(raw, &v) != 0 || v < 300 || v > 5000) {
                send_error(fd, 400, "Bad Request", "invalid long_press_ms (300-5000)");
                return 0;
            }
            snprintf(cmds[ncmd++], 128, "SET long_press_ms %d", v);
        }
        if (json_get(body, "airplay_name", raw, sizeof(raw)) == 0) {
            char oldname[128], err[96];
            if (validate_airplay_name(raw, err, sizeof(err)) != 0) {
                send_error(fd, 400, "Bad Request", err);
                return 0;
            }
            name_seen = 1;
            if (read_airplay_name(oldname, sizeof(oldname)) != 0)
                oldname[0] = '\0';
            if (strcmp(oldname, raw) != 0) {
                if (set_airplay_name(raw, err, sizeof(err)) != 0) {
                    send_error(fd, 500, "Internal Server Error", err);
                    return 0;
                }
                snprintf(cmds[ncmd++], 128, "SET airplay_restart 1");
            }
        }
    }
    if (ncmd == 0) {
        if (name_seen) {
            if (ringvol_request("STATUS", last, sizeof(last)) == 0) {
                char merged[RESP_BUF];
                if (merge_status_with_name(last, merged, sizeof(merged)) == 0)
                    send_json(fd, 200, "OK", merged);
                else
                    send_json(fd, 200, "OK", last);
                return 0;
            }
            send_error(fd, 503, "Service Unavailable", "ringvol unavailable");
            return 0;
        }
        send_error(fd, 400, "Bad Request", "no valid settings in body");
        return 0;
    }
    for (i = 0; i < ncmd; i++) {
        if (ringvol_set(cmds[i], last, sizeof(last)) != 0) {
            if (strstr(last, "\"ok\":false"))
                send_error(fd, 400, "Bad Request", "rejected by ringvol");
            else
                send_error(fd, 503, "Service Unavailable", "ringvol unavailable");
            return 0;
        }
    }
    {
        char merged[RESP_BUF];
        if (merge_status_with_name(last, merged, sizeof(merged)) == 0)
            send_json(fd, 200, "OK", merged);
        else
            send_json(fd, 200, "OK", last);
    }
    return 0;
}

static void serve_index(int fd) {
    FILE *f = fopen(WEB_INDEX_PATH, "rb");
    long size;
    char *buf;

    if (!f) {
        send_error(fd, 500, "Internal Server Error", "web page missing");
        return;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        send_error(fd, 500, "Internal Server Error", "web page read failed");
        return;
    }
    size = ftell(f);
    if (size < 0 || size > 1024 * 1024) {
        fclose(f);
        send_error(fd, 500, "Internal Server Error", "web page size invalid");
        return;
    }
    rewind(f);
    buf = malloc((size_t)size + 1);
    if (!buf) {
        fclose(f);
        send_error(fd, 500, "Internal Server Error", "out of memory");
        return;
    }
    if (fread(buf, 1, (size_t)size, f) != (size_t)size) {
        free(buf);
        fclose(f);
        send_error(fd, 500, "Internal Server Error", "web page read failed");
        return;
    }
    fclose(f);
    buf[size] = '\0';
    send_response(fd, 200, "OK", "text/html; charset=utf-8", buf, (size_t)size, 0);
    free(buf);
}

static void handle_client(int fd) {
    char req[REQ_BUF];
    char method[16];
    char rawpath[256];
    char path[256];
    char *hdr_end = NULL;
    size_t total = 0;
    size_t hdr_len = 0;
    size_t content_len = 0;
    int is_json = 0;
    const char *body = NULL;
    char status[RESP_BUF];
    struct timeval tv;
    ssize_t n;
    char *line, *q;

    tv.tv_sec = 2;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    while (total < sizeof(req) - 1) {
        n = recv(fd, req + total, sizeof(req) - 1 - total, 0);
        if (n <= 0)
            break;
        total += (size_t)n;
        req[total] = '\0';
        hdr_end = strstr(req, "\r\n\r\n");
        if (hdr_end)
            break;
        if (total > 8192)
            break;
    }
    if (!hdr_end) {
        send_error(fd, 400, "Bad Request", "incomplete request");
        return;
    }
    hdr_len = (size_t)(hdr_end - req) + 4;

    method[0] = '\0';
    rawpath[0] = '\0';
    if (sscanf(req, "%15s %255s", method, rawpath) != 2) {
        send_error(fd, 400, "Bad Request", "bad request line");
        return;
    }
    snprintf(path, sizeof(path), "%s", rawpath);
    q = strchr(path, '?');
    if (q)
        *q = '\0';

    /* Parse Content-Length and Content-Type from the header block. */
    line = strstr(req, "\r\n");
    while (line && line < hdr_end) {
        char *ls = line + 2;
        char *le = strstr(ls, "\r\n");
        size_t ll;
        if (!le || le > hdr_end)
            break;
        ll = (size_t)(le - ls);
        if (ll >= 15 && strncasecmp(ls, "Content-Length:", 15) == 0) {
            char val[32];
            int cl = 0;
            size_t i = 15, j = 0;
            while (i < ll && ls[i] == ' ')
                i++;
            while (i < ll && isdigit((unsigned char)ls[i]) && j + 1 < sizeof(val))
                val[j++] = ls[i++];
            val[j] = '\0';
            if (j == 0 || parse_int_strict(val, &cl) != 0 || cl < 0) {
                send_error(fd, 400, "Bad Request", "bad Content-Length");
                return;
            }
            content_len = (size_t)cl;
        } else if (ll >= 13 && strncasecmp(ls, "Content-Type:", 13) == 0) {
            if (header_has_token(ls + 13, ll - 13, "json"))
                is_json = 1;
        }
        line = le;
    }
    if (content_len > MAX_BODY) {
        send_error(fd, 413, "Payload Too Large", "request body too large");
        return;
    }
    if (hdr_len + content_len >= sizeof(req)) {
        send_error(fd, 413, "Payload Too Large", "request too large");
        return;
    }
    while (total < hdr_len + content_len) {
        n = recv(fd, req + total, sizeof(req) - 1 - total, 0);
        if (n <= 0)
            break;
        total += (size_t)n;
    }
    if (total < hdr_len + content_len) {
        send_error(fd, 400, "Bad Request", "incomplete body");
        return;
    }
    req[total] = '\0';
    body = req + hdr_len;

    if (!strcmp(method, "GET")) {
        if (!strcmp(path, "/") || !strcmp(path, "/index.html")) {
            serve_index(fd);
            return;
        }
        if (!strcmp(path, "/favicon.ico")) {
            send_response(fd, 204, "No Content", "image/x-icon", NULL, 0, 0);
            return;
        }
        if (!strcmp(path, "/api/status")) {
            if (ringvol_request("STATUS", status, sizeof(status)) != 0)
                send_error(fd, 503, "Service Unavailable", "ringvol unavailable");
            else {
                char merged[RESP_BUF];
                if (merge_status_with_name(status, merged, sizeof(merged)) == 0)
                    send_json(fd, 200, "OK", merged);
                else
                    send_json(fd, 200, "OK", status);
            }
            return;
        }
        send_error(fd, 404, "Not Found", "not found");
        return;
    }

    if (!strcmp(method, "PUT") || !strcmp(method, "POST")) {
        if (!strcmp(path, "/api/light") || !strcmp(path, "/api/feedback") ||
            !strcmp(path, "/api/sleep") || !strcmp(path, "/api/system")) {
            if (!is_json) {
                send_error(fd, 415, "Unsupported Media Type",
                           "Content-Type must be application/json");
                return;
            }
            handle_api_set(fd,
                           !strcmp(path, "/api/light") ? "light" :
                           (!strcmp(path, "/api/feedback") ? "feedback" :
                            (!strcmp(path, "/api/sleep") ? "sleep" : "system")),
                           body);
            return;
        }
        send_error(fd, 404, "Not Found", "not found");
        return;
    }

    send_error(fd, 405, "Method Not Allowed", "method not allowed");
}

int main(int argc, char **argv) {
    int port = HTTP_PORT;
    int fd;
    struct sockaddr_in addr;
    int one = 1;
    int flags;

    if (argc >= 2) {
        if (parse_int_strict(argv[1], &port) != 0 || port < 1 || port > 65535) {
            fprintf(stderr, "usage: webctl [port]\n");
            return 1;
        }
    }

    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGHUP, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        logmsg("socket failed: %s", strerror(errno));
        return 1;
    }
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((unsigned short)port);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        logmsg("bind port %d failed: %s", port, strerror(errno));
        close(fd);
        return 1;
    }
    if (listen(fd, 16) < 0) {
        logmsg("listen failed: %s", strerror(errno));
        close(fd);
        return 1;
    }
    flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0)
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    logmsg("listening on 0.0.0.0:%d", port);

    while (!stop_flag) {
        struct pollfd pfd;
        int r;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        r = poll(&pfd, 1, 500);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            logmsg("poll failed: %s", strerror(errno));
            break;
        }
        if (r == 0)
            continue;
        for (;;) {
            int c = accept(fd, NULL, NULL);
            if (c < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                    break;
                if (errno == EINTR)
                    continue;
                logmsg("accept failed: %s", strerror(errno));
                break;
            }
            handle_client(c);
            close(c);
        }
    }
    close(fd);
    return 0;
}
