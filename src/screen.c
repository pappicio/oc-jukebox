/* The daemon does one thing at a time in one thread: what the touchscreen asks goes through its own web address, like a browser.
 * Here only the choice and the names of the songs are read directly. */
#define _GNU_SOURCE
#include "screen.h"
#include "happypage.h"
#include "util.h"

#include <ctype.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int port, started;
static char data_dir[512], version_of[16];

/* The threads made meanwhile leave the signals to the daemon's own thread */
static void quiet(int on, sigset_t *old)
{
    sigset_t s;
    if (!on) { pthread_sigmask(SIG_SETMASK, old, NULL); return; }
    sigemptyset(&s);
    sigaddset(&s, SIGTERM);
    sigaddset(&s, SIGINT);
    pthread_sigmask(SIG_BLOCK, &s, old);
}

/* ------------------------------------------------------------ what is on the page */

/* The motors move: a song takes two taps, like the question of the web page */
#define CLEAR "Bed clear, hands out? Tap again"

static Json *parts(void)
{
    Json *a = jarr();
    char *all = jukebox_titles(), *l, *save = NULL;
    jpush(a, hp_part("stop", "button", "Stop", "danger", NULL));
    jpush(a, hp_part("next", "button", "Next", NULL, NULL));
    for (l = strtok_r(all, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
        char *t = strchr(l, '\t');
        if (!t) continue;
        *t++ = '\0';
        jpush(a, hp_part(l, "button", *t ? t : l + 2, NULL, CLEAR));
    }
    free(all);
    return a;
}

/* Asks the daemon. Its answer, or NULL and why. */
static Json *ask(const char *method, const char *path, char *err, size_t esz)
{
    char url[300];
    HttpResp r;
    Json *j = NULL;
    snprintf(url, sizeof(url), "http://127.0.0.1:%d%s", port, path);
    snprintf(err, esz, "OC Jukebox is busy");
    if (http_request(method, url, "X-OC-Jukebox: 1\r\n", "", 0, 45, 64 * 1024, &r) == 0) {
        j = json_parse(r.body, r.len, NULL, 0);
        if (r.status != 200) {
            snprintf(err, esz, "%s", jstr_or(j, "error", "OC Jukebox refused"));
            json_free(j);
            j = NULL;
        }
        http_resp_free(&r);
    }
    return j;
}

/* What plays now, asked once for each question of the page; only the thread of the agent gets here */
static const Json *state(void)
{
    static Json *last;
    static double at = -9;
    struct timespec t;
    double now;
    char err[200];
    clock_gettime(CLOCK_MONOTONIC, &t);
    now = (double)t.tv_sec + (double)t.tv_nsec / 1e9;
    if (now - at > 0.5) {
        json_free(last);
        last = ask("GET", "/api/state", err, sizeof(err));
        clock_gettime(CLOCK_MONOTONIC, &t);
        at = (double)t.tv_sec + (double)t.tv_nsec / 1e9;
    }
    return last;
}

static Json *values(void) { return jobj(); }

static Json *hidden(void)
{
    Json *a = jarr();
    const char *now = jstr_or(state(), "state", "idle");
    if (!strcmp(now, "idle")) jpush(a, jstr("stop"));
    if (strcmp(now, "playing")) jpush(a, jstr("next"));
    return a;
}

static void line(char *t, size_t sz, const char **colour)
{
    static const char *DOING[][2] = {{"checking", "Checking the printer"}, {"homing", "Homing"},
                                     {"moving", "Lowering the bed, moving to the center"}, {"stopping", "Finishing and restoring the limits"}};
    const Json *s = state();
    const char *now = jstr_or(s, "state", "idle"), *wrong = jstr_or(s, "error", "");
    const Json *halt = s ? jget(s, "stopping") : NULL;
    size_t k;
    *colour = "accent";
    if (!s) { snprintf(t, sz, "OC Jukebox is not answering"); *colour = "warning"; }
    else if (halt && halt->t == J_BOOL && halt->b && strcmp(now, "stopping")) snprintf(t, sz, "Stopping when the current command ends");
    else if (!strcmp(now, "playing")) { snprintf(t, sz, "Playing: %s", jstr_or(s, "title", "")); *colour = "success"; }
    else if (strcmp(now, "idle")) {
        snprintf(t, sz, "%s", now);
        for (k = 0; k < sizeof(DOING) / sizeof(DOING[0]); k++) if (!strcmp(now, DOING[k][0])) snprintf(t, sz, "%s", DOING[k][1]);
    } else if (wrong[0]) { snprintf(t, sz, "%c%s", toupper((unsigned char)wrong[0]), wrong + 1); *colour = "danger"; }
    else { snprintf(t, sz, "Tap a song"); *colour = "dim"; }
}

static void work(const char *what, char *t, size_t sz, const char **colour)
{
    char path[200], err[200];
    Json *j;
    if (!strcmp(what, "stop") || !strcmp(what, "next")) snprintf(path, sizeof(path), "/api/%s", what);
    else snprintf(path, sizeof(path), "/api/play?id=%s", what);       /* small letters, digits, _ and - only */
    j = ask("POST", path, err, sizeof(err));
    if (!j) { snprintf(t, sz, "%s", err); *colour = "danger"; }
    json_free(j);
}

static int tap(const char *id, int on, char *err, size_t esz)
{
    (void)on;
    (void)err;
    (void)esz;
    hp_later(!strcmp(id, "stop") ? "Stopping..." : !strcmp(id, "next") ? "Next..." : "Starting...", work, id, 256 * 1024);
    return 0;
}

/* ------------------------------------------------------------ for the daemon */

static char *text_of(Json *j)
{
    size_t n;
    char *t = json_dump(j, -1, 0, &n);
    json_free(j);
    return t;
}

char *screen_get(void)
{
    sigset_t old;
    Json *j;
    quiet(1, &old);
    j = hp_shown();
    quiet(0, &old);
    return text_of(j);
}

char *screen_post(const char *body, size_t n, int *status)
{
    char err[200] = "bad json";
    sigset_t old;
    Json *data = json_parse(body, n, NULL, 0), *r;
    quiet(1, &old);
    r = data && data->t == J_OBJ ? hp_set(data, err, sizeof(err)) : NULL;
    quiet(0, &old);
    json_free(data);
    if (!r) {
        *status = 400;
        r = jobj();
        jset(r, "error", jstr(err));
    }
    return text_of(r);
}

void screen_edited(void) { if (started) hs_edited(); }

static void say(const char *text) { printf("%s\n", text); fflush(stdout); }

void screen_start(int p, const char *data, const char *version)
{
    static const HpConf page = {parts, NULL, values, hidden, line, tap};
    static HsConf hs;
    const char *root = getenv("OC_DIR");        /* tests */
    sigset_t old;
    port = p;
    snprintf(data_dir, sizeof(data_dir), "%s", data);
    snprintf(version_of, sizeof(version_of), "%s", version);
    hs.page = "oc-jukebox";
    hs.key = "oc-jukebox-screen";
    hs.agent = "oc_jukebox";
    hs.version = version_of;
    hs.data = data_dir;
    hs.root = root && *root ? root : "/usr/data/opencreator";
    hs.moonraker = jukebox_moonraker;
    hs.log = say;
    quiet(1, &old);
    hp_start(&hs, &page);
    quiet(0, &old);
    started = 1;
}
