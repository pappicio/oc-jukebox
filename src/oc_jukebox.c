/*
 * oc-jukebox: plays melodies with the X/Y motors of the Creator 5 (oc-plugin startup item).
 *
 * The sound of a stepper follows its step rate: speed [mm/s] = frequency [Hz] * mm per full step.
 * On CoreXY a move along X or along Y turns both motors at the same speed, so every note is one
 * straight move; consecutive notes turn by 90 degrees and draw squares inside a safe window, or go
 * back and forth on one axis only.
 *
 * The bed is the second voice: its motor plays the bass with moves of a few mm, in the same G1 as
 * the melody, so that Klipper keeps the two voices together.
 *
 *   - one small process serves the page (web/index.html) and the API
 *   - a song runs in a forked child, which streams G-code to Moonraker in chunks of about 1 s;
 *     when it ends, all its memory goes back to the system
 *   - before each chunk it checks that no print started and that nobody else moved the head
 *
 *   oc-jukebox [--port N] [--dir PLUGIN_DIR] [--version]
 *
 * All songs are RTTTL text files in /usr/data/opencreator/oc-jukebox-data/songs/, outside the plugin.
 * The ones in the plugin's songs/ are only copied there, once each (see seed_songs).
 * This file may be distributed under the terms of the GNU GPLv3 license.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "screen.h"

#define VERSION     "1.5.0"
#define DATA_DIR    "/usr/data/opencreator/oc-jukebox-data"
#define TUNNEL_MARK "/usr/data/opencreator/tunneled/tunneled.sh"
#define SOC_MOON    "http://127.0.0.1:7125"
#define MAX_HEADER  8192
#define MAX_BODY    (256 * 1024)
#define MAX_SONG    16384       /* bytes of one RTTTL file */
#define MAX_NOTES   3000
#define MAX_SONGS   300
#define MAX_REPLY   (8 * 1024 * 1024)
#define CHUNK_S     1.0         /* music sent with each request */
#define Z_ROOM      30.0        /* height of the space in which the bed plays */
#define LOUD_PCT    50          /* current bandwidth of the motor drivers while playing: louder steps */
#define RESTORE     "/tmp/oc-jukebox.restore"   /* G-code that puts the printer's own values back */
#define EDGE_MM     15.0        /* the window always stays this far from the axis limits */
#define X_HARD_MAX  245.0       /* tool docks: the head approaches them from X250 */

static char g_dir[512] = ".", g_data[512];
static int g_port = 8794, g_srv = -1;
static volatile sig_atomic_t g_stop;

enum { ST_IDLE, ST_CHECK, ST_HOMING, ST_MOVING, ST_PLAYING, ST_STOPPING };
static const char *ST_NAME[] = { "idle", "checking", "homing", "moving", "playing", "stopping" };
enum { REP_ONCE, REP_ONE, REP_ALL };

/* shared with the player process */
static struct shared {
    volatile int state, stop, skip, loop;
    volatile double t_start, dur;
    volatile long last_end;
    char song[80], title[128], error[256];
} *sh;
static pid_t g_child;

static struct settings {
    double x_min, x_max, y_min, y_max;
    int z_drop, accel, vmax, tempo, octave, home, bass, bass_oct, loud, motors_off, axis;    /* axis: 0 X and Y, 1 only X, 2 only Y */
    char moonraker[128], apikey[128];
} S;

/* ---- helpers --------------------------------------------------------------- */

static void logmsg(const char *fmt, ...)
{
    char ts[32];
    time_t now = time(NULL);
    va_list ap;
    strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", localtime(&now));
    printf("%s ", ts);
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
    fflush(stdout);
}

static double mono(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

typedef struct { char *s; size_t n, cap; } buf_t;

static void b_add(buf_t *b, const char *s, size_t n)
{
    if (b->n + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 512;
        char *p;
        while (cap < b->n + n + 1)
            cap *= 2;
        p = realloc(b->s, cap);
        if (!p)
            abort();
        b->s = p;
        b->cap = cap;
    }
    memcpy(b->s + b->n, s, n);
    b->n += n;
    b->s[b->n] = 0;
}
static void b_str(buf_t *b, const char *s) { b_add(b, s, strlen(s)); }
__attribute__((format(printf, 2, 3)))
static void b_fmt(buf_t *b, const char *fmt, ...)
{
    char tmp[512];
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n > 0)
        b_add(b, tmp, (size_t)n < sizeof tmp ? (size_t)n : sizeof tmp - 1);
}
static void b_json(buf_t *b, const char *s)
{
    b_add(b, "\"", 1);
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            char e[2] = { '\\', (char)c };
            b_add(b, e, 2);
        } else if (c == '\n')
            b_add(b, "\\n", 2);
        else if (c < 32)
            b_fmt(b, "\\u%04x", c);
        else
            b_add(b, s, 1);
    }
    b_add(b, "\"", 1);
}
static void b_free(buf_t *b) { free(b->s); memset(b, 0, sizeof *b); }

static char *read_file(const char *path, size_t max, size_t *len)
{
    struct stat st;
    char *d = NULL;
    size_t n = 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return NULL;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && (size_t)st.st_size <= max && (d = malloc((size_t)st.st_size + 1))) {
        while (n < (size_t)st.st_size) {
            ssize_t r = read(fd, d + n, (size_t)st.st_size - n);
            if (r <= 0)
                break;
            n += (size_t)r;
        }
        d[n] = 0;
        if (len)
            *len = n;
    }
    close(fd);
    return d;
}

static int write_file(const char *path, const char *d, size_t n)
{
    char tmp[700];
    int fd, ok;
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0)
        return -1;
    ok = write(fd, d, n) == (ssize_t)n;
    ok &= fsync(fd) == 0;
    ok &= close(fd) == 0;
    if (!ok || rename(tmp, path)) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

/* ---- JSON lookup (members of an object, in place) ------------------------------ */

static const char *j_ws(const char *p) { while (*p && isspace((unsigned char)*p)) p++; return p; }
static const char *j_strend(const char *p)      /* p at the opening quote; returns past the closing one */
{
    for (p++; *p && *p != '"'; p++)
        if (*p == '\\' && p[1])
            p++;
    return *p ? p + 1 : p;
}
static const char *j_skip(const char *p)
{
    int depth = 0;
    p = j_ws(p);
    do {
        if (*p == '"') {
            p = j_strend(p);
            if (!depth)
                return p;
            continue;
        }
        if (*p == '{' || *p == '[')
            depth++;
        else if (*p == '}' || *p == ']') {
            if (!depth)
                return p;
            if (!--depth)
                return p + 1;
        } else if (*p == ',' && !depth)
            return p;
        if (*p)
            p++;
    } while (*p);
    return p;
}
static const char *j_get(const char *obj, const char *key)
{
    size_t k = strlen(key);
    const char *p;
    if (!obj)
        return NULL;
    p = j_ws(obj);
    if (*p != '{')
        return NULL;
    p = j_ws(p + 1);
    while (*p == '"') {
        const char *e = j_strend(p);
        int hit = (size_t)(e - p) == k + 2 && !memcmp(p + 1, key, k);
        p = j_ws(e);
        if (*p != ':')
            return NULL;
        p = j_ws(p + 1);
        if (hit)
            return p;
        p = j_ws(j_skip(p));
        if (*p != ',')
            return NULL;
        p = j_ws(p + 1);
    }
    return NULL;
}
static double j_num(const char *v, double def)
{
    char *e;
    double d;
    if (!v)
        return def;
    if (*v == '"')
        v++;
    d = strtod(v, &e);
    return e == v || !isfinite(d) ? def : d;
}
static void j_str(const char *v, char *out, size_t sz)
{
    size_t n = 0;
    if (v && *v == '"')
        for (v++; *v && *v != '"' && n + 1 < sz; v++) {
            if (*v == '\\' && v[1]) {
                v++;
                out[n++] = *v == 'n' ? ' ' : *v;
            } else
                out[n++] = *v;
        }
    out[n] = 0;
}
static double j_idx(const char *v, int i, double def)   /* number i of an array of numbers */
{
    if (!v || *v != '[')
        return def;
    for (v = j_ws(v + 1); i > 0; i--) {
        v = j_ws(j_skip(v));
        if (*v != ',')
            return def;
        v = j_ws(v + 1);
    }
    return j_num(v, def);
}

/* ---- settings ------------------------------------------------------------------ */

static double clampd(double v, double lo, double hi) { return v < lo ? lo : v > hi ? hi : v; }

static void fix_settings(void)
{
    S.x_min = clampd(S.x_min, 30, X_HARD_MAX - 60);
    S.x_max = clampd(S.x_max, S.x_min + 60, X_HARD_MAX);
    S.y_min = clampd(S.y_min, 20, 160);
    S.y_max = clampd(S.y_max, S.y_min + 60, 240);
    S.z_drop = (int)clampd(S.z_drop, 10, 150);
    S.accel = (int)clampd(S.accel, 1000, 20000);
    S.vmax = (int)clampd(S.vmax, 60, 500);
    S.tempo = (int)clampd(S.tempo, 50, 200);
    S.octave = (int)clampd(S.octave, -2, 2);
    S.home = !!S.home;
    S.bass = !!S.bass;
    S.loud = !!S.loud;
    S.axis = (int)clampd(S.axis, 0, 2);
    S.motors_off = !!S.motors_off;
    S.bass_oct = (int)clampd(S.bass_oct, -1, 1);
}

static void set_one(const char *k, const char *v)
{
    if (!strcmp(k, "x_min")) S.x_min = j_num(v, S.x_min);
    else if (!strcmp(k, "x_max")) S.x_max = j_num(v, S.x_max);
    else if (!strcmp(k, "y_min")) S.y_min = j_num(v, S.y_min);
    else if (!strcmp(k, "y_max")) S.y_max = j_num(v, S.y_max);
    else if (!strcmp(k, "z_drop")) S.z_drop = (int)clampd(j_num(v, S.z_drop), -1e6, 1e6);
    else if (!strcmp(k, "accel")) S.accel = (int)clampd(j_num(v, S.accel), -1e6, 1e6);
    else if (!strcmp(k, "vmax")) S.vmax = (int)clampd(j_num(v, S.vmax), -1e6, 1e6);
    else if (!strcmp(k, "tempo")) S.tempo = (int)clampd(j_num(v, S.tempo), -1e6, 1e6);
    else if (!strcmp(k, "octave")) S.octave = (int)clampd(j_num(v, S.octave), -1e6, 1e6);
    else if (!strcmp(k, "home")) S.home = atoi(v);
    else if (!strcmp(k, "bass")) S.bass = atoi(v);
    else if (!strcmp(k, "axis")) S.axis = atoi(v);
    else if (!strcmp(k, "loud")) S.loud = atoi(v);
    else if (!strcmp(k, "motors_off")) S.motors_off = atoi(v);
    else if (!strcmp(k, "bass_oct")) S.bass_oct = (int)clampd(j_num(v, S.bass_oct), -1e6, 1e6);
    else if (!strcmp(k, "moonraker")) snprintf(S.moonraker, sizeof S.moonraker, "%s", v);
    else if (!strcmp(k, "apikey") && strcmp(v, "********")) snprintf(S.apikey, sizeof S.apikey, "%s", v);
}

static void load_settings(void)
{
    char path[600], *d, *l, *save = NULL;
    memset(&S, 0, sizeof S);
    S.x_min = 50; S.x_max = 220; S.y_min = 45; S.y_max = 205;
    S.z_drop = 50; S.accel = 8000; S.vmax = 320; S.tempo = 100; S.home = 1; S.bass = 1; S.loud = 1; S.motors_off = 1;
    snprintf(path, sizeof path, "%s/settings.conf", g_data);
    if ((d = read_file(path, 8192, NULL))) {
        for (l = strtok_r(d, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
            char *eq = strchr(l, '=');
            if (eq) {
                *eq = 0;
                set_one(l, eq + 1);
            }
        }
        free(d);
    }
    fix_settings();
}

static int save_settings(void)
{
    char path[600];
    buf_t b = { 0 };
    int rc;
    b_fmt(&b, "x_min=%g\nx_max=%g\ny_min=%g\ny_max=%g\n", S.x_min, S.x_max, S.y_min, S.y_max);
    b_fmt(&b, "z_drop=%d\naccel=%d\nvmax=%d\ntempo=%d\noctave=%d\nhome=%d\nbass=%d\nbass_oct=%d\n", S.z_drop, S.accel, S.vmax, S.tempo,
          S.octave, S.home, S.bass, S.bass_oct);
    b_fmt(&b, "loud=%d\nmotors_off=%d\naxis=%d\n", S.loud, S.motors_off, S.axis);
    b_fmt(&b, "moonraker=%s\napikey=%s\n", S.moonraker, S.apikey);
    snprintf(path, sizeof path, "%s/settings.conf", g_data);
    rc = write_file(path, b.s, b.n);
    b_free(&b);
    return rc;
}

/* ---- Moonraker (plain HTTP, no curl needed) -------------------------------------- */

static int is_tunneled(void)
{
    const char *m = getenv("OC_JUKEBOX_TUNNEL_MARK");
    return access(m ? m : TUNNEL_MARK, X_OK) == 0;
}

static const char *moon_url(void)
{
    const char *env = getenv("OC_MOONRAKER_URL");
    if (S.moonraker[0])
        return S.moonraker;
    if (is_tunneled())
        return env && *env ? env : "";
    /* SoC mode: Moonraker is here, even if the environment dates from tunneled mode */
    return env && strstr(env, "127.0.0.1") ? env : SOC_MOON;
}

/* Returns the HTTP status, or 0 with a message in err. body is allocated (may be NULL). */
static int moon(const char *path, const char *json, int timeout_s, char **body, char *err, size_t esz)
{
    char host[64];
    const char *u = moon_url(), *h;
    struct sockaddr_in a;
    struct timeval tv = { 5, 0 };
    buf_t rq = { 0 }, rs = { 0 };
    int fd, port = 7125, code = 0;
    size_t hl, need = 0, hdr = 0;
    double end = mono() + timeout_s;
    char tmp[4096];

    if (body)
        *body = NULL;
    if (!*u) {
        snprintf(err, esz, "tunneled: set the SBC's Moonraker address in Settings");
        return 0;
    }
    h = strstr(u, "://");
    h = h ? h + 3 : u;
    hl = strcspn(h, ":/");
    snprintf(host, sizeof host, "%.*s", (int)(hl < sizeof host ? hl : sizeof host - 1), h);
    if (h[hl] == ':')
        port = atoi(h + hl + 1);
    if (!strcmp(host, "localhost"))
        strcpy(host, "127.0.0.1");
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)port);
    if (inet_pton(AF_INET, host, &a.sin_addr) != 1) {
        snprintf(err, esz, "Moonraker address must be an IP: %s", host);
        return 0;
    }
    fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        snprintf(err, esz, "socket: %s", strerror(errno));
        return 0;
    }
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);    /* also limits connect() */
    if (connect(fd, (struct sockaddr *)&a, sizeof a)) {
        snprintf(err, esz, "Moonraker not reachable at %s:%d", host, port);
        close(fd);
        return 0;
    }
    b_fmt(&rq, "%s %s HTTP/1.1\r\nHost: %s:%d\r\nConnection: close\r\n", json ? "POST" : "GET", path, host, port);
    if (S.apikey[0])
        b_fmt(&rq, "X-Api-Key: %s\r\n", S.apikey);
    if (json)
        b_fmt(&rq, "Content-Type: application/json\r\nContent-Length: %zu\r\n", strlen(json));
    b_str(&rq, "\r\n");
    if (json)
        b_str(&rq, json);
    for (hl = 0; hl < rq.n;) {
        ssize_t w = send(fd, rq.s + hl, rq.n - hl, MSG_NOSIGNAL);
        if (w <= 0)
            break;
        hl += (size_t)w;
    }
    b_free(&rq);
    while (rs.n < MAX_REPLY) {
        struct pollfd pf = { fd, POLLIN, 0 };
        double left = end - mono();
        ssize_t r;
        int pr;
        if (left <= 0)
            break;
        pr = poll(&pf, 1, left > 1 ? 1000 : (int)(left * 1000) + 1);
        if (pr <= 0)
            continue;
        r = recv(fd, tmp, sizeof tmp, 0);
        if (r <= 0)
            break;
        b_add(&rs, tmp, (size_t)r);
        if (!hdr) {
            char *e = strstr(rs.s, "\r\n\r\n"), *c;
            if (e) {
                hdr = (size_t)(e - rs.s) + 4;
                c = strcasestr(rs.s, "\r\ncontent-length:");
                if (c && c < e)
                    need = hdr + strtoul(c + 17, NULL, 10);
            }
        }
        if (need && rs.n >= need)
            break;
    }
    close(fd);
    if (hdr)
        sscanf(rs.s, "HTTP/%*s %d", &code);
    if (!code)
        snprintf(err, esz, "no answer from Moonraker in %d s", timeout_s);
    else if (code != 200) {
        char m[160];
        j_str(j_get(j_get(rs.s + hdr, "error"), "message"), m, sizeof m);
        snprintf(err, esz, "%s (HTTP %d)", m[0] ? m : "Moonraker error", code);
    } else if (body) {
        memmove(rs.s, rs.s + hdr, rs.n - hdr + 1);
        *body = rs.s;
        return code;
    }
    b_free(&rs);
    return code;
}

static int gcode(const char *script, int timeout_s, char *err, size_t esz)
{
    buf_t b = { 0 };
    int code;
    b_str(&b, "{\"script\":");
    b_json(&b, script);
    b_str(&b, "}");
    code = moon("/printer/gcode/script", b.s, timeout_s, NULL, err, esz);
    b_free(&b);
    return code == 200;
}

/* ---- RTTTL ----------------------------------------------------------------------- */

typedef struct { short midi; float beats; } note_t;     /* midi < 0: rest; beats in quarters */
typedef struct { char name[128]; int bpm, n, bn; note_t *v, *bass; } song_t;

static void song_free(song_t *s)
{
    free(s->v);
    free(s->bass);
    s->v = s->bass = NULL;
}

/* Notes up to end, default length d and octave o. Returns the number of notes, or -1 (message in err). */
static int parse_notes(const char *p, const char *end, int d, int o, const char *what, note_t **out, char *err, size_t esz)
{
    static const signed char SEMI[] = { 9, 11, 0, 2, 4, 5, 7, 11 };    /* a b c d e f g h */
    note_t *v = malloc(MAX_NOTES * sizeof *v), *w;
    int n = 0, any = 0;

    if (!v)
        abort();
    while (p < end) {
        int dur = d, oct = o, dots = 0, semi, c;
        if (isspace((unsigned char)*p) || *p == ',') {
            p++;
            continue;
        }
        if (isdigit((unsigned char)*p))
            dur = (int)strtol(p, (char **)&p, 10);
        c = tolower((unsigned char)*p);
        if ((dur != 1 && dur != 2 && dur != 4 && dur != 8 && dur != 16 && dur != 32) ||
            !((c >= 'a' && c <= 'h') || c == 'p')) {
            snprintf(err, esz, "%s: note %d not valid near '%.8s'", what, n + 1, p);
            goto bad;
        }
        semi = c == 'p' ? -1 : SEMI[c - 'a'];
        p++;
        if (*p == '#') {
            semi += semi >= 0;
            p++;
        }
        if (*p == '.') { dots = 1; p++; }
        if (isdigit((unsigned char)*p))
            oct = *p++ - '0';
        if (*p == '.') { dots = 1; p++; }
        if ((p < end && *p != ',' && !isspace((unsigned char)*p)) || oct < 2 || oct > 8) {
            snprintf(err, esz, "%s: note %d not valid near '%.8s'", what, n + 1, p);
            goto bad;
        }
        if (n == MAX_NOTES) {
            snprintf(err, esz, "%s: too many notes (max %d)", what, MAX_NOTES);
            goto bad;
        }
        v[n].midi = (short)(semi < 0 ? -1 : 12 * (oct + 1) + semi);
        v[n++].beats = (float)(4.0 / dur * (dots ? 1.5 : 1));
        any |= semi >= 0;
    }
    if (any) {
        w = realloc(v, (size_t)n * sizeof *v);
        *out = w ? w : v;
        return n;
    }
    snprintf(err, esz, "%s: no notes", what);
bad:
    free(v);
    return -1;
}

/* RTTTL, plus an optional fourth part: the bass for the bed (name:header:melody:bass, octave 4 if not given) */
static int parse_rtttl(const char *src, song_t *s, char *err, size_t esz)
{
    const char *p = src, *c1, *c2, *c3, *end;
    int d = 4, o = 6, b = 63;
    size_t n;

    memset(s, 0, sizeof *s);
    while (isspace((unsigned char)*p))
        p++;
    c1 = strchr(p, ':');
    c2 = c1 ? strchr(c1 + 1, ':') : NULL;
    if (!c2) {
        snprintf(err, esz, "not RTTTL (name:d=4,o=5,b=120:notes)");
        return -1;
    }
    n = (size_t)(c1 - p);
    if (n >= sizeof s->name)
        n = sizeof s->name - 1;
    memcpy(s->name, p, n);
    s->name[n] = 0;
    while (n && isspace((unsigned char)s->name[n - 1]))
        s->name[--n] = 0;
    for (p = c1 + 1; p < c2;) {
        int k = tolower((unsigned char)*p);
        if ((k == 'd' || k == 'o' || k == 'b') && p[1] == '=') {
            long v = strtol(p + 2, (char **)&p, 10);
            if (k == 'd') d = (int)v;
            else if (k == 'o') o = (int)v;
            else b = (int)v;
        } else if (isspace((unsigned char)k) || k == ',')
            p++;
        else {
            snprintf(err, esz, "bad header near '%.8s'", p);
            return -1;
        }
    }
    if ((d != 1 && d != 2 && d != 4 && d != 8 && d != 16 && d != 32) || o < 2 || o > 8 || b < 20 || b > 900) {
        snprintf(err, esz, "header out of range (d=1..32, o=2..8, b=20..900)");
        return -1;
    }
    s->bpm = b;
    end = c2 + strlen(c2);
    c3 = strchr(c2 + 1, ':');
    if ((s->n = parse_notes(c2 + 1, c3 ? c3 : end, d, o, "melody", &s->v, err, esz)) < 0)
        return -1;
    if (c3) {
        for (p = c3 + 1; isspace((unsigned char)*p) || *p == ','; p++)
            ;
        if (*p && (s->bn = parse_notes(p, end, d, 4, "bass", &s->bass, err, esz)) < 0) {
            song_free(s);
            return -1;
        }
    }
    return 0;
}

/* ---- song files: id = u-<file>, in the data folder --------------------------------- */

static int valid_id(const char *id)
{
    size_t n = strlen(id);
    if (n < 3 || n > 70 || id[0] != 'u' || id[1] != '-')
        return 0;
    for (; *id; id++)
        if (!(islower((unsigned char)*id) || isdigit((unsigned char)*id) || *id == '_' || *id == '-'))
            return 0;
    return 1;
}
static void song_path(const char *id, char *out, size_t sz)
{
    snprintf(out, sz, "%s/songs/%s.rtttl", g_data, id + 2);
}
static char *song_text(const char *id)
{
    char path[700], *d;
    size_t n;
    if (!valid_id(id))
        return NULL;
    song_path(id, path, sizeof path);
    d = read_file(path, MAX_SONG, &n);
    while (d && n && isspace((unsigned char)d[n - 1]))
        d[--n] = 0;
    return d;
}

typedef struct { char id[MAX_SONGS][76]; int n; } ids_t;
static int cmp_id(const void *a, const void *b) { return strcmp(a, b); }
static ids_t *list_songs(void)
{
    ids_t *l = calloc(1, sizeof *l);
    char dir[600];
    struct dirent *e;
    DIR *dp;
    if (!l)
        abort();
    snprintf(dir, sizeof dir, "%s/songs", g_data);
    if ((dp = opendir(dir))) {
        while ((e = readdir(dp)) && l->n < MAX_SONGS) {
            size_t n = strlen(e->d_name);
            char id[76];
            if (n < 7 || n > 70 || strcmp(e->d_name + n - 6, ".rtttl"))
                continue;
            snprintf(id, sizeof id, "u-%.*s", (int)(n - 6), e->d_name);
            if (valid_id(id))
                strcpy(l->id[l->n++], id);
        }
        closedir(dp);
    }
    qsort(l->id, (size_t)l->n, sizeof l->id[0], cmp_id);
    return l;
}

/* For screen.c */
char *jukebox_titles(void)
{
    ids_t *l = list_songs();
    buf_t b = { 0 };
    int i;
    b_str(&b, "");
    for (i = 0; i < l->n; i++) {
        char *t = song_text(l->id[i]), *p = t, *e;
        if (!t)
            continue;
        while (isspace((unsigned char)*p))
            p++;
        e = p + strcspn(p, ":\t\r\n");
        while (e > p && isspace((unsigned char)e[-1]))
            e--;
        if (e - p > 80)                         /* not in the middle of a character */
            for (e = p + 80; e > p && ((unsigned char)*e & 0xC0) == 0x80; e--)
                ;
        *e = 0;
        b_fmt(&b, "%s\t", l->id[i]);
        b_str(&b, p);
        b_str(&b, "\n");
        free(t);
    }
    free(l);
    return b.s;
}

int jukebox_moonraker(char *url, size_t sz)
{
    snprintf(url, sz, "%s", moon_url());
    return url[0] ? 0 : -1;
}

/* Copies the included songs to the data folder, each one only once: songs that the user changed or
 * deleted stay as they are, and a plugin update can still add new ones. Copies made by 1.1.0 that
 * nobody changed get the bass, also only once. */
static void trim_end(char *d)
{
    size_t n = strlen(d);
    while (n && isspace((unsigned char)d[n - 1]))
        d[--n] = 0;
}

static void seed_songs(void)
{
    char dir[600], list[600], *done, line[100];
    struct dirent *e;
    buf_t b = { 0 };
    size_t was;
    DIR *dp;
    snprintf(list, sizeof list, "%s/included.txt", g_data);
    b_str(&b, "\n");
    if ((done = read_file(list, 65536, NULL)))
        b_str(&b, done);
    free(done);
    was = b.n;
    snprintf(dir, sizeof dir, "%s/songs", g_dir);
    if ((dp = opendir(dir))) {
        while ((e = readdir(dp))) {
            size_t n = strlen(e->d_name), len;
            char from[900], to[900], *d;
            if (n < 7 || n > 70 || strcmp(e->d_name + n - 6, ".rtttl"))
                continue;
            snprintf(from, sizeof from, "%s/%s", dir, e->d_name);
            snprintf(to, sizeof to, "%s/songs/%s", g_data, e->d_name);
            snprintf(line, sizeof line, "\n%s\n", e->d_name);
            if (strstr(b.s, line)) {
                char *mine, *nw, *c;
                int k;
                snprintf(line, sizeof line, "\n%s+bass\n", e->d_name);
                if (strstr(b.s, line))
                    continue;
                mine = read_file(to, MAX_SONG, NULL);
                nw = read_file(from, MAX_SONG, &len);
                for (c = nw, k = 0; c && k < 3; k++)
                    c = strchr(c + (k > 0), ':');
                if (mine && c) {
                    trim_end(mine);
                    if (strlen(mine) == (size_t)(c - nw) && !memcmp(mine, nw, strlen(mine)) && !write_file(to, nw, len))
                        logmsg("%s: bass added", e->d_name);
                }
                free(mine);
                free(nw);
                b_str(&b, line + 1);
                continue;
            }
            if (access(to, F_OK)) {
                d = read_file(from, MAX_SONG, &len);
                if (!d || write_file(to, d, len)) {
                    logmsg("WARNING: cannot copy %s", to);
                    free(d);
                    continue;
                }
                free(d);
            }
            b_str(&b, line + 1);
            b_fmt(&b, "%s+bass\n", e->d_name);
        }
        closedir(dp);
    }
    if (b.n != was)
        write_file(list, b.s + 1, b.n - 1);
    b_free(&b);
}

static int import_one(const char *txt, char *id, size_t isz, char *err, size_t esz)
{
    song_t s;
    char slug[48], path[700];
    size_t n = 0;
    const char *p;
    int i, r;
    if (strlen(txt) > MAX_SONG - 2) {
        snprintf(err, esz, "song too long");
        return -1;
    }
    if (parse_rtttl(txt, &s, err, esz))
        return -1;
    song_free(&s);
    for (p = s.name; *p && n < sizeof slug - 1; p++) {
        if (isalnum((unsigned char)*p))
            slug[n++] = (char)tolower((unsigned char)*p);
        else if (n && slug[n - 1] != '_')
            slug[n++] = '_';
    }
    while (n && slug[n - 1] == '_')
        n--;
    slug[n] = 0;
    if (!n)
        strcpy(slug, "song");
    for (i = 1; i <= MAX_SONGS; i++) {
        if (i == 1)
            snprintf(id, isz, "u-%s", slug);
        else
            snprintf(id, isz, "u-%s_%d", slug, i);
        song_path(id, path, sizeof path);
        if (access(path, F_OK))
            break;
    }
    {
        buf_t b = { 0 };
        b_str(&b, txt);
        b_str(&b, "\n");
        r = write_file(path, b.s, b.n);
        b_free(&b);
    }
    if (r)
        snprintf(err, esz, "cannot write %s", path);
    return r;
}

/* ---- player (child process) --------------------------------------------------------- */

typedef struct {
    double x0, x1, y0, y1, x, y, step_mm, accel, vmax;
    double z0, z1, z, zstep_mm, zaccel, zvmax;     /* zstep_mm 0: no bass */
    int zdir;
    int k;          /* side of the square: +X +Y -X -Y */
    int last;       /* direction of the last move, when only one axis plays */
    double old_accel, old_mcr;
    int prepared, print_started;
    int bw[3];      /* configured current bandwidth of X, Y, Z in percent; 0 = not supported */
} rig_t;

static int query_state(const char *what, char **body, char *err, size_t esz)
{
    char path[256];
    snprintf(path, sizeof path, "/printer/objects/query?%s", what);
    return moon(path, NULL, 20, body, err, esz) == 200;
}
static const char *status_of(const char *json) { return j_get(j_get(json, "result"), "status"); }

static int is_printing(const char *st)
{
    char s[24];
    j_str(j_get(j_get(st, "print_stats"), "state"), s, sizeof s);
    return !strcmp(s, "printing") || !strcmp(s, "paused");
}
static int is_homed(const char *st)
{
    char h[8];
    j_str(j_get(j_get(st, "toolhead"), "homed_axes"), h, sizeof h);
    return strchr(h, 'x') && strchr(h, 'y') && strchr(h, 'z');
}

/* length of a move that starts and ends at rest, lasts t and cruises at v when there is time for it */
static double move_len(double v, double t, double a)
{
    return t < 2 * v / a ? a * t * t / 4 : v * (t - v / a);
}

/* distance covered after time q by a move of length move_len(v, t, a) */
static double pos_at(double v, double t, double a, double q)
{
    double ta = fmin(v / a, t / 2), vp = a * ta;
    if (q <= 0)
        return 0;
    if (q >= t)
        return vp * (t - ta);
    if (q < ta)
        return a * q * q / 2;
    if (q <= t - ta)
        return vp * (q - ta / 2);
    return vp * (t - ta) - a * (t - q) * (t - q) / 2;
}

typedef struct { double end, vz; } bnote_t;                 /* end time and speed (0 = rest) */
typedef struct { bnote_t *v; int n, i; double now; } bass_t;  /* i: current note at time now */

#define BSEG 64
/* Splits the next t seconds where the bass changes. Returns the number of pieces. */
static int bass_take(bass_t *q, double t, double *end, double *vz)
{
    double t0 = q->now, t1 = t0 + t;
    int n = 0;
    while (n < BSEG - 1) {
        while (q->i < q->n && q->v[q->i].end <= t0 + 0.002)
            q->i++;
        vz[n] = q->i < q->n ? q->v[q->i].vz : 0;
        if (q->i >= q->n || q->v[q->i].end >= t1 - 0.002)
            break;
        t0 = q->v[q->i].end;
        end[n++] = t0 - q->now;
    }
    end[n++] = t;
    q->now = t1;
    return n;
}

/* The bed turns at every move; it goes on in the same direction only if there is no room.
 * Returns the direction, or 0 if len does not fit at all. */
static int bed_dir(rig_t *r, double len)
{
    int k, d = -r->zdir;
    for (k = 0; k < 2; k++, d = -d)
        if (r->z + d * len >= r->z0 && r->z + d * len <= r->z1)
            return r->zdir = d;
    return 0;
}

/* t seconds with the melody at speed v (0 = rest) and the bass taken from q */
static void add_note(rig_t *r, buf_t *b, double v, double t, bass_t *q)
{
    double wx = r->x1 - r->x0, wy = r->y1 - r->y0;
    double half = (S.axis == 1 ? wx : S.axis == 2 ? wy : fmin(wx, wy)) / 2, end[BSEG], vz[BSEG], d;
    int n = 1, i, k, m;

    if (v <= 0) {
        double t0 = 0;
        m = bass_take(q, t, end, vz);
        for (k = 0; k < m; t0 = end[k++]) {
            d = vz[k] > 0 ? move_len(vz[k], end[k] - t0, r->zaccel) : 0;
            i = d > 0.02 ? bed_dir(r, d) : 0;
            if (i) {
                r->z += i * d;
                b_fmt(b, "G1 Z%.4f F%.2f\n", r->z, vz[k] * 60);
            } else
                b_fmt(b, "G4 P%.0f\n", (end[k] - t0) * 1000);
        }
        return;
    }
    while (move_len(v, t / n, r->accel) > half)
        n++;
    for (i = 0; i < n; i++) {
        int y = S.axis ? S.axis == 2 : r->k & 1, dir, zd;
        double *pos = y ? &r->y : &r->x, lo = y ? r->y0 : r->x0, hi = y ? r->y1 : r->x1;
        double a = r->accel, dz = 0, from = *pos, p0 = 0;
        m = bass_take(q, t / n, end, vz);
        for (k = 0; k < m; k++)         /* Klipper slows down moves that would pass the Z acceleration limit */
            if (vz[k] > 0)
                a = fmin(a, r->zaccel * v / vz[k]);
        d = move_len(v, t / n, a);
        if (d < 0.05)
            continue;
        for (k = 0; k < m; k++) {
            double p1 = pos_at(v, t / n, a, end[k]);
            dz += (p1 - p0) * vz[k] / v;
            p0 = p1;
        }
        zd = dz > 0 ? bed_dir(r, dz) : 0;
        dir = S.axis ? (r->last > 0 ? -1 : 1) : r->k < 2 ? 1 : -1;
        if (from + dir * d < lo || from + dir * d > hi)     /* the other way always fits: d <= half the window */
            dir = -dir;
        /* same way as the note before: stop in between, or the two notes would run together */
        if (S.axis && dir == r->last)
            b_str(b, "G4 P1\n");
        r->last = dir;
        for (k = 0, p0 = 0; k < m; k++) {
            double p1 = pos_at(v, t / n, a, end[k]), ratio = zd ? vz[k] / v : 0;
            *pos = from + dir * p1;
            b_fmt(b, "G1 %c%.3f", y ? 'Y' : 'X', *pos);
            if (ratio > 0) {
                r->z += zd * (p1 - p0) * ratio;
                b_fmt(b, " Z%.4f", r->z);
            }
            b_fmt(b, " F%.1f\n", v * sqrt(1 + ratio * ratio) * 60);
            p0 = p1;
        }
        r->k = (r->k + 1) & 3;
    }
}

/* 0 = go on; 1 = stop requested; -1 = error (in err) */
static int guard(rig_t *r, char *err, size_t esz)
{
    char *js;
    const char *st, *pos;
    int rc = 0;
    if (sh->stop || g_stop)
        return 1;
    if (!query_state("print_stats=state&toolhead=position,homed_axes", &js, err, esz))
        return -1;
    st = status_of(js);
    pos = j_get(j_get(st, "toolhead"), "position");
    if (is_printing(st)) {
        r->print_started = 1;
        snprintf(err, esz, "a print started: music stopped");
        rc = -1;
    } else if (!is_homed(st)) {
        snprintf(err, esz, "motors turned off: music stopped");
        rc = -1;
    } else if (fabs(j_idx(pos, 0, 0) - r->x) > 20 || fabs(j_idx(pos, 1, 0) - r->y) > 20) {
        /* 20 mm: room for tool offsets */
        snprintf(err, esz, "something else moved the head: music stopped");
        rc = -1;
    }
    free(js);
    return rc;
}

/* gear_ratio: [[2.4, 1.0], ...] or "2.4:1, ..."; none = 1; 0 if not understood */
static double gear_of(const char *g)
{
    const char *end = g ? j_skip(g) : NULL;
    double gear = 1, first = 0;
    int odd = 0;
    while (g && g < end) {
        if (isdigit((unsigned char)*g)) {
            char *e;
            double x = strtod(g, &e);
            if (x <= 0)
                return 0;
            if (odd)
                gear *= first / x;
            else
                first = x;
            odd = !odd;
            g = e;
        } else
            g++;
    }
    return odd ? 0 : gear;
}

/* Puts limits and motor bandwidth back, if RESTORE says that they were changed */
static void restore(void)
{
    char err[160], *g = read_file(RESTORE, 1024, NULL);
    if (!g)
        return;
    if (!gcode(g, 60, err, sizeof err))
        logmsg("WARNING: limits not restored (restart Klipper to do it): %s", err);
    else
        logmsg("limits restored");
    unlink(RESTORE);
    free(g);
}

/* Louder motors. Always at a standstill (M400 in the same script); not available = play at normal volume. */
static void loud(rig_t *r, const char *limits)
{
    char on[320] = "M400", off[512], err[160];
    size_t a = 4, b = (size_t)snprintf(off, sizeof off, "%s", limits);
    int i;
    for (i = 0; i < 3; i++)
        if (r->bw[i] > LOUD_PCT) {
            a += (size_t)snprintf(on + a, sizeof on - a, "\nMCLIB_SET_BANDWIDTH STEPPER=stepper_%c PERCENT=%d", "xyz"[i],
                                  LOUD_PCT);
            b += (size_t)snprintf(off + b, sizeof off - b, "\nMCLIB_SET_BANDWIDTH STEPPER=stepper_%c PERCENT=%d",
                                  "xyz"[i], r->bw[i]);
        }
    if (a == 4) {
        logmsg("louder motors not supported here");
        return;
    }
    if (write_file(RESTORE, off, b)) {      /* no way to undo it: don't do it */
        logmsg("cannot write " RESTORE ": normal volume");
        write_file(RESTORE, limits, strlen(limits));
        return;
    }
    if (!gcode(on, 60, err, sizeof err)) {
        logmsg("normal volume: %s", err);
        /* some motors may have changed: only the bandwidth goes back, the song still needs its limits */
        snprintf(on, sizeof on, "M400%s", off + strlen(limits));
        gcode(on, 60, err, sizeof err);
        write_file(RESTORE, limits, strlen(limits));
    }
}

static int prepare(rig_t *r, char *err, size_t esz)
{
    char *js, idle[24], cmd[640], limits[160];
    const char *st, *cfg, *th;
    double z, zt, zmax;
    int homed, n;

    sh->state = ST_CHECK;
    if (!query_state("print_stats=state&idle_timeout=state&toolhead", &js, err, esz))
        return -1;
    st = status_of(js);
    homed = is_homed(st);
    j_str(j_get(j_get(st, "idle_timeout"), "state"), idle, sizeof idle);
    n = is_printing(st);
    free(js);
    if (n) {
        snprintf(err, esz, "the printer is printing");
        return -1;
    }
    if (!strcmp(idle, "Printing") && (long)mono() - sh->last_end > 10) {
        snprintf(err, esz, "the printer is busy with another command");
        return -1;
    }
    if (!query_state("configfile=settings", &js, err, esz))
        return -1;
    cfg = j_get(j_get(status_of(js), "configfile"), "settings");
    {
        const char *sx = j_get(cfg, "stepper_x");
        double rd = j_num(j_get(sx, "rotation_distance"), 0);
        double fs = j_num(j_get(sx, "full_steps_per_rotation"), 200);
        r->step_mm = rd > 0 && fs > 0 ? rd / fs : 0;
        r->accel = fmin(S.accel, j_num(j_get(j_get(cfg, "printer"), "max_accel"), S.accel));
        r->vmax = fmin(S.vmax, j_num(j_get(j_get(cfg, "printer"), "max_velocity"), S.vmax));
        if (S.loud) {
            static const char *M[] = { "mclib stepper_x", "mclib stepper_y", "mclib stepper_z" };
            int i;
            for (i = 0; i < 3; i++)
                r->bw[i] = (int)clampd(j_num(j_get(j_get(cfg, M[i]), "current_bandwidth"), 0), 0, 400);
        }
        if (S.bass) {
            const char *sz = j_get(cfg, "stepper_z"), *g = j_get(sz, "gear_ratio");
            double gear = gear_of(g);
            rd = j_num(j_get(sz, "rotation_distance"), 0);
            fs = j_num(j_get(sz, "full_steps_per_rotation"), 200);
            r->zaccel = j_num(j_get(j_get(cfg, "printer"), "max_z_accel"), 100);
            r->zvmax = j_num(j_get(j_get(cfg, "printer"), "max_z_velocity"), 5) * 0.9;
            if (rd > 0 && fs > 0 && gear > 0 && r->zaccel > 0 && r->zvmax > 0)
                r->zstep_mm = rd / fs / gear;
            else
                logmsg("bass off: stepper_z not understood");
        }
    }
    free(js);
    malloc_trim(0);
    if (r->step_mm <= 0 || r->accel < 100 || r->vmax < 10) {
        snprintf(err, esz, "stepper_x rotation_distance not found in the Klipper config");
        return -1;
    }
    if (sh->stop)
        return 1;
    if (S.home || !homed) {
        sh->state = ST_HOMING;
        if (!gcode("G28", 300, err, esz))
            return -1;
        if (sh->stop)
            return 1;
        homed = 0;
    }
    if (!query_state("print_stats=state&toolhead", &js, err, esz))
        return -1;
    st = status_of(js);
    th = j_get(st, "toolhead");
    if (is_printing(st) || !is_homed(st)) {
        snprintf(err, esz, is_printing(st) ? "a print started" : "homing not complete");
        free(js);
        return -1;
    }
    z = j_idx(j_get(th, "position"), 2, 0);
    zmax = j_idx(j_get(th, "axis_maximum"), 2, 0) - 10;
    r->x0 = fmax(S.x_min, j_idx(j_get(th, "axis_minimum"), 0, 0) + EDGE_MM);
    r->x1 = fmin(S.x_max, j_idx(j_get(th, "axis_maximum"), 0, 0) - EDGE_MM);
    r->y0 = fmax(S.y_min, j_idx(j_get(th, "axis_minimum"), 1, 0) + EDGE_MM);
    r->y1 = fmin(S.y_max, j_idx(j_get(th, "axis_maximum"), 1, 0) - EDGE_MM);
    r->old_accel = j_num(j_get(th, "max_accel"), 0);
    r->old_mcr = j_num(j_get(th, "minimum_cruise_ratio"), -1);
    free(js);
    if (r->x1 - r->x0 < 40 || r->y1 - r->y0 < 40 || r->old_accel <= 0) {
        snprintf(err, esz, "movement window too small, check the settings");
        return -1;
    }
    /* just homed: lower the bed by z_drop; not homed again: only if it is still high */
    zt = homed ? fmax(z, S.z_drop) : z + S.z_drop;
    zt = fmax(fmin(zt, zmax), z);
    if (r->zstep_mm > 0) {
        /* the bed plays between zt and zt + Z_ROOM: never closer to the nozzle than zt */
        if (zmax - Z_ROOM >= S.z_drop)
            zt = fmin(zt, zmax - Z_ROOM);
        else
            r->zstep_mm = 0;
    }
    r->z = r->z0 = zt;
    r->z1 = zt + Z_ROOM;
    r->zdir = -1;
    r->x = (r->x0 + r->x1) / 2;
    r->y = (r->y0 + r->y1) / 2;
    sh->state = ST_MOVING;
    n = snprintf(cmd, sizeof cmd, "SAVE_GCODE_STATE NAME=OC_JUKEBOX\nM220 S100\nG90\nG1 Z%.2f F600\n"
                 "G1 X%.2f Y%.2f F6000\nM400\nSET_VELOCITY_LIMIT ACCEL=%.0f", zt, r->x, r->y, r->accel);
    if (r->old_mcr >= 0)
        snprintf(cmd + n, sizeof cmd - (size_t)n, " MINIMUM_CRUISE_RATIO=0");
    n = snprintf(limits, sizeof limits, "M400\nSET_VELOCITY_LIMIT ACCEL=%.3f", r->old_accel);
    if (r->old_mcr >= 0)
        snprintf(limits + n, sizeof limits - (size_t)n, " MINIMUM_CRUISE_RATIO=%.4f", r->old_mcr);
    if (write_file(RESTORE, limits, strlen(limits))) {
        snprintf(err, esz, "cannot write " RESTORE);
        return -1;
    }
    r->prepared = 1;
    if (!gcode(cmd, 120, err, esz))
        return -1;
    if (S.loud)
        loud(r, limits);
    return 0;
}

/* off: also turn the motors off (only after a normal end or Stop) */
static void cleanup(rig_t *r, int off)
{
    char err[160];
    if (!r->prepared)
        return;
    /* a print that just started keeps its own G-code state */
    if (!r->print_started && !gcode("M400\nRESTORE_GCODE_STATE NAME=OC_JUKEBOX", 60, err, sizeof err))
        logmsg("G-code state not restored: %s", err);
    restore();
    if (off && !gcode("M84", 60, err, sizeof err))
        logmsg("motors not turned off: %s", err);
}

static int play_song(rig_t *r, const char *id, char *err, size_t esz)
{
    char *txt = song_text(id), perr[160];
    song_t s;
    bass_t q = { 0 };
    buf_t b = { 0 };
    double beat, chunk = 0, dur = 0, limit = CHUNK_S * 1.5;
    int i, top = 0, shift = S.octave * 12, rc = 0;

    if (!txt || parse_rtttl(txt, &s, perr, sizeof perr)) {
        snprintf(err, esz, "%s: %s", id, txt ? perr : "song not found");
        free(txt);
        return -1;
    }
    free(txt);
    beat = 60.0 / s.bpm * 100 / S.tempo;
    for (i = 0; i < s.n; i++) {
        if (s.v[i].midi > top)
            top = s.v[i].midi;
        dur += s.v[i].beats * beat;
    }
    while (440 * pow(2, (top + shift - 69) / 12.0) * r->step_mm > r->vmax)
        shift -= 12;
    if (s.bn && r->zstep_mm > 0 && (q.v = malloc((size_t)s.bn * sizeof *q.v))) {
        int btop = 0, bs = S.bass_oct * 12;
        double e = 0;
        for (i = 0; i < s.bn; i++)
            if (s.bass[i].midi > btop)
                btop = s.bass[i].midi;
        while (440 * pow(2, (btop + bs - 69) / 12.0) * r->zstep_mm > r->zvmax)
            bs -= 12;
        for (q.n = 0; q.n < s.bn; q.n++) {
            e += s.bass[q.n].beats * beat;
            q.v[q.n].end = e;
            q.v[q.n].vz = s.bass[q.n].midi < 0 ? 0 : 440 * pow(2, (s.bass[q.n].midi + bs - 69) / 12.0) * r->zstep_mm;
        }
    }
    snprintf(sh->song, sizeof sh->song, "%s", id);
    snprintf(sh->title, sizeof sh->title, "%s", s.name);
    sh->dur = dur;
    sh->t_start = mono();
    sh->state = ST_PLAYING;
    logmsg("playing %s: %d notes, bass %d, %.1f s, octave %+d, top %.0f mm/s", id, s.n, q.n, dur, shift / 12,
           440 * pow(2, (top + shift - 69) / 12.0) * r->step_mm);
    b_str(&b, "G90\n");
    for (i = 0; i < s.n && !rc; i++) {
        double t = s.v[i].beats * beat;
        if (chunk == 0 && (rc = guard(r, err, esz)))    /* r->x/y: where the last chunk ended */
            break;
        add_note(r, &b, s.v[i].midi < 0 ? 0 : 440 * pow(2, (s.v[i].midi + shift - 69) / 12.0) * r->step_mm, t, &q);
        chunk += t;
        if (chunk >= limit || i == s.n - 1) {
            if (!gcode(b.s, 60, err, esz))
                rc = -1;
            b.n = 0;
            b_str(&b, "G90\n");
            chunk = 0;
            limit = CHUNK_S;
            if (sh->skip)
                break;
        }
    }
    b_free(&b);
    free(q.v);
    song_free(&s);
    return rc;
}

static void on_signal(int sig) { (void)sig; g_stop = 1; }

static void player(const char *first, int repeat)
{
    char err[256] = "", id[80];
    rig_t r;
    int rc;
    memset(&r, 0, sizeof r);
    snprintf(id, sizeof id, "%s", first);
    rc = prepare(&r, err, sizeof err);
    while (!rc) {
        ids_t *l;
        int i, skipped;
        rc = play_song(&r, id, err, sizeof err);
        skipped = sh->skip;
        sh->skip = 0;
        if (rc || (repeat == REP_ONCE && !skipped))
            break;
        sh->loop++;
        if (repeat == REP_ALL || skipped) {
            l = list_songs();
            for (i = 0; i < l->n && strcmp(l->id[i], id); i++)
                ;
            if (l->n)
                snprintf(id, sizeof id, "%s", l->id[(i + 1) % l->n]);
            free(l);
        }
        if (!gcode("G4 P900", 30, err, sizeof err))
            rc = -1;
    }
    sh->state = ST_STOPPING;
    cleanup(&r, rc >= 0 && S.motors_off);
    if (rc < 0) {
        snprintf(sh->error, sizeof sh->error, "%s", err);
        logmsg("stopped: %s", err);
    }
    sh->last_end = (long)mono();
    sh->state = ST_IDLE;
}

static void reap(void)
{
    int st;
    if (g_child && waitpid(g_child, &st, WNOHANG) == g_child) {
        g_child = 0;
        if (!WIFEXITED(st)) {
            snprintf(sh->error, sizeof sh->error, "the player crashed: music stopped");
            logmsg("player died, status %d", st);
            restore();
        }
        sh->state = ST_IDLE;
    }
}

/* ---- HTTP server ---------------------------------------------------------------------- */

typedef struct { char method[8], path[128], query[512], *body; size_t len; int own; } req_t;

static void send_all(int fd, const char *d, size_t n)
{
    while (n) {
        ssize_t w = send(fd, d, n, MSG_NOSIGNAL);
        if (w <= 0)
            return;
        d += w;
        n -= (size_t)w;
    }
}
static void respond(int fd, int code, const char *type, const char *extra, const char *d, size_t n)
{
    char h[512];
    int k = snprintf(h, sizeof h, "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n%s"
                     "Cache-Control: no-store\r\nConnection: close\r\n\r\n", code, code == 200 ? "OK" : "Error",
                     type, n, extra);
    send_all(fd, h, (size_t)k);
    send_all(fd, d, n);
}
static void respond_buf(int fd, buf_t *b)
{
    respond(fd, 200, "application/json", "", b->s, b->n);
    b_free(b);
}
static void respond_err(int fd, int code, const char *msg)
{
    buf_t b = { 0 };
    b_str(&b, "{\"ok\":false,\"error\":");
    b_json(&b, msg);
    b_str(&b, "}");
    respond(fd, code, "application/json", "", b.s, b.n);
    b_free(&b);
}
static void respond_ok(int fd) { respond(fd, 200, "application/json", "", "{\"ok\":true}", 11); }

static int hexval(int c)
{
    return isdigit(c) ? c - '0' : isxdigit(c) ? tolower(c) - 'a' + 10 : -1;
}
static int param(const char *q, const char *key, char *out, size_t sz)
{
    size_t k = strlen(key), n = 0;
    out[0] = 0;
    while (q && *q) {
        if (!strncmp(q, key, k) && q[k] == '=') {
            for (q += k + 1; *q && *q != '&' && n + 1 < sz; q++) {
                int c = (unsigned char)*q;
                if (c == '+')
                    c = ' ';
                else if (c == '%' && hexval((unsigned char)q[1]) >= 0 && hexval((unsigned char)q[2]) >= 0) {
                    c = hexval((unsigned char)q[1]) * 16 + hexval((unsigned char)q[2]);
                    q += 2;
                }
                if (c >= 32)
                    out[n++] = (char)c;
            }
            out[n] = 0;
            return 1;
        }
        q = strchr(q, '&');
        if (q)
            q++;
    }
    return 0;
}

static int read_request(int fd, req_t *r)
{
    char *h = malloc(MAX_HEADER + 1), *e = NULL, *q, *c;
    size_t n = 0, have, want = 0;
    double end = mono() + 15;
    int rc = -1;
    memset(r, 0, sizeof *r);
    if (!h)
        return -1;
    while (n < MAX_HEADER && mono() < end) {
        ssize_t k = recv(fd, h + n, MAX_HEADER - n, 0);
        if (k <= 0)
            goto out;
        n += (size_t)k;
        h[n] = 0;
        if ((e = strstr(h, "\r\n\r\n")))
            break;
    }
    if (!e)
        goto out;
    e += 4;
    have = n - (size_t)(e - h);
    if ((c = strcasestr(h, "\r\ncontent-length:")) && c < e)
        want = strtoul(c + 17, NULL, 10);
    /* only this page sends X-OC-Jukebox: other web sites can't start the motors from a browser */
    c = strcasestr(h, "\r\nx-oc-jukebox:");
    r->own = c && c < e;
    if (want > MAX_BODY) {
        rc = -2;
        goto out;
    }
    if (!(r->body = malloc(want + 1)))
        goto out;
    if (have > want)
        have = want;
    memcpy(r->body, e, have);
    while (have < want && mono() < end) {
        ssize_t k = recv(fd, r->body + have, want - have, 0);
        if (k <= 0)
            goto out;
        have += (size_t)k;
    }
    if (have < want)
        goto out;
    r->body[want] = 0;
    r->len = want;
    {
        char url[640];
        if (sscanf(h, "%7s %639s", r->method, url) != 2)
            goto out;
        if ((q = strchr(url, '?'))) {
            *q++ = 0;
            snprintf(r->query, sizeof r->query, "%s", q);
        }
        snprintf(r->path, sizeof r->path, "%s", url);
    }
    rc = 0;
out:
    free(h);
    if (rc) {
        free(r->body);
        r->body = NULL;
    }
    return rc;
}

static void h_state(int fd)
{
    buf_t b = { 0 };
    double el = sh->state == ST_PLAYING ? mono() - sh->t_start : 0;
    b_fmt(&b, "{\"ok\":true,\"version\":\"" VERSION "\",\"state\":\"%s\",\"stopping\":%s,\"elapsed\":%.1f,\"dur\":%.1f,"
          "\"loop\":%d,\"song\":", ST_NAME[sh->state], sh->stop && sh->state != ST_IDLE ? "true" : "false", el, sh->dur,
          sh->loop);
    b_json(&b, sh->song);
    b_str(&b, ",\"title\":");
    b_json(&b, sh->title);
    b_str(&b, ",\"error\":");
    b_json(&b, sh->error);
    b_str(&b, "}");
    respond_buf(fd, &b);
}

static void h_songs(int fd)
{
    ids_t *l = list_songs();
    buf_t b = { 0 };
    int i, n = 0;
    b_str(&b, "{\"ok\":true,\"songs\":[");
    for (i = 0; i < l->n; i++) {
        char *t = song_text(l->id[i]);
        if (!t)
            continue;
        b_fmt(&b, "%s{\"id\":\"%s\",\"rtttl\":", n++ ? "," : "", l->id[i]);
        b_json(&b, t);
        b_str(&b, "}");
        free(t);
    }
    b_str(&b, "]}");
    free(l);
    respond_buf(fd, &b);
}

static void h_export(int fd, req_t *r)
{
    char id[80], extra[200];
    buf_t b = { 0 };
    char *t;
    if (param(r->query, "id", id, sizeof id)) {
        if (!(t = song_text(id))) {
            respond_err(fd, 404, "song not found");
            return;
        }
        b_str(&b, t);
        b_str(&b, "\n");
        free(t);
        snprintf(extra, sizeof extra, "Content-Disposition: attachment; filename=\"%s.rtttl\"\r\n", id + 2);
    } else {
        ids_t *l = list_songs();
        int i;
        for (i = 0; i < l->n; i++)
            if ((t = song_text(l->id[i]))) {
                char *p;
                for (p = t; *p; p++)        /* one song per line */
                    if (*p == '\n' || *p == '\r')
                        *p = ' ';
                b_str(&b, t);
                b_str(&b, "\n");
                free(t);
            }
        free(l);
        snprintf(extra, sizeof extra, "Content-Disposition: attachment; filename=\"oc-jukebox-songs.rtttl\"\r\n");
    }
    respond(fd, 200, "text/plain; charset=utf-8", extra, b.s ? b.s : "", b.n);
    b_free(&b);
}

static int colons(const char *s) { int n = 0; for (; *s; s++) n += *s == ':'; return n; }

/* One or more songs: a line with two ':' starts a song, other lines continue it. */
static void h_import(int fd, req_t *r)
{
    buf_t cur = { 0 }, ok = { 0 }, bad = { 0 }, out = { 0 };
    char *l, *save = NULL, err[200], id[80], *body = r->body;
    int added = 0, failed = 0, last = 0;
    ids_t *all = list_songs();
    int room = MAX_SONGS - all->n;
    free(all);
    if (!strncmp(body, "\xef\xbb\xbf", 3))
        body += 3;
    l = strtok_r(body, "\r\n", &save);
    while (!last) {
        if (!l)
            last = 1;
        if (last || colons(l) >= 2) {
            if (cur.n) {
                if (added >= room)
                    snprintf(err, sizeof err, "too many songs (max %d)", MAX_SONGS);
                if (added < room && !import_one(cur.s, id, sizeof id, err, sizeof err))
                    b_fmt(&ok, "%s\"%s\"", added++ ? "," : "", id);
                else {
                    char m[300];
                    snprintf(m, sizeof m, "%.40s: %s", cur.s, err);
                    b_str(&bad, failed++ ? "," : "");
                    b_json(&bad, m);
                }
            }
            cur.n = 0;
        }
        if (l) {
            while (isspace((unsigned char)*l))
                l++;
            if (*l)
                b_str(&cur, l);
        }
        if (!last)
            l = strtok_r(NULL, "\r\n", &save);
    }
    if (!added && !failed)
        respond_err(fd, 400, "empty file");
    else {
        b_fmt(&out, "{\"ok\":%s,\"added\":[", added ? "true" : "false");
        b_str(&out, ok.s ? ok.s : "");
        b_str(&out, "],\"errors\":[");
        b_str(&out, bad.s ? bad.s : "");
        b_str(&out, "]}");
        logmsg("import: %d added, %d refused", added, failed);
        screen_edited();
        respond_buf(fd, &out);
    }
    b_free(&cur);
    b_free(&ok);
    b_free(&bad);
}

static void h_save(int fd, req_t *r)        /* replaces a song */
{
    char id[80], path[700], err[200];
    song_t s;
    param(r->query, "id", id, sizeof id);
    if (!valid_id(id)) {
        respond_err(fd, 400, "song not valid");
        return;
    }
    song_path(id, path, sizeof path);
    if (access(path, F_OK))
        respond_err(fd, 404, "song not found");
    else if (r->len > MAX_SONG - 2)
        respond_err(fd, 413, "song too long");
    else if (parse_rtttl(r->body, &s, err, sizeof err))
        respond_err(fd, 400, err);
    else {
        song_free(&s);
        if (write_file(path, r->body, r->len))
            respond_err(fd, 500, "cannot save");
        else {
            screen_edited();
            respond_ok(fd);
        }
    }
}

static void h_delete(int fd, req_t *r)
{
    char id[80], path[700];
    param(r->query, "id", id, sizeof id);
    if (!valid_id(id)) {
        respond_err(fd, 400, "song not valid");
        return;
    }
    song_path(id, path, sizeof path);
    if (unlink(path))
        respond_err(fd, 404, "song not found");
    else {
        logmsg("deleted %s", id);
        screen_edited();
        respond_ok(fd);
    }
}

static void h_play(int fd, req_t *r)
{
    char id[80], rep[8], *t;
    int repeat, i;
    param(r->query, "id", id, sizeof id);
    param(r->query, "repeat", rep, sizeof rep);
    repeat = !strcmp(rep, "one") ? REP_ONE : !strcmp(rep, "all") ? REP_ALL : REP_ONCE;
    if (g_child) {
        respond_err(fd, 409, "already playing");
        return;
    }
    if (!(t = song_text(id))) {
        respond_err(fd, 404, "song not found");
        return;
    }
    free(t);
    sh->stop = sh->skip = sh->loop = 0;
    sh->error[0] = 0;
    sh->dur = 0;
    sh->state = ST_CHECK;
    snprintf(sh->song, sizeof sh->song, "%s", id);
    sh->title[0] = 0;
    fflush(stdout);
    g_child = fork();
    if (g_child == 0) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);       /* the daemon ends: stop and restore the limits */
        for (i = 3; i < 256; i++)               /* the page, and the connection of the touchscreen */
            close(i);
        player(id, repeat);
        fflush(stdout);
        _exit(0);
    }
    if (g_child < 0) {
        g_child = 0;
        sh->state = ST_IDLE;
        respond_err(fd, 500, "cannot start the player");
        return;
    }
    respond_ok(fd);
}

static void h_settings(int fd, req_t *r)
{
    static const char *KEYS[] = { "x_min", "x_max", "y_min", "y_max", "z_drop", "accel", "vmax", "tempo", "octave",
                                  "home", "bass", "bass_oct", "loud", "motors_off", "axis", "moonraker", "apikey", NULL };
    buf_t b = { 0 };
    if (!strcmp(r->method, "POST")) {
        char v[128];
        int i;
        for (i = 0; KEYS[i]; i++)
            if (param(r->body, KEYS[i], v, sizeof v))
                set_one(KEYS[i], v);
        fix_settings();
        if (save_settings()) {
            respond_err(fd, 500, "cannot save the settings");
            return;
        }
    }
    b_fmt(&b, "{\"ok\":true,\"x_min\":%g,\"x_max\":%g,\"y_min\":%g,\"y_max\":%g,", S.x_min, S.x_max, S.y_min, S.y_max);
    b_fmt(&b, "\"loud\":%d,\"motors_off\":%d,\"axis\":%d,", S.loud, S.motors_off, S.axis);
    b_fmt(&b, "\"z_drop\":%d,\"accel\":%d,\"vmax\":%d,\"tempo\":%d,\"octave\":%d,\"home\":%d,\"bass\":%d,\"bass_oct\":%d,\"mode\":\"%s\",\"moonraker\":",
          S.z_drop, S.accel, S.vmax, S.tempo, S.octave, S.home, S.bass, S.bass_oct, is_tunneled() ? "tunneled" : "soc");
    b_json(&b, S.moonraker);
    b_str(&b, ",\"target\":");
    b_json(&b, moon_url());
    b_str(&b, ",\"apikey\":");
    b_json(&b, S.apikey[0] ? "********" : "");
    b_str(&b, "}");
    respond_buf(fd, &b);
}

static void h_screen(int fd, req_t *r)      /* the page on the touchscreen: what is ticked */
{
    int code = 200;
    char *j = !strcmp(r->method, "POST") ? screen_post(r->body ? r->body : "", r->len, &code) : screen_get();
    if (!j) {
        respond_err(fd, 500, "no memory");
        return;
    }
    respond(fd, code, "application/json", "", j, strlen(j));
    free(j);
}

static void handle(int fd)
{
    req_t r;
    const char *p;
    int post, rc = read_request(fd, &r);
    if (rc) {
        if (rc == -2)
            respond_err(fd, 413, "file too large");
        return;
    }
    p = r.path;
    post = !strcmp(r.method, "POST");
    if (post && !r.own)
        respond_err(fd, 403, "missing X-OC-Jukebox header");
    else if (!strcmp(p, "/") || !strcmp(p, "/index.html")) {
        char path[600], *d;
        size_t n;
        snprintf(path, sizeof path, "%s/web/index.html", g_dir);
        d = read_file(path, 1024 * 1024, &n);
        if (d)
            respond(fd, 200, "text/html; charset=utf-8", "", d, n);
        else
            respond_err(fd, 404, "web/index.html missing");
        free(d);
    } else if (!strcmp(p, "/api/state")) h_state(fd);
    else if (!strcmp(p, "/api/songs")) h_songs(fd);
    else if (!strcmp(p, "/api/screen")) h_screen(fd, &r);
    else if (!strcmp(p, "/api/export")) h_export(fd, &r);
    else if (!strcmp(p, "/api/settings")) h_settings(fd, &r);
    else if (post && !strcmp(p, "/api/import")) h_import(fd, &r);
    else if (post && !strcmp(p, "/api/save")) h_save(fd, &r);
    else if (post && !strcmp(p, "/api/delete")) h_delete(fd, &r);
    else if (post && !strcmp(p, "/api/play")) h_play(fd, &r);
    else if (post && !strcmp(p, "/api/stop")) { sh->stop = 1; respond_ok(fd); }
    else if (post && !strcmp(p, "/api/next")) { sh->skip = 1; respond_ok(fd); }
    else respond_err(fd, 404, "not found");
    free(r.body);
}

int main(int argc, char **argv)
{
    struct sockaddr_in a;
    struct sigaction sa;
    char path[600];
    const char *env;
    int one = 1, i;

    /* small heap: one arena, memory back to the system early */
    mallopt(M_ARENA_MAX, 1);
    mallopt(M_TRIM_THRESHOLD, 64 * 1024);
    mallopt(M_MMAP_THRESHOLD, 64 * 1024);

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--port") && i + 1 < argc)
            g_port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--dir") && i + 1 < argc)
            snprintf(g_dir, sizeof g_dir, "%s", argv[++i]);
        else if (!strcmp(argv[i], "--version")) {
            puts(VERSION);
            return 0;
        }
    }
    env = getenv("OC_JUKEBOX_DATA");
    snprintf(g_data, sizeof g_data, "%s", env && *env ? env : DATA_DIR);
    mkdir(g_data, 0755);
    snprintf(path, sizeof path, "%s/songs", g_data);
    if (mkdir(path, 0755) && errno != EEXIST)
        logmsg("WARNING: cannot create %s: %s", path, strerror(errno));
    load_settings();
    seed_songs();
    sh = mmap(NULL, sizeof *sh, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (sh == MAP_FAILED) {
        perror("mmap");
        return 1;
    }
    sh->last_end = -1000;

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    g_srv = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    setsockopt(g_srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)g_port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (g_srv < 0 || bind(g_srv, (struct sockaddr *)&a, sizeof a) || listen(g_srv, 8)) {
        logmsg("ERROR: cannot listen on port %d: %s", g_port, strerror(errno));
        return 1;
    }
    logmsg("oc-jukebox " VERSION " on port %d, moonraker %s", g_port, moon_url());
    restore();      /* a previous daemon was killed while playing */
    screen_start(g_port, g_data, VERSION);
    while (!g_stop) {
        struct pollfd pf = { g_srv, POLLIN, 0 };
        struct timeval tv = { 10, 0 };
        int c, n = poll(&pf, 1, g_child ? 1000 : -1);
        reap();
        if (n <= 0 || (c = accept4(g_srv, NULL, NULL, SOCK_CLOEXEC)) < 0)
            continue;
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        handle(c);
        close(c);
        malloc_trim(0);
    }
    close(g_srv);
    if (g_child) {
        sh->stop = 1;
        for (i = 0; i < 50 && g_child; i++) {
            usleep(100000);
            reap();
        }
    }
    logmsg("stopped");
    return 0;
}
