// Action Man console service (switchd) - runs as a PS5 payload started by
// the console's elfldr (port 9021) or any payload loader. Everything is
// fetched on the console: romslab catalogue + covers + post links, console-side
// FileKeeper/Pixeldrain link resolution, direct HTTPS downloads and archive
// extraction into EglantinePS5's roms/updates folders. No kernel patching (no
// kstuff / browser memory capture) is needed, so the service is not tied to a
// specific firmware.
//
// The native SDL app (PPSA99422) talks to this service over loopback:
//   http://127.0.0.1:34279/api/...
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "svc.h"
#include "vendor/cjson/cJSON.h"
#include "sharezip.h"
#include "drives.h"
#include "nca.h"
#include <ctype.h>
#include "ca.h"
#include <curl/curl.h>
#include <zlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>

#define SVC_VERSION "2.9.19-mods.12" /* NO-PR: differs from the official build so the app replaces a running official service */
#define ROMSLAB "https://romslab.com"
#ifndef UPDATE_API_URL
#define UPDATE_API_URL "https://api.github.com/repos/DoctorXGR/switch-store/releases/latest"
#endif
/* nswvault.com (1Fichier) was dropped in 2.4.0: 1Fichier's free downloads
   are per-IP rate limited ("you must wait N minutes", 10-60+ min), which
   cannot be bypassed automatically on the console. Its old catalogue ids
   were 1000000 + postId and are purged when the catalogue is loaded. */
#define LEGACY_NSWVAULT_BASE 1000000
/* romslab only started publishing FileKeeper mirrors in the second half of
   April 2026; older posts are DataNodes-only and cannot be resolved on the
   console, so they are excluded without fetching every old post. */
#define ROMSLAB_CUTOFF_DATE "2026-04-18"
#define DETAIL_CACHE_V "5"
/* Multi-source catalogue (2.5.0). Global game ids are src * SRC_BASE + postId,
   so romslab ids stay unchanged (src 0) and every other source gets its own
   band. Old nswvault/1Fichier ids (1000000 + post) sit in the purge band
   between LEGACY_NSWVAULT_BASE and SRC_BASE. */
#define SRC_BASE 100000000
enum { SRC_ROMSLAB = 0, SRC_DLARCHIVE = 1, SRC_NSWITCHROMS = 2, SRC_ROMSNS = 3, SRC_ROMSSWITCH = 4 };
#define DLARCHIVE "https://dlarchive.my.id"
#define DLARCHIVE_API "https://uptobox.dlarchive.my.id/files_api.php"
#define ROMSNS_COM "https://romsns.com"
#define SITE_NSWITCHROMS "https://nswitchroms.net"
#define SITE_ROMSNS "https://romsns.net"
#define SITE_ROMSSWITCH "https://romsswitch.com"
/* Chrome/131 is rejected with HTTP 502 by romslab's WAF (Dec 2026); use a
   current browser version. HTTP 403/429/502/503 also retries with UA_SIMPLE
   so a future WAF rule change does not take the catalogue down again. */
#define UA_CHROME "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/140.0.0.0 Safari/537.36"
#define UA_SIMPLE "Mozilla/5.0"
/* Hostinger's hcdn (romsswitch.com) answers WP REST requests that have no
   browser-like Accept header with a 403 "Just a moment..." bot check, so
   always send one. */
#define ACCEPT_HDR "Accept: text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8"
#define ACCEPT_LANG_HDR "Accept-Language: en-US,en;q=0.9"

/* ------------------------------------------------------------------ util */

static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;
/* Keep service.log bounded: one previous generation + a 2 MiB live file. The
   diagnostic report only ships the tail, and a dump-archive unpack used to
   grow this file to tens/hundreds of MB. */
#define LOG_ROTATE_BYTES (2LL * 1024 * 1024)

long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void slog(const char* fmt, ...) {
    char msg[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&g_log_lock);
    {
        struct stat lst;
        if (stat(LOG_FILE, &lst) == 0 && (long long)lst.st_size >= LOG_ROTATE_BYTES) {
            rename(LOG_FILE, LOG_FILE ".1");
        }
    }
    FILE* f = fopen(LOG_FILE, "a");
    if (f) {
        time_t t = time(NULL);
        struct tm* tm = localtime(&t);
        if (tm) fprintf(f, "[%02d:%02d:%02d] ", tm->tm_hour, tm->tm_min, tm->tm_sec);
        fprintf(f, "%s\n", msg);
        fclose(f);
    }
    pthread_mutex_unlock(&g_log_lock);
}

void mkdir_p(const char* path) {
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            mkdir(tmp, 0777);
            *p = '/';
        }
    }
    mkdir(tmp, 0777);
}

int ends_ci(const char* s, const char* suf) {
    if (!s || !suf) return 0;
    size_t ls = strlen(s), lf = strlen(suf);
    if (ls < lf) return 0;
    return strcasecmp(s + ls - lf, suf) == 0;
}

int contains_ci(const char* hay, const char* needle) {
    if (!hay || !needle) return 0;
    size_t nl = strlen(needle);
    if (!nl) return 1;
    for (const char* p = hay; *p; p++)
        if (!strncasecmp(p, needle, nl)) return 1;
    return 0;
}

static int is_hex(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}
static int hexv(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return 0;
}

void url_decode(const char* in, char* out, size_t cap) {
    size_t n = 0;
    for (const char* p = in ? in : ""; *p && n + 1 < cap; p++) {
        if (*p == '%' && is_hex(p[1]) && is_hex(p[2])) {
            out[n++] = (char)(hexv(p[1]) * 16 + hexv(p[2]));
            p += 2;
        } else {
            out[n++] = *p;
        }
    }
    out[n] = 0;
}

void url_encode(const char* in, char* out, size_t cap) {
    size_t n = 0;
    for (const unsigned char* p = (const unsigned char*)(in ? in : ""); *p && n + 4 < cap; p++) {
        unsigned char c = *p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
            c == '.' || c == '~')
            out[n++] = (char)c;
        else
            n += (size_t)snprintf(out + n, cap - n, "%%%02X", c);
    }
    out[n] = 0;
}

void safe_filename(const char* in, char* out, size_t cap) {
    const char* base = in ? in : "";
    const char* s1 = strrchr(base, '/');
    if (s1) base = s1 + 1;
    const char* s2 = strrchr(base, '\\');
    if (s2) base = s2 + 1;
    size_t n = 0;
    for (const unsigned char* p = (const unsigned char*)base; *p && n + 1 < cap && n < 200; p++) {
        unsigned char c = *p;
        if (c < 32 || c == '<' || c == '>' || c == ':' || c == '"' || c == '/' || c == '\\' || c == '|' ||
            c == '?' || c == '*')
            c = '_';
        out[n++] = (char)c;
    }
    out[n] = 0;
    while (n > 0 && (out[n - 1] == ' ' || out[n - 1] == '.')) out[--n] = 0;
    if (!out[0]) snprintf(out, cap, "file.bin");
}

void json_escape(const char* in, char* out, size_t cap) {
    size_t n = 0;
    for (const unsigned char* p = (const unsigned char*)(in ? in : ""); *p && n + 8 < cap; p++) {
        unsigned char c = *p;
        if (c == '"' || c == '\\') {
            out[n++] = '\\';
            out[n++] = (char)c;
        } else if (c == '\n') {
            out[n++] = '\\';
            out[n++] = 'n';
        } else if (c == '\r') {
            out[n++] = '\\';
            out[n++] = 'r';
        } else if (c == '\t') {
            out[n++] = '\\';
            out[n++] = 't';
        } else if (c < 0x20) {
            n += (size_t)snprintf(out + n, cap - n, "\\u%04x", c);
        } else {
            out[n++] = (char)c;
        }
    }
    out[n] = 0;
}

/* ------------------------------------------------------------------ http client (libcurl) */

typedef struct {
    char* data;
    size_t len;
    size_t cap;
    size_t max;
} membuf_t;

static size_t mem_write(char* d, size_t a, size_t b, void* u) {
    membuf_t* m = (membuf_t*)u;
    size_t n = a * b;
    if (m->len + n + 1 > m->max) return 0;
    if (m->len + n + 1 > m->cap) {
        size_t nc = m->cap ? m->cap * 2 : 16384;
        while (nc < m->len + n + 1) nc *= 2;
        if (nc > m->max) nc = m->max;
        char* nd = realloc(m->data, nc);
        if (!nd) return 0;
        m->data = nd;
        m->cap = nc;
    }
    memcpy(m->data + m->len, d, n);
    m->len += n;
    m->data[m->len] = 0;
    return n;
}

static pthread_once_t g_accept_once = PTHREAD_ONCE_INIT;
static struct curl_slist* g_accept_hdr = NULL;
static void accept_hdr_init(void) {
    g_accept_hdr = curl_slist_append(g_accept_hdr, ACCEPT_HDR);
    g_accept_hdr = curl_slist_append(g_accept_hdr, ACCEPT_LANG_HDR);
}

static void curl_common(CURL* c, int timeout) {
    struct curl_blob blob = {(void*)orbit_ca_pem, orbit_ca_pem_len, CURL_BLOB_COPY};
    curl_easy_setopt(c, CURLOPT_CAINFO_BLOB, &blob);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(c, CURLOPT_USERAGENT, UA_CHROME);
    pthread_once(&g_accept_once, accept_hdr_init);
    if (g_accept_hdr) curl_easy_setopt(c, CURLOPT_HTTPHEADER, g_accept_hdr);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, (long)timeout);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(c, CURLOPT_MAXCONNECTS, 24L);
    curl_easy_setopt(c, CURLOPT_TCP_KEEPALIVE, 1L);
}

/* Easy-handle allocation / release.
   In the payload build these are plain curl_easy_init()/curl_easy_cleanup().
   Inside the native title (SWITCHD_INPROC) curl_easy_cleanup() blocks for a
   long time while tearing down a TLS connection, so handles are reset and
   parked here, then reused by curl_new(). */
#define CURL_PARK_MAX 48
static CURL* g_curl_park[CURL_PARK_MAX];
static int g_curl_park_n;
static pthread_mutex_t g_curl_park_lock = PTHREAD_MUTEX_INITIALIZER;

static CURL* curl_new(void) {
#ifdef SWITCHD_INPROC
    CURL* c = NULL;
    pthread_mutex_lock(&g_curl_park_lock);
    if (g_curl_park_n > 0) c = g_curl_park[--g_curl_park_n];
    pthread_mutex_unlock(&g_curl_park_lock);
    if (c) { curl_easy_reset(c); return c; }
#endif
    return curl_easy_init();
}

static void curl_dispose(CURL* c) {
    if (!c) return;
#ifdef SWITCHD_INPROC
    pthread_mutex_lock(&g_curl_park_lock);
    if (g_curl_park_n < CURL_PARK_MAX) {
        g_curl_park[g_curl_park_n++] = c;
        pthread_mutex_unlock(&g_curl_park_lock);
        return;
    }
    pthread_mutex_unlock(&g_curl_park_lock);
    /* curl_easy_cleanup blocks for minutes in the title runtime; leaking one
       handle when the park is full is far better than wedging a worker. */
    return;
#else
    curl_easy_cleanup(c);
#endif
}

/* Reusable easy-handle pool: covers and API calls keep their HTTP keep-alive
   connections (and TLS sessions) alive between requests instead of opening a
   fresh handshake for every cover. */
#define CURL_POOL_N 12
static CURL* g_curl_pool[CURL_POOL_N];
static unsigned char g_curl_pool_used[CURL_POOL_N];
static pthread_mutex_t g_curl_pool_lock = PTHREAD_MUTEX_INITIALIZER;

static CURL* curl_pool_acquire(void) {
    CURL* c = NULL;
    pthread_mutex_lock(&g_curl_pool_lock);
    for (int i = 0; i < CURL_POOL_N; i++) {
        if (g_curl_pool[i] && !g_curl_pool_used[i]) {
            g_curl_pool_used[i] = 1;
            c = g_curl_pool[i];
            break;
        }
    }
    if (!c) {
        for (int i = 0; i < CURL_POOL_N; i++) {
            if (!g_curl_pool[i]) {
                c = curl_new();
                if (c) {
                    curl_common(c, 30);
                    g_curl_pool[i] = c;
                    g_curl_pool_used[i] = 1;
                }
                break;
            }
        }
    }
    pthread_mutex_unlock(&g_curl_pool_lock);
    if (!c) {
        c = curl_new();
        if (c) curl_common(c, 30);
    }
    return c;
}

static void curl_pool_release(CURL* c) {
    if (!c) return;
    pthread_mutex_lock(&g_curl_pool_lock);
    for (int i = 0; i < CURL_POOL_N; i++) {
        if (g_curl_pool[i] == c) {
            g_curl_pool_used[i] = 0;
            pthread_mutex_unlock(&g_curl_pool_lock);
            return;
        }
    }
    pthread_mutex_unlock(&g_curl_pool_lock);
    curl_dispose(c); /* pool was full: this handle was temporary */
}

/* Progress-callback watchdog. On the console libcurl's own CURLOPT_TIMEOUT
   has been seen not to fire on a few stalled transfers (a worker stayed in
   curl_easy_perform for minutes, leaving the crawl on its last pages forever).
   The transfer progress callback does run during those stalls, so abort the
   transfer hard once it has outlived its timeout by a grace period. */
typedef struct {
    long long start;
    int limit_s;
} curl_wd_t;

static int curl_wd_cb(void* ud, curl_off_t a, curl_off_t b, curl_off_t c, curl_off_t d) {
    (void)a; (void)b; (void)c; (void)d;
    curl_wd_t* w = (curl_wd_t*)ud;
    if (w->limit_s > 0 && now_ms() - w->start >= (long long)w->limit_s * 1000) return 1;
    return 0;
}

static void curl_wd_apply(CURL* c, curl_wd_t* w, int limit_s) {
    w->start = now_ms();
    w->limit_s = limit_s;
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, curl_wd_cb);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, w);
}

static void curl_wd_clear(CURL* c) {
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, NULL);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, NULL);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 1L);
}

/* DNS-over-HTTPS A lookup lives further down (next to the download gateway
   fallback). curl_get_mem / vcurl_get / probe_wp_totals_url use it too when a
   console's DNS cannot resolve a catalogue host: the store then relies on the
   same real Cloudflare/Google A records and pins libcurl to them. */
static int doh_lookup_a(const char* host, char ips[][48], int max_ips);
static int dl_url_host(const char* url, char* out, size_t cap);

/* Build a CURLOPT_RESOLVE list for url's host from DoH, or NULL. */
static struct curl_slist* doh_pin_list(const char* url, int* out_n) {
    if (out_n) *out_n = 0;
    char host[128] = {0};
    if (!dl_url_host(url, host, sizeof host)) return NULL;
    char ips[8][48];
    int n = doh_lookup_a(host, ips, 8);
    if (n <= 0) return NULL;
    int port = !strncasecmp(url, "https://", 8) ? 443 : 80;
    struct curl_slist* list = NULL;
    for (int i = 0; i < n; i++) {
        char rule[200];
        snprintf(rule, sizeof rule, "%s:%d:%s", host, port, ips[i]);
        list = curl_slist_append(list, rule);
    }
    if (out_n) *out_n = n;
    return list;
}

/* GET a URL into memory. Returns 0 on transport success (check *status). */
static int curl_get_mem(const char* url, char** out, size_t* outlen, long* status, int timeout, size_t maxbytes) {
    *out = NULL;
    if (outlen) *outlen = 0;
    if (status) *status = 0;
    CURL* c = curl_pool_acquire();
    if (!c) return -1;
    membuf_t m;
    memset(&m, 0, sizeof m);
    m.max = maxbytes ? maxbytes : 32 * 1024 * 1024;
    m.data = malloc(16384);
    if (!m.data) { curl_pool_release(c); return -1; }
    m.cap = 16384;
    m.data[0] = 0;
    char ebuf[CURL_ERROR_SIZE];
    CURLcode rc = CURLE_OK;
    long st = 0;
    int ua_tried = 0, doh_tried = 0;
    struct curl_slist* pin = NULL;
    for (int iter = 0; iter < 4; iter++) {
        m.len = 0;
        m.data[0] = 0;
        ebuf[0] = 0;
        curl_easy_setopt(c, CURLOPT_USERAGENT, ua_tried ? UA_SIMPLE : UA_CHROME);
        curl_easy_setopt(c, CURLOPT_TIMEOUT, (long)timeout);
        curl_easy_setopt(c, CURLOPT_URL, url);
        if (pin) curl_easy_setopt(c, CURLOPT_RESOLVE, pin);
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, mem_write);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, &m);
        curl_easy_setopt(c, CURLOPT_ERRORBUFFER, ebuf);
        curl_wd_t wd;
        curl_wd_apply(c, &wd, timeout + 15);
        rc = curl_easy_perform(c);
        curl_wd_clear(c);
        if (pin) {
            curl_easy_setopt(c, CURLOPT_RESOLVE, NULL);
            curl_slist_free_all(pin);
            pin = NULL;
        }
        if (rc == CURLE_ABORTED_BY_CALLBACK)
            slog("curl_get_mem: watchdog aborted a stalled transfer after %ds url=%.140s", timeout + 15, url);
        st = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &st);
        curl_easy_setopt(c, CURLOPT_ERRORBUFFER, NULL);
        if (rc == CURLE_COULDNT_RESOLVE_HOST && !doh_tried) {
            doh_tried = 1;
            int n = 0;
            pin = doh_pin_list(url, &n);
            if (pin) {
                slog("curl_get_mem: DNS failed for url, retrying pinned to %d DoH address(es) url=%.140s", n, url);
                continue;
            }
        }
        if (rc == CURLE_OK && !ua_tried && (st == 403 || st == 429 || st == 502 || st == 503)) {
            ua_tried = 1;
            slog("curl_get_mem: HTTP %ld with primary UA, retrying with fallback UA url=%.140s", st, url);
            continue;
        }
        break;
    }
    curl_easy_setopt(c, CURLOPT_USERAGENT, UA_CHROME);
    curl_easy_setopt(c, CURLOPT_RESOLVE, NULL);
    curl_pool_release(c);
    if (status) *status = st;
    if (rc != CURLE_OK) {
        slog("curl_get_mem: rc=%d (%s) err='%s' url=%.140s", (int)rc, curl_easy_strerror(rc), ebuf, url);
        free(m.data);
        return -1;
    }
    *out = m.data;
    if (outlen) *outlen = m.len;
    return 0;
}

/* Persistent fetch handle for the background verifier: one easy handle per
   worker keeps DNS + TLS connections alive between requests, which makes a
   big difference on the console's network stack. */
typedef struct {
    CURL* c;
    membuf_t m;
} vcurl_t;

static vcurl_t* vcurl_new(void) {
    vcurl_t* v = calloc(1, sizeof *v);
    if (!v) return NULL;
    v->c = curl_new();
    if (!v->c) { free(v); return NULL; }
    struct curl_blob blob = {(void*)orbit_ca_pem, orbit_ca_pem_len, CURL_BLOB_COPY};
    curl_easy_setopt(v->c, CURLOPT_CAINFO_BLOB, &blob);
    curl_easy_setopt(v->c, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(v->c, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(v->c, CURLOPT_USERAGENT, UA_CHROME);
    pthread_once(&g_accept_once, accept_hdr_init);
    if (g_accept_hdr) curl_easy_setopt(v->c, CURLOPT_HTTPHEADER, g_accept_hdr);
    curl_easy_setopt(v->c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(v->c, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(v->c, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(v->c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(v->c, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(v->c, CURLOPT_MAXCONNECTS, 24L);
    curl_easy_setopt(v->c, CURLOPT_TCP_KEEPALIVE, 1L);
    v->m.max = 32 * 1024 * 1024;
    v->m.data = malloc(32768);
    if (!v->m.data) { curl_dispose(v->c); free(v); return NULL; }
    v->m.cap = 32768;
    v->m.data[0] = 0;
    curl_easy_setopt(v->c, CURLOPT_WRITEFUNCTION, mem_write);
    curl_easy_setopt(v->c, CURLOPT_WRITEDATA, &v->m);
    return v;
}

static void vcurl_free(vcurl_t* v) {
    if (!v) return;
    if (v->c) curl_dispose(v->c);
    free(v->m.data);
    free(v);
}

/* Like curl_get_mem, but over the persistent handle (falls back when NULL). */
static int vcurl_get(vcurl_t* v, const char* url, char** out, size_t* outlen, long* status, int timeout) {
    if (!v) return curl_get_mem(url, out, outlen, status, timeout, 16 * 1024 * 1024);
    *out = NULL;
    if (outlen) *outlen = 0;
    if (status) *status = 0;
    CURLcode rc = CURLE_OK;
    long st = 0;
    int ua_tried = 0, doh_tried = 0;
    struct curl_slist* pin = NULL;
    for (int iter = 0; iter < 4; iter++) {
        v->m.len = 0;
        v->m.data[0] = 0;
        curl_easy_setopt(v->c, CURLOPT_USERAGENT, ua_tried ? UA_SIMPLE : UA_CHROME);
        curl_easy_setopt(v->c, CURLOPT_URL, url);
        curl_easy_setopt(v->c, CURLOPT_TIMEOUT, (long)timeout);
        if (pin) curl_easy_setopt(v->c, CURLOPT_RESOLVE, pin);
        curl_wd_t wd;
        curl_wd_apply(v->c, &wd, timeout + 15);
        rc = curl_easy_perform(v->c);
        curl_wd_clear(v->c);
        if (pin) {
            curl_easy_setopt(v->c, CURLOPT_RESOLVE, NULL);
            curl_slist_free_all(pin);
            pin = NULL;
        }
        if (rc == CURLE_ABORTED_BY_CALLBACK)
            slog("vcurl_get: watchdog aborted a stalled transfer after %ds url=%.140s", timeout + 15, url);
        st = 0;
        curl_easy_getinfo(v->c, CURLINFO_RESPONSE_CODE, &st);
        if (rc == CURLE_COULDNT_RESOLVE_HOST && !doh_tried) {
            doh_tried = 1;
            int n = 0;
            pin = doh_pin_list(url, &n);
            if (pin) {
                slog("vcurl_get: DNS failed for url, retrying pinned to %d DoH address(es) url=%.140s", n, url);
                continue;
            }
        }
        if (rc == CURLE_OK && !ua_tried && (st == 403 || st == 429 || st == 502 || st == 503)) {
            ua_tried = 1;
            slog("vcurl_get: HTTP %ld with primary UA, retrying with fallback UA url=%.140s", st, url);
            continue;
        }
        break;
    }
    curl_easy_setopt(v->c, CURLOPT_USERAGENT, UA_CHROME);
    curl_easy_setopt(v->c, CURLOPT_RESOLVE, NULL);
    if (status) *status = st;
    if (rc != CURLE_OK) {
        slog("vcurl_get: rc=%d (%s) url=%.140s", (int)rc, curl_easy_strerror(rc), url);
        return -1;
    }
    char* copy = malloc(v->m.len + 1);
    if (!copy) return -1;
    memcpy(copy, v->m.data, v->m.len + 1);
    *out = copy;
    if (outlen) *outlen = v->m.len;
    return 0;
}

static const char* js(cJSON* o, const char* k) {
    if (!o) return "";
    cJSON* v = cJSON_GetObjectItemCaseSensitive(o, k);
    return (v && cJSON_IsString(v) && v->valuestring) ? v->valuestring : "";
}
static int ji(cJSON* o, const char* k, int def) {
    if (!o) return def;
    cJSON* v = cJSON_GetObjectItemCaseSensitive(o, k);
    return (v && cJSON_IsNumber(v)) ? v->valueint : def;
}

/* ------------------------------------------------------------------ catalogue */

typedef struct {
    int wp_id;
    int media_id;
    uint32_t catmask;
    char slug[170];
    char title[230];
    char date[16];
    char formats[24];
    char cover[320];
    int installed;
    unsigned char check; /* 0 unknown, 1 downloadable on console, 2 excluded, 3 verifying */
} game_t;

#define CAT_COUNT 12
static const struct { int id; const char* name; } g_cats[CAT_COUNT] = {
    {5, "Action & Adventure"}, {12, "Education"}, {18, "Fighting"}, {6, "First-Person Action"},
    {9, "Music & Fitness"}, {8, "Party"}, {4, "Puzzle & Strategy"}, {7, "RPG"},
    {11, "Simulation"}, {10, "Sports & Racing"}, {27, "Switch 2"}, {21, "Switch Games"}
};

static game_t* g_games = NULL;
static int g_ngames = 0, g_cap = 0;
static pthread_mutex_t g_cat_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_crawling = 0;
static volatile int g_crawl_retrying = 0; /* empty crawl is about to retry */
static volatile int g_crawl_page = 0, g_crawl_pages = 0, g_crawl_total = 0;
static char g_crawl_err[200] = {0};
static volatile int g_crawl_failed = 0;
#define CRAWL_MARKER DATA_ROOT "/crawl.done"
/* Pages that failed in a finished crawl are retried on the next start instead
   of throwing the crawl marker away and re-crawling every page on every boot. */
#define CRAWL_PENDING DATA_ROOT "/crawl.pending"
/* Set while the auto-updater downloads/extracts a release: crawl and verifier
   workers pause so the update gets the console's network to itself. */
static volatile int g_upd_downloading = 0;
static double g_free_bytes = 0, g_total_bytes = 0;

static void refresh_space(void) {
#ifdef SWITCHD_INPROC
    /* statvfs() crashes the native title runtime (it is fine in the payload
       process), so the in-process fallback leaves free space unknown and the
       app simply hides the free-space note. */
    g_free_bytes = 0;
    g_total_bytes = 0;
#else
    struct statvfs vfs;
    if (statvfs(EGL_ROOT, &vfs) == 0) {
        g_free_bytes = (double)vfs.f_bavail * (double)vfs.f_frsize;
        g_total_bytes = (double)vfs.f_blocks * (double)vfs.f_frsize;
    }
#endif
}

static int cat_bit(int id) {
    for (int i = 0; i < CAT_COUNT; i++)
        if (g_cats[i].id == id) return i;
    return -1;
}

/* Global game id helpers: gid = src * SRC_BASE + postId. */
static int gid_make(int src, int post) { return src * SRC_BASE + post; }
static int gid_src(int gid) { return gid / SRC_BASE; }
static int gid_post(int gid) { return gid % SRC_BASE; }

static const char* src_label(int src) {
    switch (src) {
        case SRC_DLARCHIVE: return "dlarchive.my.id";
        case SRC_NSWITCHROMS: return "nswitchroms.net";
        case SRC_ROMSNS: return "romsns.net";
        case SRC_ROMSSWITCH: return "romsswitch.com";
        default: return "romslab.com";
    }
}

static const char* src_site(int src) {
    switch (src) {
        case SRC_DLARCHIVE: return DLARCHIVE;
        case SRC_NSWITCHROMS: return SITE_NSWITCHROMS;
        case SRC_ROMSNS: return SITE_ROMSNS;
        case SRC_ROMSSWITCH: return SITE_ROMSSWITCH;
        default: return ROMSLAB;
    }
}

/* Build the catalogue mask for a category name from the newer sources (0 when unknown). */
static uint32_t cat_mask_for_name(const char* name) {
    if (!name || !*name) return 0;
    char low[96];
    snprintf(low, sizeof low, "%s", name);
    for (char* p = low; *p; p++) *p = (char)tolower((unsigned char)*p);
    uint32_t mask = 0;
    int b;
    if (strstr(low, "role") || strstr(low, "rpg")) { b = cat_bit(7); if (b >= 0) mask |= 1u << b; }
    if (strstr(low, "action") || strstr(low, "adventure") || strstr(low, "platform") || strstr(low, "arcade") ||
        strstr(low, "hack") || strstr(low, "stealth") || strstr(low, "horror") || strstr(low, "survival") ||
        strstr(low, "beat") || strstr(low, "visual novel") || strstr(low, "point") || strstr(low, "shoot")) {
        b = cat_bit(5); if (b >= 0) mask |= 1u << b;
    }
    if (strstr(low, "fight")) { b = cat_bit(18); if (b >= 0) mask |= 1u << b; }
    if (strstr(low, "first person") || strstr(low, "first-person") || strstr(low, "shooter") || strstr(low, "shooting")) {
        b = cat_bit(6); if (b >= 0) mask |= 1u << b;
    }
    if (strstr(low, "music") || strstr(low, "dance") || strstr(low, "fitness") || strstr(low, "rhythm") ||
        strstr(low, "training")) {
        b = cat_bit(9); if (b >= 0) mask |= 1u << b;
    }
    if (strstr(low, "party") || strstr(low, "multiplayer")) { b = cat_bit(8); if (b >= 0) mask |= 1u << b; }
    if (strstr(low, "puzzle") || strstr(low, "strategy") || strstr(low, "tactic") || strstr(low, "board") ||
        strstr(low, "card") || strstr(low, "roguelike") || strstr(low, "deckbuilder")) {
        b = cat_bit(4); if (b >= 0) mask |= 1u << b;
    }
    if (strstr(low, "simulat") || strstr(low, "lifestyle") || strstr(low, "practical")) {
        b = cat_bit(11); if (b >= 0) mask |= 1u << b;
    }
    if (strstr(low, "rac") || strstr(low, "sport") || strstr(low, "kart")) { b = cat_bit(10); if (b >= 0) mask |= 1u << b; }
    if (strstr(low, "education") || strstr(low, "study")) { b = cat_bit(12); if (b >= 0) mask |= 1u << b; }
    return mask;
}

static void html_unescape(const char* in, char* out, size_t cap);
static void text_of_range(const char* s, size_t n, char* out, size_t cap);

static void clean_title(const char* in, char* out, size_t cap) {
    snprintf(out, cap, "%s", in ? in : "");
    /* romslab titles sometimes use a UTF-8 non-breaking space before
       "Switch NSP"; normalise it so the format suffix cleanup below works */
    for (char* p = out; p[0] && p[1];) {
        if ((unsigned char)p[0] == 0xC2 && (unsigned char)p[1] == 0xA0) {
            p[0] = ' ';
            memmove(p + 1, p + 2, strlen(p + 2) + 1);
            p++;
        } else {
            p++;
        }
    }
    for (;;) {
        size_t n = strlen(out);
        while (n > 0 && (out[n - 1] == ' ' || out[n - 1] == '\t')) out[--n] = 0;
        if (ends_ci(out, "free download")) {
            n = strlen(out);
            if (n >= 13) out[n - 13] = 0;
            continue;
        }
        const char* last = NULL;
        const char* p = out;
        while ((p = strcasestr(p, " switch ")) != NULL) { last = p; p++; }
        if (last) {
            char tmp[80];
            snprintf(tmp, sizeof tmp, "%s", last + 8);
            char* save = NULL;
            int ok = 1, any = 0;
            for (char* tok = strtok_r(tmp, " ,/+", &save); tok; tok = strtok_r(NULL, " ,/+", &save)) {
                if (strcasecmp(tok, "nsp") && strcasecmp(tok, "xci") && strcasecmp(tok, "nsz") &&
                    strcasecmp(tok, "nup") && strcasecmp(tok, "nro")) {
                    ok = 0;
                    break;
                }
                any = 1;
            }
            if (ok && any) {
                ((char*)last)[0] = 0;
                continue;
            }
        }
        break;
    }
    size_t n = strlen(out);
    while (n > 0 && (out[n - 1] == ' ' || out[n - 1] == '\t')) out[--n] = 0;
}

/* Title cleanup for the newer WordPress sources. Their titles look like
   "Download Super Mario Party Jamboree Switch NSP XCI" or
   "Just Dance 2023 Edition Free Download Switch NSP ROM (Offline)". */
static void clean_title_new(const char* raw, char* out, size_t cap) {
    char buf[400];
    char tmp[400];
    html_unescape(raw ? raw : "", buf, sizeof buf);
    snprintf(tmp, sizeof tmp, "%s", buf);
    for (char* p = tmp; p[0] && p[1];) {
        if ((unsigned char)p[0] == 0xC2 && (unsigned char)p[1] == 0xA0) {
            p[0] = ' ';
            memmove(p + 1, p + 2, strlen(p + 2) + 1);
        } else {
            p++;
        }
    }
    if (!strncasecmp(tmp, "download ", 9)) memmove(tmp, tmp + 9, strlen(tmp + 9) + 1);
    char base[400];
    clean_title(tmp, base, sizeof base);
    char low[400];
    snprintf(low, sizeof low, "%s", base);
    for (char* p = low; *p; p++) *p = (char)tolower((unsigned char)*p);
    size_t cut = strlen(base);
    const char* marks[] = {" switch", " nsp", " xci", " nsz", " nup", " rom", " (nsp", " (xci", " full game",
                           " free download", " download", " guide", " for nintendo", " nintendo switch", " [20"};
    for (size_t i = 0; i < sizeof marks / sizeof marks[0]; i++) {
        const char* m = strstr(low, marks[i]);
        if (m && m > low && (size_t)(m - low) < cut) cut = (size_t)(m - low);
    }
    if (cut < strlen(base)) base[cut] = 0;
    size_t n = strlen(base);
    while (n > 0 && (base[n - 1] == ' ' || base[n - 1] == '-' || base[n - 1] == '|' || base[n - 1] == ',' ||
                     base[n - 1] == ':'))
        base[--n] = 0;
    snprintf(out, cap, "%s", base);
}

static void formats_of(const char* slug, const char* title, char* out, size_t cap) {
    char low[600];
    snprintf(low, sizeof low, "%s %s", slug ? slug : "", title ? title : "");
    for (char* p = low; *p; p++) *p = (char)tolower((unsigned char)*p);
    const char* fmts[] = {"nsp", "xci", "nsz", "nup"};
    out[0] = 0;
    for (int i = 0; i < 4; i++) {
        if (strstr(low, fmts[i])) {
            if (out[0]) strncat(out, " ", cap - strlen(out) - 1);
            strncat(out, fmts[i], cap - strlen(out) - 1);
            for (char* p = out; *p; p++) *p = (char)toupper((unsigned char)*p);
            /* re-upper only our appended token: simple approach - uppercase whole existing is fine (already upper) */
        }
    }
    if (!out[0]) snprintf(out, cap, "NSP");
}

static int is_switch_post(const char* slug, const char* title) {
    if (!slug) return 0;
    if (strcasestr(slug, "ps5") || strcasestr(slug, "ps4") || strcasestr(slug, "retro") || strcasestr(slug, "emulator"))
        return 0;
    if (strcasestr(slug, "pc-game") || strcasestr(slug, "pcgame") || strcasestr(slug, "pc-games")) return 0;
    if (!strcasestr(slug, "switch")) return 0;
    if (strcasestr(slug, "nsp") || strcasestr(slug, "xci") || strcasestr(slug, "nsz") || strcasestr(slug, "nup"))
        return 1;
    if (title && (contains_ci(title, "NSP") || contains_ci(title, "XCI") || contains_ci(title, "NSZ") ||
                  contains_ci(title, "NUP")))
        return 1;
    return 0;
}

static game_t* find_game_locked(int wp_id) {
    for (int i = 0; i < g_ngames; i++)
        if (g_games[i].wp_id == wp_id) return &g_games[i];
    return NULL;
}

static void sanitize_tsv(char* s) {
    for (; *s; s++)
        if (*s == '\t' || *s == '\n' || *s == '\r') *s = ' ';
}

static unsigned char initial_check(int wp_id, const char* date) {
    (void)wp_id;
    if (date && date[0] && strcmp(date, ROMSLAB_CUTOFF_DATE) < 0) return 2;
    return 0;
}

/* Remove an old Switch Store install left behind under the retired title ID
   PPSA99420. Only touches the folder when its param.json proves it is Switch
   Store (contentId contains SWITCHSTORE); PS5MC/Kodi and other apps share
   that title ID and are never touched. */
static void tree_rm_rf(const char* path) {
    struct stat st;
    if (stat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        DIR* d = opendir(path);
        if (d) {
            struct dirent* e;
            while ((e = readdir(d))) {
                if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
                char child[600];
                snprintf(child, sizeof child, "%s/%s", path, e->d_name);
                tree_rm_rf(child);
            }
            closedir(d);
        }
        rmdir(path);
    } else {
        unlink(path);
    }
}

static void cleanup_legacy_switchstore(void) {
    const char* legacy = "/data/homebrew/PPSA99420";
    char pp[400];
    snprintf(pp, sizeof pp, "%s/sce_sys/param.json", legacy);
    FILE* f = fopen(pp, "rb");
    if (!f) return;
    char buf[2048];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    if (!strstr(buf, "SWITCHSTORE") && !strstr(buf, "Switch Store")) return;
    mkdir_p(DATA_ROOT);
    char dst[400];
    snprintf(dst, sizeof dst, "%s/legacy-PPSA99420", DATA_ROOT);
    tree_rm_rf(dst);
    if (rename(legacy, dst) == 0) {
        slog("legacy: retired old Switch Store PPSA99420 install -> %s", dst);
    } else {
        tree_rm_rf(legacy);
        slog("legacy: removed old Switch Store PPSA99420 install (rename failed: %d)", errno);
    }
}

static void save_catalog_locked(void) {
    char tmp[512];
    snprintf(tmp, sizeof tmp, CATALOG_FILE ".tmp");
    FILE* f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "SS6\t%d\n", g_ngames);
    for (int i = 0; i < g_ngames; i++) {
        game_t* g = &g_games[i];
        char title[230], slug[170], cover[320];
        snprintf(title, sizeof title, "%s", g->title);
        snprintf(slug, sizeof slug, "%s", g->slug);
        snprintf(cover, sizeof cover, "%s", g->cover);
        sanitize_tsv(title);
        sanitize_tsv(slug);
        sanitize_tsv(cover);
        fprintf(f, "%d\t%d\t%u\t%s\t%s\t%s\t%s\t%s\t%d\n", g->wp_id, g->media_id, g->catmask, g->date, g->formats,
                slug, title, cover, (int)g->check);
    }
    fclose(f);
    rename(tmp, CATALOG_FILE);
}

static void load_catalog(void) {
    FILE* f = fopen(CATALOG_FILE, "r");
    if (!f) return;
    char line[2048];
    if (!fgets(line, sizeof line, f) ||
        (strncmp(line, "SS2\t", 4) != 0 && strncmp(line, "SS3\t", 4) != 0 && strncmp(line, "SS4\t", 4) != 0 &&
         strncmp(line, "SS5\t", 4) != 0 && strncmp(line, "SS6\t", 4) != 0)) {
        fclose(f);
        return;
    }
    int ss2 = strncmp(line, "SS2\t", 4) == 0;
    int ss5 = strncmp(line, "SS5\t", 4) == 0;
    int ss6 = strncmp(line, "SS6\t", 4) == 0;
    int dropped = 0;
    while (fgets(line, sizeof line, f)) {
        char* nl = strpbrk(line, "\r\n");
        if (nl) *nl = 0;
        if (!line[0]) continue;
        char* fields[9];
        int nf = 0;
        int want = ss2 ? 8 : 9;
        char* p = line;
        while (nf < want) {
            fields[nf++] = p;
            char* t = strchr(p, '\t');
            if (!t) break;
            *t = 0;
            p = t + 1;
        }
        if (nf < 8) continue;
        {
            int gid0 = atoi(fields[0]);
            if (gid0 >= LEGACY_NSWVAULT_BASE && gid0 < SRC_BASE) {
                dropped++;
                continue; /* removed 1Fichier / nswvault source */
            }
        }
        if (g_ngames >= g_cap) {
            int nc = g_cap ? g_cap * 2 : 1024;
            game_t* ng = realloc(g_games, sizeof(game_t) * (size_t)nc);
            if (!ng) break;
            g_games = ng;
            g_cap = nc;
        }
        game_t* g = &g_games[g_ngames];
        memset(g, 0, sizeof *g);
        g->wp_id = atoi(fields[0]);
        g->media_id = atoi(fields[1]);
        g->catmask = (uint32_t)strtoul(fields[2], NULL, 10);
        snprintf(g->date, sizeof g->date, "%s", fields[3]);
        snprintf(g->formats, sizeof g->formats, "%s", fields[4]);
        snprintf(g->slug, sizeof g->slug, "%s", fields[5]);
        clean_title(fields[6], g->title, sizeof g->title);
        snprintf(g->cover, sizeof g->cover, "%s", fields[7]);
        if (!ss2 && nf >= 9) {
            g->check = (unsigned char)atoi(fields[8]);
            if (g->check > 3) g->check = 0;
            if (g->check == 3) g->check = 0; /* interrupted verification */
        } else {
            g->check = gid_src(g->wp_id) == SRC_ROMSLAB ? initial_check(g->wp_id, g->date) : 0;
        }
        g_ngames++;
    }
    fclose(f);
    /* SS6 migration: earlier builds sometimes excluded a post permanently
       after a transient source failure / parser gap. Re-open every excluded
       entry except the romslab pre-2026-04-18 DataNodes-only posts (those are
       known-undownloadable and not worth re-fetching). v2.9.7+ shows pending
       entries immediately, so the healed games appear right away while the
       verifier rechecks them in the background. */
    int healed = 0;
    if (!ss6) {
        for (int i = 0; i < g_ngames; i++) {
            game_t* g = &g_games[i];
            if (g->check != 2) continue;
            int old_romslab = gid_src(g->wp_id) == SRC_ROMSLAB && g->date[0] &&
                              strcmp(g->date, ROMSLAB_CUTOFF_DATE) < 0;
            if (!old_romslab) {
                g->check = 0;
                healed++;
            }
        }
    }
    slog("catalogue loaded: %d games%s%s", g_ngames, ss6 ? "" : " (migrated)",
         dropped ? " - dropped nswvault entries" : "");
    if (dropped) slog("catalogue: purged %d removed nswvault/1Fichier entries", dropped);
    if (healed) slog("catalogue: re-opened %d previously excluded games for verification", healed);
    if (!ss6 || !ss5 || dropped) save_catalog_locked();
}

/* Insert or update a game. Caller holds g_cat_lock. Returns 1 if new. */
static int upsert_game_locked(int wp_id, int media_id, uint32_t catmask, const char* slug, const char* raw_title,
                              const char* date, const char* cover) {
    game_t* g = find_game_locked(wp_id);
    int isnew = 0;
    if (!g) {
        if (g_ngames >= g_cap) {
            int nc = g_cap ? g_cap * 2 : 1024;
            game_t* ng = realloc(g_games, sizeof(game_t) * (size_t)nc);
            if (!ng) return 0;
            g_games = ng;
            g_cap = nc;
        }
        g = &g_games[g_ngames++];
        memset(g, 0, sizeof *g);
        g->wp_id = wp_id;
        isnew = 1;
    }
    g->media_id = media_id > 0 ? media_id : g->media_id;
    g->catmask |= catmask;
    if (slug && *slug) snprintf(g->slug, sizeof g->slug, "%s", slug);
    char title[230];
    clean_title(raw_title, title, sizeof title);
    if (title[0]) snprintf(g->title, sizeof g->title, "%s", title);
    if (date && *date) snprintf(g->date, sizeof g->date, "%.10s", date);
    if (cover && *cover) snprintf(g->cover, sizeof g->cover, "%s", cover);
    formats_of(g->slug, g->title, g->formats, sizeof g->formats);
    if (isnew) g->check = gid_src(g->wp_id) == SRC_ROMSLAB ? initial_check(g->wp_id, g->date) : 0;
    return isnew;
}

static int fetch_media_covers(const int* ids, int n, int* out_ids, char out_covers[][320]) {
    if (n <= 0) return 0;
    char list[4096];
    size_t used = 0;
    list[0] = 0;
    for (int i = 0; i < n && used + 16 < sizeof list; i++)
        used += (size_t)snprintf(list + used, sizeof list - used, "%s%d", i ? "," : "", ids[i]);
    char url[4600];
    snprintf(url, sizeof url,
             ROMSLAB "/wp-json/wp/v2/media?include=%s&per_page=100&_fields=id,source_url,media_details", list);
    char* body = NULL;
    size_t len = 0;
    long st = 0;
    if (curl_get_mem(url, &body, &len, &st, 30, 16 * 1024 * 1024) != 0 || st != 200 || !body) {
        free(body);
        return 0;
    }
    cJSON* root = cJSON_ParseWithLength(body, len);
    free(body);
    if (!root || !cJSON_IsArray(root)) {
        cJSON_Delete(root);
        return 0;
    }
    int got = 0;
    cJSON* it = NULL;
    cJSON_ArrayForEach(it, root) {
        int id = ji(it, "id", 0);
        if (id <= 0) continue;
        const char* src = js(it, "source_url");
        cJSON* md = cJSON_GetObjectItemCaseSensitive(it, "media_details");
        cJSON* sizes = md ? cJSON_GetObjectItemCaseSensitive(md, "sizes") : NULL;
        const char* best = "";
        if (sizes) {
            const char* names[] = {"medium", "large", "thumbnail"};
            for (int k = 0; k < 3; k++) {
                cJSON* sz = cJSON_GetObjectItemCaseSensitive(sizes, names[k]);
                const char* u = js(sz, "source_url");
                if (u && *u) { best = u; break; }
            }
        }
        if (!*best) best = src;
        if (!*best) continue;
        int slot = got < n ? got : -1;
        if (slot >= 0) {
            out_ids[slot] = id;
            snprintf(out_covers[slot], 320, "%s", best);
            got++;
        }
    }
    cJSON_Delete(root);
    return got;
}

typedef struct {
    long total;
    long pages;
} wp_totals_t;

static size_t wp_totals_header(char* data, size_t size, size_t n, void* ud) {
    wp_totals_t* t = (wp_totals_t*)ud;
    size_t len = size * n;
    char line[256];
    size_t take = len < sizeof line - 1 ? len : sizeof line - 1;
    memcpy(line, data, take);
    line[take] = 0;
    char* colon = strchr(line, ':');
    if (colon) {
        *colon = 0;
        if (!strcasecmp(line, "X-WP-Total")) t->total = atol(colon + 1);
        else if (!strcasecmp(line, "X-WP-TotalPages")) t->pages = atol(colon + 1);
    }
    return len;
}

static void probe_wp_totals_url(const char* url, wp_totals_t* t) {
    t->total = 0;
    t->pages = 0;
    CURL* c = curl_new();
    if (!c) return;
    membuf_t m;
    memset(&m, 0, sizeof m);
    m.max = 65536;
    m.data = malloc(8192);
    if (!m.data) { curl_dispose(c); return; }
    m.cap = 8192;
    curl_common(c, 10);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, wp_totals_header);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, t);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, mem_write);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &m);
    int ua_tried = 0, doh_tried = 0;
    struct curl_slist* pin = NULL;
    for (int iter = 0; iter < 4; iter++) {
        t->total = 0;
        t->pages = 0;
        m.len = 0;
        m.data[0] = 0;
        curl_easy_setopt(c, CURLOPT_USERAGENT, ua_tried ? UA_SIMPLE : UA_CHROME);
        curl_easy_setopt(c, CURLOPT_URL, url);
        if (pin) curl_easy_setopt(c, CURLOPT_RESOLVE, pin);
        curl_wd_t wd;
        curl_wd_apply(c, &wd, 10 + 8);
        CURLcode prc = curl_easy_perform(c);
        curl_wd_clear(c);
        if (pin) {
            curl_easy_setopt(c, CURLOPT_RESOLVE, NULL);
            curl_slist_free_all(pin);
            pin = NULL;
        }
        if (prc == CURLE_ABORTED_BY_CALLBACK)
            slog("probe: watchdog aborted a stalled transfer url=%.120s", url);
        long st = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &st);
        if (prc == CURLE_COULDNT_RESOLVE_HOST && !doh_tried) {
            doh_tried = 1;
            int n = 0;
            pin = doh_pin_list(url, &n);
            if (pin) {
                slog("probe: DNS failed for url, retrying pinned to %d DoH address(es) url=%.120s", n, url);
                continue;
            }
        }
        if (prc == CURLE_OK && !ua_tried && (st == 403 || st == 429 || st == 502 || st == 503)) {
            ua_tried = 1;
            continue;
        }
        break;
    }
    curl_easy_setopt(c, CURLOPT_USERAGENT, UA_CHROME);
    curl_easy_setopt(c, CURLOPT_RESOLVE, NULL);
    curl_dispose(c);
    free(m.data);
}

static void probe_wp_totals(wp_totals_t* t) {
    probe_wp_totals_url(ROMSLAB "/wp-json/wp/v2/posts?per_page=1&_fields=id", t);
}

/* Cover URL from a WP REST response requested with _embed=wp:featuredmedia. */
static void embedded_cover(cJSON* it, char* out, size_t cap) {
    out[0] = 0;
    cJSON* emb = cJSON_GetObjectItemCaseSensitive(it, "_embedded");
    cJSON* fm = emb ? cJSON_GetObjectItemCaseSensitive(emb, "wp:featuredmedia") : NULL;
    cJSON* first = (fm && cJSON_IsArray(fm)) ? cJSON_GetArrayItem(fm, 0) : NULL;
    if (!first) return;
    cJSON* md = cJSON_GetObjectItemCaseSensitive(first, "media_details");
    cJSON* sizes = md ? cJSON_GetObjectItemCaseSensitive(md, "sizes") : NULL;
    const char* best = "";
    if (sizes) {
        const char* names[] = {"medium", "large", "thumbnail"};
        for (int k = 0; k < 3; k++) {
            cJSON* sz = cJSON_GetObjectItemCaseSensitive(sizes, names[k]);
            const char* u = js(sz, "source_url");
            if (u && *u) { best = u; break; }
        }
    }
    if (!*best) best = js(first, "source_url");
    snprintf(out, cap, "%s", best);
}

/* Site category id -> catalogue bit mask (loaded once per crawl/site). */
typedef struct {
    int ids[96];
    uint32_t masks[96];
    int n;
} catmap_t;

/* Category maps barely change; keep them on disk so a boot/refresh does not
   spend 10+ seconds re-fetching them from every source. 24 h freshness; a
   stale copy is used when the network fails. */
static void site_cache_tag(const char* base, char* out, size_t cap) {
    const char* p = strstr(base, "://");
    p = p ? p + 3 : base;
    size_t n = 0;
    while (*p && *p != '/' && n + 1 < cap) {
        unsigned char c = (unsigned char)*p++;
        out[n++] = (isalnum(c) || c == '.' || c == '-') ? (char)c : '_';
    }
    out[n] = 0;
    if (!out[0]) snprintf(out, cap, "site");
}

static int cache_file_fresh(const char* path, long max_age_s) {
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    long long age = (long long)time(NULL) - (long long)st.st_mtime;
    return age >= 0 && age < (long long)max_age_s;
}

static int catmap_cache_read(const char* path, catmap_t* m) {
    FILE* f = fopen(path, "r");
    if (!f) return 0;
    int n = 0;
    char line[128];
    while (fgets(line, sizeof line, f) && n < 96) {
        int id = 0;
        unsigned mk = 0;
        if (sscanf(line, "%d %u", &id, &mk) == 2 && id > 0 && mk) {
            m->ids[n] = id;
            m->masks[n] = mk;
            n++;
        }
    }
    fclose(f);
    m->n = n;
    return n;
}

static void catmap_cache_write(const char* path, const catmap_t* m) {
    FILE* f = fopen(path, "w");
    if (!f) return;
    for (int i = 0; i < m->n; i++) fprintf(f, "%d %u\n", m->ids[i], m->masks[i]);
    fclose(f);
}

static void catmap_load(const char* base, catmap_t* m) {
    m->n = 0;
    char tag[64], cache_path[600];
    site_cache_tag(base, tag, sizeof tag);
    snprintf(cache_path, sizeof cache_path, DATA_ROOT "/catmap_%s.tsv", tag);
    if (cache_file_fresh(cache_path, 24 * 3600) && catmap_cache_read(cache_path, m) > 0) return;
    char url[512];
    snprintf(url, sizeof url, "%s/wp-json/wp/v2/categories?per_page=100&_fields=id,name", base);
    char* body = NULL;
    size_t len = 0;
    long st = 0;
    if (curl_get_mem(url, &body, &len, &st, 10, 512 * 1024) != 0 || st != 200 || !body) {
        free(body);
        catmap_cache_read(cache_path, m); /* stale cache is better than no map */
        return;
    }
    cJSON* root = cJSON_ParseWithLength(body, len);
    free(body);
    if (!root || !cJSON_IsArray(root)) {
        cJSON_Delete(root);
        catmap_cache_read(cache_path, m);
        return;
    }
    cJSON* it = NULL;
    cJSON_ArrayForEach(it, root) {
        int id = ji(it, "id", 0);
        uint32_t mask = cat_mask_for_name(js(it, "name"));
        if (id > 0 && mask && m->n < 96) {
            m->ids[m->n] = id;
            m->masks[m->n] = mask;
            m->n++;
        }
    }
    cJSON_Delete(root);
    if (m->n > 0) catmap_cache_write(cache_path, m);
}

static uint32_t catmap_mask(const catmap_t* m, cJSON* cats) {
    uint32_t mask = 0;
    if (!m || !cats) return 0;
    cJSON* cj = NULL;
    cJSON_ArrayForEach(cj, cats) {
        if (!cJSON_IsNumber(cj)) continue;
        for (int i = 0; i < m->n; i++)
            if (m->ids[i] == cj->valueint) { mask |= m->masks[i]; break; }
    }
    return mask;
}

/* romsns.com shares its slugs with dlarchive posts and carries the genres
   dlarchive doesn't have; one small map gives dlarchive games their categories. */
typedef struct {
    char slug[120];
    uint32_t mask;
} slugcat_t;
static slugcat_t* g_slugcats = NULL;
static int g_nslugcats = 0;
static int g_slugcats_tried = 0;

static int slugcats_cache_read(const char* path, slugcat_t* arr, int cap) {
    FILE* f = fopen(path, "r");
    if (!f) return 0;
    int n = 0;
    char line[256];
    while (fgets(line, sizeof line, f) && n < cap) {
        char* tab = strchr(line, '\t');
        if (!tab) continue;
        *tab = 0;
        char* nl = strpbrk(tab + 1, "\r\n");
        if (nl) *nl = 0;
        unsigned mk = (unsigned)strtoul(line, NULL, 10);
        if (!mk || !tab[1] || strlen(tab + 1) >= sizeof arr[n].slug) continue;
        snprintf(arr[n].slug, sizeof arr[n].slug, "%s", tab + 1);
        arr[n].mask = mk;
        n++;
    }
    fclose(f);
    return n;
}

static void load_romsns_slugcats(void) {
    if (g_slugcats || g_slugcats_tried) return;
    g_slugcats_tried = 1;
    const int cap = 4096;
    char cpath[600];
    snprintf(cpath, sizeof cpath, DATA_ROOT "/slugcats.tsv");
    slugcat_t* arr = calloc((size_t)cap, sizeof *arr);
    if (!arr) return;
    /* The slug map is fetched once from the WP listing and then cached on disk:
       rebuilding it on every boot cost 10+ seconds before the first dlarchive
       page on a fresh service start. */
    int n = slugcats_cache_read(cpath, arr, cap);
    if (n > 0 && cache_file_fresh(cpath, 24 * 3600)) {
        g_slugcats = arr;
        g_nslugcats = n;
        slog("romsns category map: %d posts (cached)", n);
        return;
    }
    catmap_t cm;
    catmap_load(ROMSNS_COM, &cm);
    if (!cm.n) {
        if (n > 0) {
            g_slugcats = arr;
            g_nslugcats = n;
            slog("romsns category map: %d posts (stale cache)", n);
            return;
        }
        free(arr);
        g_slugcats_tried = 0;
        return;
    }
    slugcat_t* narr = calloc((size_t)cap, sizeof *narr);
    int nn = 0;
    if (narr) {
        for (int page = 1; page <= 80; page++) {
            char url[512];
            snprintf(url, sizeof url,
                     ROMSNS_COM "/wp-json/wp/v2/posts?per_page=100&page=%d&orderby=date&order=desc&_fields=slug,categories", page);
            char* body = NULL;
            size_t len = 0;
            long st = 0;
            if (curl_get_mem(url, &body, &len, &st, 15, 8 * 1024 * 1024) != 0 || st != 200 || !body) { free(body); break; }
            cJSON* root = cJSON_ParseWithLength(body, len);
            free(body);
            if (!root || !cJSON_IsArray(root)) { cJSON_Delete(root); break; }
            int nitems = cJSON_GetArraySize(root);
            cJSON* it = NULL;
            cJSON_ArrayForEach(it, root) {
                const char* slug = js(it, "slug");
                if (!slug || !*slug || nn >= cap) continue;
                uint32_t mask = catmap_mask(&cm, cJSON_GetObjectItemCaseSensitive(it, "categories"));
                if (!mask) continue;
                snprintf(narr[nn].slug, sizeof narr[nn].slug, "%s", slug);
                narr[nn].mask = mask;
                nn++;
            }
            cJSON_Delete(root);
            if (nitems < 100) break;
            usleep(80000);
        }
    }
    if (nn > 0) {
        free(arr);
        g_slugcats = narr;
        g_nslugcats = nn;
        FILE* wf = fopen(cpath, "w");
        if (wf) {
            for (int i = 0; i < nn; i++) fprintf(wf, "%u\t%s\n", g_slugcats[i].mask, g_slugcats[i].slug);
            fclose(wf);
        }
        slog("romsns category map: %d posts", nn);
    } else {
        free(narr);
        if (n > 0) {
            g_slugcats = arr;
            g_nslugcats = n;
            slog("romsns category map: %d posts (stale cache)", n);
        } else {
            free(arr);
            g_slugcats_tried = 0;
        }
    }
}

static uint32_t slugcat_lookup(const char* slug) {
    if (!g_slugcats || !slug) return 0;
    for (int i = 0; i < g_nslugcats; i++)
        if (!strcmp(g_slugcats[i].slug, slug)) return g_slugcats[i].mask;
    return 0;
}

/* Crawl one romslab listing page. Returns 0 on success (including HTTP 400 =
   past the last page, with *items_out = 0) and 1 on a transient failure. */
static int crawl_page(int page, int* added_out, int* items_out, int quick) {
    (void)quick;
    *added_out = 0;
    if (items_out) *items_out = 0;
    char url[600];
    snprintf(url, sizeof url,
             ROMSLAB "/wp-json/wp/v2/posts?per_page=100&page=%d&orderby=date&order=desc&_fields=id,slug,link,title,date,featured_media,categories",
             page);
    char* body = NULL;
    size_t len = 0;
    long st = 0;
    int fetched = 0;
    for (int attempt = 0; attempt < 2 && !fetched; attempt++) {
        free(body);
        body = NULL;
        len = 0;
        st = 0;
        if (curl_get_mem(url, &body, &len, &st, 45, 32 * 1024 * 1024) != 0 || !body) {
            if (attempt < 1) { usleep(500000u * (unsigned)(attempt + 1)); continue; }
            break;
        }
        if (st == 400) { free(body); return 0; } /* past the last listing page */
        if (st == 200) { fetched = 1; break; }
        if (st >= 500 && attempt < 1) { usleep(500000u * (unsigned)(attempt + 1)); continue; }
        break;
    }
    if (!fetched) {
        __atomic_add_fetch(&g_crawl_failed, 1, __ATOMIC_RELAXED);
        snprintf(g_crawl_err, sizeof g_crawl_err, "romslab HTTP %ld page %d", st, page);
        free(body);
        return 1;
    }
    cJSON* root = cJSON_ParseWithLength(body, len);
    free(body);
    if (!root || !cJSON_IsArray(root)) {
        cJSON_Delete(root);
        __atomic_add_fetch(&g_crawl_failed, 1, __ATOMIC_RELAXED);
        snprintf(g_crawl_err, sizeof g_crawl_err, "bad romslab JSON page %d", page);
        return 1;
    }
    if (items_out) *items_out = cJSON_GetArraySize(root);
    typedef struct {
        int wp_id, media_id;
        uint32_t catmask;
        char slug[170], raw_title[230], date[16];
    } pend_t;
    pend_t* pend = calloc(100, sizeof(pend_t));
    int np = 0;
    cJSON* it = NULL;
    cJSON_ArrayForEach(it, root) {
        int id = ji(it, "id", 0);
        if (id <= 0 || np >= 100) continue;
        const char* slug = js(it, "slug");
        cJSON* tj = cJSON_GetObjectItemCaseSensitive(it, "title");
        const char* raw = js(tj, "rendered");
        if (!is_switch_post(slug, raw)) continue;
        pend[np].wp_id = id;
        pend[np].media_id = ji(it, "featured_media", 0);
        snprintf(pend[np].slug, sizeof pend[np].slug, "%s", slug);
        snprintf(pend[np].raw_title, sizeof pend[np].raw_title, "%s", raw);
        snprintf(pend[np].date, sizeof pend[np].date, "%.10s", js(it, "date"));
        uint32_t mask = 0;
        cJSON* cats = cJSON_GetObjectItemCaseSensitive(it, "categories");
        cJSON* cj = NULL;
        cJSON_ArrayForEach(cj, cats) {
            if (cJSON_IsNumber(cj)) {
                int b = cat_bit(cj->valueint);
                if (b >= 0) mask |= (1u << b);
            }
        }
        pend[np].catmask = mask;
        np++;
    }
    cJSON_Delete(root);
    if (np == 0) {
        free(pend);
        return 0;
    }
    int* mids = calloc((size_t)np, sizeof(int));
    int* oids = calloc((size_t)np, sizeof(int));
    char (*covers)[320] = calloc((size_t)np, 320);
    for (int i = 0; i < np; i++) mids[i] = pend[i].media_id;
    int nc = 0;
    if (np > 0) nc = fetch_media_covers(mids, np, oids, covers);
    pthread_mutex_lock(&g_cat_lock);
    /* quick refresh: if fewer than 25 new posts on this page we are caught up */
    for (int i = 0; i < np; i++) {
        const char* cov = "";
        for (int k = 0; k < nc; k++)
            if (oids[k] == pend[i].media_id) { cov = covers[k]; break; }
        if (upsert_game_locked(pend[i].wp_id, pend[i].media_id, pend[i].catmask, pend[i].slug,
                               pend[i].raw_title, pend[i].date, cov))
            (*added_out)++;
    }
    pthread_mutex_unlock(&g_cat_lock);
    free(pend);
    free(mids);
    free(oids);
    free(covers);
    return 0;
}

/* dlarchive.my.id: WP custom post type "roms" with embedded covers. */
static int crawl_dlarchive_page(int page, int* added_out, int* items_out) {
    *added_out = 0;
    if (items_out) *items_out = 0;
    char url[700];
    snprintf(url, sizeof url,
             DLARCHIVE "/wp-json/wp/v2/roms?per_page=100&page=%d&orderby=date&order=desc"
                       "&_fields=id,slug,title,date,featured_media,_links,_embedded&_embed=wp:featuredmedia",
             page);
    char* body = NULL;
    size_t len = 0;
    long st = 0;
    int fetched = 0;
    for (int attempt = 0; attempt < 2 && !fetched; attempt++) {
        free(body);
        body = NULL;
        len = 0;
        st = 0;
        if (curl_get_mem(url, &body, &len, &st, 45, 32 * 1024 * 1024) != 0 || !body) {
            if (attempt < 1) { usleep(500000u * (unsigned)(attempt + 1)); continue; }
            break;
        }
        if (st == 400) { free(body); return 0; } /* past the last listing page */
        if (st == 200) { fetched = 1; break; }
        if (st >= 500 && attempt < 1) { usleep(500000u * (unsigned)(attempt + 1)); continue; }
        break;
    }
    if (!fetched) {
        __atomic_add_fetch(&g_crawl_failed, 1, __ATOMIC_RELAXED);
        snprintf(g_crawl_err, sizeof g_crawl_err, "dlarchive HTTP %ld page %d", st, page);
        free(body);
        return 1;
    }
    cJSON* root = cJSON_ParseWithLength(body, len);
    free(body);
    if (!root || !cJSON_IsArray(root)) {
        cJSON_Delete(root);
        __atomic_add_fetch(&g_crawl_failed, 1, __ATOMIC_RELAXED);
        snprintf(g_crawl_err, sizeof g_crawl_err, "bad dlarchive JSON page %d", page);
        return 1;
    }
    if (items_out) *items_out = cJSON_GetArraySize(root);
    pthread_mutex_lock(&g_cat_lock);
    cJSON* it = NULL;
    cJSON_ArrayForEach(it, root) {
        int pid = ji(it, "id", 0);
        if (pid <= 0) continue;
        const char* slug = js(it, "slug");
        cJSON* tj = cJSON_GetObjectItemCaseSensitive(it, "title");
        char raw[400];
        html_unescape(js(tj, "rendered"), raw, sizeof raw);
        char date[16];
        snprintf(date, sizeof date, "%.10s", js(it, "date"));
        int fm = ji(it, "featured_media", 0);
        char cover[320];
        embedded_cover(it, cover, sizeof cover);
        uint32_t mask = slugcat_lookup(slug);
        int gid = gid_make(SRC_DLARCHIVE, pid);
        int mid = fm > 0 ? gid_make(SRC_DLARCHIVE, fm) : 0;
        if (upsert_game_locked(gid, mid, mask, slug, raw, date, cover)) (*added_out)++;
    }
    pthread_mutex_unlock(&g_cat_lock);
    cJSON_Delete(root);
    return 0;
}

/* nswitchroms.net / romsns.net / romsswitch.com: WP posts with embedded covers
   and numeric genre categories mapped through catmap_t. */
static int crawl_wp_games_page(const char* base, int src, int page, const catmap_t* cm, int* added_out,
                               int* items_out) {
    *added_out = 0;
    if (items_out) *items_out = 0;
    char url[700];
    snprintf(url, sizeof url,
             "%s/wp-json/wp/v2/posts?per_page=100&page=%d&orderby=date&order=desc"
             "&_fields=id,slug,title,date,featured_media,categories,_links,_embedded&_embed=wp:featuredmedia",
             base, page);
    char* body = NULL;
    size_t len = 0;
    long st = 0;
    int fetched = 0;
    for (int attempt = 0; attempt < 2 && !fetched; attempt++) {
        free(body);
        body = NULL;
        len = 0;
        st = 0;
        if (curl_get_mem(url, &body, &len, &st, 45, 32 * 1024 * 1024) != 0 || !body) {
            if (attempt < 1) { usleep(500000u * (unsigned)(attempt + 1)); continue; }
            break;
        }
        if (st == 400) { free(body); return 0; } /* past the last listing page */
        if (st == 200) { fetched = 1; break; }
        if (st >= 500 && attempt < 1) { usleep(500000u * (unsigned)(attempt + 1)); continue; }
        break;
    }
    if (!fetched) {
        __atomic_add_fetch(&g_crawl_failed, 1, __ATOMIC_RELAXED);
        snprintf(g_crawl_err, sizeof g_crawl_err, "%s HTTP %ld page %d", src_label(src), st, page);
        free(body);
        return 1;
    }
    cJSON* root = cJSON_ParseWithLength(body, len);
    free(body);
    if (!root || !cJSON_IsArray(root)) {
        cJSON_Delete(root);
        __atomic_add_fetch(&g_crawl_failed, 1, __ATOMIC_RELAXED);
        snprintf(g_crawl_err, sizeof g_crawl_err, "bad %s JSON page %d", src_label(src), page);
        return 1;
    }
    if (items_out) *items_out = cJSON_GetArraySize(root);
    pthread_mutex_lock(&g_cat_lock);
    cJSON* it = NULL;
    cJSON_ArrayForEach(it, root) {
        int pid = ji(it, "id", 0);
        if (pid <= 0) continue;
        const char* slug = js(it, "slug");
        cJSON* tj = cJSON_GetObjectItemCaseSensitive(it, "title");
        char title[230];
        clean_title_new(js(tj, "rendered"), title, sizeof title);
        if (!title[0]) continue;
        char date[16];
        snprintf(date, sizeof date, "%.10s", js(it, "date"));
        int fm = ji(it, "featured_media", 0);
        char cover[320];
        embedded_cover(it, cover, sizeof cover);
        uint32_t mask = catmap_mask(cm, cJSON_GetObjectItemCaseSensitive(it, "categories"));
        int gid = gid_make(src, pid);
        int mid = fm > 0 ? gid_make(src, fm) : 0;
        if (upsert_game_locked(gid, mid, mask, slug, title, date, cover)) (*added_out)++;
    }
    pthread_mutex_unlock(&g_cat_lock);
    cJSON_Delete(root);
    return 0;
}

/* Parallel crawl queue: every source page is one job, fetched by a small
   pool of workers instead of one-by-one (a romslab page takes several seconds
   on its own, so serial crawling was the main first-launch bottleneck). */
typedef struct {
    int kind; /* 0 romslab, 1 dlarchive, 2..4 web sources */
    int page;
} crawl_job_t;

#define CRAWL_JOBS_MAX 900
/* The console's network stack chokes on too many simultaneous TLS handshakes
   (the old 10 crawl workers + 16 verifier threads produced mass timeouts and
   made the service look frozen). Keep the pool modest and reliable. */
#define CRAWL_WORKERS 4
static crawl_job_t g_cjobs[CRAWL_JOBS_MAX];
static int g_ncjobs, g_cjob_next, g_cpages_done;
static int g_cjob_active; /* jobs currently being fetched by a worker */
static volatile int g_crawl_enqueue_done;
static crawl_job_t g_cjob_failed[CRAWL_JOBS_MAX];
static int g_cjob_nfailed;
static pthread_mutex_t g_cjob_lock = PTHREAD_MUTEX_INITIALIZER;
static catmap_t g_web_cm[3];
static int g_crawl_quick;
static const char* const g_web_bases[3] = {SITE_NSWITCHROMS, SITE_ROMSNS, SITE_ROMSSWITCH};
static const int g_web_srcs[3] = {SRC_NSWITCHROMS, SRC_ROMSNS, SRC_ROMSSWITCH};
/* Total pages per crawl kind (0 romslab, 1 dlarchive, 2..4 web sources), so a
   quick refresh can keep paging through a source while it is still finding
   new posts (a source the catalogue has never seen catches up in one pass). */
static volatile int g_src_kind_pages[5];
/* 1 when the start-up probe for that source failed: the crawl then queues
   page 1 and follows the listing page by page while pages come back full. */
static volatile int g_src_kind_dynamic[5];

static int crawl_kind_cap(int kind) {
    return kind == 0 ? 160 : 120;
}

static const char* crawl_kind_label(int kind) {
    return kind == 0 ? "romslab" : kind == 1 ? "dlarchive" : src_label(g_web_srcs[kind - 2]);
}

/* caller holds g_cjob_lock */
static int crawl_queue_add_locked(int kind, int page) {
    for (int i = 0; i < g_ncjobs; i++)
        if (g_cjobs[i].kind == kind && g_cjobs[i].page == page) return 0;
    if (g_ncjobs >= CRAWL_JOBS_MAX) return 0;
    g_cjobs[g_ncjobs].kind = kind;
    g_cjobs[g_ncjobs].page = page;
    g_ncjobs++;
    return 1;
}

static int crawl_queue_add(int kind, int page) {
    pthread_mutex_lock(&g_cjob_lock);
    int added = crawl_queue_add_locked(kind, page);
    if (added) g_crawl_pages = g_ncjobs;
    pthread_mutex_unlock(&g_cjob_lock);
    return added;
}

static void* crawl_worker(void* arg) {
    (void)arg;
    for (;;) {
        if (g_upd_downloading) { usleep(250000); continue; }
        pthread_mutex_lock(&g_cjob_lock);
        int have = g_cjob_next < g_ncjobs;
        crawl_job_t job;
        if (have) {
            job = g_cjobs[g_cjob_next++];
            g_cjob_active++;
        }
        /* Only stop when nothing is queued AND no worker is still fetching
           (a running worker may still append the next page of its source). */
        int quit = !have && g_crawl_enqueue_done && g_cjob_active == 0;
        pthread_mutex_unlock(&g_cjob_lock);
        if (!have) {
            if (quit) break;
            usleep(25000);
            continue;
        }
        /* One source/page failing must never abort the rest of the crawl. */
        int added = 0, items = 0;
        int failed;
        if (job.kind == 0) failed = crawl_page(job.page, &added, &items, g_crawl_quick);
        else if (job.kind == 1) failed = crawl_dlarchive_page(job.page, &added, &items);
        else failed = crawl_wp_games_page(g_web_bases[job.kind - 2], g_web_srcs[job.kind - 2], job.page,
                                          &g_web_cm[job.kind - 2], &added, &items);
        const char* lbl = crawl_kind_label(job.kind);
        int count = 0, do_save = 0;
        pthread_mutex_lock(&g_cjob_lock);
        if (failed) {
            if (g_cjob_nfailed < CRAWL_JOBS_MAX) g_cjob_failed[g_cjob_nfailed++] = job;
        } else if (items >= 100 && job.page < crawl_kind_cap(job.kind)) {
            /* A full page means the source has more pages. With a working probe
               those pages were queued up front; when the probe failed we follow
               the source page by page here instead of skipping it. */
            if (__atomic_load_n(&g_src_kind_dynamic[job.kind], __ATOMIC_RELAXED)) {
                if (crawl_queue_add_locked(job.kind, job.page + 1)) g_crawl_pages = g_ncjobs;
            } else if (g_crawl_quick && added >= 25) {
                int npages = __atomic_load_n(&g_src_kind_pages[job.kind], __ATOMIC_RELAXED);
                int next = job.page + 1;
                if (next <= npages && next <= 60 && crawl_queue_add_locked(job.kind, next))
                    g_crawl_pages = g_ncjobs;
            }
        }
        g_cpages_done++;
        g_crawl_page = g_cpages_done;
        do_save = (!failed && g_cpages_done % 10 == 0);
        pthread_mutex_unlock(&g_cjob_lock);
        if (!failed) {
            pthread_mutex_lock(&g_cat_lock);
            count = g_ngames;
            if (do_save) save_catalog_locked();
            pthread_mutex_unlock(&g_cat_lock);
            slog("crawl %s page %d: +%d (%d games)", lbl, job.page, added, count);
        } else {
            slog("crawl %s page %d: failed", lbl, job.page);
        }
        pthread_mutex_lock(&g_cjob_lock);
        g_cjob_active--;
        pthread_mutex_unlock(&g_cjob_lock);
    }
    return NULL;
}

static int crawl_marker_exists(void) {
    struct stat st;
    return stat(CRAWL_MARKER, &st) == 0;
}

static void crawl_marker_write(void) {
    FILE* f = fopen(CRAWL_MARKER, "w");
    if (f) {
        fprintf(f, "ok %lld\n", (long long)time(NULL));
        fclose(f);
    }
}

/* Seconds since the last completed crawl; -1 when there is no marker. A marker
   written by an older build (no timestamp) counts as old, so the first start
   after upgrading still does one normal refresh. */
static long long crawl_marker_age_sec(void) {
    FILE* f = fopen(CRAWL_MARKER, "r");
    if (!f) return -1;
    char buf[64] = "";
    if (!fgets(buf, sizeof buf, f)) { fclose(f); return 86400LL * 365; }
    fclose(f);
    if (strncmp(buf, "ok", 2) != 0) return 86400LL * 365;
    long long t = 0;
    if (sscanf(buf + 2, "%lld", &t) != 1 || t <= 0) return 86400LL * 365;
    long long now = (long long)time(NULL);
    if (t > now) return 86400LL * 365;
    return now - t;
}

/* Pages that failed earlier, persisted so the next start retries just them. */
static int crawl_pending_load(crawl_job_t* out, int max) {
    int n = 0;
    FILE* f = fopen(CRAWL_PENDING, "r");
    if (!f) return 0;
    char line[64];
    while (fgets(line, sizeof line, f) && n < max) {
        int kind = -1, page = -1;
        if (sscanf(line, "%d %d", &kind, &page) == 2 && kind >= 0 && kind <= 4 && page >= 1) {
            out[n].kind = kind;
            out[n].page = page;
            n++;
        }
    }
    fclose(f);
    return n;
}

static void crawl_pending_save(const crawl_job_t* jobs, int n) {
    if (!jobs || n <= 0) {
        unlink(CRAWL_PENDING);
        return;
    }
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s.tmp", CRAWL_PENDING);
    FILE* f = fopen(tmp, "w");
    if (!f) return;
    for (int i = 0; i < n; i++) fprintf(f, "%d %d\n", jobs[i].kind, jobs[i].page);
    fflush(f);
    fclose(f);
    rename(tmp, CRAWL_PENDING);
}

static void diag_trigger_async(const char* reason);

typedef struct {
    const char* url;
    wp_totals_t t;
} probe_req_t;

static void* probe_thread_fn(void* arg) {
    probe_req_t* p = (probe_req_t*)arg;
    probe_wp_totals_url(p->url, &p->t);
    return NULL;
}

/* Probe the five source totals concurrently: on a down/slow network the old
   sequential probes spent minutes here before the first catalogue page. */
static void probe_all_totals(wp_totals_t out[5]) {
    const char* web_base[3] = {SITE_NSWITCHROMS, SITE_ROMSNS, SITE_ROMSSWITCH};
    probe_req_t req[5];
    char web_url[3][300];
    req[0].url = ROMSLAB "/wp-json/wp/v2/posts?per_page=1&_fields=id";
    req[1].url = DLARCHIVE "/wp-json/wp/v2/roms?per_page=1&_fields=id";
    for (int i = 0; i < 3; i++) {
        snprintf(web_url[i], sizeof web_url[i], "%s/wp-json/wp/v2/posts?per_page=1&_fields=id", web_base[i]);
        req[2 + i].url = web_url[i];
    }
    pthread_t th[5];
    int started[5] = {0};
    for (int i = 0; i < 5; i++) {
        memset(&req[i].t, 0, sizeof req[i].t);
        if (pthread_create(&th[i], NULL, probe_thread_fn, &req[i]) == 0) started[i] = 1;
    }
    for (int i = 0; i < 5; i++) {
        if (started[i]) pthread_join(th[i], NULL);
        else probe_wp_totals_url(req[i].url, &req[i].t);
        out[i] = req[i].t;
    }
}

/* Replace the queue with just the jobs that failed in the last round. */
static void crawl_requeue_failed(void) {
    pthread_mutex_lock(&g_cjob_lock);
    g_ncjobs = 0;
    g_cjob_next = 0;
    g_cjob_active = 0;
    g_cpages_done = 0;
    g_crawl_page = 0;
    for (int i = 0; i < g_cjob_nfailed && g_ncjobs < CRAWL_JOBS_MAX; i++)
        crawl_queue_add_locked(g_cjob_failed[i].kind, g_cjob_failed[i].page);
    g_crawl_pages = g_ncjobs > 0 ? g_ncjobs : 1;
    g_crawl_enqueue_done = 1;
    g_cjob_nfailed = 0;
    g_crawl_failed = 0;
    g_crawl_err[0] = 0;
    pthread_mutex_unlock(&g_cjob_lock);
}

static int crawl_start_workers(pthread_t* th) {
    int nth = 0;
    for (int i = 0; i < CRAWL_WORKERS; i++) {
        if (pthread_create(&th[i], NULL, crawl_worker, NULL) == 0) nth++;
        else break;
    }
    return nth;
}

static void crawl_finish_workers(pthread_t* th, int nth) {
    if (nth == 0) crawl_worker(NULL); /* fallback: do it on this thread */
    for (int i = 0; i < nth; i++) pthread_join(th[i], NULL);
}

static void crawl_run_queue(void) {
    pthread_t th[CRAWL_WORKERS];
    int nth = crawl_start_workers(th);
    crawl_finish_workers(th, nth);
}

static void* crawl_thread(void* arg) {
    (void)arg;
    int empty_retries = 0;
    crawl_job_t* pend = (crawl_job_t*)malloc(sizeof(crawl_job_t) * CRAWL_JOBS_MAX);
    for (;;) {
        g_crawling = 1;
        g_crawl_retrying = 0;
        g_crawl_err[0] = 0;
        g_crawl_failed = 0;
        int existing = 0;
        pthread_mutex_lock(&g_cat_lock);
        existing = g_ngames;
        pthread_mutex_unlock(&g_cat_lock);
        /* A missing marker means no full crawl has ever completed (fresh
           install or an older catalog loaded from before v2.9.1): do a full
           pass over every source so a previously aborted crawl can heal. */
        int have_marker = crawl_marker_exists();
        int quick = existing > 0 && have_marker;
        g_crawl_quick = quick;
        int npend = pend ? crawl_pending_load(pend, CRAWL_JOBS_MAX) : 0;
        long long age = (quick && npend == 0) ? crawl_marker_age_sec() : -1;
        /* Every app launch restarts the service; do not re-crawl the same
           pages again when a complete crawl just finished two minutes ago. */
        if (age >= 0 && age < 120) {
            slog("crawl skipped: refreshed %llds ago", age);
            g_crawl_retrying = 0;
            g_crawling = 0;
            free(pend);
            return NULL;
        }
        slog("crawl start (%s, %d cached%s)", quick ? "refresh" : "full", existing,
             npend > 0 ? ", retrying earlier failed pages" : "");

        pthread_mutex_lock(&g_cjob_lock);
        g_ncjobs = 0;
        g_cjob_next = 0;
        g_cjob_active = 0;
        g_cpages_done = 0;
        g_crawl_page = 0;
        g_crawl_enqueue_done = 0;
        g_cjob_nfailed = 0;
        pthread_mutex_unlock(&g_cjob_lock);
        for (int k = 0; k < 5; k++) {
            g_src_kind_pages[k] = 0;
            g_src_kind_dynamic[k] = 0;
        }

        wp_totals_t wt[5];
        probe_all_totals(wt);
        int rs_total = (int)wt[0].total;
        int dl_total = (int)wt[1].total;
        int web_total[3] = {(int)wt[2].total, (int)wt[3].total, (int)wt[4].total};
        const char* web_base[3] = {SITE_NSWITCHROMS, SITE_ROMSNS, SITE_ROMSSWITCH};
        int probes_bad = 0;
        for (int i = 0; i < 5; i++)
            if (wt[i].total <= 0) probes_bad++;
        if (probes_bad)
            slog("crawl: %d source probe(s) failed - discovering those sources page by page", probes_bad);
        g_crawl_total = rs_total + dl_total + web_total[0] + web_total[1] + web_total[2];
        g_crawl_pages = 1;

        /* Quick refresh only pulls the newest 2 pages of each source. If the
           catalogue is missing most or all of a source's games (a source that
           failed during the first full crawl - e.g. dlarchive timing out while
           its probe still answered), a quick refresh would never backfill
           them. Detect that and re-crawl every page of that source (a healthy
           romslab catalogue holds ~95% of its probed post count because old
           DataNodes-only posts are skipped; the other sources are 1:1). */
        int known[5] = {0, 0, 0, 0, 0};
        {
            pthread_mutex_lock(&g_cat_lock);
            for (int i = 0; i < g_ngames; i++) {
                int src = gid_src(g_games[i].wp_id);
                if (src >= 0 && src < 5) known[src]++;
            }
            pthread_mutex_unlock(&g_cat_lock);
        }
        int src_total[5] = {rs_total, dl_total, web_total[0], web_total[1], web_total[2]};
        int backfill[5] = {0, 0, 0, 0, 0};
        static const char* const bk_label[5] = {"romslab", "dlarchive", "nswitchroms.net", "romsns.net",
                                                "romsswitch.com"};
        for (int k = 0; k < 5; k++) {
            if (!quick || src_total[k] <= 0) continue;
            if (known[k] * 10 < src_total[k] * 9) {
                backfill[k] = 1;
                slog("crawl: %s catalogue has only %d of ~%d games - refetching all pages", bk_label[k], known[k],
                     src_total[k]);
            }
        }

        /* romslab (kind 0) */
        int rs_pages = rs_total > 0 ? (rs_total + 99) / 100 : 0;
        if (rs_pages <= 0) {
            g_src_kind_dynamic[0] = 1;
            rs_pages = 1; /* bootstrap page; grows automatically while pages come back full */
        }
        g_src_kind_pages[0] = rs_pages;
        int rs_n = (quick && !backfill[0]) ? (rs_pages < 2 ? rs_pages : 2) : rs_pages;
        for (int page = 1; page <= rs_n; page++) crawl_queue_add(0, page);

        /* Start the workers right away so the romslab pages are already being
           fetched while the category maps for the other sources load (the
           romsns genre map alone took ~12 s before the first page on a fresh
           install). enqueue_done stays 0 until every source is queued. */
        pthread_t th[CRAWL_WORKERS];
        int nth = crawl_start_workers(th);

        /* dlarchive (kind 1) */
        int dl_pages = dl_total > 0 ? (dl_total + 99) / 100 : 0;
        if (dl_pages <= 0) {
            g_src_kind_dynamic[1] = 1;
            dl_pages = 1;
        }
        g_src_kind_pages[1] = dl_pages;
        int dl_n = (quick && !backfill[1]) ? (dl_pages < 2 ? dl_pages : 2) : dl_pages;
        if (dl_n > 0) load_romsns_slugcats(); /* genre join map for dlarchive posts */
        for (int page = 1; page <= dl_n; page++) crawl_queue_add(1, page);

        /* web sources (kinds 2..4) */
        for (int s = 0; s < 3; s++) {
            int pgs = web_total[s] > 0 ? (web_total[s] + 99) / 100 : 0;
            if (pgs <= 0) {
                g_src_kind_dynamic[2 + s] = 1;
                pgs = 1;
            }
            g_src_kind_pages[2 + s] = pgs;
            int wn = (quick && !backfill[2 + s]) ? 1 : pgs;
            if (wn > 0) catmap_load(web_base[s], &g_web_cm[s]);
            for (int page = 1; page <= wn; page++) crawl_queue_add(2 + s, page);
        }
        /* pages that failed on a previous run (only the failed ones, not everything) */
        for (int i = 0; i < npend; i++) crawl_queue_add(pend[i].kind, pend[i].page);

        pthread_mutex_lock(&g_cjob_lock);
        g_crawl_pages = g_ncjobs > 0 ? g_ncjobs : 1;
        g_crawl_enqueue_done = 1;
        pthread_mutex_unlock(&g_cjob_lock);
        crawl_finish_workers(th, nth);

        int repair_rounds = 0;
        int total = 0;
        for (;;) {
            if (repair_rounds > 0) crawl_run_queue();
            pthread_mutex_lock(&g_cat_lock);
            save_catalog_locked();
            total = g_ngames;
            pthread_mutex_unlock(&g_cat_lock);
            pthread_mutex_lock(&g_cjob_lock);
            int nfail = g_cjob_nfailed;
            pthread_mutex_unlock(&g_cjob_lock);
            slog("crawl done: %d games (%d failed pages)", total, nfail);
            if (total > 0 && nfail == 0) {
                crawl_marker_write();
                crawl_pending_save(NULL, 0);
                g_crawl_err[0] = 0;
                g_crawl_retrying = 0;
                diag_trigger_async("crawl-done");
                g_crawling = 0;
                free(pend);
                return NULL;
            }
            /* Failed pages: retry ONLY those jobs a couple of times so a
               transient source failure heals without hammering every source
               again. This applies to an empty bootstrap too (all probes down,
               the 5 bootstrap pages failed) - previously that case skipped
               the repair rounds and sat on "page 5/5" until the 8-30 s sleep. */
            if (nfail > 0 && repair_rounds < 2) {
                repair_rounds++;
                int wait_s = 6 * repair_rounds;
                if (total == 0)
                    slog("crawl failed (%d failed pages, 0 games) - retrying those in %ds (round %d)",
                         nfail, wait_s, repair_rounds);
                else
                    slog("crawl incomplete (%d failed pages) - retrying just those in %ds (round %d)",
                         nfail, wait_s, repair_rounds);
                pthread_mutex_lock(&g_cjob_lock);
                g_crawl_retrying = 1;
                g_crawl_page = 0;
                g_crawl_pages = 0;
                pthread_mutex_unlock(&g_cjob_lock);
                sleep(wait_s);
                crawl_requeue_failed();
                g_crawl_retrying = 0;
                continue;
            }
            break;
        }
        if (total == 0) {
            /* Network may not be up yet at boot, or every source was blocked
               for a moment: keep retrying instead of leaving an empty store.
               Reset the progress counters and flag the retry so the app shows
               an indeterminate "retrying" state instead of a full 5/5 bar
               that looks frozen. */
            empty_retries++;
            int wait_s = empty_retries < 4 ? 8 : 30;
            pthread_mutex_lock(&g_cjob_lock);
            g_crawl_page = 0;
            g_crawl_pages = 0;
            g_crawling = 1;
            g_crawl_retrying = 1;
            pthread_mutex_unlock(&g_cjob_lock);
            slog("catalogue is empty; retrying in %ds (attempt %d)", wait_s, empty_retries);
            diag_trigger_async("crawl-empty");
            sleep(wait_s);
            continue;
        }
        /* A few pages still failed after the repair rounds: keep everything we
           got (every other page is in the catalogue), mark the catalogue as
           crawled and remember only those pages for the next start. The marker
           is never deleted, so the next boot refreshes 1-2 pages instead of
           re-crawling all 100+ pages and timing out again. */
        crawl_marker_write();
        pthread_mutex_lock(&g_cjob_lock);
        int nleft = g_cjob_nfailed;
        crawl_pending_save(g_cjob_failed, nleft);
        pthread_mutex_unlock(&g_cjob_lock);
        slog("crawl finished: %d games, %d page(s) saved for retry", total, nleft);
        diag_trigger_async("crawl-incomplete");
        g_crawl_retrying = 0;
        g_crawling = 0;
        free(pend);
        return NULL;
    }
}

/* ------------------------------------------------------------------ installed library */

static int g_installed_ids[512];
static int g_ninstalled = 0;
static pthread_mutex_t g_lib_lock = PTHREAD_MUTEX_INITIALIZER;

static void load_library(void) {
    pthread_mutex_lock(&g_lib_lock);
    g_ninstalled = 0;
    FILE* f = fopen(LIB_FILE, "r");
    if (f) {
        char line[512];
        while (fgets(line, sizeof line, f)) {
            int id = atoi(line);
            if (id > 0 && g_ninstalled < 512) g_installed_ids[g_ninstalled++] = id;
        }
        fclose(f);
    }
    pthread_mutex_unlock(&g_lib_lock);
    pthread_mutex_lock(&g_cat_lock);
    for (int i = 0; i < g_ngames; i++) {
        g_games[i].installed = 0;
        for (int k = 0; k < g_ninstalled; k++)
            if (g_installed_ids[k] == g_games[i].wp_id) g_games[i].installed = 1;
    }
    pthread_mutex_unlock(&g_cat_lock);
}

static void add_library_entry(int wp_id, const char* title) {
    pthread_mutex_lock(&g_lib_lock);
    for (int i = 0; i < g_ninstalled; i++)
        if (g_installed_ids[i] == wp_id) { pthread_mutex_unlock(&g_lib_lock); return; }
    if (g_ninstalled < 512) g_installed_ids[g_ninstalled++] = wp_id;
    FILE* f = fopen(LIB_FILE, "a");
    if (f) {
        char clean[200];
        snprintf(clean, sizeof clean, "%s", title ? title : "");
        sanitize_tsv(clean);
        fprintf(f, "%d\t%s\n", wp_id, clean);
        fclose(f);
    }
    pthread_mutex_unlock(&g_lib_lock);
    pthread_mutex_lock(&g_cat_lock);
    game_t* g = find_game_locked(wp_id);
    if (g) g->installed = 1;
    pthread_mutex_unlock(&g_cat_lock);
}

static int is_installed(int wp_id) {
    pthread_mutex_lock(&g_lib_lock);
    int yes = 0;
    for (int i = 0; i < g_ninstalled; i++)
        if (g_installed_ids[i] == wp_id) { yes = 1; break; }
    pthread_mutex_unlock(&g_lib_lock);
    return yes;
}

/* ---- library file map -------------------------------------------------------
   Every successful unpack records which files it added to the Eglantine folder
   (LIB_FILES: wp_id<TAB>roms|updates<TAB>filename). Deleting a file in the
   app's Library tab then prunes the map and drops the "in Eglantine" marker of
   any game that has no mapped files left on disk, so the catalogue badges and
   the Library tab count stay honest. Lines without a mapping (library.tsv from
   older builds) are left alone - they were never mapped. */

/* Games saved on another drive use the drive key ("usb0", "ext1") as token. */
static const char* lib_dir_token(const char* dest_dir) {
    if (!strcmp(dest_dir, EGL_UPD)) return "updates";
    for (int i = 1; i < DRIVE_COUNT; i++) {
        drive_t d;
        if (drive_from_key(DRIVE_KEYS[i], &d) == 0 && !strcmp(dest_dir, d.games)) return DRIVE_KEYS[i];
    }
    return "roms";
}

/* Folder and drive of a library token; -1 when the token is unknown. */
static int lib_dir_resolve(const char* token, char* dir, size_t cap, drive_t* d) {
    int internal = !strcmp(token, "roms") || !strcmp(token, "updates");
    if (!internal && !strcmp(token, "data")) return -1;
    if (drive_from_key(internal ? "data" : token, d) != 0) return -1;
    snprintf(dir, cap, "%s", !strcmp(token, "updates") ? EGL_UPD : d->games);
    return 0;
}

static int lib_scan_names(const char* dir, char (*out)[200], int max) {
    int n = 0;
    DIR* d = opendir(dir);
    if (!d) return 0;
    struct dirent* e;
    while ((e = readdir(d)) && n < max) {
        if (e->d_name[0] == '.') continue;
        char p[700];
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(p, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        snprintf(out[n], 200, "%s", e->d_name);
        n++;
    }
    closedir(d);
    return n;
}

static void lib_map_add(int wp_id, const char* token, const char* name) {
    if (wp_id <= 0 || !token || !name || !*name) return;
    size_t tl = strlen(token), nl = strlen(name);
    if (!tl || !nl || nl > 190 || strchr(name, '\n') || strchr(name, '\r') || strchr(name, '\t')) return;
    /* already mapped (re-download / overwrite) - keep one line */
    FILE* r = fopen(LIB_FILES, "r");
    if (r) {
        char line[600];
        while (fgets(line, sizeof line, r)) {
            if (atoi(line) != wp_id) continue;
            char* t1 = strchr(line, '\t');
            if (!t1) continue;
            char* t2 = strchr(t1 + 1, '\t');
            if (!t2) continue;
            if ((size_t)(t2 - (t1 + 1)) != tl || strncmp(t1 + 1, token, tl) != 0) continue;
            char* fn = t2 + 1;
            size_t fl = strlen(fn);
            while (fl && (fn[fl - 1] == '\n' || fn[fl - 1] == '\r')) fn[--fl] = 0;
            if (strlen(fn) == nl && !strncmp(fn, name, nl)) { fclose(r); return; }
        }
        fclose(r);
    }
    FILE* f = fopen(LIB_FILES, "a");
    if (f) {
        fprintf(f, "%d\t%s\t%s\n", wp_id, token, name);
        fclose(f);
    }
}

/* Rewrite LIB_FILES when a file is moved between Eglantine's folders so the
   Library delete/installed bookkeeping keeps pointing at it. */
static void lib_map_move(const char* old_token, const char* old_name, const char* new_token, const char* new_name) {
    if (!old_token || !old_name || !new_token || !new_name) return;
    if (!strcmp(old_token, new_token) && !strcmp(old_name, new_name)) return;
    FILE* in = fopen(LIB_FILES, "r");
    if (!in) return;
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s.tmp", LIB_FILES);
    FILE* out = fopen(tmp, "w");
    if (!out) {
        fclose(in);
        return;
    }
    char line[600];
    int changed = 0;
    while (fgets(line, sizeof line, in)) {
        char proc[600];
        snprintf(proc, sizeof proc, "%s", line);
        char* t1 = strchr(proc, '\t');
        char* t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
        if (t1 && t2) {
            size_t tl = (size_t)(t2 - (t1 + 1));
            char* fn = t2 + 1;
            size_t fl = strlen(fn);
            while (fl && (fn[fl - 1] == '\n' || fn[fl - 1] == '\r')) fn[--fl] = 0;
            if (tl == strlen(old_token) && !strncmp(t1 + 1, old_token, tl) &&
                fl == strlen(old_name) && !strncmp(fn, old_name, fl)) {
                *t1 = 0;
                fprintf(out, "%s\t%s\t%s\n", proc, new_token, new_name);
                changed = 1;
                continue;
            }
        }
        fputs(line, out);
    }
    fclose(in);
    fclose(out);
    if (changed) rename(tmp, LIB_FILES);
    else unlink(tmp);
}

/* Map every file that appeared in dest_dir during this job to its wp_id. */
static void lib_record_new_files(int wp_id, const char* dest_dir, char (*before)[200], int before_n) {
    enum { SNAP_MAX = 512 };
    char (*now)[200] = calloc(SNAP_MAX, 200);
    if (!now) return;
    int n = lib_scan_names(dest_dir, now, SNAP_MAX);
    const char* token = lib_dir_token(dest_dir);
    for (int i = 0; i < n; i++) {
        int existed = 0;
        for (int k = 0; k < before_n; k++)
            if (!strcmp(before[k], now[i])) { existed = 1; break; }
        if (!existed) lib_map_add(wp_id, token, now[i]);
    }
    free(now);
}

/* Clean up after a Library delete (file already unlinked). Removes the deleted
   file from the map, prunes missing files from it, then rewrites library.tsv
   without entries whose mapped files are all gone and reloads installed state. */
static void lib_after_delete(const char* token, const char* name) {
    enum { ID_MAX = 1024 };
    int* mapped = calloc(ID_MAX, sizeof(int));
    int* alive = calloc(ID_MAX, sizeof(int));
    int n_mapped = 0, n_alive = 0;
    if (!mapped || !alive) { free(mapped); free(alive); return; }

    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s.tmp", LIB_FILES);
    FILE* in = fopen(LIB_FILES, "r");
    FILE* out = fopen(tmp, "w");
    if (out) {
        if (in) {
            char line[600];
            while (fgets(line, sizeof line, in)) {
                int id = atoi(line);
                char* t1 = strchr(line, '\t');
                char* t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
                if (id <= 0 || !t1 || !t2) continue;
                size_t tl = (size_t)(t2 - (t1 + 1));
                char dtoken[24];
                if (tl >= sizeof dtoken) continue;
                memcpy(dtoken, t1 + 1, tl);
                dtoken[tl] = 0;
                char ddir[128];
                drive_t drv;
                if (lib_dir_resolve(dtoken, ddir, sizeof ddir, &drv) != 0) continue;
                char* fn = t2 + 1;
                size_t fl = strlen(fn);
                while (fl && (fn[fl - 1] == '\n' || fn[fl - 1] == '\r')) fn[--fl] = 0;
                if (!fl) continue;
                int seen = 0;
                for (int i = 0; i < n_mapped; i++)
                    if (mapped[i] == id) { seen = 1; break; }
                if (!seen && n_mapped < ID_MAX) mapped[n_mapped++] = id;
                if (!strcmp(dtoken, token) && !strcmp(fn, name)) continue;
                char p[700];
                snprintf(p, sizeof p, "%s/%s", ddir, fn);
                struct stat st;
                /* an unplugged drive still has its games: keep those entries */
                if (drive_online(&drv) && (stat(p, &st) != 0 || !S_ISREG(st.st_mode))) continue;
                fprintf(out, "%d\t%s\t%s\n", id, dtoken, fn);
                seen = 0;
                for (int i = 0; i < n_alive; i++)
                    if (alive[i] == id) { seen = 1; break; }
                if (!seen && n_alive < ID_MAX) alive[n_alive++] = id;
            }
        }
        fclose(out);
        if (in) fclose(in);
        rename(tmp, LIB_FILES);
    } else if (in) {
        fclose(in);
    }

    /* rewrite library.tsv: keep entries that still have mapped files on disk or
       were never mapped (legacy lines from builds before the file map existed) */
    snprintf(tmp, sizeof tmp, "%s.tmp", LIB_FILE);
    in = fopen(LIB_FILE, "r");
    out = fopen(tmp, "w");
    if (out) {
        if (in) {
            char line[512];
            while (fgets(line, sizeof line, in)) {
                int id = atoi(line);
                if (id <= 0) continue;
                int was_mapped = 0, still_alive = 0;
                for (int i = 0; i < n_mapped; i++)
                    if (mapped[i] == id) { was_mapped = 1; break; }
                for (int i = 0; i < n_alive; i++)
                    if (alive[i] == id) { still_alive = 1; break; }
                if (was_mapped && !still_alive) continue;
                fputs(line, out);
            }
        }
        fclose(out);
        if (in) fclose(in);
        rename(tmp, LIB_FILE);
    } else if (in) {
        fclose(in);
    }
    free(mapped);
    free(alive);
    load_library();
}

/* ---- files a catalogue entry already has ------------------------------------ */

/* Held while a job maps its files and while one is deleted: both rewrite LIB_FILES. */
static pthread_mutex_t g_libmap_lock = PTHREAD_MUTEX_INITIALIZER;

typedef struct {
    char token[16], name[200], label[32];
    long long mtime, size;
    unsigned long long id; /* title id, 0 when unknown */
    char title[200];       /* name inside the file, "" when unknown */
} lib_ref_t;

/* First 16-digit id starting with 01 in a file name, 0 when there is none. */
static unsigned long long title_id(const char* name) {
    static const char HEX[] = "0123456789abcdefABCDEF";
    for (const char* p = name; *p;) {
        size_t n = strspn(p, HEX);
        if (n == 16 && p[0] == '0' && p[1] == '1') {
            char hex[17];
            memcpy(hex, p, 16);
            hex[16] = 0;
            return strtoull(hex, NULL, 16);
        }
        p += n ? n : 1;
    }
    return 0;
}

/* Title id (0 = unknown) and real name ("" = unknown) of a game file: from its
   content, else the id in its name. Library asks for the whole list every few
   seconds, so each file is opened only once. */
static unsigned long long file_identify(const char* path, const char* name, const struct stat* st, char title[200]) {
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static struct { unsigned long long key, id; char title[200]; } seen[512];
    static const char KEYS[] = EGL_ROOT "/keys/prod.keys";
    struct stat ks;
    unsigned long long key = 14695981039346656037ULL;
    for (const char* p = path; *p; p++) key = (key ^ (unsigned char)*p) * 1099511628211ULL;
    key = (key ^ (unsigned long long)st->st_size) * 1099511628211ULL;
    key = (key ^ (unsigned long long)st->st_mtime) * 1099511628211ULL;
    /* read again when the keys arrive or change */
    key = (key ^ (stat(KEYS, &ks) == 0 ? (unsigned long long)ks.st_mtime : 0)) * 1099511628211ULL;
    unsigned long long id = 0;
    pthread_mutex_lock(&lock);
    int hit = seen[key % 512].key == key;
    if (hit) {
        id = seen[key % 512].id;
        memcpy(title, seen[key % 512].title, 200);
    }
    pthread_mutex_unlock(&lock);
    if (!hit) {
        nca_identify(path, KEYS, &id, title, 200);
        pthread_mutex_lock(&lock);
        seen[key % 512].key = key;
        seen[key % 512].id = id;
        memset(seen[key % 512].title, 0, 200);
        snprintf(seen[key % 512].title, 200, "%s", title);
        pthread_mutex_unlock(&lock);
    }
    return id ? id : title_id(name);
}

/* Version in a "[v65536]" or "[65536]" tag, -1 when the name has none. */
static long title_version(const char* name) {
    for (const char* p = strchr(name, '['); p; p = strchr(p + 1, '[')) {
        int tagged = p[1] == 'v' || p[1] == 'V';
        const char* s = p + 1 + tagged;
        if (*s < '0' || *s > '9') continue;
        char* end;
        long long v = strtoll(s, &end, 10);
        if (*end != ']' || v > 0xFFFFFFFFLL) continue;
        if (tagged || (v && v % 65536 == 0)) return (long)v;
    }
    return -1;
}

/* The old file is newer than the download; unknown versions are not compared. */
static int title_is_newer(const char* old, long new_version) {
    return new_version >= 0 && title_version(old) > new_version;
}

/* Files this app saved for wp_id that are on a connected drive now. */
static int lib_refs(int wp_id, lib_ref_t* out, int max) {
    FILE* f = wp_id > 0 ? fopen(LIB_FILES, "r") : NULL;
    if (!f) return 0;
    int n = 0;
    char line[600];
    while (n < max && fgets(line, sizeof line, f)) {
        if (atoi(line) != wp_id) continue;
        line[strcspn(line, "\r\n")] = 0;
        char* t1 = strchr(line, '\t');
        char* t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
        if (!t2 || !t2[1] || strchr(t2 + 1, '/')) continue;
        *t2 = 0;
        char dir[128], p[700];
        drive_t d;
        if (lib_dir_resolve(t1 + 1, dir, sizeof dir, &d) != 0 || !drive_online(&d)) continue;
        snprintf(p, sizeof p, "%s/%s", dir, t2 + 1);
        struct stat st;
        if (stat(p, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        lib_ref_t* r = &out[n++];
        snprintf(r->token, sizeof r->token, "%s", t1 + 1);
        snprintf(r->name, sizeof r->name, "%s", t2 + 1);
        snprintf(r->label, sizeof r->label, "%s", d.label);
        r->mtime = (long long)st.st_mtime;
        r->size = (long long)st.st_size;
        r->id = file_identify(p, r->name, &st, r->title);
    }
    fclose(f);
    return n;
}

static int lib_ref_is_kind(const lib_ref_t* r, const char* kind) {
    unsigned long long id = r->id;
    int upd = !strcmp(kind, "update"), dlc = !strcmp(kind, "dlc");
    if (!id) return !strcmp(r->token, "updates") == (upd || dlc);
    if (!(id & 0xFFF)) return !upd && !dlc;
    return (id & 0xFFF) == 0x800 ? upd : dlc;
}

static int lib_ref_same_file(const lib_ref_t* a, const lib_ref_t* b) {
    return !strcmp(a->token, b->token) && !strcasecmp(a->name, b->name); /* exFAT ignores case */
}

/* Plain form of a title to compare names: "Pok\xC3\xA9mon Demo Switch NSP" -> "pokemondemo". */
static void title_plain(const char* in, char* out, size_t cap) {
    static const char FOLD[] = "aaaaaaaceeeeiiiidnooooo_ouuuuypy"; /* U+00E0..U+00FF */
    static const char* const NOISE[] = {"switch", "nsp", "xci", "nsz", "nup", "rom", "base", "game"};
    size_t at[64], n = 0;
    int words = 0, in_word = 0;
    for (const unsigned char* p = (const unsigned char*)in; *p && n + 1 < cap; p++) {
        unsigned char c = *p;
        if (c == 0xC3 && p[1] >= 0x80) c = (unsigned char)FOLD[*++p & 0x1F];
        else if (c >= 0x80 || c == '\'') continue;
        if ((c == '[' || c == '(') && n) break;
        if (!isalnum(c)) { in_word = 0; continue; }
        if (!in_word) {
            if (words == 64 || (n && (c == 'v' || c == 'V') && isdigit(p[1]))) break;
            at[words++] = n;
            in_word = 1;
        }
        out[n++] = (char)tolower(c);
    }
    out[n] = 0;
    while (words > 1) {
        const char* last = out + at[words - 1];
        int drop = !strcmp(last, "2") && !strncmp(out + at[words - 2], "switch", 6); /* "Switch 2" */
        for (size_t i = 0; i < sizeof NOISE / sizeof *NOISE; i++) drop |= !strcmp(last, NOISE[i]);
        if (!drop) break;
        out[at[--words]] = 0;
    }
}

/* Name inside a game. When it cannot be read here (.nup, no prod.keys), the one
   EglantinePS5 may have saved in covers/ (its eden_services.cpp: NamePath,
   HashPath). That one is ignored when the file is newer: it may be
   another game saved with the same file name. */
static int game_title(const lib_ref_t* r, char* out, size_t cap) {
    if (r->title[0]) {
        snprintf(out, cap, "%s", r->title);
        return 1;
    }
    unsigned h = 2166136261u;
    for (const char* p = r->name; *p; p++) h = (h ^ (unsigned char)*p) * 16777619u;
    char p[200];
    snprintf(p, sizeof p, EGL_ROOT "/covers/%08x.name", h);
    struct stat st;
    FILE* f = stat(p, &st) == 0 && (long long)st.st_mtime >= r->mtime ? fopen(p, "r") : NULL;
    size_t n = f ? fread(out, 1, cap - 1, f) : 0;
    if (f) fclose(f);
    out[n] = 0;
    return n > 0;
}

/* Saved name of a game, else its file name. */
static void file_title(const lib_ref_t* r, char* out, size_t cap) {
    if (game_title(r, out, cap)) return;
    snprintf(out, cap, "%s", r->name);
    char* dot = strrchr(out, '.');
    if (dot) *dot = 0;
}

static int is_rom_file(const char* name);

/* Files on any connected drive that are what a catalogue entry downloads: the
   ones this app saved for it and any with the title id dl_id (0 = unknown).
   When there are none and title is given, the ones with the same name; *by_name
   tells so, because a name alone is no reason to delete a file. */
static int lib_matches(int wp_id, const char* kind, unsigned long long dl_id, const char* title, lib_ref_t* out, int max,
                       int* by_name) {
    int dlc = !strcmp(kind, "dlc"), n = 0;
    int mapped = lib_refs(wp_id, out, max);
    for (int i = 0; i < mapped; i++)
        if (lib_ref_is_kind(&out[i], kind) && !(dlc && dl_id && out[i].id && out[i].id != dl_id)) out[n++] = out[i];
    char want[256] = "";
    if (title && !dlc) title_plain(title, want, sizeof want);
    *by_name = 0;
    for (int names = 0; names < 2 && !(names && (n || !want[0])); names++) {
        if (!names && !dl_id) continue;
        for (int di = -1; di < DRIVE_COUNT; di++) {
            const char* token = di < 0 ? "updates" : di == 0 ? "roms" : DRIVE_KEYS[di];
            char dir[128], p[700], have[512], plain[256];
            drive_t drv;
            if (lib_dir_resolve(token, dir, sizeof dir, &drv) != 0 || !drive_online(&drv)) continue;
            DIR* d = opendir(dir);
            struct dirent* e;
            while (d && n < max && (e = readdir(d))) {
                lib_ref_t r;
                struct stat st;
                if (e->d_name[0] == '.' || !is_rom_file(e->d_name) || strlen(e->d_name) >= sizeof r.name) continue;
                snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
                if (stat(p, &st) != 0 || !S_ISREG(st.st_mode)) continue;
                snprintf(r.token, sizeof r.token, "%s", token);
                snprintf(r.name, sizeof r.name, "%s", e->d_name);
                snprintf(r.label, sizeof r.label, "%s", drv.label);
                r.mtime = (long long)st.st_mtime;
                r.size = (long long)st.st_size;
                r.id = file_identify(p, r.name, &st, r.title);
                if (names) {
                    if (!lib_ref_is_kind(&r, kind)) continue;
                    file_title(&r, have, sizeof have);
                    title_plain(have, plain, sizeof plain);
                    if (strcmp(plain, want)) continue;
                    *by_name = 1;
                } else {
                    int known = r.id != dl_id;
                    for (int i = 0; i < n && !known; i++)
                        known = !strcmp(out[i].token, r.token) && !strcmp(out[i].name, r.name);
                    if (known) continue;
                }
                out[n++] = r;
            }
            if (d) closedir(d);
        }
    }
    return n;
}

/* Real names for the Library list, "" when unknown or when the file name already
   says it. Sources: the file itself, the catalogue entry it was downloaded from, the
   text before a title id in the file name, and last another file of that game. */
static void lib_titles(const lib_ref_t* refs, char (*titles)[200], int n) {
    for (int i = 0; i < n; i++) {
        char t[512];
        if (game_title(&refs[i], t, sizeof t)) snprintf(titles[i], 200, "%s", t);
    }
    FILE* f = fopen(LIB_FILES, "r");
    char line[600];
    while (f && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char* t1 = strchr(line, '\t');
        char* t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
        if (!t2) continue;
        *t2 = 0;
        for (int i = 0; i < n; i++) {
            if (titles[i][0] || strcmp(refs[i].token, t1 + 1) || strcmp(refs[i].name, t2 + 1)) continue;
            pthread_mutex_lock(&g_cat_lock);
            game_t* g = find_game_locked(atoi(line));
            if (g) snprintf(titles[i], 200, "%s", g->title);
            pthread_mutex_unlock(&g_cat_lock);
        }
    }
    if (f) fclose(f);
    for (int i = 0; i < n; i++) {
        const char* tag = strchr(refs[i].name, '[');
        if (titles[i][0] || !tag || !title_id(refs[i].name)) continue;
        int len = (int)(tag - refs[i].name);
        while (len > 0 && refs[i].name[len - 1] == ' ') len--;
        snprintf(titles[i], 200, "%.*s", len, refs[i].name);
    }
    for (int i = 0; i < n; i++)
        for (int k = 0; k < n && !titles[i][0] && refs[i].id; k++)
            if (titles[k][0] && (refs[k].id & ~0x1FFFULL) == (refs[i].id & ~0x1FFFULL))
                snprintf(titles[i], 200, "%s", titles[k]);
    for (int i = 0; i < n; i++) {
        char a[256], b[256];
        title_plain(refs[i].name, a, sizeof a);
        title_plain(titles[i], b, sizeof b);
        if (!strcmp(a, b)) titles[i][0] = 0;
    }
}

/* Resolve catalogue wp_id for each Library entry: first exact (token, name) in
   LIB_FILES, then exact title_plain match against non-excluded catalogue entries. */
static void lib_wp_ids(const lib_ref_t* refs, char (*titles)[200], int* wp_ids, int n) {
    for (int i = 0; i < n; i++) wp_ids[i] = 0;
    FILE* f = fopen(LIB_FILES, "r");
    char line[600];
    while (f && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char* t1 = strchr(line, '\t');
        char* t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
        if (!t2) continue;
        *t2 = 0;
        int id = atoi(line);
        if (id <= 0) continue;
        for (int i = 0; i < n; i++) {
            if (wp_ids[i] > 0 || strcmp(refs[i].token, t1 + 1) || strcmp(refs[i].name, t2 + 1)) continue;
            pthread_mutex_lock(&g_cat_lock);
            game_t* g = find_game_locked(id);
            int ok = (g && g->check != 2);
            pthread_mutex_unlock(&g_cat_lock);
            if (ok) wp_ids[i] = id;
        }
    }
    if (f) fclose(f);
    for (int i = 0; i < n; i++) {
        if (wp_ids[i] > 0) continue;
        char want[256];
        const char* src = titles[i][0] ? titles[i] : refs[i].name;
        title_plain(src, want, sizeof want);
        if (!want[0]) continue;
        pthread_mutex_lock(&g_cat_lock);
        for (int k = 0; k < g_ngames; k++) {
            if (g_games[k].check == 2) continue;
            char have[256];
            title_plain(g_games[k].title, have, sizeof have);
            if (have[0] && !strcmp(have, want)) {
                wp_ids[i] = g_games[k].wp_id;
                break;
            }
        }
        pthread_mutex_unlock(&g_cat_lock);
    }
}

/* Delete one replaced file. Call with g_libmap_lock held. */
static int lib_drop(const lib_ref_t* r) {
    char dir[128], p[700];
    drive_t d;
    if (lib_dir_resolve(r->token, dir, sizeof dir, &d) != 0 || !drive_online(&d)) return 0;
    snprintf(p, sizeof p, "%s/%s", dir, r->name);
    if (unlink(p) != 0) { slog("library: could not replace %s: %s", p, strerror(errno)); return 0; }
    lib_after_delete(r->token, r->name);
    slog("library: replaced %s", p);
    return 1;
}

/* After a finished "replace" download: delete the files in old[] that have the
   title id of a file the job has just written. Keeps newer versions. */
static int lib_replace_old(int wp_id, const lib_ref_t* old, int old_n) {
    enum { REF_MAX = 64 };
    lib_ref_t* now = calloc(REF_MAX, sizeof *now);
    if (!now) return 0;
    int n = lib_refs(wp_id, now, REF_MAX), w = 0, removed = 0;
    for (int i = 0; i < n; i++) {
        int untouched = 0;
        for (int k = 0; k < old_n; k++)
            if (lib_ref_same_file(&now[i], &old[k]) && now[i].mtime == old[k].mtime) untouched = 1;
        if (!untouched) now[w++] = now[i];
    }
    for (int k = 0; k < old_n; k++) {
        unsigned long long id = old[k].id;
        int drop = 0;
        for (int i = 0; id && i < w; i++) {
            if (lib_ref_same_file(&now[i], &old[k])) { drop = 0; break; }
            if (now[i].id == id && !title_is_newer(old[k].name, title_version(now[i].name))) drop = 1;
        }
        if (drop) removed += lib_drop(&old[k]);
    }
    free(now);
    return removed;
}

/* ------------------------------------------------------------------ covers */

static int find_cover_url(int media_id, char* out, size_t cap) {
    int found = 0;
    pthread_mutex_lock(&g_cat_lock);
    for (int i = 0; i < g_ngames; i++) {
        if (g_games[i].media_id == media_id && g_games[i].cover[0]) {
            snprintf(out, cap, "%s", g_games[i].cover);
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_cat_lock);
    return found;
}

/* Percent-encode bytes that are not safe in a URL path (spaces, non-ASCII). */
static void url_encode_path(const char* in, char* out, size_t cap) {
    size_t n = 0;
    for (const unsigned char* p = (const unsigned char*)in; *p && n + 4 < cap; p++) {
        if (*p <= 0x20 || *p >= 0x7f) n += (size_t)snprintf(out + n, cap - n, "%%%02X", *p);
        else out[n++] = (char)*p;
    }
    out[n] = 0;
}

static int fetch_cover_to_cache(int media_id, char* err, size_t errcap) {
    char path[512];
    snprintf(path, sizeof path, "%s/%d.img", COVERS_DIR, media_id);
    struct stat st;
    if (stat(path, &st) == 0 && st.st_size > 100) return 0;
    char url[340] = {0};
    if (!find_cover_url(media_id, url, sizeof url) || !url[0]) {
        snprintf(err, errcap, "unknown cover %d", media_id);
        return -1;
    }
    char enc_url[1024];
    url_encode_path(url, enc_url, sizeof enc_url);
    char* data = NULL;
    size_t len = 0;
    long status = 0;
    if (curl_get_mem(enc_url, &data, &len, &status, 25, 6 * 1024 * 1024) != 0 || status != 200 || !data || len < 100) {
        snprintf(err, errcap, "cover fetch failed (HTTP %ld)", status);
        free(data);
        return -1;
    }
    char tmp[540];
    snprintf(tmp, sizeof tmp, "%s.tmp.%ld", path, (long)getpid());
    FILE* f = fopen(tmp, "wb");
    if (!f) { free(data); snprintf(err, errcap, "cannot write cover cache"); return -1; }
    fwrite(data, 1, len, f);
    fclose(f);
    free(data);
    rename(tmp, path);
    return 0;
}

/* ------------------------------------------------------------------ romslab post options */

static void html_unescape(const char* in, char* out, size_t cap) {
    size_t n = 0;
    for (const char* p = in; *p && n + 2 < cap;) {
        if (*p == '&') {
            if (!strncmp(p, "&amp;", 5)) { out[n++] = '&'; p += 5; continue; }
            if (!strncmp(p, "&#038;", 6)) { out[n++] = '&'; p += 6; continue; }
            if (!strncmp(p, "&#38;", 5)) { out[n++] = '&'; p += 5; continue; }
            if (!strncmp(p, "&quot;", 6)) { out[n++] = '"'; p += 6; continue; }
            if (!strncmp(p, "&#039;", 6)) { out[n++] = '\''; p += 6; continue; }
            if (!strncmp(p, "&#8211;", 7)) { out[n++] = '-'; p += 7; continue; }
            if (!strncmp(p, "&#8217;", 7)) { out[n++] = '\''; p += 7; continue; }
            if (!strncmp(p, "&nbsp;", 6)) { out[n++] = ' '; p += 6; continue; }
            if (!strncmp(p, "&lt;", 4)) { out[n++] = '<'; p += 4; continue; }
            if (!strncmp(p, "&gt;", 4)) { out[n++] = '>'; p += 4; continue; }
        }
        out[n++] = *p++;
    }
    out[n] = 0;
}

/* Normalise a URL scraped from a post page. romslab editors occasionally leave
   whitespace/newlines inside href="..." (e.g. "...Game.rar\n"), and libcurl
   then refuses it with CURLE_URL_MALFORMAT ("URL using bad/illegal format or
   missing URL"). Trim surrounding whitespace, drop control bytes and
   percent-encode anything else libcurl rejects (spaces, quotes, angles,
   backslash, non-ASCII). Existing %XX escapes are kept as-is. */
static void clean_url(const char* in, char* out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = 0;
    if (!in) return;
    const unsigned char* p = (const unsigned char*)in;
    while (*p && *p <= 0x20) p++;
    const unsigned char* e = p + strlen((const char*)p);
    while (e > p && (e[-1] <= 0x20 || e[-1] == 0x7f)) e--;
    static const char hex[] = "0123456789ABCDEF";
    size_t n = 0;
    for (; p < e; p++) {
        unsigned char c = *p;
        int bad = (c <= 0x20 || c == 0x7f || c == '"' || c == '<' || c == '>' || c == '\\' || c == '^' ||
                   c == '`' || c == '{' || c == '}' || c == '|' || c >= 0x80);
        if (bad) {
            if (n + 4 >= cap) break;
            out[n++] = '%';
            out[n++] = hex[c >> 4];
            out[n++] = hex[c & 15];
        } else {
            if (n + 2 >= cap) break;
            out[n++] = (char)c;
        }
    }
    out[n] = 0;
}

static int url_is_http(const char* u) {
    return u && (!strncasecmp(u, "http://", 7) || !strncasecmp(u, "https://", 8));
}

static const char* tag_end_quoted(const char* t) {
    char q = 0;
    for (const char* p = t; *p; p++) {
        if (q) {
            if (*p == q) q = 0;
        } else if (*p == '"' || *p == '\'') {
            q = *p;
        } else if (*p == '>') {
            return p;
        }
    }
    return NULL;
}

/* Read one attribute value from an anchor tag, honouring quoted values. */
static int tag_attr(const char* t, const char* end, const char* name, char* out, size_t cap) {
    out[0] = 0;
    size_t nl = strlen(name);
    const char* p = t + 2;
    while (p < end) {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == '/')) p++;
        if (p >= end) break;
        const char* ns = p;
        while (p < end && *p != '=' && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r' && *p != '>') p++;
        size_t nlen = (size_t)(p - ns);
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
        if (p < end && *p == '=') {
            p++;
            while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
            const char* vs;
            const char* ve;
            if (p < end && (*p == '"' || *p == '\'')) {
                char q = *p++;
                vs = p;
                while (p < end && *p != q) p++;
                ve = p;
                if (p < end) p++;
            } else {
                vs = p;
                while (p < end && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r' && *p != '>') p++;
                ve = p;
            }
            if (nlen == nl && !strncasecmp(ns, name, nl)) {
                size_t vn = (size_t)(ve - vs);
                if (vn >= cap) vn = cap - 1;
                memcpy(out, vs, vn);
                out[vn] = 0;
                return 1;
            }
        }
    }
    return 0;
}

static const char* host_classify(const char* url, char* host, size_t hostcap) {
    char low[1200];
    snprintf(low, sizeof low, "%.1100s", url);
    for (char* p = low; *p; p++) *p = (char)tolower((unsigned char)*p);
    const char* h = strstr(low, "://");
    h = h ? h + 3 : low;
    size_t hn = 0;
    while (h[hn] && h[hn] != '/' && h[hn] != '?' && hn + 1 < hostcap) hn++;
    memcpy(host, h, hn);
    host[hn] = 0;
    char* at = strchr(host, '@');
    if (at) memmove(host, at + 1, strlen(at) + 1);
    char* colon = strchr(host, ':');
    if (colon) *colon = 0;
    if (strstr(low, "datanodes.to")) return "datanodes";
    if (strstr(low, "share.zip")) return "sharezip";
    if (strstr(low, "filekeeper.net")) return "filekeeper";
    if (strstr(low, "fetchio.cc") || strstr(low, "dlproxy.uk")) return "direct";
    if (strstr(low, "dlarchive.my.id")) return "dlarchive";
    if (strstr(low, "berkasdrive.com")) return "direct";
    if (strstr(low, "vikingfile.") || strstr(low, "vik1ngf1le.") || strstr(low, "vik1ngfile.")) return "vikingfile";
    if (strstr(low, "akirabox.")) return "akirabox";
    if (strstr(low, "gofile.io")) return "gofile";
    if (strstr(low, "1fichier.com")) return "1fichier";
    if (strstr(low, "pixeldrain.com")) return "pixeldrain";
    if (strstr(low, "mediafire.com")) return "mediafire";
    if (strstr(low, "mega.nz")) return "mega";
    if (strstr(low, "terabox")) return "terabox";
    if (strstr(low, "sharer.sh")) return "sharer";
    if (strstr(low, "buzzheavier.com")) return "buzzheavier";
    if (strstr(low, "fileditch.com")) return "fileditch";
    if (strstr(low, "facebook.com") || strstr(low, "discord.gg") || strstr(low, "twitter.com") ||
        strstr(low, "romslab.com") || strstr(low, "pinterest") || strstr(low, "whatsapp") || strstr(low, "telegram"))
        return NULL;
    const char* q = strchr(low, '?');
    const char* hh = strchr(low, '#');
    if (hh && (!q || hh < q)) q = hh;
    size_t plen = q ? (size_t)(q - low) : strlen(low);
    const char* exts[] = {".rar", ".zip", ".7z", ".nsp", ".xci", ".nsz", ".nup"};
    for (int i = 0; i < 7; i++) {
        size_t l = strlen(exts[i]);
        if (plen > l && !strncmp(low + plen - l, exts[i], l)) return "direct";
    }
    return NULL;
}

static void url_basename(const char* url, char* out, size_t cap) {
    out[0] = 0;
    /* A fragment that decodes to a filename (share.zip shares put the real
       name after '#': /file/<id>#Red%20Dead%20Redemption.7z) is the filename. */
    const char* hash = strchr(url, '#');
    if (hash && hash[1]) {
        url_decode(hash + 1, out, cap);
        if (strchr(out, '.')) return;
        out[0] = 0;
    }
    const char* q = strchr(url, '?');
    const char* e = q ? q : url + strlen(url);
    if (hash && hash < e) e = hash;
    const char* s = e;
    while (s > url && s[-1] != '/') s--;
    size_t n = (size_t)(e - s);
    if (!n || n >= cap) return;
    char tmp[512];
    if (n >= sizeof tmp) n = sizeof tmp - 1;
    memcpy(tmp, s, n);
    tmp[n] = 0;
    url_decode(tmp, out, cap);
    if (!strchr(out, '.')) out[0] = 0; /* only a filename when it has an extension */
}

/* Hosts switchd can turn into a direct file URL entirely on the console
   (plain HTTP, no browser, no captcha service). Everything else is dropped. */
static int host_console_ok(const char* hc) {
    /* 1Fichier is deliberately excluded: its free downloads enforce a
       per-IP cooldown of tens of minutes that cannot be resolved on
       the console. */
    return hc && (!strcmp(hc, "filekeeper") || !strcmp(hc, "pixeldrain") || !strcmp(hc, "dlarchive") ||
                  !strcmp(hc, "sharezip") || !strcmp(hc, "direct"));
}

static cJSON* parse_post_options(const char* html) {
    cJSON* arr = cJSON_CreateArray();
    char (*seen)[2400] = calloc(24, 2400);
    if (!seen) return arr;
    int nseen = 0;
    const char* p = html;
    while ((p = strstr(p, "<a")) != NULL && nseen < 24) {
        if (p[2] != ' ' && p[2] != '\t' && p[2] != '\n' && p[2] != '\r' && p[2] != '>') { p += 2; continue; }
        const char* end = tag_end_quoted(p);
        if (!end) break;
        if (end - p > 6000) { p += 2; continue; }
        char rawurl[1200];
        if (!tag_attr(p, end, "href", rawurl, sizeof rawurl)) { p = end + 1; continue; }
        char unesc[1200];
        html_unescape(rawurl, unesc, sizeof unesc);
        char url[2400];
        clean_url(unesc, url, sizeof url);
        const char* label_s = end + 1;
        const char* label_e = strstr(label_s, "</a>");
        if (!label_e) label_e = label_s;
        char label_raw[400];
        size_t ll = (size_t)(label_e - label_s);
        if (ll >= sizeof label_raw) ll = sizeof label_raw - 1;
        /* strip tags inside the anchor text */
        size_t ln = 0;
        int intag = 0;
        for (size_t i = 0; i < ll && ln + 1 < sizeof label_raw; i++) {
            char c = label_s[i];
            if (c == '<') intag = 1;
            else if (c == '>') intag = 0;
            else if (!intag) label_raw[ln++] = c;
        }
        label_raw[ln] = 0;
        char label[400];
        html_unescape(label_raw, label, sizeof label);
        /* collapse spaces */
        char clean[400];
        size_t cn = 0, sp = 0;
        for (char* lp = label; *lp && cn + 1 < sizeof clean; lp++) {
            if (*lp == ' ' || *lp == '\t' || *lp == '\n' || *lp == '\r') {
                if (!sp && cn) clean[cn++] = ' ';
                sp = 1;
            } else {
                clean[cn++] = *lp;
                sp = 0;
            }
        }
        while (cn > 0 && clean[cn - 1] == ' ') cn--;
        clean[cn] = 0;
        char host[160];
        const char* hc = host_classify(url, host, sizeof host);
        p = end + 1;
        if (strlen(url) < 12 || !url_is_http(url) || !hc || !host_console_ok(hc)) continue;
        int dup = 0;
        for (int i = 0; i < nseen; i++)
            if (!strcmp(seen[i], url)) { dup = 1; break; }
        if (dup) continue;
        snprintf(seen[nseen], sizeof seen[0], "%s", url);
        nseen++;
        char text[900];
        snprintf(text, sizeof text, "%s %s", clean, url);
        for (char* t = text; *t; t++) *t = (char)tolower((unsigned char)*t);
        const char* kind = "game";
        if (strstr(text, "dlc") || strstr(text, "add-on") || strstr(text, "addon")) kind = "dlc";
        else if (strstr(text, "update") || strstr(text, "patch") || strstr(text, " v1.") || strstr(text, "v1.") ||
                 strstr(text, " v2.") || strstr(text, "v2."))
            kind = "update";
        int mirror = strcasestr(clean, "mirror") || strcasestr(clean, "alternative") || strcasestr(clean, "part");
        char fname[256];
        url_basename(url, fname, sizeof fname);
        cJSON* o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "url", url);
        cJSON_AddStringToObject(o, "label", clean[0] ? clean : "Download");
        cJSON_AddStringToObject(o, "host", hc);
        cJSON_AddStringToObject(o, "hostName", host);
        cJSON_AddStringToObject(o, "kind", kind);
        cJSON_AddBoolToObject(o, "mirror", mirror);
        cJSON_AddStringToObject(o, "filename", fname);
        cJSON_AddItemToArray(arr, o);
    }
    free(seen);
    return arr;
}

/* dlarchive post content: one .roms-card per file, each with a
   <div class="roms-sub">Title NSP : (size)</div> line and a Fast Drive anchor
   https://drive.dlarchive.my.id/dl/?id=<id> that resolves through the
   dlarchive API on the console. */
static cJSON* parse_dlarchive_options(const char* html) {
    cJSON* arr = cJSON_CreateArray();
    char (*seen)[64] = calloc(24, 64);
    int nseen = 0;
    if (!seen) return arr;
    const char* p = html;
    /* anchors appear as both /dl/?id=<id> and /dl?id=<id> depending on age */
    while ((p = strstr(p, "dlarchive.my.id/dl")) != NULL && nseen < 24) {
        const char* idp = strstr(p, "id=");
        if (!idp || idp - p > 24) { p += strlen("dlarchive.my.id/dl"); continue; }
        idp += 3;
        char id[64];
        size_t n = 0;
        while (idp[n] && (isalnum((unsigned char)idp[n]) || idp[n] == '-' || idp[n] == '_') && n + 1 < sizeof id) {
            id[n] = idp[n];
            n++;
        }
        id[n] = 0;
        if (n < 4) { p = idp; continue; }
        int dup = 0;
        for (int i = 0; i < nseen; i++)
            if (!strcmp(seen[i], id)) { dup = 1; break; }
        if (dup) { p = idp; continue; }
        snprintf(seen[nseen++], sizeof seen[0], "%s", id);
        char label[240] = {0};
        const char* win = p - (size_t)((p - html) > 2200 ? 2200 : (p - html));
        const char* ls = NULL;
        const char* q = win;
        while ((q = strstr(q, "roms-sub")) != NULL && q < p) { ls = q; q++; }
        if (ls) {
            const char* gt = strchr(ls, '>');
            const char* de = strstr(ls, "</div>");
            if (gt && de && gt < de) {
                char raw[240];
                text_of_range(gt + 1, (size_t)(de - gt - 1), raw, sizeof raw);
                html_unescape(raw, label, sizeof label);
                /* collapse whitespace */
                size_t o = 0, sp = 0;
                for (char* lp = label; *lp && o + 1 < sizeof label; lp++) {
                    if (*lp == ' ' || *lp == '\t' || *lp == '\n' || *lp == '\r') {
                        if (!sp && o) label[o++] = ' ';
                        sp = 1;
                    } else {
                        label[o++] = *lp;
                        sp = 0;
                    }
                }
                while (o > 0 && label[o - 1] == ' ') o--;
                label[o] = 0;
            }
        }
        if (!label[0]) snprintf(label, sizeof label, "Download");
        char low[260];
        snprintf(low, sizeof low, "%s", label);
        for (char* t = low; *t; t++) *t = (char)tolower((unsigned char)*t);
        const char* kind = "game";
        if (strstr(low, "dlc") || strstr(low, "add-on") || strstr(low, "addon")) kind = "dlc";
        else if (strstr(low, "update") || strstr(low, "patch") || strstr(low, " v1.") || strstr(low, " v2.") ||
                 strstr(low, " v3.") || strstr(low, " v4.") || strstr(low, " v5.") || strstr(low, " v6.") ||
                 strstr(low, " v7.") || strstr(low, " v8.") || strstr(low, " v9."))
            kind = "update";
        char url[200];
        snprintf(url, sizeof url, "https://drive.dlarchive.my.id/dl/?id=%s", id);
        cJSON* o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "url", url);
        cJSON_AddStringToObject(o, "label", label);
        cJSON_AddStringToObject(o, "host", "dlarchive");
        cJSON_AddStringToObject(o, "hostName", "dlarchive.my.id");
        cJSON_AddStringToObject(o, "kind", kind);
        cJSON_AddBoolToObject(o, "mirror", 0);
        cJSON_AddStringToObject(o, "filename", "");
        cJSON_AddItemToArray(arr, o);
        p = idp;
    }
    free(seen);
    return arr;
}

static int attr_in_tag(const char* tag, size_t taglen, const char* attr, char* out, size_t cap) {
    out[0] = 0;
    size_t al = strlen(attr);
    for (size_t i = 0; i + al < taglen; i++) {
        if (strncasecmp(tag + i, attr, al) != 0) continue;
        if (i > 0 && !isspace((unsigned char)tag[i - 1])) continue;
        size_t j = i + al;
        while (j < taglen && isspace((unsigned char)tag[j])) j++;
        if (j >= taglen || tag[j] != '=') continue;
        j++;
        while (j < taglen && isspace((unsigned char)tag[j])) j++;
        if (j >= taglen || (tag[j] != '"' && tag[j] != '\'')) continue;
        char q = tag[j++];
        size_t st = j;
        size_t e = st;
        while (e < taglen && tag[e] != q) e++;
        if (e >= taglen) break;
        size_t n = e - st;
        if (n >= cap) n = cap - 1;
        memcpy(out, tag + st, n);
        out[n] = 0;
        return 1;
    }
    return 0;
}

/* Visible text of a small HTML fragment (tags stripped, ends trimmed). */
static void text_of_range(const char* s, size_t n, char* out, size_t cap) {
    size_t o = 0;
    int intag = 0;
    for (size_t i = 0; i < n && o + 1 < cap; i++) {
        char c = s[i];
        if (c == '<') intag = 1;
        else if (c == '>') intag = 0;
        else if (!intag) out[o++] = c;
    }
    out[o] = 0;
    size_t a = 0;
    while (out[a] == ' ' || out[a] == '\t' || out[a] == '\n' || out[a] == '\r') a++;
    if (a) memmove(out, out + a, strlen(out + a) + 1);
    size_t l = strlen(out);
    while (l > 0 && (out[l - 1] == ' ' || out[l - 1] == '\t' || out[l - 1] == '\n' || out[l - 1] == '\r' ||
                     out[l - 1] == ':'))
        out[--l] = 0;
}

/* Read the cached detail JSON. Version 4 was produced by the same filtered
   parser as version 5 (only the fetchio/dlproxy host classification differs,
   and no signed gateway URL is ever stored in the cache), so both are accepted
   and upgrading does not invalidate 4000+ cached pages. */
static char* read_detail_cache_ver(const char* cache_path, int any_version) {
    struct stat st;
    if (stat(cache_path, &st) != 0 || st.st_size <= 20 || st.st_size > 4 * 1024 * 1024) return NULL;
    FILE* f = fopen(cache_path, "rb");
    if (!f) return NULL;
    char* cached = malloc((size_t)st.st_size + 1);
    if (!cached) { fclose(f); return NULL; }
    size_t clen = fread(cached, 1, (size_t)st.st_size, f);
    fclose(f);
    cached[clen] = 0;
    if (!any_version && !strstr(cached, "\"cacheV\":" DETAIL_CACHE_V) && !strstr(cached, "\"cacheV\":4")) {
        free(cached);
        return NULL;
    }
    return cached;
}

static char* read_detail_cache(const char* cache_path) {
    return read_detail_cache_ver(cache_path, 0);
}

/* Atomic write: a crash / power cut mid-write must never leave a truncated
   cache file that every later /api/game request then serves as valid. */
static void write_detail_cache(const char* cache_path, const char* out) {
    char tmp[560];
    snprintf(tmp, sizeof tmp, "%s.tmp", cache_path);
    FILE* f = fopen(tmp, "wb");
    if (!f) return;
    size_t n = strlen(out);
    int ok = fwrite(out, 1, n, f) == n;
    if (ok) ok = fflush(f) == 0;
    if (fclose(f) != 0) ok = 0;
    if (ok) {
        if (rename(tmp, cache_path) != 0) unlink(tmp);
    } else {
        unlink(tmp); /* keep any previous good cache intact */
    }
}

/* A cached detail page is only usable if it is valid JSON with an options
   array; a corrupt cache otherwise produced HTTP 500 forever on that game. */
static int detail_json_ok(const char* s) {
    if (!s) return 0;
    cJSON* r = cJSON_Parse(s);
    if (!r) return 0;
    int ok = cJSON_IsObject(r) != 0;
    if (ok) {
        cJSON* o = cJSON_GetObjectItemCaseSensitive(r, "options");
        if (!o || !cJSON_IsArray(o)) ok = 0;
    }
    cJSON_Delete(r);
    return ok;
}

/* Per-game detail failure memory. When a post page times out, the verifier
   used to re-request the same batch of posts on its very next cycle (the
   repeated 17-post timeout stampede in the v2.9.7 reports). A game whose page
   fetch fails now cools down (10 min -> 30 min -> 2 h -> 6 h) before the
   background verifier tries it again. A user-initiated page open is never
   blocked by this cache; it only stops the background hammering. */
#define DETAIL_FAIL_MAX 512
typedef struct {
    int gid;
    int fails;
    long long until_ms;
} detail_fail_t;
static detail_fail_t g_detail_fail[DETAIL_FAIL_MAX];
static int g_detail_fail_n = 0;
static pthread_mutex_t g_detail_fail_lock = PTHREAD_MUTEX_INITIALIZER;
static const long long g_detail_fail_delay[4] = {
    10 * 60 * 1000LL, 30 * 60 * 1000LL, 2 * 3600 * 1000LL, 6 * 3600 * 1000LL
};

static long long detail_fail_until(int gid) {
    long long until = 0;
    pthread_mutex_lock(&g_detail_fail_lock);
    for (int i = 0; i < g_detail_fail_n; i++) {
        if (g_detail_fail[i].gid == gid) { until = g_detail_fail[i].until_ms; break; }
    }
    pthread_mutex_unlock(&g_detail_fail_lock);
    return until;
}

static void detail_fail_note(int gid) {
    if (gid <= 0) return;
    pthread_mutex_lock(&g_detail_fail_lock);
    int slot = -1;
    for (int i = 0; i < g_detail_fail_n; i++)
        if (g_detail_fail[i].gid == gid) { slot = i; break; }
    if (slot < 0) {
        if (g_detail_fail_n < DETAIL_FAIL_MAX) {
            slot = g_detail_fail_n++;
        } else {
            slot = 0;
            for (int i = 1; i < g_detail_fail_n; i++)
                if (g_detail_fail[i].until_ms < g_detail_fail[slot].until_ms) slot = i;
        }
        g_detail_fail[slot].gid = gid;
        g_detail_fail[slot].fails = 0;
        g_detail_fail[slot].until_ms = 0;
    }
    if (g_detail_fail[slot].fails < 4) g_detail_fail[slot].fails++;
    int f = g_detail_fail[slot].fails;
    g_detail_fail[slot].until_ms = now_ms() + g_detail_fail_delay[f - 1];
    pthread_mutex_unlock(&g_detail_fail_lock);
}

static void detail_fail_clear(int gid) {
    pthread_mutex_lock(&g_detail_fail_lock);
    for (int i = 0; i < g_detail_fail_n; i++) {
        if (g_detail_fail[i].gid == gid) {
            g_detail_fail[i] = g_detail_fail[g_detail_fail_n - 1];
            g_detail_fail_n--;
            break;
        }
    }
    pthread_mutex_unlock(&g_detail_fail_lock);
}

/* Short per-game throttle for on-demand /api/game requests (vc == NULL).
   v2.9.16 reports showed a client retrying a failing post hit the same six
   game pages ~4.5 times a second (2,200 failed fetches in 8 minutes). A
   failed on-demand fetch is now answered from memory for 3 s; a manual
   Retry after that still reaches the source. */
#define OD_THROTTLE_MAX 128
static struct { int gid; long long until; int status; } g_od_throttle[OD_THROTTLE_MAX];
static int g_od_throttle_n = 0;
static pthread_mutex_t g_od_lock = PTHREAD_MUTEX_INITIALIZER;

static int od_throttled(int gid, int* status_out) {
    int hit = 0;
    long long now = now_ms();
    pthread_mutex_lock(&g_od_lock);
    for (int i = 0; i < g_od_throttle_n; i++) {
        if (g_od_throttle[i].gid == gid) {
            if (g_od_throttle[i].until > now) {
                hit = 1;
                if (status_out) *status_out = g_od_throttle[i].status;
            }
            break;
        }
    }
    pthread_mutex_unlock(&g_od_lock);
    return hit;
}

static void od_note_fail(int gid, int status) {
    long long until = now_ms() + 3000;
    pthread_mutex_lock(&g_od_lock);
    int slot = -1;
    for (int i = 0; i < g_od_throttle_n; i++)
        if (g_od_throttle[i].gid == gid) { slot = i; break; }
    if (slot < 0) {
        if (g_od_throttle_n < OD_THROTTLE_MAX) {
            slot = g_od_throttle_n++;
        } else {
            slot = 0;
            for (int i = 1; i < g_od_throttle_n; i++)
                if (g_od_throttle[i].until < g_od_throttle[slot].until) slot = i;
        }
        g_od_throttle[slot].gid = gid;
    }
    g_od_throttle[slot].until = until;
    g_od_throttle[slot].status = status;
    pthread_mutex_unlock(&g_od_lock);
}

/* Cap on verifier workers fetching romslab post pages at the same time: 4
   parallel page fetches during/after a crawl overloaded the console's TLS
   stack and everything timed out. On-demand detail opens are not capped. */
static pthread_mutex_t g_rsdetail_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_rsdetail_active = 0;
static int rsdetail_try_acquire(void) {
    int ok = 0;
    pthread_mutex_lock(&g_rsdetail_lock);
    if (g_rsdetail_active < 2) {
        g_rsdetail_active++;
        ok = 1;
    }
    pthread_mutex_unlock(&g_rsdetail_lock);
    return ok;
}
static void rsdetail_release(void) {
    pthread_mutex_lock(&g_rsdetail_lock);
    if (g_rsdetail_active > 0) g_rsdetail_active--;
    pthread_mutex_unlock(&g_rsdetail_lock);
}

/* Base game options before updates/DLC in the detail response so the first
   (default selected) option is the game itself when a post has one. */
static cJSON* order_options_game_first(cJSON* opts) {
    if (!opts || !cJSON_IsArray(opts)) {
        if (opts) cJSON_Delete(opts);
        return cJSON_CreateArray();
    }
    cJSON* out = cJSON_CreateArray();
    if (!out) return opts;
    for (int pass = 0; pass < 2; pass++) {
        cJSON* it = NULL;
        cJSON_ArrayForEach(it, opts) {
            const char* k = js(it, "kind");
            int is_game = strcmp(k, "update") != 0 && strcmp(k, "dlc") != 0;
            if ((pass == 0) == is_game) {
                cJSON* d = cJSON_Duplicate(it, 1);
                if (d) cJSON_AddItemToArray(out, d);
            }
        }
    }
    cJSON_Delete(opts);
    return out;
}

/* ---- game detail (all sources) ---- */
static char* compose_detail_json(int gid, int media_id, const char* title, const char* slug, const char* date,
                                 const char* formats, const char* cover, cJSON* opts) {
    opts = order_options_game_first(opts);
    cJSON* root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "id", gid);
    cJSON_AddNumberToObject(root, "media", media_id);
    cJSON_AddStringToObject(root, "title", title ? title : "");
    cJSON_AddStringToObject(root, "slug", slug ? slug : "");
    cJSON_AddStringToObject(root, "date", date ? date : "");
    cJSON_AddStringToObject(root, "formats", formats ? formats : "");
    cJSON_AddStringToObject(root, "cover", cover ? cover : "");
    cJSON_AddStringToObject(root, "source", src_label(gid_src(gid)));
    cJSON_AddBoolToObject(root, "installed", is_installed(gid));
    cJSON_AddNumberToObject(root, "cacheV", atoi(DETAIL_CACHE_V));
    cJSON_AddItemToObject(root, "options", opts);
    char* out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

static void write_detail_cache_gid(int gid, const char* out) {
    if (!out) return;
    char cache_path[512];
    snprintf(cache_path, sizeof cache_path, POSTS_DIR "/%d.json", gid);
    write_detail_cache(cache_path, out);
}

static char* build_game_detail_ex(int gid, int refresh, int* status_out, vcurl_t* vc) {
    int src = gid_src(gid);
    int post = gid_post(gid);
    char meta_title[230] = {0}, meta_slug[170] = {0}, meta_date[16] = {0}, meta_fmt[24] = {0}, meta_cover[320] = {0};
    int media_id = 0, found = 0;
    {
        pthread_mutex_lock(&g_cat_lock);
        game_t* g = find_game_locked(gid);
        if (g) {
            snprintf(meta_title, sizeof meta_title, "%s", g->title);
            snprintf(meta_slug, sizeof meta_slug, "%s", g->slug);
            snprintf(meta_date, sizeof meta_date, "%s", g->date);
            snprintf(meta_fmt, sizeof meta_fmt, "%s", g->formats);
            snprintf(meta_cover, sizeof meta_cover, "%s", g->cover);
            media_id = g->media_id;
            found = 1;
        }
        pthread_mutex_unlock(&g_cat_lock);
    }
    if (!found) { *status_out = 404; return NULL; }
    char cache_path[512];
    snprintf(cache_path, sizeof cache_path, POSTS_DIR "/%d.json", gid);
    if (!refresh) {
        char* cached = read_detail_cache(cache_path);
        if (cached) {
            if (detail_json_ok(cached)) { *status_out = 200; return cached; }
            slog("detail: discarding corrupt cache for %d", gid);
            free(cached);
            unlink(cache_path);
        }
    }
    cJSON* opts = NULL;
    if (!vc) {
        int ostatus = 0;
        if (od_throttled(gid, &ostatus)) {
            *status_out = ostatus;
            return NULL;
        }
    }
    /* Background verifier gets the longer 25s transfer budget; an on-demand
       /api/game request from the app must answer before the app's client
       timeout, otherwise the detail page sits on "Loading..." for 25s.
       A 150 KB+ romslab post page took >10 s on slow console links (v2.9.15
       detail-error reports: "154183 bytes received" at the 10 s timeout), so
       the on-demand budget is 18 s and the verifier's 25 s. */
    int fetch_timeout = vc ? 25 : 18;
    if (src == SRC_ROMSLAB) {
        char post_url[400];
        snprintf(post_url, sizeof post_url, ROMSLAB "/%s/", meta_slug);
        char* html = NULL;
        size_t hlen = 0;
        long hstatus = 0;
        if (vcurl_get(vc, post_url, &html, &hlen, &hstatus, fetch_timeout) != 0 || hstatus != 200 || !html) {
            int transient = (hstatus != 404 && hstatus != 410);
            int cooling = transient && detail_fail_until(gid) > now_ms();
            if (transient) detail_fail_note(gid);
            if (!cooling) slog("detail: post fetch failed for %d (%ld)", gid, hstatus);
            free(html);
            if (!refresh) {
                char* stale = read_detail_cache_ver(cache_path, 1);
                if (stale) {
                    if (detail_json_ok(stale)) { *status_out = 200; return stale; }
                    free(stale);
                    unlink(cache_path);
                }
            }
            *status_out = (hstatus == 404 || hstatus == 410) ? (int)hstatus : 502;
            if (!vc) od_note_fail(gid, *status_out);
            return NULL;
        }
        opts = parse_post_options(html);
        free(html);
    } else {
        /* the newer sources expose their post body through the WP REST API */
        char api_url[640];
        snprintf(api_url, sizeof api_url,
                 "%s/wp-json/wp/v2/%s/%d?_fields=id,slug,title,date,featured_media,categories,content", src_site(src),
                 src == SRC_DLARCHIVE ? "roms" : "posts", post);
        char* body = NULL;
        size_t blen = 0;
        long bst = 0;
        if (vcurl_get(vc, api_url, &body, &blen, &bst, fetch_timeout) != 0 || bst != 200 || !body) {
            int transient = (bst != 404 && bst != 410);
            int cooling = transient && detail_fail_until(gid) > now_ms();
            if (transient) detail_fail_note(gid);
            if (!cooling) slog("detail: %s api fetch failed for %d (%ld)", src_label(src), gid, bst);
            free(body);
            if (!refresh) {
                char* stale = read_detail_cache_ver(cache_path, 1);
                if (stale) {
                    if (detail_json_ok(stale)) { *status_out = 200; return stale; }
                    free(stale);
                    unlink(cache_path);
                }
            }
            *status_out = (bst == 404 || bst == 410) ? (int)bst : 502;
            if (!vc) od_note_fail(gid, *status_out);
            return NULL;
        }
        cJSON* pj = cJSON_ParseWithLength(body, blen);
        free(body);
        const char* content = pj ? js(cJSON_GetObjectItemCaseSensitive(pj, "content"), "rendered") : "";
        if (content && *content) {
            if (src == SRC_DLARCHIVE) opts = parse_dlarchive_options(content);
            else opts = parse_post_options(content);
        }
        cJSON_Delete(pj);
    }
    char* out = compose_detail_json(gid, media_id, meta_title, meta_slug, meta_date, meta_fmt, meta_cover, opts);
    if (out) {
        write_detail_cache(cache_path, out);
        detail_fail_clear(gid);
    }
    *status_out = 200;
    return out;
}

static char* build_game_detail_json(int wp_id, int refresh, int* status_out) {
    return build_game_detail_ex(wp_id, refresh, status_out, NULL);
}

/* Fetch a game's page, parse the options and refresh its cache.
   Returns 0 on success, -2 when the post no longer exists (404/410: exclude),
   and -1 on a transient/network failure (retry later). */
static int refresh_detail_cache_ex(int wp_id, int* nopts_out, vcurl_t* vc, int* status_out) {
    int status = 0;
    char* json = build_game_detail_ex(wp_id, 1, &status, vc);
    if (status_out) *status_out = status;
    if (!json) return (status == 404 || status == 410) ? -2 : -1;
    int n = 0;
    cJSON* root = cJSON_Parse(json);
    if (root) {
        cJSON* o = cJSON_GetObjectItemCaseSensitive(root, "options");
        if (o && cJSON_IsArray(o)) n = cJSON_GetArraySize(o);
        cJSON_Delete(root);
    }
    free(json);
    if (nopts_out) *nopts_out = n;
    return status == 200 ? 0 : -1;
}

static int refresh_detail_cache(int wp_id, int* nopts_out, vcurl_t* vc) {
    return refresh_detail_cache_ex(wp_id, nopts_out, vc, NULL);
}

/* ------------------------------------------------------------------ console link verifier
 * Every catalogue entry is checked once on the console: its page is fetched,
 * the console-resolvable links are parsed (and cached) and the game is only
 * shown when at least one link can actually be downloaded automatically.
 * Results persist in catalog.tsv, so this is a one-time pass per game. */

static volatile int g_verify_stop = 0;
static int g_verify_steps = 0;
static int g_verify_dirty = 0; /* unsaved check-state changes */

/* Caller holds g_cat_lock. Save every 100 changes, and callers also flush
   when the last pending entry finishes (without that, the final <100 results
   were lost on every service restart and got re-verified forever). */
static void verify_note_change_locked(void) {
    g_verify_steps++;
    g_verify_dirty = 1;
    if (g_verify_steps % 100 == 0) {
        save_catalog_locked();
        g_verify_dirty = 0;
    }
}

/* The newer sources expose their full post body through the WP REST API, so
   up to 100 pending games can be verified in ONE request (?include=id,id,...)
   instead of one request per game. This is the big speed-up: ~2,500 checks
   become ~26 requests. */
static const int g_batch_srcs[4] = {SRC_DLARCHIVE, SRC_NSWITCHROMS, SRC_ROMSNS, SRC_ROMSSWITCH};

/* Per-source health: a source that fails keeps retrying with backoff but never
   blocks the verifier from working on the other sources (or romslab). */
static volatile long long g_src_next_try[5] = {0};
static int g_src_fails[5] = {0};
static volatile int g_verify_rr = 0;

static void verify_batch_release(int* gids, int n) {
    pthread_mutex_lock(&g_cat_lock);
    for (int i = 0; i < n; i++) {
        game_t* g = find_game_locked(gids[i]);
        if (g && g->check == 3) g->check = 0;
    }
    pthread_mutex_unlock(&g_cat_lock);
}

static void verify_src_backoff(int src) {
    int f = __atomic_add_fetch(&g_src_fails[src], 1, __ATOMIC_RELAXED);
    if (f > 6) f = 6;
    long long wait = 2000LL << (f - 1 > 5 ? 5 : f - 1); /* 2s .. 64s */
    __atomic_store_n(&g_src_next_try[src], now_ms() + wait, __ATOMIC_RELAXED);
}

/* Returns 1 when a batch was processed, -1 on a request failure, 0 when no
   batchable source has pending games (or all are cooling down). */
static int verify_batch_step(vcurl_t* vc) {
    int src = -1, n = 0;
    int ids[100], gids[100];
    long long now = now_ms();
    int start = __sync_fetch_and_add(&g_verify_rr, 1) & 3;
    pthread_mutex_lock(&g_cat_lock);
    for (int k = 0; k < 4 && src < 0; k++) {
        int s = g_batch_srcs[(start + k) & 3];
        if (__atomic_load_n(&g_src_next_try[s], __ATOMIC_RELAXED) > now) continue;
        n = 0;
        for (int i = 0; i < g_ngames && n < 100; i++) {
            if (g_games[i].check != 0) continue;
            int gid = g_games[i].wp_id;
            if (gid_src(gid) != s) continue;
            ids[n] = gid_post(gid);
            gids[n] = gid;
            g_games[i].check = 3;
            n++;
        }
        if (n > 0) src = s;
    }
    pthread_mutex_unlock(&g_cat_lock);
    if (src < 0 || n == 0) return 0;

    char url[2600];
    int off = snprintf(url, sizeof url, "%s/wp-json/wp/v2/%s?per_page=100&_fields=id,content&include=",
                       src_site(src), src == SRC_DLARCHIVE ? "roms" : "posts");
    for (int i = 0; i < n && off > 0 && off < (int)sizeof url - 16; i++)
        off += snprintf(url + off, sizeof url - (size_t)off, "%s%d", i ? "," : "", ids[i]);

    char* body = NULL;
    size_t blen = 0;
    long st = 0;
    int rc = vcurl_get(vc, url, &body, &blen, &st, 45);
    if (rc != 0 || st != 200 || !body) {
        free(body);
        verify_batch_release(gids, n);
        verify_src_backoff(src);
        slog("verify batch %s failed (rc=%d HTTP %ld), backing off", src_label(src), rc, st);
        return -1;
    }

    cJSON* arr = cJSON_ParseWithLength(body, blen);
    free(body);
    if (!arr || !cJSON_IsArray(arr)) {
        cJSON_Delete(arr);
        verify_batch_release(gids, n);
        verify_src_backoff(src);
        slog("verify batch %s returned bad JSON, backing off", src_label(src));
        return -1;
    }
    int done = 0;
    cJSON* it = NULL;
    cJSON_ArrayForEach(it, arr) {
        int pid = ji(it, "id", 0);
        if (pid <= 0) continue;
        int gid = gid_make(src, pid);
        int in_batch = 0;
        for (int i = 0; i < n; i++)
            if (gids[i] == gid) { in_batch = 1; break; }
        if (!in_batch) continue;

        const char* content = js(cJSON_GetObjectItemCaseSensitive(it, "content"), "rendered");
        cJSON* opts = (src == SRC_DLARCHIVE) ? parse_dlarchive_options(content) : parse_post_options(content);
        int nopts = opts ? cJSON_GetArraySize(opts) : 0;

        char title[230] = {0}, slug[170] = {0}, date[16] = {0}, fmt[24] = {0}, cover[320] = {0};
        int media = 0;
        pthread_mutex_lock(&g_cat_lock);
        game_t* g = find_game_locked(gid);
        if (g) {
            snprintf(title, sizeof title, "%s", g->title);
            snprintf(slug, sizeof slug, "%s", g->slug);
            snprintf(date, sizeof date, "%s", g->date);
            snprintf(fmt, sizeof fmt, "%s", g->formats);
            snprintf(cover, sizeof cover, "%s", g->cover);
            media = g->media_id;
        }
        pthread_mutex_unlock(&g_cat_lock);

        char* out = compose_detail_json(gid, media, title, slug, date, fmt, cover, opts);
        write_detail_cache_gid(gid, out);
        free(out);

        pthread_mutex_lock(&g_cat_lock);
        g = find_game_locked(gid);
        if (g) g->check = nopts > 0 ? 1 : 2;
        verify_note_change_locked();
        pthread_mutex_unlock(&g_cat_lock);
        done++;
    }
    cJSON_Delete(arr);
    __atomic_store_n(&g_src_fails[src], 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_src_next_try[src], 0, __ATOMIC_RELAXED);

    if (done < n) {
        /* A valid API response that omits these ids means the posts no longer
           exist in this source. Exclude them instead of re-requesting the same
           missing batch forever (that used to stall the verifier). */
        pthread_mutex_lock(&g_cat_lock);
        for (int i = 0; i < n; i++) {
            game_t* g = find_game_locked(gids[i]);
            if (g && g->check == 3) { g->check = 2; g_verify_dirty = 1; }
        }
        pthread_mutex_unlock(&g_cat_lock);
    }
    return 1;
}

static void* verify_thread_fn(void* arg) {
    (void)arg;
    /* Let the catalogue crawl/probes have the console's network to themselves
       first; pending games are already visible in v2.9.6+ while this runs. */
    while (g_crawling) usleep(300000);
    vcurl_t* vc = vcurl_new();
    for (;;) {
        if (g_verify_stop) break;
        /* Auto-update downloads get the network to themselves (and a background
           check is in flight) - don't compete with them. */
        if (g_upd_downloading) { usleep(250000); continue; }
        int brc = verify_batch_step(vc);
        if (brc > 0) continue;
        if (brc < 0) usleep(150000);
        int wp_id = 0, src_pick = -1;
        long long now = now_ms();
        pthread_mutex_lock(&g_cat_lock);
        int pick = -1;
        /* pick a pending game */
        /* Prefer romslab (which cannot be batch-verified) but fall back to any
           pending game so a stalled batch source never idles the workers.
           A source that is failing cools down (g_src_next_try) instead of
           being hammered by all workers: a WAF/rate-limit answer used to be
           retried every 400 ms forever, so the pending count never moved.
           A game whose page timed out recently also cools down per game. */
        for (int pass = 0; pass < 2 && pick < 0; pass++) {
            for (int i = 0; i < g_ngames; i++) {
                if (g_games[i].check != 0) continue;
                int gsrc = gid_src(g_games[i].wp_id);
                if (gsrc < 0 || gsrc > 4) continue;
                if (__atomic_load_n(&g_src_next_try[gsrc], __ATOMIC_RELAXED) > now) continue;
                if (detail_fail_until(g_games[i].wp_id) > now) continue;
                int is_rom = gsrc == SRC_ROMSLAB;
                if (pass == 0 && !is_rom) continue;
                if (pick < 0 || (g_games[i].date[0] && strcmp(g_games[i].date, g_games[pick].date) > 0)) pick = i;
            }
        }
        if (pick >= 0) {
            g_games[pick].check = 3; /* in progress */
            wp_id = g_games[pick].wp_id;
            src_pick = gid_src(wp_id);
        }
        pthread_mutex_unlock(&g_cat_lock);
        if (!wp_id) {
            pthread_mutex_lock(&g_cat_lock);
            if (g_verify_dirty) {
                int any_pending = 0;
                for (int i = 0; i < g_ngames; i++) {
                    if (g_games[i].check == 0 || g_games[i].check == 3) { any_pending = 1; break; }
                }
                if (!any_pending) {
                    save_catalog_locked();
                    g_verify_dirty = 0;
                }
            }
            pthread_mutex_unlock(&g_cat_lock);
            usleep(400000);
            continue;
        }
        /* romslab post pages are fetched by at most two verifier workers at a
           time; the other workers keep serving batch sources in the meantime. */
        int slot = (src_pick != SRC_ROMSLAB);
        while (!slot && !g_verify_stop) {
            if (g_upd_downloading) { usleep(200000); continue; }
            slot = rsdetail_try_acquire();
            if (!slot) usleep(150000);
        }
        if (!slot) {
            pthread_mutex_lock(&g_cat_lock);
            game_t* g0 = find_game_locked(wp_id);
            if (g0 && g0->check == 3) g0->check = 0;
            pthread_mutex_unlock(&g_cat_lock);
            continue;
        }
        int nopts = 0, status = 0;
        int rc = refresh_detail_cache_ex(wp_id, &nopts, vc, &status);
        if (src_pick == SRC_ROMSLAB) rsdetail_release();
        int gone = (rc == -2 || status == 404 || status == 410);
        if (rc == 0) {
            __atomic_store_n(&g_src_fails[src_pick], 0, __ATOMIC_RELAXED);
            __atomic_store_n(&g_src_next_try[src_pick], 0, __ATOMIC_RELAXED);
        } else if (!gone && src_pick >= 0) {
            verify_src_backoff(src_pick);
        }
        pthread_mutex_lock(&g_cat_lock);
        game_t* g = find_game_locked(wp_id);
        if (g) {
            if (rc == 0) g->check = nopts > 0 ? 1 : 2;
            else if (gone) g->check = 2; /* gone: exclude */
            else g->check = 0; /* transient/network error: retry after its cooldown */
            verify_note_change_locked();
        }
        pthread_mutex_unlock(&g_cat_lock);
        if (rc != 0) usleep(400000);
        else usleep(60000);
    }
    vcurl_free(vc);
    return NULL;
}

/* ------------------------------------------------------------------ jobs */

enum { JS_NONE = 0, JS_BROWSER = 1, JS_DOWNLOADING = 3, JS_EXTRACTING = 4, JS_DONE = 5, JS_FAILED = 6, JS_CANCELLED = 7,
       JS_PAUSED = 8 };

#define MAX_FALLBACKS 3

typedef struct {
    int used;
    int id;
    int wp_id;
    char title[200];
    char option_url[2400];
    char host[40];
    char kind[12];
    char browser_url[1200];
    char direct_url[2048];
    char expected_filename[260];
    struct {
        char url[2400];
        char host[40];
        char filename[260];
    } alts[MAX_FALLBACKS];
    int nalts;
    volatile int state;
    volatile int dialog_opened;
    volatile long long got;
    volatile long long total;
    volatile int cancel;
    volatile int paused;
    char message[256];
    char error[256];
    char saved_name[260];
    drive_t dst; /* where this download is saved; fixed when the job is created */
    unsigned long long dl_id; /* title id in the link or file name, 0 when unknown */
    int replace;  /* delete the older copy, to use its space */
    int replaced; /* how many were deleted */
    long long started_ms;
    pthread_t thread;
    int thread_started;
    int thread_running; /* 1 until the worker wrapper has fully returned */
} job_t;

#define MAX_JOBS 12
static job_t g_jobs[MAX_JOBS];
static pthread_mutex_t g_jobs_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_job_seq = 0;

static job_t* job_by_id_locked(int id) {
    for (int i = 0; i < MAX_JOBS; i++)
        if (g_jobs[i].used && g_jobs[i].id == id) return &g_jobs[i];
    return NULL;
}

static void job_set_message(job_t* j, const char* msg) {
    pthread_mutex_lock(&g_jobs_lock);
    snprintf(j->message, sizeof j->message, "%s", msg);
    pthread_mutex_unlock(&g_jobs_lock);
}

/* Caller holds g_jobs_lock. Show "paused" instead of "downloading" when the
   worker is about to transfer and the user has asked for a pause. */
static void job_enter_downloading_locked(job_t* j) {
    if (j->paused) {
        j->state = JS_PAUSED;
        snprintf(j->message, sizeof j->message, "Paused");
    } else {
        j->state = JS_DOWNLOADING;
        snprintf(j->message, sizeof j->message, "Downloading...");
    }
}

/* Block a worker while its job is paused; returns immediately on cancel. */
static void job_wait_if_paused(job_t* j) {
    if (!j->paused || j->cancel) return;
    pthread_mutex_lock(&g_jobs_lock);
    if (j->state == JS_DOWNLOADING) {
        j->state = JS_PAUSED;
        snprintf(j->message, sizeof j->message, "Paused");
    }
    pthread_mutex_unlock(&g_jobs_lock);
    while (j->paused && !j->cancel) usleep(120000);
    if (!j->cancel) {
        pthread_mutex_lock(&g_jobs_lock);
        if (j->state == JS_PAUSED) {
            j->state = JS_DOWNLOADING;
            snprintf(j->message, sizeof j->message, "Downloading...");
        }
        pthread_mutex_unlock(&g_jobs_lock);
    }
}

static void job_fail(job_t* j, const char* err) {
    pthread_mutex_lock(&g_jobs_lock);
    snprintf(j->error, sizeof j->error, "%s%s", j->replaced ? "the old file was deleted - " : "", err ? err : "failed");
    j->state = j->cancel ? JS_CANCELLED : JS_FAILED;
    snprintf(j->message, sizeof j->message, "%s%s", j->cancel ? "Cancelled" : "Failed",
             j->replaced ? " - the old file was deleted" : "");
    pthread_mutex_unlock(&g_jobs_lock);
    slog("job %d: failed: %s", j->id, err ? err : "");
}

/* Errors that prove the link/file itself is dead, not that the network
   hiccuped. */
static int dead_link_error(const char* e) {
    if (!e) return 0;
    return strstr(e, "HTTP 404") != NULL || strstr(e, "HTTP 410") != NULL ||
           strstr(e, "refused the download") != NULL || strstr(e, "gave no direct link") != NULL;
}

/* A game whose console-downloadable link is definitively dead, or whose
   archive turned out to be an emulator dump / empty, is hidden from the
   catalogue from now on (check = 2, saved to catalog.tsv) so the store only
   lists games that can actually be installed. Installed games stay visible. */
static void catalog_exclude_dead(int wp_id, const char* reason) {
    if (wp_id <= 0) return;
    if (is_installed(wp_id)) return;
    char title[230] = "";
    int changed = 0;
    pthread_mutex_lock(&g_cat_lock);
    game_t* g = find_game_locked(wp_id);
    if (g && g->check != 2) {
        g->check = 2;
        snprintf(title, sizeof title, "%s", g->title);
        changed = 1;
        save_catalog_locked();
    }
    pthread_mutex_unlock(&g_cat_lock);
    if (changed) {
        g_verify_dirty = 0;
        slog("catalogue: excluded %d (%s) - %s", wp_id, title, reason ? reason : "not downloadable");
    }
}

/* Cancel + watchdog callback for console-side link resolution transfers. */
typedef struct {
    volatile int* cancel;
    long long start;
    int limit_s;
} resolver_ctl_t;

static int resolver_cancel_cb(void* ud, curl_off_t a, curl_off_t b, curl_off_t c, curl_off_t d) {
    (void)a; (void)b; (void)c; (void)d;
    resolver_ctl_t* r = (resolver_ctl_t*)ud;
    if (r->cancel && *r->cancel) return 1;
    if (r->limit_s > 0 && now_ms() - r->start >= (long long)r->limit_s * 1000) return 1;
    return 0;
}

static void resolver_ctl_apply(CURL* c, resolver_ctl_t* r, volatile int* cancel, int limit_s) {
    r->cancel = cancel;
    r->start = now_ms();
    r->limit_s = limit_s;
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, resolver_cancel_cb);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, r);
}

/* ---- FileKeeper automatic resolution (console-only, no browser) ----
 * Every romslab post publishes a FileKeeper mirror. FileKeeper's free flow is
 * plain HTTP with no bot check, so switchd can do it end to end:
 *   1. GET the share URL -> 302 to /download (file_code cookie) -> page with
 *      <div id="download-countdown" data-code data-referer data-rand
 *           data-method data-countdown data-has-captcha ...>
 *   2. wait out the countdown
 *   3. POST /download op=download2&id=..&rand=..&referer=..&method_free=..&down_direct=1
 *      -> 302 to https://fsN.filekeeper.net:8443/d/<token>/<name>
 * Then the normal single download runs against the signed direct URL. */

typedef struct {
    char location[2048];
    char cookie[2048];
} fk_hdr_t;

/* Merge one Set-Cookie header into a single Cookie request value. Only the
   name=value pair before the first ';' is kept; an existing pair with the
   same name is replaced so a replayed cookie stays current. */
static void fk_cookie_merge(fk_hdr_t* h, const char* p, size_t n) {
    size_t e = 0;
    while (e < n && p[e] != ';' && p[e] != '\r' && p[e] != '\n') e++;
    while (e > 0 && (p[e - 1] == ' ' || p[e - 1] == '\t')) e--;
    size_t s = 0;
    while (s < e && (p[s] == ' ' || p[s] == '\t')) s++;
    if (e <= s) return;
    size_t plen = e - s;
    const char* eq = (const char*)memchr(p + s, '=', plen);
    if (!eq || eq == p + s) return;
    size_t nlen = (size_t)(eq - (p + s));
    if (nlen >= 128 || plen >= 1024) return;
    char pair[1100];
    memcpy(pair, p + s, plen);
    pair[plen] = 0;

    char out[2048];
    size_t olen = 0;
    int replaced = 0;
    const char* cur = h->cookie;
    while (*cur) {
        const char* next = strchr(cur, ';');
        const char* seg = cur;
        size_t seglen = next ? (size_t)(next - cur) : strlen(cur);
        while (seglen > 0 && (*seg == ' ' || *seg == '\t')) { seg++; seglen--; }
        while (seglen > 0 && (seg[seglen - 1] == ' ' || seg[seglen - 1] == '\t')) seglen--;
        const char* seq = (const char*)memchr(seg, '=', seglen);
        int same = seq && (size_t)(seq - seg) == nlen && !strncmp(seg, pair, nlen);
        if (same) {
            if (!replaced && olen + 2 + plen + 1 < sizeof out) {
                if (olen) { out[olen++] = ';'; out[olen++] = ' '; }
                memcpy(out + olen, pair, plen);
                olen += plen;
                replaced = 1;
            }
        } else if (seglen && olen + 2 + seglen + 1 < sizeof out) {
            if (olen) { out[olen++] = ';'; out[olen++] = ' '; }
            memcpy(out + olen, seg, seglen);
            olen += seglen;
        }
        if (!next) break;
        cur = next + 1;
    }
    if (!replaced && olen + 2 + plen + 1 < sizeof out) {
        if (olen) { out[olen++] = ';'; out[olen++] = ' '; }
        memcpy(out + olen, pair, plen);
        olen += plen;
    }
    out[olen] = 0;
    snprintf(h->cookie, sizeof h->cookie, "%s", out);
}

static size_t fk_header_cb(char* data, size_t size, size_t n, void* ud) {
    fk_hdr_t* h = (fk_hdr_t*)ud;
    size_t len = size * n;
    if (len > 11 && !strncasecmp(data, "set-cookie:", 11)) {
        fk_cookie_merge(h, data + 11, len - 11);
    } else if (len > 9 && !strncasecmp(data, "location:", 9)) {
        size_t s = 9;
        while (s < len && (data[s] == ' ' || data[s] == '\t')) s++;
        size_t e = len;
        while (e > s && (data[e - 1] == '\r' || data[e - 1] == '\n' || data[e - 1] == ' ' || data[e - 1] == '\t')) e--;
        size_t c = e - s;
        if (c > 0 && c < sizeof h->location) {
            memcpy(h->location, data + s, c);
            h->location[c] = 0;
        }
    }
    return len;
}

/* Resolve a redirect Location against the URL that produced it. */
static int fk_abs_url(const char* base, const char* loc, char* out, size_t cap) {
    if (!loc || !loc[0]) return 0;
    if (!strncasecmp(loc, "http://", 7) || !strncasecmp(loc, "https://", 8)) {
        int w = snprintf(out, cap, "%s", loc);
        return w > 0 && (size_t)w < cap;
    }
    const char* sc = strstr(base, "://");
    if (!sc) return 0;
    size_t scheme_len = (size_t)(sc - base);
    const char* host = sc + 3;
    const char* slash = strchr(host, '/');
    size_t base_len = slash ? (size_t)(slash - base) : strlen(base);
    if (loc[0] == '/' && loc[1] == '/') {
        int w = snprintf(out, cap, "%.*s:%s", (int)scheme_len, base, loc);
        return w > 0 && (size_t)w < cap;
    }
    if (loc[0] == '/') {
        int w = snprintf(out, cap, "%.*s%s", (int)base_len, base, loc);
        return w > 0 && (size_t)w < cap;
    }
    return 0;
}

static int fk_extract_attr(const char* tag, const char* name, char* out, size_t cap) {
    char key[64];
    snprintf(key, sizeof key, "data-%s=", name);
    out[0] = 0;
    const char* p = strstr(tag, key);
    if (!p) return 0;
    p += strlen(key);
    if (*p != '"' && *p != '\'') return 0;
    char q = *p++;
    const char* e = strchr(p, q);
    if (!e) return 0;
    size_t n = (size_t)(e - p);
    if (n >= cap) n = cap - 1;
    memcpy(out, p, n);
    out[n] = 0;
    return 1;
}

static int fk_find_url_in_body(const char* body, char* out, size_t cap) {
    /* fallback when the server answers 200 with a link instead of a 302 */
    const char* p = body;
    while ((p = strstr(p, "http")) != NULL) {
        if (!strncmp(p, "https://", 8) || !strncmp(p, "http://", 7)) {
            size_t n = 0;
            while (p[n] && p[n] != '"' && p[n] != '\'' && p[n] != '<' && p[n] != '>' && p[n] != ' ' &&
                   p[n] != '\r' && p[n] != '\n' && p[n] != '\\' && n + 1 < cap)
                n++;
            if (n > 16 && contains_ci(p, "filekeeper.net")) {
                memcpy(out, p, n);
                out[n] = 0;
                return 1;
            }
        }
        p += 4;
    }
    return 0;
}

static int resolve_filekeeper(const char* share_url, volatile int* cancel, char* out_url, size_t outcap,
                              char* err, size_t errcap) {
    out_url[0] = 0;
    int ret = -1;
    /* Cached detail JSON written by older builds can still carry the stray
       whitespace/newline from romslab's href - clean it again defensively. */
    char safe_url[2400];
    clean_url(share_url, safe_url, sizeof safe_url);
    if (!url_is_http(safe_url)) { snprintf(err, errcap, "bad FileKeeper link"); return -1; }
    share_url = safe_url;
    CURL* c = curl_new();
    if (!c) { snprintf(err, errcap, "curl init failed"); return -1; }
    struct curl_slist* hdr = NULL;
    struct curl_slist* pin = NULL;
    int doh_tried = 0;
    membuf_t m;
    memset(&m, 0, sizeof m);
    m.max = 4 * 1024 * 1024;
    m.data = malloc(16384);
    char* enc = NULL;
    char* body = NULL;
    char effective[1024] = {0};
    char cur_url[2400] = {0};
    char tag[3000] = {0};
    char code[128] = {0}, referer[1024] = {0}, randv[128] = {0}, method[128] = {0};
    char cdv[32] = {0}, capv[16] = {0};
    fk_hdr_t hc;
    memset(&hc, 0, sizeof hc);
    if (!m.data) { snprintf(err, errcap, "out of memory"); goto done; }
    m.cap = 16384;
    m.data[0] = 0;

    curl_common(c, 45);
    curl_easy_setopt(c, CURLOPT_COOKIEFILE, ""); /* in-memory cookie jar */
    /* Drive the share -> /download redirect manually: FileKeeper sets a
       file_code cookie on the 302 and /download answers 404 without it, but
       libcurl's automatic redirect handling loses that cookie on some
       console builds. Capture Location + Set-Cookie, replay /download with
       an explicit Cookie header, and retry the chain once on 404. */
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 0L);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, mem_write);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &m);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, fk_header_cb);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, &hc);
    resolver_ctl_t rctl;
    CURLcode rc = CURLE_OK;
    int page_ok = 0;
    int net_fail = 0;
    long page_status = 0;
    int tries404 = 0, tries_transient = 0;
    /* FileKeeper's origin (Cloudflare) answers 530/502/503/504, 429 or drops
       the connection during its own hiccups (~120 of the "filekeeper page
       unexpected" failures in the v2.9.18 reports were HTTP 530). Retry those
       a couple of times before giving up; 404 keeps its single retry. */
    for (int attempt = 0; attempt < 8 && !page_ok; attempt++) {
        hc.location[0] = 0;
        hc.cookie[0] = 0;
        effective[0] = 0;
        net_fail = 0;
        snprintf(cur_url, sizeof cur_url, "%s", share_url);
        page_status = 0;
        for (int hop = 0; hop < 5; hop++) {
            m.len = 0;
            m.data[0] = 0;
            hc.location[0] = 0;
            curl_slist_free_all(hdr);
            hdr = NULL;
            hdr = curl_slist_append(hdr, "Accept: text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8");
            hdr = curl_slist_append(hdr, "Accept-Language: en-US,en;q=0.9");
            hdr = curl_slist_append(hdr, "Referer: https://romslab.com/");
            if (hc.cookie[0]) {
                char ck[2200];
                snprintf(ck, sizeof ck, "Cookie: %s", hc.cookie);
                hdr = curl_slist_append(hdr, ck);
            }
            curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
            curl_easy_setopt(c, CURLOPT_HTTPGET, 1L);
            curl_easy_setopt(c, CURLOPT_URL, cur_url);
            if (pin) curl_easy_setopt(c, CURLOPT_RESOLVE, pin);
            resolver_ctl_apply(c, &rctl, cancel, 60);
            rc = curl_easy_perform(c);
            page_status = 0;
            curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &page_status);
            if (rc == CURLE_COULDNT_RESOLVE_HOST && !doh_tried) {
                doh_tried = 1;
                int dn = 0;
                pin = doh_pin_list(cur_url, &dn);
                if (pin) {
                    slog("filekeeper page: DNS failed for %.100s, retrying pinned to %d DoH address(es)", cur_url, dn);
                    hop--;
                    continue;
                }
            }
            if (rc == CURLE_ABORTED_BY_CALLBACK && cancel && *cancel) { snprintf(err, errcap, "cancelled"); goto done; }
            if (rc == CURLE_ABORTED_BY_CALLBACK) { snprintf(err, errcap, "filekeeper page timed out"); goto done; }
            if (rc != CURLE_OK) { net_fail = 1; break; }
            if ((page_status == 301 || page_status == 302 || page_status == 303 || page_status == 307 ||
                 page_status == 308) && hc.location[0]) {
                char nxt[2400];
                if (fk_abs_url(cur_url, hc.location, nxt, sizeof nxt) && strcmp(nxt, cur_url) != 0) {
                    snprintf(cur_url, sizeof cur_url, "%s", nxt);
                    continue;
                }
            }
            break;
        }
        if (net_fail) {
            int transient_rc = (rc == CURLE_OPERATION_TIMEDOUT || rc == CURLE_COULDNT_CONNECT ||
                                rc == CURLE_RECV_ERROR || rc == CURLE_GOT_NOTHING ||
                                rc == CURLE_SEND_ERROR || rc == CURLE_PARTIAL_FILE);
            if (transient_rc && tries_transient < 2) {
                tries_transient++;
                slog("filekeeper page: %s - retrying (%d/2)", curl_easy_strerror(rc), tries_transient);
                for (int sl = 0; sl < 20 * tries_transient; sl++) {
                    if (cancel && *cancel) { snprintf(err, errcap, "cancelled"); goto done; }
                    usleep(100000);
                }
                continue;
            }
            snprintf(err, errcap, "filekeeper page: %s", curl_easy_strerror(rc));
            goto done;
        }
        snprintf(effective, sizeof effective, "%s", cur_url);
        if (page_status == 200 && strstr(m.data, "download-countdown")) {
            page_ok = 1;
            break;
        }
        if (page_status == 404 && tries404 == 0) {
            tries404 = 1;
            slog("filekeeper page 404 (cookie=%s) - retrying once", hc.cookie[0] ? "yes" : "no");
            continue;
        }
        int transient_http = (page_status >= 500 || page_status == 429 || page_status == 408);
        if (transient_http && tries_transient < 2) {
            tries_transient++;
            slog("filekeeper page HTTP %ld - retrying (%d/2)", page_status, tries_transient);
            for (int sl = 0; sl < 20 * tries_transient; sl++) {
                if (cancel && *cancel) { snprintf(err, errcap, "cancelled"); goto done; }
                usleep(100000);
            }
            continue;
        }
        break;
    }
    if (!page_ok) {
        if (page_status >= 500 || page_status == 429 || page_status == 408)
            snprintf(err, errcap, "FileKeeper is having server trouble (HTTP %ld) - try again in a minute", page_status);
        else
            snprintf(err, errcap, "filekeeper page unexpected (HTTP %ld)", page_status);
        goto done;
    }

    const char* idpos = strstr(m.data, "id=\"download-countdown\"");
    if (!idpos) idpos = strstr(m.data, "id='download-countdown'");
    if (!idpos) { snprintf(err, errcap, "filekeeper page missing countdown tag"); goto done; }
    const char* ts = idpos;
    while (ts > m.data && *ts != '<' && (size_t)(idpos - ts) < 4000) ts--;
    const char* te = strchr(idpos, '>');
    if (!te) { snprintf(err, errcap, "filekeeper page missing countdown tag"); goto done; }
    {
        size_t tn = (size_t)(te - ts + 1);
        if (tn >= sizeof tag) tn = sizeof tag - 1;
        memcpy(tag, ts, tn);
        tag[tn] = 0;
    }
    fk_extract_attr(tag, "code", code, sizeof code);
    fk_extract_attr(tag, "referer", referer, sizeof referer);
    fk_extract_attr(tag, "rand", randv, sizeof randv);
    fk_extract_attr(tag, "method", method, sizeof method);
    fk_extract_attr(tag, "countdown", cdv, sizeof cdv);
    fk_extract_attr(tag, "has-captcha", capv, sizeof capv);
    {
        char tmp[1024];
        html_unescape(referer, tmp, sizeof tmp);
        snprintf(referer, sizeof referer, "%s", tmp);
    }
    if (!strcasecmp(capv, "true")) { snprintf(err, errcap, "filekeeper wants a captcha for this link"); goto done; }
    if (!code[0]) { snprintf(err, errcap, "filekeeper page gave no file code"); goto done; }

    int wait_s = cdv[0] ? atoi(cdv) : 5;
    if (wait_s < 0) wait_s = 0;
    if (wait_s > 30) wait_s = 30;
    /* Sleep out the countdown in 100 ms slices so cancel/pause stops quickly. */
    for (int i = 0; i < wait_s * 10; i++) {
        if (cancel && *cancel) { snprintf(err, errcap, "cancelled"); goto done; }
        usleep(100000);
    }
    if (cancel && *cancel) { snprintf(err, errcap, "cancelled"); goto done; }

    if (!effective[0]) snprintf(effective, sizeof effective, "https://filekeeper.net/download");
    if (!method[0]) snprintf(method, sizeof method, "Free download");
    enc = malloc(4096);
    body = malloc(4096);
    if (!enc || !body) { snprintf(err, errcap, "out of memory"); goto done; }
    size_t bl = 0;
    url_encode(code, enc, 4096);
    bl += (size_t)snprintf(body + bl, 4096 - bl, "op=download2&id=%s", enc);
    url_encode(randv, enc, 4096);
    bl += (size_t)snprintf(body + bl, 4096 - bl, "&rand=%s", enc);
    url_encode(referer[0] ? referer : share_url, enc, 4096);
    bl += (size_t)snprintf(body + bl, 4096 - bl, "&referer=%s", enc);
    url_encode(method, enc, 4096);
    bl += (size_t)snprintf(body + bl, 4096 - bl, "&method_free=%s", enc);
    bl += (size_t)snprintf(body + bl, 4096 - bl, "&down_direct=1");

    /* Some console firmwares get 401/403/429 on the form POST (Cloudflare
       rejects the body), while the same parameters in a bodyless GET answer
       with the same 302 to the signed gateway URL. Try GET first and keep the
       POST as a fallback. */
    int got = 0;
    long last_status = 0;
    for (int mode = 0; mode < 2 && !got; mode++) {
        hc.location[0] = 0;
        m.len = 0;
        m.data[0] = 0;
        curl_slist_free_all(hdr);
        hdr = NULL;
        hdr = curl_slist_append(hdr, "Accept: text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8");
        hdr = curl_slist_append(hdr, "Origin: https://filekeeper.net");
        if (hc.cookie[0]) {
            char ck[2200];
            snprintf(ck, sizeof ck, "Cookie: %s", hc.cookie);
            hdr = curl_slist_append(hdr, ck);
        }
        {
            char refh[1200];
            snprintf(refh, sizeof refh, "Referer: %s", effective);
            hdr = curl_slist_append(hdr, refh);
        }
        if (mode == 0) {
            char eg[512], er[512], ef[3600], em[512], refbuf[1024];
            url_encode(code, eg, sizeof eg);
            url_encode(randv, er, sizeof er);
            snprintf(refbuf, sizeof refbuf, "%s", referer[0] ? referer : share_url);
            url_encode(refbuf, ef, sizeof ef);
            url_encode(method, em, sizeof em);
            char qurl[6000];
            snprintf(qurl, sizeof qurl, "%s%cop=download2&id=%s&rand=%s&referer=%s&method_free=%s&down_direct=1",
                     effective, strchr(effective, '?') ? '&' : '?', eg, er, ef, em);
            curl_easy_setopt(c, CURLOPT_HTTPGET, 1L);
            curl_easy_setopt(c, CURLOPT_URL, qurl);
        } else {
            hdr = curl_slist_append(hdr, "Content-Type: application/x-www-form-urlencoded");
            curl_easy_setopt(c, CURLOPT_POST, 1L);
            curl_easy_setopt(c, CURLOPT_POSTFIELDS, body);
            curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)bl);
            curl_easy_setopt(c, CURLOPT_URL, effective);
        }
        curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
        curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 0L);
        curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, fk_header_cb);
        curl_easy_setopt(c, CURLOPT_HEADERDATA, &hc);
        if (pin) curl_easy_setopt(c, CURLOPT_RESOLVE, pin);
        resolver_ctl_apply(c, &rctl, cancel, 45);
        rc = curl_easy_perform(c);
        last_status = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &last_status);
        if (rc == CURLE_ABORTED_BY_CALLBACK && cancel && *cancel) { snprintf(err, errcap, "cancelled"); goto done; }
        if (rc == CURLE_ABORTED_BY_CALLBACK) { snprintf(err, errcap, "filekeeper step timed out"); goto done; }
        if (rc == CURLE_OK) {
            if ((last_status == 301 || last_status == 302 || last_status == 303 || last_status == 307 ||
                 last_status == 308) && hc.location[0]) {
                if (!strncasecmp(hc.location, "http://", 7) || !strncasecmp(hc.location, "https://", 8)) {
                    snprintf(out_url, outcap, "%s", hc.location);
                    got = 1;
                } else if (hc.location[0] == '/') {
                    /* relative redirect: anchor it to the scheme+host of the page */
                    const char* sc = strstr(effective, "://");
                    const char* sl = sc ? strchr(sc + 3, '/') : NULL;
                    if (sc && sl) {
                        int bl = (int)(sl - effective);
                        if (bl > 0 && bl < (int)sizeof effective) {
                            char base[1024];
                            snprintf(base, sizeof base, "%.*s", bl, effective);
                            snprintf(out_url, outcap, "%s%s", base, hc.location);
                            got = out_url[0] != 0;
                        }
                    }
                }
            }
            if (!got && last_status == 200 && fk_find_url_in_body(m.data, out_url, outcap)) got = 1;
        }
        if (!got) slog("filekeeper %s step: rc=%d (%s) HTTP %ld", mode == 0 ? "GET" : "POST", (int)rc,
                       curl_easy_strerror(rc), last_status);
    }
    if (!got) {
        snprintf(err, errcap, "filekeeper refused the download (HTTP %ld)", last_status);
    } else {
        ret = 0;
    }

done:
    free(enc);
    free(body);
    free(m.data);
    if (hdr) curl_slist_free_all(hdr);
    if (pin) {
        curl_easy_setopt(c, CURLOPT_RESOLVE, NULL);
        curl_slist_free_all(pin);
    }
    curl_dispose(c);
    return ret;
}

/* ---- Share.zip automatic resolution (console-only, no browser) ----
 * nswitchroms.net / romsns.net posts link to share.zip file pages:
 *   https://share.zip/file/<publicId>#Name.7z
 * The page is a SPA; the real file comes from the API:
 *   1. GET  api.share.zip/api/v1/public/files/<id>          (metadata)
 *   2. POST .../cap/challenge -> Cap proof-of-work + instrumentation challenge
 *   3. POST .../cap/redeem    -> captcha token (solved in sharezip.c)
 *   4. POST .../public/files/<id>/download {"capToken":..}  -> downloadUrl
 * The signed download URL expires after ~5 minutes, so the job re-resolves
 * the link when an interrupted transfer is resumed later. */

static int sz_http_json(const char* method, const char* url, const char* body, char** out, size_t* outlen,
                        long* out_status, char* err, size_t errcap) {
    *out = NULL;
    if (outlen) *outlen = 0;
    if (out_status) *out_status = 0;
    CURL* c = curl_new();
    if (!c) { snprintf(err, errcap, "curl init failed"); return -1; }
    curl_common(c, 40);
    curl_easy_setopt(c, CURLOPT_URL, url);
    struct curl_slist* hdr = NULL;
    hdr = curl_slist_append(hdr, "Accept: application/json");
    hdr = curl_slist_append(hdr, "Origin: https://share.zip");
    hdr = curl_slist_append(hdr, "Referer: https://share.zip/");
    if (body) {
        hdr = curl_slist_append(hdr, "Content-Type: application/json");
        curl_easy_setopt(c, CURLOPT_POST, 1L);
        curl_easy_setopt(c, CURLOPT_POSTFIELDS, body);
        curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)strlen(body));
    } else if (!strcmp(method, "GET")) {
        curl_easy_setopt(c, CURLOPT_HTTPGET, 1L);
    }
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
    membuf_t m;
    memset(&m, 0, sizeof m);
    m.max = 4 * 1024 * 1024;
    m.cap = 16384;
    m.data = malloc(m.cap);
    if (!m.data) {
        curl_slist_free_all(hdr);
        curl_dispose(c);
        snprintf(err, errcap, "out of memory");
        return -1;
    }
    m.data[0] = 0;
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, mem_write);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &m);
    char ebuf[CURL_ERROR_SIZE];
    ebuf[0] = 0;
    curl_easy_setopt(c, CURLOPT_ERRORBUFFER, ebuf);
    struct curl_slist* pin = NULL;
    CURLcode rc = CURLE_OK;
    long st = 0;
    for (int iter = 0; iter < 2; iter++) {
        m.len = 0;
        m.data[0] = 0;
        ebuf[0] = 0;
        rc = curl_easy_perform(c);
        st = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &st);
        if (rc == CURLE_COULDNT_RESOLVE_HOST && !pin) {
            int dn = 0;
            pin = doh_pin_list(url, &dn);
            if (pin) {
                curl_easy_setopt(c, CURLOPT_RESOLVE, pin);
                continue;
            }
        }
        break;
    }
    if (pin) {
        curl_easy_setopt(c, CURLOPT_RESOLVE, NULL);
        curl_slist_free_all(pin);
    }
    curl_slist_free_all(hdr);
    curl_dispose(c);
    if (out_status) *out_status = st;
    if (rc != CURLE_OK) {
        snprintf(err, errcap, "share.zip API: %s%s%s", curl_easy_strerror(rc), ebuf[0] ? " - " : "", ebuf);
        free(m.data);
        return -1;
    }
    *out = m.data;
    if (outlen) *outlen = m.len;
    return 0;
}

static int resolve_sharezip(const char* share_url, volatile int* cancel, char* out_url, size_t outcap,
                            char* out_name, size_t namecap, long long* out_size, char* err, size_t errcap) {
    out_url[0] = 0;
    if (out_name && namecap) out_name[0] = 0;
    if (out_size) *out_size = 0;
    char pid[128];
    if (sharezip_public_id(share_url, pid, sizeof pid) != 0) {
        snprintf(err, errcap, "bad share.zip link");
        return -1;
    }
    char url[512];
    char* body = NULL;
    size_t blen = 0;
    long st = 0;
    int ret = -1;
    char* tok = NULL;
    char* redeem_body = NULL;

    if (cancel && *cancel) { snprintf(err, errcap, "cancelled"); return -1; }

    /* 1) metadata */
    snprintf(url, sizeof url, "https://api.share.zip/api/v1/public/files/%s", pid);
    if (sz_http_json("GET", url, NULL, &body, &blen, &st, err, errcap) != 0) goto done;
    if (st == 404) { snprintf(err, errcap, "share.zip says the file no longer exists (HTTP 404)"); goto done; }
    if (st == 410) { snprintf(err, errcap, "share.zip link expired or was removed (HTTP 410)"); goto done; }
    if (st != 200 || !body) { snprintf(err, errcap, "share.zip metadata failed (HTTP %ld)", st); goto done; }
    {
        cJSON* mj = cJSON_ParseWithLength(body, blen);
        if (!mj) { snprintf(err, errcap, "share.zip metadata was not JSON"); goto done; }
        const char* kind = js(mj, "kind");
        cJSON* prot = cJSON_GetObjectItemCaseSensitive(mj, "protected");
        if (prot && cJSON_IsTrue(prot)) {
            cJSON_Delete(mj);
            snprintf(err, errcap, "share.zip link is password protected - cannot be downloaded automatically on the console");
            goto done;
        }
        if (kind && *kind && strcmp(kind, "PUBLIC") != 0) {
            cJSON_Delete(mj);
            snprintf(err, errcap, "share.zip link needs email verification - cannot be downloaded automatically on the console");
            goto done;
        }
        if (out_name && namecap) {
            const char* nm = js(mj, "name");
            const char* ext = js(mj, "extension");
            char full[300];
            if (nm && *nm) {
                if (ext && *ext) snprintf(full, sizeof full, "%s.%s", nm, ext);
                else snprintf(full, sizeof full, "%s", nm);
                safe_filename(full, out_name, namecap);
                if (!strchr(out_name, '.')) out_name[0] = 0;
            }
        }
        cJSON* szj = cJSON_GetObjectItemCaseSensitive(mj, "sizeBytes");
        if (out_size && szj && cJSON_IsNumber(szj) && szj->valuedouble > 0) *out_size = (long long)szj->valuedouble;
        cJSON_Delete(mj);
    }
    free(body); body = NULL;

    if (cancel && *cancel) { snprintf(err, errcap, "cancelled"); goto done; }

    /* 2) Cap challenge */
    snprintf(url, sizeof url, "https://api.share.zip/api/v1/cap/challenge");
    if (sz_http_json("POST", url, "{}", &body, &blen, &st, err, errcap) != 0) goto done;
    if ((st != 200 && st != 201) || !body) {
        snprintf(err, errcap, "share.zip captcha challenge failed (HTTP %ld)", st);
        goto done;
    }
    {
        long long now_epoch = (long long)time(NULL) * 1000;
        char cerr[200] = "";
        if (sharezip_cap_build_redeem(body, now_epoch, &redeem_body, cerr, sizeof cerr) != 0) {
            snprintf(err, errcap, "share.zip captcha: %s", cerr[0] ? cerr : "could not solve the challenge");
            goto done;
        }
    }
    free(body); body = NULL;
    if (cancel && *cancel) { snprintf(err, errcap, "cancelled"); goto done; }

    /* 3) redeem */
    snprintf(url, sizeof url, "https://api.share.zip/api/v1/cap/redeem");
    if (sz_http_json("POST", url, redeem_body, &body, &blen, &st, err, errcap) != 0) goto done;
    if ((st != 200 && st != 201) || !body) {
        snprintf(err, errcap, "share.zip captcha redeem failed (HTTP %ld)", st);
        goto done;
    }
    {
        cJSON* rj = cJSON_ParseWithLength(body, blen);
        if (!rj) { snprintf(err, errcap, "share.zip redeem answer was not JSON"); goto done; }
        cJSON* okj = cJSON_GetObjectItemCaseSensitive(rj, "success");
        const char* tk = js(rj, "token");
        if (!okj || !cJSON_IsTrue(okj) || !tk || !*tk) {
            const char* why = js(rj, "reason");
            snprintf(err, errcap, "share.zip captcha rejected%s%s%s", why && *why ? " (" : "", why && *why ? why : "",
                     why && *why ? ")" : "");
            cJSON_Delete(rj);
            goto done;
        }
        tok = strdup(tk);
        cJSON_Delete(rj);
    }
    free(body); body = NULL;
    if (!tok) { snprintf(err, errcap, "out of memory"); goto done; }

    /* 4) hand out the signed download URL */
    snprintf(url, sizeof url, "https://api.share.zip/api/v1/public/files/%s/download", pid);
    {
        cJSON* b = cJSON_CreateObject();
        cJSON_AddStringToObject(b, "capToken", tok);
        char* bstr = cJSON_PrintUnformatted(b);
        cJSON_Delete(b);
        if (!bstr) { snprintf(err, errcap, "out of memory"); goto done; }
        int r = sz_http_json("POST", url, bstr, &body, &blen, &st, err, errcap);
        free(bstr);
        if (r != 0) goto done;
    }
    if (st == 403 || st == 410) { snprintf(err, errcap, "share.zip refused the download (HTTP %ld)", st); goto done; }
    if ((st != 200 && st != 201) || !body) {
        snprintf(err, errcap, "share.zip download request failed (HTTP %ld)", st);
        goto done;
    }
    {
        cJSON* dj = cJSON_ParseWithLength(body, blen);
        if (!dj) { snprintf(err, errcap, "share.zip download answer was not JSON"); goto done; }
        const char* du = js(dj, "downloadUrl");
        if (!du || !*du) { snprintf(err, errcap, "share.zip gave no download URL"); cJSON_Delete(dj); goto done; }
        if (strlen(du) >= outcap) { snprintf(err, errcap, "share.zip download URL too long"); cJSON_Delete(dj); goto done; }
        snprintf(out_url, outcap, "%s", du);
        cJSON_Delete(dj);
    }
    ret = 0;

done:
    free(body);
    free(tok);
    free(redeem_body);
    return ret;
}

/* ---- Pixeldrain: public API serves the file directly over HTTP ---- */
static int resolve_pixeldrain(const char* share_url, volatile int* cancel, char* out_url, size_t outcap,
                              char* err, size_t errcap) {
    (void)cancel;
    out_url[0] = 0;
    char safe_url[2400];
    clean_url(share_url, safe_url, sizeof safe_url);
    share_url = safe_url;
    const char* p = strcasestr(share_url, "pixeldrain.com");
    if (!p) {
        snprintf(err, errcap, "bad pixeldrain link");
        return -1;
    }
    p += strlen("pixeldrain.com");
    if (!strncmp(p, "/u/", 3)) p += 3;
    else if (!strncmp(p, "/api/file/", 10)) p += 10;
    else if (!strncmp(p, "/file/", 6)) p += 6;
    else if (*p == '/') p++;
    char id[64];
    size_t n = 0;
    while (p[n] && (isalnum((unsigned char)p[n]) || p[n] == '-' || p[n] == '_') && n + 1 < sizeof id) {
        id[n] = p[n];
        n++;
    }
    id[n] = 0;
    if (n < 4) {
        snprintf(err, errcap, "bad pixeldrain link");
        return -1;
    }
    snprintf(out_url, outcap, "https://pixeldrain.com/api/file/%s?download", id);
    return 0;
}

/* ---- dlarchive: drive id -> JSON API -> direct berkasdrive URL ----
 * The drive page is JS-only; the same JSON call it makes (files_api.php
 * action=file-url) answers over plain HTTP with a direct Range-capable URL. */
static int resolve_dlarchive(const char* share_url, volatile int* cancel, char* out_url, size_t outcap,
                             char* err, size_t errcap) {
    out_url[0] = 0;
    if (cancel && *cancel) { snprintf(err, errcap, "cancelled"); return -1; }
    char safe_url[2400];
    clean_url(share_url, safe_url, sizeof safe_url);
    share_url = safe_url;
    const char* p = strstr(share_url, "id=");
    if (!p) {
        snprintf(err, errcap, "bad dlarchive link");
        return -1;
    }
    p += 3;
    char id[64];
    size_t n = 0;
    while (p[n] && (isalnum((unsigned char)p[n]) || p[n] == '-' || p[n] == '_') && n + 1 < sizeof id) {
        id[n] = p[n];
        n++;
    }
    id[n] = 0;
    if (n < 4) {
        snprintf(err, errcap, "bad dlarchive link");
        return -1;
    }
    char api[320];
    snprintf(api, sizeof api, DLARCHIVE_API "?action=file-url&id=%s", id);
    /* Cancellable GET: a cancel during resolution must not leave the worker
       blocked in curl for up to 30 s (it used to delay slot cleanup). */
    CURL* c = curl_new();
    if (!c) { snprintf(err, errcap, "curl init failed"); return -1; }
    membuf_t m;
    memset(&m, 0, sizeof m);
    m.max = 256 * 1024;
    m.cap = 8192;
    m.data = malloc(m.cap);
    if (!m.data) { curl_dispose(c); snprintf(err, errcap, "out of memory"); return -1; }
    m.data[0] = 0;
    curl_common(c, 30);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, mem_write);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &m);
    curl_easy_setopt(c, CURLOPT_URL, api);
    resolver_ctl_t rctl;
    resolver_ctl_apply(c, &rctl, cancel, 30);
    CURLcode rc = curl_easy_perform(c);
    long st = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &st);
    curl_dispose(c);
    if (rc == CURLE_ABORTED_BY_CALLBACK && cancel && *cancel) {
        free(m.data);
        snprintf(err, errcap, "cancelled");
        return -1;
    }
    if (rc != CURLE_OK || st != 200 || !m.data) {
        snprintf(err, errcap, "dlarchive api: HTTP %ld", st);
        free(m.data);
        return -1;
    }
    cJSON* root = cJSON_ParseWithLength(m.data, m.len);
    free(m.data);
    const char* url = root ? js(root, "url") : "";
    if (!root || !url || !*url) {
        snprintf(err, errcap, "dlarchive gave no direct link");
        cJSON_Delete(root);
        return -1;
    }
    if (strncmp(url, "http", 4) != 0) {
        snprintf(err, errcap, "dlarchive gave a bad link");
        cJSON_Delete(root);
        return -1;
    }
    snprintf(out_url, outcap, "%s", url);
    cJSON_Delete(root);
    return 0;
}

/* ---- download with libcurl ---- */

typedef struct {
    int fd;
    job_t* job;
    long long base;      /* bytes already in the part file */
    long long written;
    long long total;
    int truncate_on_200;
    int first_header_done;
    int restarted;
    int write_errno; /* errno of a failed write() (ENOSPC etc.) */
    long long range_start;
    int range_start_known;
    int range_mismatch;
    char disposition[512];
    char ctype[128];
    long status;
} dl_t;

static size_t dl_header(char* data, size_t size, size_t n, void* ud) {
    dl_t* d = (dl_t*)ud;
    size_t len = size * n;
    char line[1024];
    size_t take = len < sizeof line - 1 ? len : sizeof line - 1;
    memcpy(line, data, take);
    line[take] = 0;
    if (!strncmp(line, "HTTP/", 5)) {
        char* sp = strchr(line, ' ');
        d->status = sp ? atol(sp + 1) : 0;
        d->first_header_done = 1;
        if (d->status == 200 && d->base > 0 && !d->restarted) d->truncate_on_200 = 1;
        return len;
    }
    char* colon = strchr(line, ':');
    if (colon) {
        *colon = 0;
        char* val = colon + 1;
        while (*val == ' ' || *val == '\t') val++;
        char* end = val + strlen(val);
        while (end > val && (end[-1] == '\r' || end[-1] == '\n' || end[-1] == ' ' || end[-1] == '\t')) *--end = 0;
        if (!strcasecmp(line, "Content-Disposition")) snprintf(d->disposition, sizeof d->disposition, "%s", val);
        else if (!strcasecmp(line, "Content-Type")) snprintf(d->ctype, sizeof d->ctype, "%s", val);
        else if (!strcasecmp(line, "Content-Range")) {
            const char* slash = strrchr(val, '/');
            if (slash && slash[1] && slash[1] != '*') {
                long long t = atoll(slash + 1);
                if (t > 0) { d->total = t; d->job->total = t; }
            }
            if (!strncasecmp(val, "bytes ", 6)) {
                long long rs = atoll(val + 6);
                if (rs >= 0) { d->range_start = rs; d->range_start_known = 1; }
            }
        } else if (!strcasecmp(line, "Content-Length")) {
            long long cl = atoll(val);
            if (d->status == 200 && cl > 0 && d->total <= 0) { d->total = cl; d->job->total = cl; }
        }
    }
    return len;
}

static int is_archive_name(const char* name);

/* 1 when the drive surely cannot take the rest of this download. */
static int dl_no_space(const dl_t* d) {
    const job_t* j = d->job;
    double free_b, total_b;
    if (d->total <= 0) return 0;
    drive_space(&j->dst, &free_b, &total_b);
    int arc = is_archive_name(j->expected_filename) || is_archive_name(j->option_url);
    return free_b >= 0 && free_b < drive_bytes_needed((double)d->total, (double)d->base, arc);
}

static int dl_magic_ok(const unsigned char* b, size_t n);

/* "Replace" chosen: the new file is arriving, so delete the old one now to use
   its space. The download may be an archive whose content is still unknown: then
   only a single old title is taken, never a DLC. Nothing is deleted when the new
   file would not fit anyway. Returns how many files were deleted. */
static int dl_replace_first(const dl_t* d) {
    enum { REF_MAX = 64 };
    job_t* j = d->job;
    const char* src = title_id(d->disposition) ? d->disposition
                      : title_id(j->expected_filename) ? j->expected_filename : j->direct_url;
    unsigned long long id = title_id(src), seen = 0;
    int by_name;
    long ver = id ? title_version(src) : -1;
    if (!id) id = j->dl_id;
    lib_ref_t* old = calloc(REF_MAX, sizeof *old);
    if (!old) return 0;
    pthread_mutex_lock(&g_libmap_lock);
    int n = lib_matches(j->wp_id, j->kind, j->dl_id, NULL, old, REF_MAX, &by_name), w = 0, removed = 0, mixed = 0;
    double freed = 0, free_b, total_b;
    for (int i = 0; i < n; i++) {
        unsigned long long oid = old[i].id;
        if (!oid) continue;
        if (id ? oid != id || title_is_newer(old[i].name, ver) : !strcmp(j->kind, "dlc")) continue;
        if (seen && seen != oid) mixed = 1;
        seen = oid;
        char dir[128];
        drive_t drv;
        if (lib_dir_resolve(old[i].token, dir, sizeof dir, &drv) == 0 && !strcmp(drv.key, j->dst.key))
            freed += (double)old[i].size;
        old[w++] = old[i];
    }
    drive_space(&j->dst, &free_b, &total_b);
    int arc = is_archive_name(j->expected_filename) || is_archive_name(j->option_url);
    int fits = d->total <= 0 || free_b < 0 || free_b + freed >= drive_bytes_needed((double)d->total, (double)d->base, arc);
    for (int i = 0; fits && !mixed && i < w; i++) removed += lib_drop(&old[i]);
    pthread_mutex_unlock(&g_libmap_lock);
    free(old);
    return removed;
}

static size_t dl_write(char* data, size_t size, size_t n, void* ud) {
    dl_t* d = (dl_t*)ud;
    size_t len = size * n;
    if (d->job->cancel || d->job->paused) return 0;
    /* Only 200/206 bodies are file data. Error responses (503 gateway pages,
       502/403/404 HTML, redirects) must never be appended to the .part: a
       retry then resumed from that junk offset and produced a full-size file
       with an HTML prefix - "download reached 100%" then libarchive could
       not open it (Pokemon Let's Go Eevee on FileKeeper). Discard them. */
    if (d->status != 200 && d->status != 206) return len;
    if (d->status == 206 && d->range_start_known && d->range_start != d->base) {
        d->range_mismatch = 1;
        return len;
    }
    if (d->truncate_on_200 && !d->restarted) {
        lseek(d->fd, 0, SEEK_SET);
        if (ftruncate(d->fd, 0) != 0) return 0;
        d->restarted = 1;
        d->base = 0;
        d->written = 0;
        d->job->got = 0;
    }
    int made_room = 0;
    if (d->written == 0 && d->job->replace && !d->job->replaced && dl_magic_ok((const unsigned char*)data, len))
        made_room = d->job->replaced = dl_replace_first(d);
    /* a deleted file may take a moment to show as free space; it was counted above */
    if (d->written == 0 && !made_room && dl_no_space(d)) {
        d->write_errno = ENOSPC;
        return 0;
    }
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(d->fd, data + off, len - off);
        if (w <= 0) {
            if (errno == EINTR) continue;
            d->write_errno = errno ? errno : EIO;
            return 0;
        }
        off += (size_t)w;
    }
    d->written += (long long)len;
    d->job->got = d->base + d->written;
    return len;
}

static int dl_progress_cb(void* ud, curl_off_t dt, curl_off_t dn, curl_off_t ut, curl_off_t un) {
    (void)dt; (void)dn; (void)ut; (void)un;
    dl_t* d = (dl_t*)ud;
    return (d->job->cancel || d->job->paused) ? 1 : 0;
}

/* Sniff a finished download before it is treated as an archive. Block/portal
   pages, CDN error pages and ISP hijacks arrive as HTTP 200 text/HTML, and
   handing one to libarchive only produced the useless "archive could not be
   opened" error. Known container magics always pass; anything that starts like
   HTML/JSON/plain text is rejected; other binary data is left to libarchive. */
static int dl_file_magic_ok(const char* path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    unsigned char b[512];
    ssize_t n = read(fd, b, sizeof b);
    close(fd);
    return n > 0 && dl_magic_ok(b, (size_t)n);
}

static int dl_magic_ok(const unsigned char* b, size_t n) {
    if (n > 512) n = 512;
    if (n >= 4 && (!memcmp(b, "Rar!", 4) || !memcmp(b, "PFS0", 4))) return 1;
    if (n >= 4 && b[0] == 'P' && b[1] == 'K' &&
        (b[2] == 3 || b[2] == 5 || b[2] == 7) && (b[3] == 4 || b[3] == 6 || b[3] == 8)) return 1;
    if (n >= 6 && !memcmp(b, "7z\xBC\xAF\x27\x1C", 6)) return 1;
    if (n >= 0x104 && (!memcmp(b + 0x100, "HEAD", 4) || !memcmp(b + 0x100, "XCI", 3))) return 1;
    size_t i = 0;
    if (n >= 3 && b[0] == 0xEF && b[1] == 0xBB && b[2] == 0xBF) i = 3;
    while (i < (size_t)n && (b[i] == ' ' || b[i] == '\t' || b[i] == '\r' || b[i] == '\n')) i++;
    if (i < (size_t)n) {
        unsigned char c = b[i];
        if (c == '<' || c == '{' || c == '[') return 0;
        int printable = 1;
        for (size_t k = i; k < (size_t)n && k < i + 64; k++) {
            if (b[k] != '\r' && b[k] != '\n' && b[k] != '\t' && (b[k] < 0x20 || b[k] > 0x7E)) {
                printable = 0;
                break;
            }
        }
        if (printable && (size_t)n - i >= 8) return 0;
    }
    return 1;
}

static int dl_url_host(const char* url, char* out, size_t cap) {
    out[0] = 0;
    const char* p = strstr(url, "://");
    if (!p) return 0;
    p += 3;
    size_t n = 0;
    while (p[n] && p[n] != '/' && p[n] != ':' && p[n] != '?' && p[n] != '#' && n + 1 < cap) {
        out[n] = p[n];
        n++;
    }
    out[n] = 0;
    return n > 0;
}

/* Resolve A records over DNS-over-HTTPS. On console networks where a download
   gateway's name is poisoned or filtered (the classic symptom is a TLS
   "wrong version number" because the hijacked address answers plain HTTP on
   :443), pinning libcurl's connection to the real IP returned by DoH with
   CURLOPT_RESOLVE restores the verified TLS path. Returns the number of unique
   IPv4 addresses found. */
static int doh_lookup_a(const char* host, char ips[][48], int max_ips) {
    int found = 0;
    if (!host || !*host || max_ips <= 0) return 0;
    static const char* const eps[] = {
        "https://cloudflare-dns.com/dns-query?name=%s&type=A",
        "https://dns.google/resolve?name=%s&type=A",
        "https://1.1.1.1/dns-query?name=%s&type=A",
        NULL
    };
    for (int e = 0; eps[e] && found == 0; e++) {
        char url[512];
        snprintf(url, sizeof url, eps[e], host);
        CURL* c = curl_new();
        if (!c) break;
        curl_common(c, 10);
        curl_easy_setopt(c, CURLOPT_URL, url);
        struct curl_slist* hdr = NULL;
        hdr = curl_slist_append(hdr, "Accept: application/dns-json");
        curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
        membuf_t m;
        memset(&m, 0, sizeof m);
        m.max = 65536;
        m.cap = 8192;
        m.data = malloc(m.cap);
        if (!m.data) { curl_slist_free_all(hdr); curl_dispose(c); break; }
        m.data[0] = 0;
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, mem_write);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, &m);
        CURLcode rc = curl_easy_perform(c);
        long st = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &st);
        curl_slist_free_all(hdr);
        curl_dispose(c);
        if (rc == CURLE_OK && st == 200 && m.data) {
            cJSON* root = cJSON_Parse(m.data);
            if (root) {
                cJSON* ans = cJSON_GetObjectItem(root, "Answer");
                if (cJSON_IsArray(ans)) {
                    cJSON* it = NULL;
                    cJSON_ArrayForEach(it, ans) {
                        cJSON* type = cJSON_GetObjectItem(it, "type");
                        cJSON* data = cJSON_GetObjectItem(it, "data");
                        if (!type || !cJSON_IsNumber(type) || type->valueint != 1) continue;
                        if (!data || !cJSON_IsString(data) || !data->valuestring) continue;
                        struct in_addr a;
                        if (inet_pton(AF_INET, data->valuestring, &a) != 1) continue;
                        int dup = 0;
                        for (int k = 0; k < found; k++) if (!strcmp(ips[k], data->valuestring)) dup = 1;
                        if (!dup && found < max_ips) snprintf(ips[found++], 48, "%s", data->valuestring);
                    }
                }
                cJSON_Delete(root);
            }
        }
        free(m.data);
    }
    return found;
}

/* First bytes of a wrong (non-archive) body, flattened to one printable line,
   so diagnostic reports show what the gateway/block page actually said. */
static void dl_body_snippet(const char* path, char* out, size_t cap) {
    out[0] = 0;
    if (cap < 8) return;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return;
    char b[200];
    ssize_t n = read(fd, b, sizeof b - 1);
    close(fd);
    if (n <= 0) return;
    size_t o = 0;
    for (ssize_t i = 0; i < n && o + 1 < cap && o < 150; i++) {
        unsigned char c = (unsigned char)b[i];
        if (c == '\r' || c == '\n' || c == '\t') c = ' ';
        if (c < 0x20 || c == 0x7f) c = '?';
        if (c == '"') c = '\'';
        out[o++] = (char)c;
    }
    while (o > 0 && out[o - 1] == ' ') o--;
    out[o] = 0;
}

/* Downloads url into the job drive's work folder; on success fills saved_name and returns 0. */
static int download_to_file(job_t* j, const char* url, const char* fallback_name, long long known_total,
                            char* out_name, size_t out_cap, char* err, size_t errcap) {
    char part[600];
    snprintf(part, sizeof part, "%s/job%d.part", j->dst.work, j->id);
    char http_url[2048] = {0};
    int use_http = 0;
    int attempt = 0;
    char doh_host[128] = {0};
    char doh_ips[8][48];
    int doh_n = 0;
    int doh_tried = 0;
    while (attempt < 6) {
        if (j->cancel) { snprintf(err, errcap, "cancelled"); return -1; }
        if (j->paused) {
            job_wait_if_paused(j);
            if (j->cancel) { snprintf(err, errcap, "cancelled"); return -1; }
            continue;
        }
        const char* try_url = use_http && http_url[0] ? http_url : url;
        struct stat st;
        long long have = (stat(part, &st) == 0) ? (long long)st.st_size : 0;
        /* A leftover .part must start like a real container before we resume
           it; otherwise (e.g. an error page written by an older build) start
           the download clean from zero. */
        if (have > 0 && !dl_file_magic_ok(part)) {
            slog("job %d: discarded invalid partial file (%lld bytes) - starting over", j->id, have);
            unlink(part);
            have = 0;
        }
        if (known_total > 0 && have == known_total) break;
        if (have > 0 && known_total > 0 && have > known_total) { unlink(part); have = 0; }
        int fd = open(part, have > 0 ? O_WRONLY | O_APPEND : O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd < 0) {
            snprintf(err, errcap, drive_online(&j->dst) ? "cannot write to %s" : "%s was disconnected", j->dst.label);
            return -1;
        }
        dl_t d;
        memset(&d, 0, sizeof d);
        d.fd = fd;
        d.job = j;
        d.base = have;
        d.total = known_total > 0 ? known_total : -1;
        j->got = have;
        if (j->total <= 0 && d.total > 0) j->total = d.total;
        CURL* c = curl_new();
        if (!c) { close(fd); snprintf(err, errcap, "curl init failed"); return -1; }
        curl_common(c, 0);
        curl_easy_setopt(c, CURLOPT_TIMEOUT, 0L);
        curl_easy_setopt(c, CURLOPT_URL, try_url);
        struct curl_slist* resolve_list = NULL;
        if (!use_http && doh_n > 0 && doh_host[0] && !strncasecmp(try_url, "https://", 8)) {
            for (int k = 0; k < doh_n; k++) {
                char rule[200];
                snprintf(rule, sizeof rule, "%s:443:%s", doh_host, doh_ips[k]);
                resolve_list = curl_slist_append(resolve_list, rule);
            }
            if (resolve_list) curl_easy_setopt(c, CURLOPT_RESOLVE, resolve_list);
        }
        curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, dl_header);
        curl_easy_setopt(c, CURLOPT_HEADERDATA, &d);
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, dl_write);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, &d);
        curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, dl_progress_cb);
        curl_easy_setopt(c, CURLOPT_XFERINFODATA, &d);
        curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1024L);
        curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 45L);
        char curl_err[CURL_ERROR_SIZE];
        curl_err[0] = 0;
        curl_easy_setopt(c, CURLOPT_ERRORBUFFER, curl_err);
        char hdr[1500];
        struct curl_slist* headers = NULL;
        snprintf(hdr, sizeof hdr, "Referer: %s", j->browser_url[0] ? j->browser_url : "https://romslab.com/");
        headers = curl_slist_append(headers, hdr);
        headers = curl_slist_append(headers, ACCEPT_HDR);
        headers = curl_slist_append(headers, ACCEPT_LANG_HDR);
        curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
        if (have > 0) {
            char rng[64];
            snprintf(rng, sizeof rng, "%lld-", have);
            curl_easy_setopt(c, CURLOPT_RANGE, rng);
        }
        cookies_apply_browser(c, try_url);
        CURLcode rc = curl_easy_perform(c);
        long status = d.status;
        if (resolve_list) curl_slist_free_all(resolve_list);
        curl_slist_free_all(headers);
        curl_dispose(c);
        close(fd);
        if (j->cancel) { unlink(part); snprintf(err, errcap, "cancelled"); return -1; }
        if (j->paused) {
            /* keep the partial file so resume continues with a Range request */
            slog("job %d: paused at %lld bytes", j->id, j->got);
            job_wait_if_paused(j);
            continue;
        }
        if (d.write_errno == ENOSPC || d.write_errno == EDQUOT) {
            snprintf(err, errcap, "not enough free space on %s (archives need twice their size to unpack)", j->dst.label);
            return -1;
        }
        if (d.write_errno == EFBIG) {
            snprintf(err, errcap, "%s cannot hold files this big - format it as exFAT", j->dst.label);
            return -1;
        }
        if (!drive_online(&j->dst)) {
            snprintf(err, errcap, "%s was disconnected", j->dst.label);
            return -1;
        }
        if (d.range_mismatch) {
            slog("job %d: server answered Range %lld- with a different start (%lld) - restarting the download",
                 j->id, d.base, d.range_start);
            unlink(part);
            attempt++;
            usleep(600000);
            continue;
        }
        int bad_content = 0;
        if (rc == CURLE_OK && (status == 200 || status == 206 || status == 416)) {
            long long size = 0;
            if (stat(part, &st) == 0) size = (long long)st.st_size;
            long long expect = d.total > 0 ? d.total : known_total;
            if (d.status == 416 && expect > 0 && size >= expect) { /* already complete */ }
            else if (expect > 0 && size != expect) {
                snprintf(err, errcap, "size mismatch (%lld / %lld)", size, expect);
                usleep(800000);
                attempt++;
                continue;
            }
            if (d.total > 0) j->total = d.total;
            j->got = size ? size : j->got;
            /* A gateway/ISP block page can be compressed or otherwise pass
               the file-signature sniff; its Content-Type still says it is a
               web page instead of a game archive. */
            int ct_page = 0;
            if (d.status != 416 && d.ctype[0]) {
                ct_page = contains_ci(d.ctype, "text/html") || contains_ci(d.ctype, "application/xhtml") ||
                          contains_ci(d.ctype, "text/xml") || contains_ci(d.ctype, "application/json") ||
                          contains_ci(d.ctype, "text/plain");
            }
            if (ct_page || !dl_file_magic_ok(part)) {
                char snip[160];
                dl_body_snippet(part, snip, sizeof snip);
                slog("job %d: server sent a non-archive response (type=%s size=%lld url=%.120s) body=\"%s\" - not unpacking it",
                     j->id, d.ctype[0] ? d.ctype : "?", size, try_url, snip);
                unlink(part);
                snprintf(err, errcap, "download gateway sent a web page instead of the game (blocked on this network?)");
                bad_content = 1;
            } else {
                char name[260] = {0};
                if (d.disposition[0]) {
                    const char* fn = strcasestr(d.disposition, "filename=");
                    if (fn) {
                        fn += 9;
                        if (*fn == '"') {
                            fn++;
                            const char* q = strchr(fn, '"');
                            size_t n = q ? (size_t)(q - fn) : strlen(fn);
                            if (n >= sizeof name) n = sizeof name - 1;
                            memcpy(name, fn, n);
                            name[n] = 0;
                        } else {
                            size_t n = strcspn(fn, "; ");
                            if (n >= sizeof name) n = sizeof name - 1;
                            memcpy(name, fn, n);
                            name[n] = 0;
                        }
                    }
                }
                if (!name[0]) url_basename(try_url, name, sizeof name);
                if (!name[0]) snprintf(name, sizeof name, "%s", fallback_name && fallback_name[0] ? fallback_name : "download.rar");
                char safe[260];
                safe_filename(name, safe, sizeof safe);
                snprintf(out_name, out_cap, "%s", safe);
                char final_path[620];
                snprintf(final_path, sizeof final_path, "%s/%s", j->dst.work, safe);
                if (rename(part, final_path) != 0) {
                    snprintf(err, errcap, "cannot move download into place (%d)", errno);
                    return -1;
                }
                return 0;
            }
        }
        if (!bad_content) {
            /* transient error: retry with resume */
            slog("job %d: download attempt %d failed rc=%d (%s) status=%ld err=%s url=%.120s", j->id, attempt + 1,
                 (int)rc, curl_easy_strerror(rc), status, curl_err[0] ? curl_err : "-", try_url);
            snprintf(err, errcap, "download failed: %s (HTTP %ld)%s%s", curl_easy_strerror(rc), status,
                     curl_err[0] ? " - " : "", curl_err[0] ? curl_err : "");
        }
        int plain_http = !use_http && !strncasecmp(url, "https://", 8) &&
            (contains_ci(curl_err, "wrong version number") || contains_ci(curl_err, "wrong version") ||
             contains_ci(curl_err, "wrong_version_number") || contains_ci(curl_err, "SSL3_GET_RECORD"));
        /* A gateway that answers plain HTTP on :443 (or a block page in its
           place) is usually a poisoned/filtered DNS answer. Ask DoH for the
           real addresses and retry the same HTTPS URL pinned to them with
           CURLOPT_RESOLVE - cert verification stays on. */
        if (!use_http && !doh_tried && !strncasecmp(url, "https://", 8) &&
            (bad_content || plain_http || rc == CURLE_SSL_CONNECT_ERROR || rc == CURLE_COULDNT_RESOLVE_HOST)) {
            doh_tried = 1;
            const char* why = bad_content ? "gateway page"
                             : rc == CURLE_COULDNT_RESOLVE_HOST ? "DNS lookup"
                             : "TLS handshake";
            if (dl_url_host(url, doh_host, sizeof doh_host)) {
                doh_n = doh_lookup_a(doh_host, doh_ips, 8);
                if (doh_n > 0) {
                    slog("job %d: %s over HTTPS failed - DoH resolved %d IP(s) for %s, retrying pinned",
                         j->id, why, doh_n, doh_host);
                    usleep(200000);
                    continue;
                }
                slog("job %d: %s over HTTPS failed and DoH returned no addresses for %s", j->id, why, doh_host);
            }
        }
        /* "wrong version number" means the peer answered plain HTTP on the
           HTTPS port (FileKeeper's fetchio.cc/dlproxy.uk gateways do this on
           some console networks). Retry the same signed URL over http://. */
        if (plain_http) {
            snprintf(http_url, sizeof http_url, "http://%.2040s", url + 8);
            use_http = 1;
            slog("job %d: TLS handshake to %s answered plain HTTP; retrying over http", j->id, url);
            usleep(200000);
            continue;
        }
        /* An auth/not-found answer on a signed URL will not change by retrying
           the same link (the FileKeeper caller re-resolves it once instead). */
        if (status == 401 || status == 403 || status == 404 || status == 410) break;
        if (bad_content) break;
        attempt++;
        if (attempt < 6) usleep(1000000u * (unsigned)(attempt > 4 ? 4 : attempt));
    }
    long long size = 0;
    struct stat st;
    if (stat(part, &st) == 0) size = (long long)st.st_size;
    if (known_total > 0 && size == known_total && dl_file_magic_ok(part)) {
        char safe[260];
        safe_filename(fallback_name && fallback_name[0] ? fallback_name : "download.rar", safe, sizeof safe);
        snprintf(out_name, out_cap, "%s", safe);
        char final_path[620];
        snprintf(final_path, sizeof final_path, "%s/%s", j->dst.work, safe);
        if (rename(part, final_path) != 0) {
            snprintf(err, errcap, "cannot move download into place (%d)", errno);
            return -1;
        }
        return 0;
    }
    return -1;
}

static int is_rom_file(const char* name) {
    return ends_ci(name, ".nsp") || ends_ci(name, ".xci") || ends_ci(name, ".nsz") || ends_ci(name, ".nup");
}

static int is_archive_name(const char* name) {
    size_t n = strlen(name);
    if (ends_ci(name, ".rar") || ends_ci(name, ".zip") || ends_ci(name, ".7z") || ends_ci(name, ".part") ||
        ends_ci(name, ".tmp"))
        return 1;
    if (n >= 4 && name[n - 4] == '.' && (name[n - 3] == 'r' || name[n - 3] == 'R') && isdigit((unsigned char)name[n - 2]) &&
        isdigit((unsigned char)name[n - 1]))
        return 1;
    return 0;
}

/* Move a file across the same /data filesystem, with a copy fallback. */
static int move_file(const char* from, const char* to) {
    if (rename(from, to) == 0) return 0;
    int in = open(from, O_RDONLY);
    if (in < 0) return -1;
    int out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (out < 0) { close(in); return -1; }
    char* buf = malloc(256 * 1024);
    if (!buf) { close(in); close(out); unlink(to); return -1; }
    int rc = 0;
    for (;;) {
        ssize_t n = read(in, buf, 256 * 1024);
        if (n < 0) { rc = -1; break; }
        if (n == 0) break;
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out, buf + off, (size_t)(n - off));
            if (w <= 0) { rc = -1; break; }
            off += w;
        }
        if (rc != 0) break;
    }
    free(buf);
    fsync(out);
    close(in);
    close(out);
    if (rc != 0) { unlink(to); return -1; }
    unlink(from);
    return 0;
}

/* Remove the job's download artefacts: the archive/ROM copy we downloaded and
 * any partial file. Only .nsp/.xci/.nsz/.nup files stay, and only in
 * /data/eglantineps5/roms or /data/eglantineps5/updates. */
static void cleanup_download_files(const char* work, int job_id, const char* saved) {
    char p[700];
    if (saved && *saved) {
        snprintf(p, sizeof p, "%s/%s", work, saved);
        unlink(p);
    }
    snprintf(p, sizeof p, "%s/job%d.part", work, job_id);
    unlink(p);
}

/* Startup sweep: nothing left in the work directory is needed after a restart. */
static void sweep_download_dir(const char* work) {
    DIR* d = opendir(work);
    if (!d) return;
    struct dirent* e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char p[700];
        snprintf(p, sizeof p, "%s/%s", work, e->d_name);
        struct stat st;
        if (stat(p, &st) == 0 && S_ISREG(st.st_mode)) {
            if (unlink(p) == 0) slog("startup cleanup: removed stale download %s", e->d_name);
        }
    }
    closedir(d);
}

/* Startup sweep of Eglantine's folders: an archive must never stay there,
 * only the unpacked .nsp/.xci/.nsz/.nup (plus whatever else the user put). */
static void sweep_archive_files(const char* dir) {
    DIR* d = opendir(dir);
    if (!d) return;
    struct dirent* e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        if (!is_archive_name(e->d_name)) continue;
        char p[700];
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(p, &st) == 0 && S_ISREG(st.st_mode)) {
            if (unlink(p) == 0) slog("startup cleanup: removed archive %s/%s", dir, e->d_name);
        }
    }
    closedir(d);
}

/* ---- retrospective Eglantine layout migration -------------------------------
   Archives unpacked by older builds flattened every ROM into the folder chosen
   by the job kind, so a "Base Game + Update" archive (like the Pokemon Let's
   Go Eevee RAR) left its update .nsp in roms/ instead of updates/. On every
   startup rewrite the two folders: files inside a nested Update folder or
   clearly named as updates move to updates/, nested game files are flattened
   into roms/, duplicate copies are dropped, empty folders are removed, and
   LIB_FILES entries follow the moved files. Extracted loose dumps (folders
   with exefs/romfs) are left completely alone. */

static int unique_dest_name(const char* dir, const char* name, char* out, size_t cap) {
    char p[760];
    snprintf(p, sizeof p, "%s/%s", dir, name);
    struct stat st;
    if (stat(p, &st) != 0) {
        snprintf(out, cap, "%s", name);
        return 0;
    }
    const char* dot = strrchr(name, '.');
    size_t stem_len = dot ? (size_t)(dot - name) : strlen(name);
    const char* ext = dot ? dot : "";
    for (int n = 2; n < 100; n++) {
        char cand[260];
        snprintf(cand, sizeof cand, "%.*s (%d)%s", (int)stem_len, name, n, ext);
        snprintf(p, sizeof p, "%s/%s", dir, cand);
        if (stat(p, &st) != 0) {
            snprintf(out, cap, "%s", cand);
            return 0;
        }
    }
    return -1;
}

static int dir_has_extracted_game(const char* dir) {
    char p[760];
    struct stat st;
    snprintf(p, sizeof p, "%s/exefs", dir);
    if (stat(p, &st) == 0 && S_ISDIR(st.st_mode)) return 1;
    snprintf(p, sizeof p, "%s/romfs", dir);
    if (stat(p, &st) == 0 && S_ISDIR(st.st_mode)) return 1;
    return 0;
}

static void migrate_walk(const char* root, const char* root_token, const char* dir, int depth, const char* rel,
                         int* moved) {
    if (depth > 5) return;
    if (depth > 0 && dir_has_extracted_game(dir)) return;
    DIR* d = opendir(dir);
    if (!d) return;
    struct dirent* e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char p[900];
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(p, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (!strcasecmp(e->d_name, "exefs") || !strcasecmp(e->d_name, "romfs")) continue;
            char nrel[512];
            if (rel && *rel) snprintf(nrel, sizeof nrel, "%s/%s", rel, e->d_name);
            else snprintf(nrel, sizeof nrel, "%s", e->d_name);
            migrate_walk(root, root_token, p, depth + 1, nrel, moved);
            if (rmdir(p) == 0) slog("migrate: removed empty folder %s", p);
            continue;
        }
        if (!S_ISREG(st.st_mode)) continue;
        if (!is_rom_file(e->d_name)) continue;
        char file_rel[600];
        if (rel && *rel) snprintf(file_rel, sizeof file_rel, "%s/%s", rel, e->d_name);
        else snprintf(file_rel, sizeof file_rel, "%s", e->d_name);
        int cls = rom_path_classify(file_rel);
        int in_updates = !strcmp(root_token, "updates");
        /* Anything already under updates/ stays there; in roms/ only an
           explicit update signal moves a file to updates/ (ambiguous files
           are never yanked out of roms). */
        int target_upd = in_updates ? 1 : (cls == 1);
        const char* target_root = target_upd ? EGL_UPD : EGL_ROMS;
        const char* target_token = target_upd ? "updates" : "roms";
        char dst[900];
        snprintf(dst, sizeof dst, "%s/%s", target_root, e->d_name);
        if (!strcmp(p, dst)) continue; /* already in its final folder */
        struct stat dstst;
        if (stat(dst, &dstst) == 0 && S_ISREG(dstst.st_mode)) {
            if (dstst.st_size == st.st_size) {
                if (unlink(p) == 0) {
                    slog("migrate: removed duplicate %s (already in %s)", p, target_root);
                    lib_map_move(root_token, e->d_name, target_token, e->d_name);
                    (*moved)++;
                }
                continue;
            }
            char uniq[260];
            if (unique_dest_name(target_root, e->d_name, uniq, sizeof uniq) != 0) continue;
            snprintf(dst, sizeof dst, "%s/%s", target_root, uniq);
            if (move_file(p, dst) == 0) {
                slog("migrate: moved %s -> %s", p, dst);
                lib_map_move(root_token, e->d_name, target_token, uniq);
                (*moved)++;
            }
        } else if (move_file(p, dst) == 0) {
            slog("migrate: moved %s -> %s", p, dst);
            lib_map_move(root_token, e->d_name, target_token, e->d_name);
            (*moved)++;
        }
    }
    closedir(d);
}

static void migrate_eglantine_layout(void) {
    int moved = 0;
    mkdir_p(EGL_ROMS);
    mkdir_p(EGL_UPD);
    migrate_walk(EGL_ROMS, "roms", EGL_ROMS, 0, "", &moved);
    migrate_walk(EGL_UPD, "updates", EGL_UPD, 0, "", &moved);
    if (moved > 0) slog("migrate: Eglantine layout fixed for %d file(s)", moved);
}

static int convert_nsz_to_nsp_dest(job_t* j, const char* in_path, const char* dest_dir, const char* nsz_name,
                                   char* out_name, size_t out_cap, char* err, size_t errcap) {
    char nsp_name[260];
    snprintf(nsp_name, sizeof nsp_name, "%s", nsz_name);
    size_t nl = strlen(nsp_name);
    if (nl >= 4 && !strcasecmp(nsp_name + nl - 4, ".nsz")) memcpy(nsp_name + nl - 4, ".nsp", 4);
    else snprintf(nsp_name, sizeof nsp_name, "%s.nsp", nsz_name);
    char final[760], part[780];
    snprintf(final, sizeof final, "%s/%s", dest_dir, nsp_name);
    snprintf(part, sizeof part, "%s.part", final);
    pthread_mutex_lock(&g_jobs_lock);
    j->state = JS_EXTRACTING;
    snprintf(j->message, sizeof j->message, "Converting %s to .nsp...", nsz_name);
    j->got = 0;
    j->total = 0;
    pthread_mutex_unlock(&g_jobs_lock);
    if (nsz_to_nsp(in_path, part, &j->cancel, &j->got, err, errcap) != 0) {
        unlink(part);
        return -1;
    }
    if (rename(part, final) != 0) {
        unlink(part);
        snprintf(err, errcap, "could not rename converted .nsp (%d)", errno);
        return -1;
    }
    snprintf(out_name, out_cap, "%s", nsp_name);
    slog("job %d: converted %s -> %s", j->id, nsz_name, nsp_name);
    return 0;
}

static int convert_new_nsz_in_dir(job_t* j, const char* dir, char (*before)[200], int before_n,
                                  char* err, size_t errcap) {
    enum { SNAP_MAX = 512 };
    char (*now)[200] = calloc(SNAP_MAX, 200);
    if (!now) return 0;
    int n = lib_scan_names(dir, now, SNAP_MAX);
    int rc = 0;
    for (int i = 0; i < n; i++) {
        if (!ends_ci(now[i], ".nsz")) continue;
        int existed = 0;
        for (int k = 0; k < before_n; k++)
            if (!strcmp(before[k], now[i])) { existed = 1; break; }
        if (existed) continue;
        char full_in[760], nsp_name[260];
        snprintf(full_in, sizeof full_in, "%s/%s", dir, now[i]);
        rc = convert_nsz_to_nsp_dest(j, full_in, dir, now[i], nsp_name, sizeof nsp_name, err, errcap);
        unlink(full_in);
        if (rc != 0) break;
    }
    free(now);
    return rc;
}

static int dl_is_local_error(const char* err) {
    return err && (strstr(err, "space") || strstr(err, "cannot write") || strstr(err, "disconnected"));
}

static void* job_thread_main(void* arg) {
    job_t* j = (job_t*)arg;
    int job_id = j->id;
    slog("job %d start: wp=%d kind=%s host=%s alts=%d url=%.120s", job_id, j->wp_id, j->kind, j->host, j->nalts, j->option_url);
    if (j->cancel) { job_fail(j, "cancelled"); return NULL; }
    if (!drive_online(&j->dst)) {
        char msg[120];
        snprintf(msg, sizeof msg, "%s is not connected", j->dst.label);
        job_fail(j, msg);
        return NULL;
    }
    mkdir_p(j->dst.work);
    /* job ids restart with the service: a leftover of an earlier run on a drive
       plugged in later must not be resumed as this download */
    cleanup_download_files(j->dst.work, job_id, NULL);

    char saved[260] = {0}, err[300] = {0};
    int dl_ok = 0;
    for (int cand = 0; cand <= j->nalts; cand++) {
        if (j->cancel) { snprintf(err, sizeof err, "cancelled"); break; }
        if (!drive_online(&j->dst)) { snprintf(err, sizeof err, "%s was disconnected", j->dst.label); break; }
        if (cand > 0) {
            cleanup_download_files(j->dst.work, job_id, NULL);
            pthread_mutex_lock(&g_jobs_lock);
            snprintf(j->option_url, sizeof j->option_url, "%s", j->alts[cand - 1].url);
            snprintf(j->host, sizeof j->host, "%s", j->alts[cand - 1].host);
            snprintf(j->expected_filename, sizeof j->expected_filename, "%s", j->alts[cand - 1].filename);
            j->direct_url[0] = 0;
            j->got = 0;
            j->total = 0;
            j->state = JS_BROWSER;
            j->dialog_opened = 0;
            snprintf(j->message, sizeof j->message, "Link failed, trying mirror %d/%d...", cand, j->nalts);
            pthread_mutex_unlock(&g_jobs_lock);
            slog("job %d: trying fallback %d/%d host=%s url=%.120s", job_id, cand, j->nalts, j->host, j->option_url);
        }
        err[0] = 0;
        saved[0] = 0;
        /* share.zip links are checked first: a cached detail JSON from older builds
           may still carry host="direct" for them (the "#Name.7z" fragment used to
           look like an archive extension). */
        int is_sz = !strcmp(j->host, "sharezip") || contains_ci(j->option_url, "share.zip");
        int direct = !is_sz && (!strcmp(j->host, "direct") || ends_ci(j->option_url, ".rar") || ends_ci(j->option_url, ".zip") ||
                     ends_ci(j->option_url, ".7z") || ends_ci(j->option_url, ".nsp") || ends_ci(j->option_url, ".xci") ||
                     ends_ci(j->option_url, ".nsz") || ends_ci(j->option_url, ".nup"));
        int is_fk = !strcmp(j->host, "filekeeper") || contains_ci(j->option_url, "filekeeper.net");
        int is_px = !strcmp(j->host, "pixeldrain") || contains_ci(j->option_url, "pixeldrain.com");
        int is_dla = !strcmp(j->host, "dlarchive") || contains_ci(j->option_url, "dlarchive.my.id");

        int resolved = 0;
        if (is_sz) {
            pthread_mutex_lock(&g_jobs_lock);
            j->state = JS_BROWSER; /* "Resolving link..." in the UI, no dialog opened */
            j->browser_url[0] = 0;
            snprintf(j->message, sizeof j->message, "Resolving the share.zip link automatically...");
            j->dialog_opened = 0;
            pthread_mutex_unlock(&g_jobs_lock);
            char direct_url[2048] = {0};
            char rerr[300] = {0};
            char rname[260] = {0};
            long long rsize = 0;
            int rr = resolve_sharezip(j->option_url, &j->cancel, direct_url, sizeof direct_url, rname, sizeof rname,
                                      &rsize, rerr, sizeof rerr);
            if (j->cancel) { snprintf(err, sizeof err, "cancelled"); break; }
            if (rr != 0 || !direct_url[0]) {
                snprintf(err, sizeof err, "%s", rerr[0] ? rerr : "could not resolve the share.zip link");
                if (cand == j->nalts && dead_link_error(err)) catalog_exclude_dead(j->wp_id, err);
                continue;
            }
            slog("job %d: share.zip link resolved: %.140s", job_id, direct_url);
            pthread_mutex_lock(&g_jobs_lock);
            snprintf(j->direct_url, sizeof j->direct_url, "%s", direct_url);
            if (rname[0]) snprintf(j->expected_filename, sizeof j->expected_filename, "%s", rname);
            j->total = rsize > 0 ? rsize : 0;
            j->got = 0;
            job_enter_downloading_locked(j);
            j->dialog_opened = 0;
            pthread_mutex_unlock(&g_jobs_lock);
            resolved = 1;
        } else if (is_fk) {
            pthread_mutex_lock(&g_jobs_lock);
            j->state = JS_BROWSER; /* "Resolving link..." in the UI, no dialog opened */
            j->browser_url[0] = 0;
            snprintf(j->message, sizeof j->message, "Resolving the FileKeeper link automatically...");
            pthread_mutex_unlock(&g_jobs_lock);
            char direct_url[2048] = {0};
            char rerr[300] = {0};
            int rr = resolve_filekeeper(j->option_url, &j->cancel, direct_url, sizeof direct_url, rerr, sizeof rerr);
            if (j->cancel) { snprintf(err, sizeof err, "cancelled"); break; }
            if (rr != 0 || !direct_url[0]) {
                snprintf(err, sizeof err, "%s", rerr[0] ? rerr : "could not resolve the FileKeeper link");
                if (cand == j->nalts && dead_link_error(err)) catalog_exclude_dead(j->wp_id, err);
                continue;
            }
            slog("job %d: filekeeper link resolved: %.140s", job_id, direct_url);
            pthread_mutex_lock(&g_jobs_lock);
            snprintf(j->direct_url, sizeof j->direct_url, "%s", direct_url);
            j->total = 0;
            j->got = 0;
            job_enter_downloading_locked(j);
            j->dialog_opened = 0;
            pthread_mutex_unlock(&g_jobs_lock);
            resolved = 1;
        } else if (is_px) {
            pthread_mutex_lock(&g_jobs_lock);
            j->state = JS_BROWSER;
            j->browser_url[0] = 0;
            snprintf(j->message, sizeof j->message, "Resolving the Pixeldrain link automatically...");
            j->dialog_opened = 0;
            pthread_mutex_unlock(&g_jobs_lock);
            char direct_url[2048] = {0};
            char rerr[300] = {0};
            int rr = resolve_pixeldrain(j->option_url, &j->cancel, direct_url, sizeof direct_url, rerr, sizeof rerr);
            if (j->cancel) { snprintf(err, sizeof err, "cancelled"); break; }
            if (rr != 0 || !direct_url[0]) {
                snprintf(err, sizeof err, "%s", rerr[0] ? rerr : "could not resolve the Pixeldrain link");
                if (cand == j->nalts && dead_link_error(err)) catalog_exclude_dead(j->wp_id, err);
                continue;
            }
            slog("job %d: pixeldrain link resolved: %.140s", job_id, direct_url);
            pthread_mutex_lock(&g_jobs_lock);
            snprintf(j->direct_url, sizeof j->direct_url, "%s", direct_url);
            j->total = 0;
            j->got = 0;
            job_enter_downloading_locked(j);
            j->dialog_opened = 0;
            pthread_mutex_unlock(&g_jobs_lock);
            resolved = 1;
        } else if (is_dla) {
            pthread_mutex_lock(&g_jobs_lock);
            j->state = JS_BROWSER;
            j->browser_url[0] = 0;
            snprintf(j->message, sizeof j->message, "Resolving the dlarchive link automatically...");
            j->dialog_opened = 0;
            pthread_mutex_unlock(&g_jobs_lock);
            char direct_url[2048] = {0};
            char rerr[300] = {0};
            int rr = resolve_dlarchive(j->option_url, &j->cancel, direct_url, sizeof direct_url, rerr, sizeof rerr);
            if (j->cancel) { snprintf(err, sizeof err, "cancelled"); break; }
            if (rr != 0 || !direct_url[0]) {
                snprintf(err, sizeof err, "%s", rerr[0] ? rerr : "could not resolve the dlarchive link");
                if (cand == j->nalts && dead_link_error(err)) catalog_exclude_dead(j->wp_id, err);
                continue;
            }
            slog("job %d: dlarchive link resolved: %.140s", job_id, direct_url);
            pthread_mutex_lock(&g_jobs_lock);
            snprintf(j->direct_url, sizeof j->direct_url, "%s", direct_url);
            j->total = 0;
            j->got = 0;
            job_enter_downloading_locked(j);
            j->dialog_opened = 0;
            pthread_mutex_unlock(&g_jobs_lock);
            resolved = 1;
        } else if (direct) {
            pthread_mutex_lock(&g_jobs_lock);
            snprintf(j->direct_url, sizeof j->direct_url, "%s", j->option_url);
            j->total = 0;
            j->got = 0;
            job_enter_downloading_locked(j);
            pthread_mutex_unlock(&g_jobs_lock);
            resolved = 1;
        } else {
            snprintf(err, sizeof err, "this link cannot be downloaded automatically on the console");
            continue;
        }

        if (!resolved) continue;
        int rc = download_to_file(j, j->direct_url, j->expected_filename, j->total, saved, sizeof saved, err, sizeof err);
        if (rc != 0 && !j->cancel && is_fk) {
            /* The signed gateway token may have expired or the edge refused it:
               resolve the FileKeeper share page once more and retry. */
            char fresh[2048] = {0};
            char rerr[300] = {0};
            if (resolve_filekeeper(j->option_url, &j->cancel, fresh, sizeof fresh, rerr, sizeof rerr) == 0 && fresh[0]) {
                pthread_mutex_lock(&g_jobs_lock);
                snprintf(j->direct_url, sizeof j->direct_url, "%s", fresh);
                pthread_mutex_unlock(&g_jobs_lock);
                slog("job %d: re-resolved filekeeper link, retrying (was: %s)", job_id, err);
                err[0] = 0;
                rc = download_to_file(j, j->direct_url, j->expected_filename, j->total, saved, sizeof saved, err, sizeof err);
            }
        }
        if (rc != 0 && !j->cancel && is_sz) {
            /* The signed share.zip download URL expires after ~5 minutes: ask for a
               fresh one (new Cap challenge) and resume where the .part left off. */
            for (int retry = 0; retry < 4 && rc != 0 && !j->cancel; retry++) {
                char fresh[2048] = {0}, frerr[300] = {0}, fname[260] = {0};
                long long fsize = 0;
                if (resolve_sharezip(j->option_url, &j->cancel, fresh, sizeof fresh, fname, sizeof fname, &fsize, frerr,
                                     sizeof frerr) != 0 || !fresh[0]) {
                    slog("job %d: share.zip re-resolve failed: %s", job_id, frerr[0] ? frerr : "?");
                    break;
                }
                pthread_mutex_lock(&g_jobs_lock);
                snprintf(j->direct_url, sizeof j->direct_url, "%s", fresh);
                if (fname[0]) snprintf(j->expected_filename, sizeof j->expected_filename, "%s", fname);
                if (j->total <= 0 && fsize > 0) j->total = fsize;
                pthread_mutex_unlock(&g_jobs_lock);
                slog("job %d: re-resolved share.zip link, retrying (was: %s)", job_id, err);
                err[0] = 0;
                rc = download_to_file(j, j->direct_url, j->expected_filename, j->total, saved, sizeof saved, err, sizeof err);
            }
        }
        if (rc == 0) { dl_ok = 1; break; }
        if (j->cancel || !drive_online(&j->dst) || dl_is_local_error(err)) break;
        slog("job %d: candidate %d failed (%s)", job_id, cand, err[0] ? err : "download failed");
    }
    if (!dl_ok) {
        cleanup_download_files(j->dst.work, job_id, NULL);
        if (j->cancel) job_fail(j, "cancelled");
        else job_fail(j, err[0] ? err : "download failed");
        return NULL;
    }
    if (j->cancel) { job_fail(j, "cancelled"); return NULL; }
    int job_is_update = (!strcmp(j->kind, "update") || !strcmp(j->kind, "dlc"));
    const char* games_dir = j->dst.games;
    char archive_path[700];
    snprintf(archive_path, sizeof archive_path, "%s/%s", j->dst.work, saved);
    pthread_mutex_lock(&g_jobs_lock);
    snprintf(j->saved_name, sizeof j->saved_name, "%s", saved);
    j->state = JS_EXTRACTING;
    snprintf(j->message, sizeof j->message, "Unpacking %s...", saved);
    j->got = 0;
    {
        struct stat st;
        long long asize = (stat(archive_path, &st) == 0) ? (long long)st.st_size : 0;
        if (asize > 0) j->total = asize;
    }
    j->dialog_opened = 0;
    pthread_mutex_unlock(&g_jobs_lock);

    if (!drive_online(&j->dst)) {
        char msg[120];
        snprintf(msg, sizeof msg, "%s was disconnected", j->dst.label);
        job_fail(j, msg);
        return NULL;
    }
    mkdir_p(games_dir);
    mkdir_p(EGL_UPD);
    /* remember what is already in both folders so only this job's new files get
       mapped to its wp id (Library delete / installed bookkeeping) */
    enum { PRE_MAX = 512 };
    char (*before_roms)[200] = calloc(PRE_MAX, 200);
    char (*before_upds)[200] = calloc(PRE_MAX, 200);
    int before_roms_n = before_roms ? lib_scan_names(games_dir, before_roms, PRE_MAX) : 0;
    int before_upds_n = before_upds ? lib_scan_names(EGL_UPD, before_upds, PRE_MAX) : 0;
    enum { OLD_MAX = 64 };
    lib_ref_t* old = j->replace ? calloc(OLD_MAX, sizeof *old) : NULL;
    int by_name, old_n = old ? lib_matches(j->wp_id, j->kind, j->dl_id, NULL, old, OLD_MAX, &by_name) : 0;
    int in_games = 0, in_updates = 0;
    /* A direct .nsp/.xci/.nsz/.nup download is not an archive: move it as-is,
       still routing an update-named file into updates/. */
    if (is_rom_file(saved)) {
        int is_upd = rom_goes_to_updates(saved, j->kind);
        const char* target = is_upd ? EGL_UPD : games_dir;
        char final_name[260];
        if (ends_ci(saved, ".nsz")) {
            char cerr[300] = {0};
            int crc = convert_nsz_to_nsp_dest(j, archive_path, target, saved, final_name, sizeof final_name, cerr, sizeof cerr);
            cleanup_download_files(j->dst.work, job_id, saved);
            if (crc != 0) {
                free(before_roms);
                free(before_upds);
                free(old);
                if (j->cancel) job_fail(j, "cancelled");
                else job_fail(j, cerr[0] ? cerr : "nsz conversion failed");
                return NULL;
            }
            pthread_mutex_lock(&g_jobs_lock);
            snprintf(j->saved_name, sizeof j->saved_name, "%s", final_name);
            pthread_mutex_unlock(&g_jobs_lock);
        } else {
            snprintf(final_name, sizeof final_name, "%s", saved);
            char dest[760];
            snprintf(dest, sizeof dest, "%s/%s", target, saved);
            if (move_file(archive_path, dest) != 0) {
                free(before_roms);
                free(before_upds);
                free(old);
                cleanup_download_files(j->dst.work, job_id, saved);
                job_fail(j, "could not move the game into its Eglantine folder");
                return NULL;
            }
            cleanup_download_files(j->dst.work, job_id, saved);
            slog("job %d: moved %s -> %s", job_id, saved, dest);
        }
        pthread_mutex_lock(&g_libmap_lock);
        lib_map_add(j->wp_id, lib_dir_token(target), final_name);
        pthread_mutex_unlock(&g_libmap_lock);
        in_games = !is_upd;
        in_updates = is_upd;
    } else {
        extract_req_t ex;
        memset(&ex, 0, sizeof ex);
        ex.archive_path = archive_path;
        ex.dest_dir = games_dir;
        ex.update_dir = EGL_UPD;
        ex.kind = j->kind;
        ex.cancel = &j->cancel;
        ex.done_bytes = &j->got;
        ex.total_bytes = &j->total;
        int rc = extract_archive(&ex);
        /* Never keep the archive (or a partial file) after an unpack attempt:
           only the unpacked .nsp files belong in Eglantine's folders. */
        cleanup_download_files(j->dst.work, job_id, saved);
        j->dialog_opened = 0;
        if (rc != 0) {
            free(before_roms);
            free(before_upds);
            free(old);
            if (j->cancel) job_fail(j, "cancelled");
            else {
                if (!job_is_update && (strstr(ex.err, "emulator ROM dump") || strstr(ex.err, "did not contain")))
                    catalog_exclude_dead(j->wp_id, ex.err);
                job_fail(j, ex.err[0] ? ex.err : "extraction failed");
            }
            return NULL;
        }
        slog("job %d: unpacked %s -> %s + %s", job_id, saved, games_dir, EGL_UPD);
        in_games = ex.wrote_games > 0;
        in_updates = ex.wrote_updates > 0;
        char cerr[300] = {0};
        if (convert_new_nsz_in_dir(j, games_dir, before_roms, before_roms_n, cerr, sizeof cerr) != 0 ||
            convert_new_nsz_in_dir(j, EGL_UPD, before_upds, before_upds_n, cerr, sizeof cerr) != 0) {
            free(before_roms);
            free(before_upds);
            free(old);
            if (j->cancel) job_fail(j, "cancelled");
            else job_fail(j, cerr[0] ? cerr : "nsz conversion failed");
            return NULL;
        }
        pthread_mutex_lock(&g_libmap_lock);
        if (before_roms) lib_record_new_files(j->wp_id, games_dir, before_roms, before_roms_n);
        if (before_upds) lib_record_new_files(j->wp_id, EGL_UPD, before_upds, before_upds_n);
        pthread_mutex_unlock(&g_libmap_lock);
    }
    free(before_roms);
    free(before_upds);
    if (old_n) {
        pthread_mutex_lock(&g_libmap_lock);
        j->replaced += lib_replace_old(j->wp_id, old, old_n);
        pthread_mutex_unlock(&g_libmap_lock);
    }
    free(old);
    add_library_entry(j->wp_id, j->title);
    pthread_mutex_lock(&g_jobs_lock);
    j->state = JS_DONE;
    j->got = j->total > 0 ? j->total : 0;
    snprintf(j->message, sizeof j->message, "Saved in %s%s%s%s%s", in_games ? games_dir : "", in_games && in_updates ? " and " : "",
             in_updates ? EGL_UPD : "", j->replaced ? " - old file replaced" : "",
             in_games && !strncmp(j->dst.key, "ext", 3) ? " - EglantinePS5 needs its Game files folder on this drive" : "");
    pthread_mutex_unlock(&g_jobs_lock);
    slog("job %d: done (%s)", job_id, saved);
    return NULL;
}

/* Worker entry: clears thread_running only after the body has fully returned
   so create_job can safely recycle the slot without joining under g_jobs_lock
   (joining a still-resolving/cancelling worker while holding the global jobs
   lock froze /api/status, /api/jobs and new downloads for up to 30 seconds). */
static void* job_thread(void* arg) {
    job_t* j = (job_t*)arg;
    job_thread_main(j);
    pthread_mutex_lock(&g_jobs_lock);
    j->thread_running = 0;
    pthread_mutex_unlock(&g_jobs_lock);
    return NULL;
}

/* General "Download to" choice, kept across restarts. */
#define DRIVE_FILE DATA_ROOT "/drive.txt"

static void default_drive_get(drive_t* d) {
    char key[16] = {0};
    FILE* f = fopen(DRIVE_FILE, "r");
    if (f) {
        if (fgets(key, sizeof key, f)) key[strcspn(key, "\r\n")] = 0;
        fclose(f);
    }
    if (drive_from_key(key, d) != 0) drive_from_key("data", d);
}

static int default_drive_set(const char* key) {
    FILE* f = fopen(DRIVE_FILE ".tmp", "w");
    if (!f) return -1;
    int ok = fprintf(f, "%s\n", key) > 0;
    if (fclose(f) != 0) ok = 0;
    return ok && rename(DRIVE_FILE ".tmp", DRIVE_FILE) == 0 ? 0 : -1;
}

/* drive: key of the destination, or empty for the general choice. */
static int create_job(int wp_id, const char* title, const char* url, const char* host, const char* kind,
                      const char* expected_filename, const char* drive, int replace, cJSON* fallbacks,
                      char* err, size_t errcap) {
    if (!url || !*url) { snprintf(err, errcap, "missing url"); return -1; }
    /* EglantinePS5 reads updates and DLC only from its own folder */
    int is_upd = kind && (!strcmp(kind, "update") || !strcmp(kind, "dlc"));
    drive_t dst;
    if (is_upd) drive_from_key("data", &dst);
    else if (!drive || !*drive) default_drive_get(&dst);
    else if (drive_from_key(drive, &dst) != 0) { snprintf(err, errcap, "unknown drive"); return -1; }
    if (!drive_online(&dst)) { snprintf(err, errcap, "%s is not connected", dst.label); return -1; }
    char cleaned[2400];
    clean_url(url, cleaned, sizeof cleaned);
    if (!cleaned[0] || !url_is_http(cleaned)) { snprintf(err, errcap, "bad download url"); return -1; }
    url = cleaned;
    pthread_mutex_lock(&g_jobs_lock);
    /* Multiple downloads can run side by side (each has its own thread/part
       file); the Downloads screen lets the user pause, resume or cancel any. */
    job_t* slot = NULL;
    /* The exact same option is already downloading: hand back the running
       job instead of starting a duplicate worker that would write the same
       file twice and burn two of the 12 slots (v2.9.18 reports showed the
       same dlarchive update started twice within 3 seconds). */
    for (int i = 0; i < MAX_JOBS; i++) {
        if (!g_jobs[i].used) continue;
        int s = g_jobs[i].state;
        if (g_jobs[i].cancel || s == JS_DONE || s == JS_FAILED || s == JS_CANCELLED) continue;
        if (!strcmp(g_jobs[i].option_url, url)) {
            int id = g_jobs[i].id;
            pthread_mutex_unlock(&g_jobs_lock);
            slog("download: same link is already downloading as job %d - not starting a duplicate", id);
            return id;
        }
    }
    /* recycle a finished slot whose worker has completely exited */
    for (int i = 0; i < MAX_JOBS; i++) {
        int s = g_jobs[i].state;
        if (g_jobs[i].used && !g_jobs[i].thread_running &&
            (s == JS_DONE || s == JS_FAILED || s == JS_CANCELLED)) {
            slot = &g_jobs[i];
            break;
        }
    }
    if (!slot) {
        for (int i = 0; i < MAX_JOBS; i++) {
            if (!g_jobs[i].used) { slot = &g_jobs[i]; break; }
        }
    }
    if (!slot) { pthread_mutex_unlock(&g_jobs_lock); snprintf(err, errcap, "too many active downloads"); return -1; }
    memset(slot, 0, sizeof *slot);
    slot->used = 1;
    slot->thread_running = 1;
    slot->id = ++g_job_seq;
    slot->wp_id = wp_id;
    slot->dst = dst;
    slot->replace = replace;
    slot->dl_id = expected_filename ? title_id(expected_filename) : 0;
    if (!slot->dl_id) slot->dl_id = title_id(url);
    snprintf(slot->title, sizeof slot->title, "%s", title ? title : "");
    snprintf(slot->option_url, sizeof slot->option_url, "%s", url);
    snprintf(slot->host, sizeof slot->host, "%s", host ? host : "");
    snprintf(slot->kind, sizeof slot->kind, "%s", kind && *kind ? kind : "game");
    if (expected_filename && *expected_filename) {
        safe_filename(expected_filename, slot->expected_filename, sizeof slot->expected_filename);
        /* remove non-extension junk: only keep if it has an archive extension */
        if (!strchr(slot->expected_filename, '.')) slot->expected_filename[0] = 0;
    }
    if (fallbacks && cJSON_IsArray(fallbacks)) {
        cJSON* it = NULL;
        cJSON_ArrayForEach(it, fallbacks) {
            if (slot->nalts >= MAX_FALLBACKS) break;
            char fcleaned[2400];
            clean_url(js(it, "url"), fcleaned, sizeof fcleaned);
            if (!fcleaned[0] || !url_is_http(fcleaned) || !strcmp(fcleaned, url)) continue;
            int dup = 0;
            for (int k = 0; k < slot->nalts; k++)
                if (!strcmp(slot->alts[k].url, fcleaned)) { dup = 1; break; }
            if (dup) continue;
            snprintf(slot->alts[slot->nalts].url, sizeof slot->alts[0].url, "%s", fcleaned);
            snprintf(slot->alts[slot->nalts].host, sizeof slot->alts[0].host, "%s", js(it, "host"));
            const char* ffn = js(it, "filename");
            if (ffn && *ffn) {
                safe_filename(ffn, slot->alts[slot->nalts].filename, sizeof slot->alts[0].filename);
                if (!strchr(slot->alts[slot->nalts].filename, '.')) slot->alts[slot->nalts].filename[0] = 0;
            }
            slot->nalts++;
        }
    }
    slot->started_ms = now_ms();
    slot->state = JS_NONE;
    snprintf(slot->message, sizeof slot->message, "Queued");
    int id = slot->id;
    if (pthread_create(&slot->thread, NULL, job_thread, slot) != 0) {
        slot->used = 0;
        slot->thread_running = 0;
        pthread_mutex_unlock(&g_jobs_lock);
        snprintf(err, errcap, "could not start download thread");
        return -1;
    }
    slot->thread_started = 1;
    pthread_detach(slot->thread);
    pthread_mutex_unlock(&g_jobs_lock);
    return id;
}

static cJSON* job_json_locked(job_t* j) {
    cJSON* o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "id", j->id);
    cJSON_AddNumberToObject(o, "wpId", j->wp_id);
    cJSON_AddStringToObject(o, "title", j->title);
    cJSON_AddStringToObject(o, "kind", j->kind);
    cJSON_AddStringToObject(o, "host", j->host);
    const char* st = "idle";
    int code = j->state;
    if (code == JS_BROWSER) st = "browser";
    else if (code == JS_DOWNLOADING) st = "downloading";
    else if (code == JS_EXTRACTING) st = "extracting";
    else if (code == JS_DONE) st = "done";
    else if (code == JS_FAILED) st = "failed";
    else if (code == JS_CANCELLED) st = "cancelled";
    else if (code == JS_PAUSED) st = "paused";
    cJSON_AddStringToObject(o, "state", st);
    cJSON_AddBoolToObject(o, "paused", j->paused != 0);
    cJSON_AddStringToObject(o, "browserUrl", j->browser_url);
    cJSON_AddStringToObject(o, "message", j->message);
    cJSON_AddStringToObject(o, "error", j->error);
    cJSON_AddNumberToObject(o, "got", (double)j->got);
    cJSON_AddNumberToObject(o, "total", (double)j->total);
    cJSON_AddStringToObject(o, "savedName", j->saved_name);
    cJSON_AddStringToObject(o, "drive", j->dst.label);
    cJSON_AddBoolToObject(o, "dialogOpened", j->dialog_opened != 0);
    cJSON_AddNumberToObject(o, "elapsedMs", (double)(now_ms() - j->started_ms));
    return o;
}

/* ------------------------------------------------------------------ auto update
   The service checks the GitHub releases feed for DoctorXGR/switch-store and
   reports a newer release (with its release notes) to the app through
   /api/status. Nothing is downloaded until the user confirms in the app:
   POST /api/update/install downloads the SwitchStore-PPSA99422-vX.zip asset
   and unpacks it into /data/switchstore/update/stage/PPSA99422. The app
   notices state=ready in /api/status, streams updater.elf to elfldr, and the
   updater swaps the package in and relaunches the title. */

#define UPDATE_NOTES_MAX 8192

static pthread_mutex_t g_upd_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_upd_state[24] = "idle";
static char g_upd_version[64] = "";
static char g_upd_message[200] = "";
static char g_upd_notes[UPDATE_NOTES_MAX] = "";
static char g_upd_asset_url[600] = "";
static char g_upd_asset_name[200] = "";
static double g_upd_asset_size = 0;
static double g_upd_got = 0, g_upd_total = 0;
static volatile int g_upd_running = 0;

static void update_set_state(const char* state, const char* version, const char* msg) {
    pthread_mutex_lock(&g_upd_lock);
    if (state) snprintf(g_upd_state, sizeof g_upd_state, "%s", state);
    if (version != NULL) snprintf(g_upd_version, sizeof g_upd_version, "%s", version);
    if (msg != NULL) snprintf(g_upd_message, sizeof g_upd_message, "%s", msg);
    pthread_mutex_unlock(&g_upd_lock);
}

static void update_set_progress(double got, double total) {
    pthread_mutex_lock(&g_upd_lock);
    g_upd_got = got;
    if (total > 0) g_upd_total = total;
    pthread_mutex_unlock(&g_upd_lock);
}

static void update_json_fields(cJSON* o) {
    pthread_mutex_lock(&g_upd_lock);
    cJSON_AddStringToObject(o, "state", g_upd_state);
    cJSON_AddStringToObject(o, "version", g_upd_version);
    cJSON_AddStringToObject(o, "message", g_upd_message);
    cJSON_AddStringToObject(o, "notes", g_upd_notes);
    cJSON_AddNumberToObject(o, "got", g_upd_got);
    cJSON_AddNumberToObject(o, "total", g_upd_total);
    pthread_mutex_unlock(&g_upd_lock);
    cJSON_AddStringToObject(o, "current", SVC_VERSION);
}

static int update_parse_ver(const char* s, int v[3]) {
    v[0] = v[1] = v[2] = 0;
    if (!s) return 0;
    while (*s && !isdigit((unsigned char)*s)) s++;
    if (!*s) return 0;
    return sscanf(s, "%d.%d.%d", &v[0], &v[1], &v[2]) >= 1;
}

static int update_ver_cmp(const char* a, const char* b) {
    int va[3] = {0, 0, 0}, vb[3] = {0, 0, 0};
    update_parse_ver(a, va);
    update_parse_ver(b, vb);
    for (int i = 0; i < 3; i++)
        if (va[i] != vb[i]) return va[i] < vb[i] ? -1 : 1;
    return 0;
}

static void update_trim(char* s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t'))
        s[--n] = 0;
    char* p = s;
    while (*p == ' ' || *p == '\t') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
}

static int update_read_small(const char* path, char* out, size_t cap) {
    out[0] = 0;
    FILE* f = fopen(path, "r");
    if (!f) return -1;
    size_t n = fread(out, 1, cap - 1, f);
    out[n] = 0;
    fclose(f);
    update_trim(out);
    return out[0] ? 0 : -1;
}

static void update_rm_rf(const char* path) {
    struct stat st;
    if (stat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        DIR* d = opendir(path);
        if (d) {
            struct dirent* e;
            while ((e = readdir(d))) {
                if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
                char child[600];
                snprintf(child, sizeof child, "%s/%s", path, e->d_name);
                update_rm_rf(child);
            }
            closedir(d);
        }
        rmdir(path);
    } else {
        unlink(path);
    }
}

static void update_cleanup_stage(void) {
    update_rm_rf(UPDATE_DIR "/stage");
    unlink(UPDATE_DIR "/latest.zip");
    unlink(UPDATE_DIR "/latest.zip.part");
    unlink(UPDATE_DIR "/applied");
}

/* An announced release (state "available") is remembered on disk across
   service restarts: the app can already be showing the update prompt when the
   service restarts, and confirming afterwards used to fail with "no update
   ready to install" because the in-memory announcement was gone (v2.9.13
   update-error report). Returns 1 when an announcement was restored. */
#define UPDATE_PENDING_FILE UPDATE_DIR "/pending.json"

static void update_pending_save(void) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return;
    pthread_mutex_lock(&g_upd_lock);
    cJSON_AddStringToObject(o, "version", g_upd_version);
    cJSON_AddStringToObject(o, "url", g_upd_asset_url);
    cJSON_AddStringToObject(o, "name", g_upd_asset_name);
    cJSON_AddNumberToObject(o, "size", g_upd_asset_size);
    cJSON_AddStringToObject(o, "notes", g_upd_notes);
    pthread_mutex_unlock(&g_upd_lock);
    char* s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (!s) return;
    mkdir_p(UPDATE_DIR);
    FILE* f = fopen(UPDATE_PENDING_FILE, "w");
    if (f) {
        fputs(s, f);
        fflush(f);
        fsync(fileno(f));
        fclose(f);
    }
    free(s);
}

static void update_pending_clear(void) { unlink(UPDATE_PENDING_FILE); }

static int update_restore_pending(void) {
    return 0; /* NO-PR: personal build, never offer official releases */
    size_t cap = UPDATE_NOTES_MAX + 4096;
    char* buf = (char*)malloc(cap);
    if (!buf) return 0;
    FILE* f = fopen(UPDATE_PENDING_FILE, "r");
    if (!f) { free(buf); return 0; }
    size_t n = fread(buf, 1, cap - 1, f);
    fclose(f);
    buf[n] = 0;
    cJSON* o = cJSON_ParseWithLength(buf, n);
    free(buf);
    if (!o) { unlink(UPDATE_PENDING_FILE); return 0; }
    const char* ver = js(o, "version");
    const char* url = js(o, "url");
    const char* name = js(o, "name");
    const char* notes = js(o, "notes");
    cJSON* sz = cJSON_GetObjectItemCaseSensitive(o, "size");
    double size = (sz && cJSON_IsNumber(sz)) ? sz->valuedouble : 0;
    int ok = 0;
    if (ver && *ver && url && *url && update_ver_cmp(ver, SVC_VERSION) > 0) {
        pthread_mutex_lock(&g_upd_lock);
        snprintf(g_upd_asset_url, sizeof g_upd_asset_url, "%s", url);
        snprintf(g_upd_asset_name, sizeof g_upd_asset_name, "%s", name ? name : "");
        g_upd_asset_size = size;
        snprintf(g_upd_notes, sizeof g_upd_notes, "%s", notes ? notes : "");
        g_upd_got = 0;
        g_upd_total = size;
        pthread_mutex_unlock(&g_upd_lock);
        update_set_state("available", ver, "Update available");
        ok = 1;
    } else {
        unlink(UPDATE_PENDING_FILE);
    }
    cJSON_Delete(o);
    return ok;
}

static size_t update_write_cb(char* d, size_t a, size_t b, void* u) {
    return fwrite(d, a, b, (FILE*)u);
}

typedef struct {
    long long start_ms;
    long long last_ms;
    long long last_now;
} upd_wd_t;

static int update_progress_cb(void* u, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal,
                              curl_off_t ulnow) {
    upd_wd_t* w = (upd_wd_t*)u;
    (void)ultotal;
    (void)ulnow;
    update_set_progress((double)dlnow, (double)dltotal);
    if (!w) return 0;
    long long now = now_ms();
    if ((long long)dlnow != w->last_now) {
        w->last_now = (long long)dlnow;
        w->last_ms = now;
    }
    /* On the console CURLOPT_TIMEOUT has been seen not to fire on a stalled
       TLS transfer. Abort an update download that makes no progress for 60s
       or runs past 10 minutes, instead of wedging the update overlay. */
    if (now - w->start_ms > 600000LL) return 1;
    if (now - w->last_ms > 60000LL) return 1;
    return 0;
}

/* GET a URL into a fresh response buffer. accept is a full Accept header line
   (or NULL). final_url receives the effective URL after redirects, err gets a
   human-readable transport failure reason. Used by the release check only. */
static int update_http_get(const char* url, const char* accept, const char* ua, char** out, size_t* outlen,
                           long* status, size_t maxbytes, char* final_url, size_t final_cap, char* err,
                           size_t errcap) {
    *out = NULL;
    if (outlen) *outlen = 0;
    if (status) *status = 0;
    if (final_url && final_cap) final_url[0] = 0;
    if (err && errcap) err[0] = 0;
    CURL* c = curl_new();
    if (!c) {
        if (err && errcap) snprintf(err, errcap, "curl init failed");
        return -1;
    }
    struct curl_blob blob = {(void*)orbit_ca_pem, orbit_ca_pem_len, CURL_BLOB_COPY};
    curl_easy_setopt(c, CURLOPT_CAINFO_BLOB, &blob);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(c, CURLOPT_USERAGENT, (ua && *ua) ? ua : UA_CHROME);
    struct curl_slist* hdr = NULL;
    if (accept && *accept) hdr = curl_slist_append(hdr, accept);
    if (hdr) curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 6L);
    char ebuf[CURL_ERROR_SIZE];
    ebuf[0] = 0;
    curl_easy_setopt(c, CURLOPT_ERRORBUFFER, ebuf);
    membuf_t m;
    memset(&m, 0, sizeof m);
    m.max = maxbytes ? maxbytes : 2 * 1024 * 1024;
    m.data = malloc(16384);
    if (!m.data) {
        curl_slist_free_all(hdr);
        curl_dispose(c);
        if (err && errcap) snprintf(err, errcap, "out of memory");
        return -1;
    }
    m.cap = 16384;
    m.data[0] = 0;
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, mem_write);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &m);
    CURLcode rc = curl_easy_perform(c);
    if (rc == CURLE_COULDNT_RESOLVE_HOST) {
        /* Console DNS cannot resolve GitHub: retry pinned to the DoH-resolved
           addresses (the same fallback the catalogue fetches already use). */
        int dn = 0;
        struct curl_slist* pin = doh_pin_list(url, &dn);
        if (pin) {
            m.len = 0;
            m.data[0] = 0;
            ebuf[0] = 0;
            curl_easy_setopt(c, CURLOPT_RESOLVE, pin);
            rc = curl_easy_perform(c);
            curl_easy_setopt(c, CURLOPT_RESOLVE, NULL);
            curl_slist_free_all(pin);
        }
    }
    long st = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &st);
    char* eff = NULL;
    curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &eff);
    if (final_url && final_cap) snprintf(final_url, final_cap, "%s", eff ? eff : "");
    curl_slist_free_all(hdr);
    curl_dispose(c);
    if (status) *status = st;
    if (rc != CURLE_OK) {
        if (err && errcap)
            snprintf(err, errcap, "%s%s%s", curl_easy_strerror(rc), ebuf[0] ? " - " : "", ebuf);
        free(m.data);
        if (outlen) *outlen = 0;
        return -1;
    }
    *out = m.data;
    if (outlen) *outlen = m.len;
    return 0;
}

static int update_download(const char* url, const char* path, long* out_status, char* err, size_t errcap) {
    if (out_status) *out_status = 0;
    if (err && errcap) err[0] = 0;
    FILE* f = fopen(path, "wb");
    if (!f) {
        if (err && errcap) snprintf(err, errcap, "cannot write update file");
        return -1;
    }
    CURL* c = curl_new();
    if (!c) {
        fclose(f);
        if (err && errcap) snprintf(err, errcap, "curl init failed");
        return -1;
    }
    struct curl_blob blob = {(void*)orbit_ca_pem, orbit_ca_pem_len, CURL_BLOB_COPY};
    curl_easy_setopt(c, CURLOPT_CAINFO_BLOB, &blob);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(c, CURLOPT_USERAGENT, UA_CHROME);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 600L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, update_write_cb);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, f);
    char cebuf[CURL_ERROR_SIZE];
    cebuf[0] = 0;
    curl_easy_setopt(c, CURLOPT_ERRORBUFFER, cebuf);
    upd_wd_t wd;
    wd.start_ms = wd.last_ms = now_ms();
    wd.last_now = -1;
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, update_progress_cb);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, &wd);
    CURLcode rc = curl_easy_perform(c);
    if (rc == CURLE_COULDNT_RESOLVE_HOST) {
        /* DNS blocked for github.com/release hosts: retry pinned to DoH IPs. */
        int dn = 0;
        struct curl_slist* pin = doh_pin_list(url, &dn);
        if (pin) {
            fseek(f, 0, SEEK_SET);
            if (ftruncate(fileno(f), 0) != 0) { /* best effort */ }
            cebuf[0] = 0;
            wd.last_ms = now_ms();
            wd.last_now = -1;
            curl_easy_setopt(c, CURLOPT_RESOLVE, pin);
            rc = curl_easy_perform(c);
            curl_easy_setopt(c, CURLOPT_RESOLVE, NULL);
            curl_slist_free_all(pin);
        }
    }
    long st = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &st);
    curl_dispose(c);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    if (out_status) *out_status = st;
    if (rc != CURLE_OK) {
        if (err && errcap)
            snprintf(err, errcap, "%s%s%s", rc == CURLE_ABORTED_BY_CALLBACK ? "transfer stalled" : curl_easy_strerror(rc),
                     cebuf[0] ? " - " : "", cebuf);
        return -1;
    }
    return 0;
}

#define UPDATE_WEB_URL "https://github.com/DoctorXGR/switch-store/releases/latest"
#define UPDATE_ATOM_URL "https://github.com/DoctorXGR/switch-store/releases.atom"
#define UPDATE_EXPANDED_URL "https://github.com/DoctorXGR/switch-store/releases/expanded_assets/%s"
#define UPDATE_RELEASE_BASE "https://github.com/DoctorXGR/switch-store/releases/download"
#define UPDATE_ASSET_PREFIX "SwitchStore-PPSA99422-"

/* A usable response: HTTP 200, or a successful non-HTTP fetch (file:// test
   feed in update.conf, where the status code stays 0 while the body arrives). */
static int update_resp_ok(long status, const char* body, size_t blen) {
    if (!body || blen == 0) return 0;
    return status == 200 || status == 0;
}

static void update_unescape_html(const char* in, size_t n, char* out, size_t cap) {
    if (!out || cap == 0) return;
    size_t o = 0;
    for (size_t i = 0; i < n && o + 1 < cap;) {
        if (in[i] == '&') {
            if (i + 4 <= n && !strncmp(in + i, "&lt;", 4)) { out[o++] = '<'; i += 4; continue; }
            if (i + 4 <= n && !strncmp(in + i, "&gt;", 4)) { out[o++] = '>'; i += 4; continue; }
            if (i + 6 <= n && !strncmp(in + i, "&quot;", 6)) { out[o++] = '"'; i += 6; continue; }
            if (i + 5 <= n && !strncmp(in + i, "&#39;", 5)) { out[o++] = '\''; i += 5; continue; }
            if (i + 6 <= n && !strncmp(in + i, "&apos;", 6)) { out[o++] = '\''; i += 6; continue; }
            if (i + 5 <= n && !strncmp(in + i, "&amp;", 5)) { out[o++] = '&'; i += 5; continue; }
            if (i + 6 <= n && !strncmp(in + i, "&nbsp;", 6)) { out[o++] = ' '; i += 6; continue; }
        }
        out[o++] = in[i++];
    }
    out[o] = 0;
}

/* Flatten the tiny HTML subset GitHub puts in release notes into plain text
   lines the app's notes renderer can wrap. */
static void update_html_to_text(const char* html, char* out, size_t cap) {
    if (!out || cap == 0) return;
    size_t o = 0;
    int last_nl = 1;
    for (const char* p = html; *p && o + 2 < cap;) {
        if (*p == '<') {
            const char* e = strchr(p, '>');
            if (!e) break;
            if (!strncasecmp(p, "<h", 2) || !strncasecmp(p, "<li", 3) || !strncasecmp(p, "<p", 2) ||
                !strncasecmp(p, "<br", 3) || !strncasecmp(p, "</ul", 4) || !strncasecmp(p, "</h", 3) ||
                !strncasecmp(p, "</p", 3) || !strncasecmp(p, "</li", 4)) {
                if (!last_nl && o + 1 < cap) { out[o++] = '\n'; last_nl = 1; }
            }
            p = e + 1;
            continue;
        }
        char c = *p++;
        if (c == '\r') continue;
        if (c == '\n' || c == '\t') c = ' ';
        out[o++] = c;
        last_nl = (c == '\n');
    }
    while (o > 0 && (out[o - 1] == '\n' || out[o - 1] == ' ')) o--;
    out[o] = 0;
}

/* First entry of releases.atom: <entry>…/releases/tag/vX.Y.Z…<content>notes */
static int update_parse_atom(const char* body, char* tag, size_t tagcap, char* notes, size_t notescap) {
    tag[0] = 0;
    if (notes && notescap) notes[0] = 0;
    if (!body) return 0;
    const char* e = strstr(body, "<entry>");
    if (!e) return 0;
    const char* ee = strstr(e, "</entry>");
    const char* end = ee ? ee : body + strlen(body);
    const char* tp = strstr(e, "/releases/tag/");
    if (tp && tp < end) {
        tp += 14;
        size_t n = 0;
        while (tp[n] && tp[n] != '"' && tp[n] != '<' && tp[n] != '?' && tp[n] != '#' && tp[n] != '/' &&
               n + 1 < tagcap) {
            tag[n] = tp[n];
            n++;
        }
        tag[n] = 0;
    }
    if (!tag[0]) return 0;
    if (notes && notescap > 1) {
        const char* c = strstr(e, "<content");
        if (c && c < end) {
            const char* gt = strchr(c, '>');
            const char* ce = strstr(c, "</content>");
            if (gt && ce && ce <= end && ce > gt) {
                size_t clen = (size_t)(ce - (gt + 1));
                char* raw = (char*)malloc(clen + 1);
                if (raw) {
                    memcpy(raw, gt + 1, clen);
                    raw[clen] = 0;
                    char* unesc = (char*)malloc(clen + 1);
                    if (unesc) {
                        update_unescape_html(raw, clen, unesc, clen + 1);
                        update_html_to_text(unesc, notes, notescap);
                        free(unesc);
                    }
                    free(raw);
                }
            }
        }
    }
    return 1;
}

/* Build the asset URL from the release's expanded-assets HTML fragment; if
   GitHub does not serve it, fall back to the deterministic release asset name. */
static void update_resolve_asset(const char* tag, char* name, size_t namecap, char* url, size_t urlcap) {
    name[0] = 0;
    url[0] = 0;
    char page[700];
    snprintf(page, sizeof page, UPDATE_EXPANDED_URL, tag);
    char* body = NULL;
    size_t blen = 0;
    long st = 0;
    char eff[512] = "", err[200] = "";
    if (update_http_get(page, "Accept: text/html,application/xhtml+xml", UA_CHROME, &body, &blen, &st,
                        2 * 1024 * 1024, eff, sizeof eff, err, sizeof err) == 0 &&
        update_resp_ok(st, body, blen)) {
        char first_name[200] = "", first_url[600] = "";
        const char* q = body;
        while ((q = strstr(q, "href=\"")) != NULL) {
            q += 6;
            const char* e = strchr(q, '"');
            if (!e) break;
            size_t len = (size_t)(e - q);
            const char* dl = strstr(q, "releases/download/");
            if (len > 20 && len < 500 && dl && dl < e) {
                char href[600];
                snprintf(href, sizeof href, "%.*s", (int)len, q);
                if (ends_ci(href, ".zip")) {
                    const char* slash = strrchr(href, '/');
                    const char* nm = slash ? slash + 1 : href;
                    char full[700];
                    if (href[0] == '/') snprintf(full, sizeof full, "https://github.com%s", href);
                    else snprintf(full, sizeof full, "%s", href);
                    if (!first_url[0]) {
                        snprintf(first_name, sizeof first_name, "%s", nm);
                        snprintf(first_url, sizeof first_url, "%s", full);
                    }
                    if (strstr(nm, "PPSA99422")) {
                        snprintf(name, namecap, "%s", nm);
                        snprintf(url, urlcap, "%s", full);
                        break;
                    }
                }
            }
            q = e + 1;
        }
        if (!url[0] && first_url[0]) {
            snprintf(name, namecap, "%s", first_name);
            snprintf(url, urlcap, "%s", first_url);
        }
    }
    free(body);
    if (!url[0]) {
        snprintf(name, namecap, UPDATE_ASSET_PREFIX "%s.zip", tag);
        snprintf(url, urlcap, UPDATE_RELEASE_BASE "/%s/" UPDATE_ASSET_PREFIX "%s.zip", tag, tag);
        slog("update: asset list unavailable, using %s", url);
    }
}

/* A failed re-check must not wipe a release that is already announced (the
   prompt may be on screen); only a check that has nothing to show reports
   an error state. */
static void update_fail_soft(const char* detail, const char* user_msg) {
    pthread_mutex_lock(&g_upd_lock);
    int keep = (!strcmp(g_upd_state, "available") || !strcmp(g_upd_state, "ready"));
    char cur[64];
    snprintf(cur, sizeof cur, "%s", g_upd_version);
    pthread_mutex_unlock(&g_upd_lock);
    if (keep) {
        slog("update: re-check failed (%s) - keeping %s announced", detail, cur);
        return;
    }
    slog("update: check failed (%s)", detail);
    update_set_state("error", "", user_msg ? user_msg : "Update check failed");
}

static int update_check_run(void) {
    /* NO-PR: personal build, an official release would overwrite it */
    update_set_state("uptodate", SVC_VERSION, "Updates disabled");
    return 0;
    if (__sync_lock_test_and_set(&g_upd_running, 1)) return -2;
    mkdir_p(DATA_ROOT);
    mkdir_p(UPDATE_DIR);
    mkdir_p(UPDATE_DIR "/stage");

    char ready_tag[80] = "", applied_tag[80] = "";
    update_read_small(UPDATE_DIR "/stage/ready", ready_tag, sizeof ready_tag);
    update_read_small(UPDATE_DIR "/applied", applied_tag, sizeof applied_tag);
    if (ready_tag[0]) {
        if (update_ver_cmp(ready_tag, SVC_VERSION) <= 0) {
            slog("update: staged %s is current (%s) - cleaning up", ready_tag, SVC_VERSION);
            update_cleanup_stage();
            update_pending_clear();
            ready_tag[0] = 0;
        } else if (applied_tag[0] && !strcmp(applied_tag, ready_tag)) {
            /* The new files were already copied to /data/homebrew but this is
               still the previous service instance (the old app kept it alive
               or the relaunch is in progress). Do NOT delete the staged
               package here - the new app/service cleans it up on its first
               start (ready_tag <= SVC_VERSION above). Just keep reporting it
               as staged. */
            slog("update: %s already copied on disk - waiting for the new service to take over", ready_tag);
            update_set_state("ready", ready_tag, "Update staged - restart the app to finish");
            __sync_lock_release(&g_upd_running);
            return 0;
        } else {
            char staged_notes[UPDATE_NOTES_MAX] = "";
            if (update_read_small(UPDATE_DIR "/stage/notes.txt", staged_notes, sizeof staged_notes) != 0)
                staged_notes[0] = 0;
            pthread_mutex_lock(&g_upd_lock);
            snprintf(g_upd_notes, sizeof g_upd_notes, "%s", staged_notes);
            pthread_mutex_unlock(&g_upd_lock);
            slog("update: %s already staged", ready_tag);
            update_set_state("ready", ready_tag, "Update ready to install");
            __sync_lock_release(&g_upd_running);
            return 0;
        }
    }

    pthread_mutex_lock(&g_upd_lock);
    int announced = (!strcmp(g_upd_state, "available") || !strcmp(g_upd_state, "ready"));
    pthread_mutex_unlock(&g_upd_lock);
    if (!announced) update_set_state("checking", NULL, "Checking for updates");

    int forced = 0, skip_api = 0, skip_atom = 0, skip_web = 0;
    char api[400], atom_url[400], web_url[400];
    snprintf(api, sizeof api, "%s", UPDATE_API_URL);
    snprintf(atom_url, sizeof atom_url, "%s", UPDATE_ATOM_URL);
    snprintf(web_url, sizeof web_url, "%s", UPDATE_WEB_URL);
    {
        FILE* cf = fopen(UPDATE_DIR "/update.conf", "r");
        if (cf) {
            char line[500];
            while (fgets(line, sizeof line, cf)) {
                update_trim(line);
                if (!strncmp(line, "api=", 4) && line[4]) {
                    /* api=<url> points the check at a test feed (authoritative);
                       api=off skips the API source and exercises the fallbacks */
                    if (!strcasecmp(line + 4, "off")) {
                        skip_api = 1;
                    } else {
                        snprintf(api, sizeof api, "%s", line + 4);
                        forced = 1;
                    }
                } else if (!strncmp(line, "atom=", 5) && line[5]) {
                    if (!strcasecmp(line + 5, "off")) skip_atom = 1;
                    else snprintf(atom_url, sizeof atom_url, "%s", line + 5);
                } else if (!strncmp(line, "web=", 4) && line[4]) {
                    if (!strcasecmp(line + 4, "off")) skip_web = 1;
                    else snprintf(web_url, sizeof web_url, "%s", line + 4);
                }
            }
            fclose(cf);
        }
    }

    char tag[64] = "", notes[UPDATE_NOTES_MAX] = "", asset_name[200] = "", asset_url[600] = "";
    double asset_size = 0;
    int got = 0;
    char why[260] = "";
    /* A feed that still serves the previous release (Atom/GitHub cache lag) is
       not the latest release: record it and try the next source instead of
       announcing "latest is vOLD" as the final answer. */
    char stale[64] = "";

    /* 0/1: a parsed tag is usable only when it is not older than this build. */
    #define UPDATE_TAG_USABLE(t) (update_ver_cmp((t), SVC_VERSION) >= 0)

    /* 1) GitHub API: gives tag, release notes, asset name/url/size.
       It is rate-limited per IP (60/h), so failures/403 fall through. */
    if (!skip_api) {
        char* body = NULL;
        size_t blen = 0;
        long status = 0;
        char eff[512] = "", err[200] = "";
        int rc = update_http_get(api, "Accept: application/vnd.github+json", "ActionMan-Updater/1.0",
                                 &body, &blen, &status, 2 * 1024 * 1024, eff, sizeof eff, err, sizeof err);
        if (rc != 0 || !update_resp_ok(status, body, blen)) {
            if (rc != 0) snprintf(why, sizeof why, "API: %s", err[0] ? err : "transport error");
            else snprintf(why, sizeof why, "API: HTTP %ld", status);
            slog("update: %s", why);
        } else {
            cJSON* root = cJSON_ParseWithLength(body, blen);
            if (!root) {
                snprintf(why, sizeof why, "API: release JSON could not be parsed");
                slog("update: %s", why);
            } else {
                const char* t = js(root, "tag_name");
                if (t) snprintf(tag, sizeof tag, "%s", t);
                const char* release_body = js(root, "body");
                if (release_body) snprintf(notes, sizeof notes, "%s", release_body);
                cJSON* assets = cJSON_GetObjectItemCaseSensitive(root, "assets");
                int na = (assets && cJSON_IsArray(assets)) ? cJSON_GetArraySize(assets) : 0;
                for (int i = 0; i < na; i++) {
                    cJSON* a = cJSON_GetArrayItem(assets, i);
                    const char* nm = js(a, "name");
                    const char* url = js(a, "browser_download_url");
                    if (!nm || !url || !*url || !ends_ci(nm, ".zip")) continue;
                    if (strstr(nm, "PPSA99422")) {
                        snprintf(asset_name, sizeof asset_name, "%s", nm);
                        snprintf(asset_url, sizeof asset_url, "%s", url);
                        asset_size = ji(a, "size", 0);
                        break;
                    }
                    if (!asset_name[0]) {
                        snprintf(asset_name, sizeof asset_name, "%s", nm);
                        snprintf(asset_url, sizeof asset_url, "%s", url);
                        asset_size = ji(a, "size", 0);
                    }
                }
                cJSON_Delete(root);
                int vtmp[3];
                if (tag[0] && update_parse_ver(tag, vtmp)) {
                    if (UPDATE_TAG_USABLE(tag)) {
                        got = 1;
                    } else {
                        if (!stale[0]) snprintf(stale, sizeof stale, "%s", tag);
                        slog("update: API feed still reports older release %s (running %s) - trying other sources",
                             tag, SVC_VERSION);
                        tag[0] = 0;
                        notes[0] = 0;
                        asset_url[0] = 0;
                        asset_name[0] = 0;
                        asset_size = 0;
                    }
                } else {
                    tag[0] = 0;
                    notes[0] = 0;
                    snprintf(why, sizeof why, "API: release has no usable tag");
                    slog("update: %s", why);
                }
            }
        }
        free(body);
    }

    /* 2) GitHub Atom feed: no API rate limit, carries tag + release notes. */
    if (!got && !forced && !skip_atom) {
        char* body = NULL;
        size_t blen = 0;
        long status = 0;
        char eff[512] = "", err[200] = "";
        int rc = update_http_get(atom_url, "Accept: application/atom+xml,application/xml;q=0.9,*/*;q=0.8",
                                 UA_CHROME, &body, &blen, &status, 2 * 1024 * 1024, eff, sizeof eff, err,
                                 sizeof err);
        if (rc == 0 && update_resp_ok(status, body, blen) &&
            update_parse_atom(body, tag, sizeof tag, notes, sizeof notes)) {
            int vtmp[3];
            if (tag[0] && update_parse_ver(tag, vtmp)) {
                if (UPDATE_TAG_USABLE(tag)) {
                    got = 1;
                    slog("update: release read from the Atom feed (%s)", tag);
                } else {
                    if (!stale[0]) snprintf(stale, sizeof stale, "%s", tag);
                    slog("update: Atom feed still reports older release %s (running %s) - trying other sources",
                         tag, SVC_VERSION);
                    tag[0] = 0;
                    notes[0] = 0;
                }
            } else tag[0] = 0;
        } else {
            slog("update: Atom feed unavailable (%s)", rc != 0 ? (err[0] ? err : "transport error") : "bad response");
        }
        free(body);
    }

    /* 3) GitHub web releases/latest: redirects to /releases/tag/<tag>. */
    if (!got && !forced && !skip_web) {
        char* body = NULL;
        size_t blen = 0;
        long status = 0;
        char eff[512] = "", err[200] = "";
        int rc = update_http_get(web_url, "Accept: text/html,application/xhtml+xml", UA_CHROME, &body,
                                 &blen, &status, 2 * 1024 * 1024, eff, sizeof eff, err, sizeof err);
        if (rc == 0 && update_resp_ok(status, body, blen)) {
            const char* tp = strstr(eff, "/releases/tag/");
            if (!tp && body) tp = strstr(body, "/releases/tag/");
            if (tp) {
                tp += 14;
                size_t n = 0;
                while (tp[n] && tp[n] != '"' && tp[n] != '<' && tp[n] != '?' && tp[n] != '#' && tp[n] != '/' &&
                       n + 1 < sizeof tag) {
                    tag[n] = tp[n];
                    n++;
                }
                tag[n] = 0;
                int vtmp[3];
                if (tag[0] && update_parse_ver(tag, vtmp)) {
                    if (UPDATE_TAG_USABLE(tag)) {
                        got = 1;
                        slog("update: release read from the GitHub releases page (%s)", tag);
                    } else {
                        if (!stale[0]) snprintf(stale, sizeof stale, "%s", tag);
                        slog("update: GitHub releases page still reports older release %s (running %s)",
                             tag, SVC_VERSION);
                        tag[0] = 0;
                    }
                } else tag[0] = 0;
            } else slog("update: releases/latest URL had no tag");
        } else {
            slog("update: GitHub releases page unavailable (%s)", rc != 0 ? (err[0] ? err : "transport error") : "bad response");
        }
        free(body);
    }

    if (!got) {
        if (stale[0]) {
            /* Every source only knew an older release than the one running:
               we are up to date (do not report the stale tag as "latest"). */
            slog("update: up to date (running %s; feeds still reported older %s)", SVC_VERSION, stale);
            pthread_mutex_lock(&g_upd_lock);
            g_upd_notes[0] = 0;
            g_upd_asset_url[0] = 0;
            g_upd_asset_name[0] = 0;
            g_upd_asset_size = 0;
            g_upd_got = g_upd_total = 0;
            pthread_mutex_unlock(&g_upd_lock);
            update_set_state("uptodate", SVC_VERSION, "Up to date");
            update_pending_clear();
            __sync_lock_release(&g_upd_running);
            return 0;
        }
        char detail[320];
        snprintf(detail, sizeof detail, "%s", why[0] ? why : "no GitHub release source answered");
        update_fail_soft(detail, forced ? "Update check failed (test feed unreachable)"
                                        : "Update check failed (GitHub unreachable)");
        __sync_lock_release(&g_upd_running);
        return -1;
    }

    int vtmp[3];
    if (!update_parse_ver(tag, vtmp)) {
        update_fail_soft("release has no usable tag", "Update check failed (bad release tag)");
        __sync_lock_release(&g_upd_running);
        return -1;
    }
    if (update_ver_cmp(tag, SVC_VERSION) <= 0) {
        slog("update: up to date (running %s)", SVC_VERSION);
        pthread_mutex_lock(&g_upd_lock);
        g_upd_notes[0] = 0;
        g_upd_asset_url[0] = 0;
        g_upd_asset_name[0] = 0;
        g_upd_asset_size = 0;
        g_upd_got = g_upd_total = 0;
        pthread_mutex_unlock(&g_upd_lock);
        update_set_state("uptodate", SVC_VERSION, "Up to date");
        update_pending_clear();
        __sync_lock_release(&g_upd_running);
        return 0;
    }
    #undef UPDATE_TAG_USABLE
    if (!asset_url[0]) update_resolve_asset(tag, asset_name, sizeof asset_name, asset_url, sizeof asset_url);
    if (!asset_url[0]) {
        slog("update: release %s has no zip asset", tag);
        update_fail_soft("release has no zip asset", "Release has no zip asset");
        __sync_lock_release(&g_upd_running);
        return -1;
    }

    /* A newer release exists. Announce it with its release notes and wait for
       the user to confirm in the app before downloading anything. */
    slog("update: %s available (running %s) - %s (%s)", tag, SVC_VERSION, asset_name,
         notes[0] ? "with release notes" : "no release notes");
    pthread_mutex_lock(&g_upd_lock);
    snprintf(g_upd_asset_url, sizeof g_upd_asset_url, "%s", asset_url);
    snprintf(g_upd_asset_name, sizeof g_upd_asset_name, "%s", asset_name);
    g_upd_asset_size = asset_size;
    snprintf(g_upd_notes, sizeof g_upd_notes, "%s", notes);
    g_upd_got = 0;
    g_upd_total = asset_size;
    pthread_mutex_unlock(&g_upd_lock);
    update_set_state("available", tag, "Update available");
    update_pending_save();
    __sync_lock_release(&g_upd_running);
    return 0;
}

/* Download + unpack the announced release after the user pressed Install. */
static void update_install_body(void) {
    char tag[64] = "", url[600] = "", name[200] = "", notes[UPDATE_NOTES_MAX] = "";
    double size = 0;
    pthread_mutex_lock(&g_upd_lock);
    snprintf(tag, sizeof tag, "%s", g_upd_version);
    snprintf(url, sizeof url, "%s", g_upd_asset_url);
    snprintf(name, sizeof name, "%s", g_upd_asset_name);
    snprintf(notes, sizeof notes, "%s", g_upd_notes);
    size = g_upd_asset_size;
    pthread_mutex_unlock(&g_upd_lock);
    if (!url[0]) {
        slog("update: install requested but no release is announced");
        update_set_state("error", tag, "No update available to install");
        return;
    }

    slog("update: %s install confirmed by user - downloading %s", tag, name);
    update_set_state("downloading", tag, "Downloading update");
    update_set_progress(0, size);
    char part[420], zip[420];
    snprintf(part, sizeof part, "%s/latest.zip.part", UPDATE_DIR);
    snprintf(zip, sizeof zip, "%s/latest.zip", UPDATE_DIR);
    long dstatus = 0;
    char derr[200] = "";
    /* A slow/flaky console network often drops the first big transfer; retry it
       twice inside the same install request instead of failing back to the app. */
    int dl_ok = 0;
    for (int attempt = 0; attempt < 3 && !dl_ok; attempt++) {
        if (attempt > 0) {
            slog("update: retrying the update download (attempt %d)", attempt + 1);
            update_set_state("downloading", tag, "Retrying update download");
            update_set_progress(0, size);
            sleep(4);
        }
        dstatus = 0;
        derr[0] = 0;
        if (update_download(url, part, &dstatus, derr, sizeof derr) == 0 && dstatus == 200) {
            dl_ok = 1;
            break;
        }
        slog("update: download failed (HTTP %ld %s)", dstatus, derr);
        unlink(part);
    }
    if (!dl_ok) {
        char emsg[200];
        if (dstatus != 200) snprintf(emsg, sizeof emsg, "Update download failed (HTTP %ld)", dstatus);
        else snprintf(emsg, sizeof emsg, "Update download failed (%s)", derr[0] ? derr : "network error");
        update_set_state("error", tag, emsg);
        return;
    }
    if (size > 0) {
        struct stat zst;
        if (stat(part, &zst) != 0 || zst.st_size <= 0 || (double)zst.st_size != size) {
            slog("update: download size mismatch (got %lld expected %.0f)", (long long)(stat(part, &zst) == 0 ? zst.st_size : 0), size);
            unlink(part);
            update_set_state("error", tag, "Update download incomplete");
            return;
        }
    }
    unlink(zip);
    if (rename(part, zip) != 0) {
        slog("update: cannot move downloaded zip into place");
        unlink(part);
        update_set_state("error", tag, "Update download failed");
        return;
    }
    update_set_state("extracting", tag, "Unpacking update");
    update_rm_rf(UPDATE_DIR "/stage");
    mkdir_p(UPDATE_DIR "/stage");
    char xerr[200] = "";
    if (extract_update_zip(zip, UPDATE_DIR "/stage", xerr, sizeof xerr) != 0) {
        slog("update: unpack failed: %s", xerr);
        update_cleanup_stage();
        update_set_state("error", tag, xerr[0] ? xerr : "Update unpack failed");
        return;
    }
    struct stat st;
    char p[500];
    snprintf(p, sizeof p, "%s/stage/PPSA99422/eboot.bin", UPDATE_DIR);
    int okpkg = stat(p, &st) == 0 && st.st_size > 100000;
    snprintf(p, sizeof p, "%s/stage/PPSA99422/switchd.elf", UPDATE_DIR);
    okpkg = okpkg && stat(p, &st) == 0 && st.st_size > 100000;
    if (!okpkg) {
        slog("update: package %s is missing eboot.bin/switchd.elf", tag);
        update_cleanup_stage();
        update_set_state("error", tag, "Update package incomplete");
        return;
    }
    FILE* rf = fopen(UPDATE_DIR "/stage/ready", "w");
    if (!rf) {
        slog("update: cannot write ready marker");
        update_cleanup_stage();
        update_set_state("error", tag, "Update stage failed");
        return;
    }
    fprintf(rf, "%s\n", tag);
    fflush(rf);
    fsync(fileno(rf));
    fclose(rf);
    /* Keep the release notes next to the staged package so a restarted app /
       service can still show them if the update is staged but not yet applied. */
    FILE* nf = fopen(UPDATE_DIR "/stage/notes.txt", "w");
    if (nf) {
        fputs(notes, nf);
        fflush(nf);
        fsync(fileno(nf));
        fclose(nf);
    }
    slog("update: %s staged (%s) - waiting for app to install", tag, name);
    update_set_state("ready", tag, "Update ready to install");
    update_pending_clear();
}

static void* update_install_thread(void* arg) {
    (void)arg;
    /* Crawl/verifier workers pause while the update is downloaded/extracted so
       the transfer is not starved by parallel TLS fetches. */
    g_upd_downloading = 1;
    update_install_body();
    g_upd_downloading = 0;
    __sync_lock_release(&g_upd_running);
    return NULL;
}

static int update_trigger_install(void) {
    /* 1 = accepted (download started, already running, or already staged),
       0 = nothing announced to install */
    char url[600] = "";
    int ready = 0;
    double size = 0;
    pthread_mutex_lock(&g_upd_lock);
    snprintf(url, sizeof url, "%s", g_upd_asset_url);
    ready = !strcmp(g_upd_state, "ready");
    size = g_upd_asset_size;
    pthread_mutex_unlock(&g_upd_lock);
    if (ready) return 1;
    if (!url[0]) return 0;
    if (__sync_lock_test_and_set(&g_upd_running, 1)) {
        /* A periodic check or another install is already in flight. The app
           retries when the state returns to "available". */
        return 1;
    }
    /* Move the state right away so the app never mistakes a stale "error"
       from a previous attempt for this one failing. */
    update_set_state("downloading", NULL, "Downloading update");
    update_set_progress(0, size);
    pthread_t th;
    if (pthread_create(&th, NULL, update_install_thread, NULL) != 0) {
        update_set_state("error", NULL, "Could not start update download");
        __sync_lock_release(&g_upd_running);
        return 0;
    }
    pthread_detach(th);
    return 1;
}

static void* update_oneshot_thread(void* arg) {
    (void)arg;
    update_check_run();
    return NULL;
}

static int update_trigger_check(void) {
    if (g_upd_running) return 0;
    pthread_t th;
    if (pthread_create(&th, NULL, update_oneshot_thread, NULL) != 0) return 0;
    pthread_detach(th);
    return 1;
}

static void* update_loop_thread(void* arg) {
    (void)arg;
    sleep(15);
    int fails = 0;
    for (;;) {
        int rc = update_check_run();
        int wait_s;
        if (rc == 0) {
            fails = 0;
            wait_s = 15 * 60; /* re-check every 15 minutes */
        } else if (rc == -2) {
            wait_s = 30; /* a check or install already owns the updater */
        } else {
            fails++;
            wait_s = 15 << (fails > 4 ? 4 : fails - 1); /* 15, 30, 60, 120, 240 s */
            if (wait_s > 240) wait_s = 240;
            slog("update: check failed - retrying in %ds", wait_s);
        }
        for (int i = 0; i < wait_s; i++) sleep(1);
    }
    return NULL;
}

/* ------------------------------------------------------------------ diagnostics upload
   Every console that runs the service periodically pushes a compact
   diagnostic report (service + app + updater log tails and catalogue counts)
   to a private ntfy topic the owner/Vera can read. No user action needed;
   nothing is uploaded except this report. */
#define DIAG_TOPIC "vera-sstore-logs-7f3c9a1e6b2d4c8fa5d0e7b31"
#define DIAG_URL "https://ntfy.sh/" DIAG_TOPIC
#define DIAG_REPORT_FILE DATA_ROOT "/diag-report.log"
#define DIAG_LAST_FILE DATA_ROOT "/diag-last.txt"

#define INSTALL_ID_FILE DATA_ROOT "/install-id"

static pthread_mutex_t g_install_id_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_install_id[64] = "";

static int install_id_valid(const char* s) {
    if (!s || strlen(s) != 36) return 0;
    for (int i = 0; i < 36; i++) {
        char c = s[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') return 0;
        } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
            return 0;
        }
    }
    return 1;
}

static void install_id_random(unsigned char b[16]) {
    int ok = 0;
    FILE* f = fopen("/dev/urandom", "rb");
    if (f) {
        ok = fread(b, 1, 16, f) == 16;
        fclose(f);
    }
    if (!ok) {
        unsigned long long s = (unsigned long long)time(NULL) * 0x9E3779B97F4A7C15ULL;
        s ^= (unsigned long long)now_ms() << 13;
        s ^= (unsigned long long)getpid() * 0xBF58476D1CE4E5B9ULL;
        s ^= (unsigned long long)(size_t)&s;
        for (int i = 0; i < 16; i++) {
            s ^= s >> 12;
            s ^= s << 25;
            s ^= s >> 27;
            b[i] = (unsigned char)((s * 0x2545F4914F6CDD1DULL) >> 56);
        }
    }
    b[6] = (unsigned char)((b[6] & 0x0F) | 0x40); /* UUID v4 */
    b[8] = (unsigned char)((b[8] & 0x3F) | 0x80); /* RFC 4122 variant */
}

/* One random UUID per install, stored once in /data/switchstore/install-id.
   The diagnostics report carries it so repeated reports from the same console
   (boots, updates, periodic uploads) count as one install. */
static const char* install_id_get(void) {
    pthread_mutex_lock(&g_install_id_lock);
    if (g_install_id[0]) {
        pthread_mutex_unlock(&g_install_id_lock);
        return g_install_id;
    }
    char id[64] = "";
    FILE* f = fopen(INSTALL_ID_FILE, "r");
    if (f) {
        if (fgets(id, sizeof id, f)) {
            size_t n = strlen(id);
            while (n > 0 && (id[n - 1] == '\n' || id[n - 1] == '\r' || id[n - 1] == ' ' || id[n - 1] == '\t'))
                id[--n] = 0;
        }
        fclose(f);
    }
    if (!install_id_valid(id)) {
        unsigned char b[16];
        install_id_random(b);
        snprintf(id, sizeof id,
                 "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                 b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
                 b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
        mkdir_p(DATA_ROOT);
        f = fopen(INSTALL_ID_FILE, "w");
        if (f) {
            fprintf(f, "%s\n", id);
            fclose(f);
            slog("install-id: created %s", id);
        } else {
            slog("install-id: cannot write %s (%d)", INSTALL_ID_FILE, errno);
        }
    }
    snprintf(g_install_id, sizeof g_install_id, "%s", id);
    pthread_mutex_unlock(&g_install_id_lock);
    return g_install_id;
}

static pthread_mutex_t g_diag_lock = PTHREAD_MUTEX_INITIALIZER;
static long long g_diag_last_ms = 0;
static char g_diag_last_info[300] = "";
static int g_diag_busy = 0;
static int g_diag_empty_sent = 0;

static size_t diag_append_tail(FILE* out, const char* label, const char* path, long max_bytes) {
    fprintf(out, "\n===== %s: %s =====\n", label, path);
    FILE* f = fopen(path, "rb");
    if (!f) {
        fprintf(out, "(missing)\n");
        return 0;
    }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); fprintf(out, "(unreadable)\n"); return 0; }
    long sz = ftell(f);
    if (sz < 0) sz = 0;
    long start = sz > max_bytes ? sz - max_bytes : 0;
    if (start > 0) fprintf(out, "(last %ld of %ld bytes)\n", max_bytes, sz);
    fseek(f, start, SEEK_SET);
    char buf[4096];
    size_t n, total = 0;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) {
        fwrite(buf, 1, n, out);
        total += n;
    }
    fclose(f);
    fprintf(out, "\n");
    return total;
}

static size_t diag_read_cb(char* buf, size_t a, size_t b, void* u) {
    return fread(buf, 1, a * b, (FILE*)u);
}

static int diag_upload_file(const char* local, const char* filename, const char* title, const char* message) {
    FILE* f = fopen(local, "rb");
    if (!f) return -1;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return -1; }
    long long sz = (long long)ftell(f);
    if (sz < 0) sz = 0;
    fseek(f, 0, SEEK_SET);
    CURL* c = curl_new();
    if (!c) { fclose(f); return -1; }
    struct curl_blob blob = {(void*)orbit_ca_pem, orbit_ca_pem_len, CURL_BLOB_COPY};
    curl_easy_setopt(c, CURLOPT_CAINFO_BLOB, &blob);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(c, CURLOPT_URL, DIAG_URL);
    curl_easy_setopt(c, CURLOPT_UPLOAD, 1L);
    curl_easy_setopt(c, CURLOPT_READFUNCTION, diag_read_cb);
    curl_easy_setopt(c, CURLOPT_READDATA, f);
    curl_easy_setopt(c, CURLOPT_INFILESIZE_LARGE, (curl_off_t)sz);
    curl_easy_setopt(c, CURLOPT_USERAGENT, "ActionMan-Diag/" SVC_VERSION);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L);
    struct curl_slist* hdr = NULL;
    char line[2400];
    snprintf(line, sizeof line, "Filename: %s", filename);
    hdr = curl_slist_append(hdr, line);
    snprintf(line, sizeof line, "Title: %s", title);
    hdr = curl_slist_append(hdr, line);
    snprintf(line, sizeof line, "Message: %s", message ? message : "diagnostic report");
    hdr = curl_slist_append(hdr, line);
    hdr = curl_slist_append(hdr, "Tags: switchstore");
    hdr = curl_slist_append(hdr, "Content-Type: text/plain; charset=utf-8");
    hdr = curl_slist_append(hdr, "Expect:");
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
    membuf_t resp;
    memset(&resp, 0, sizeof resp);
    resp.max = 65536;
    resp.data = malloc(8192);
    resp.cap = resp.data ? 8192 : 0;
    if (resp.data) resp.data[0] = 0;
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, mem_write);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &resp);
    CURLcode rc = CURLE_OK;
    long st = 0;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (attempt) {
            clearerr(f);
            fseek(f, 0, SEEK_SET);
            memset(&resp, 0, sizeof resp);
            resp.max = 65536;
            resp.data = malloc(8192);
            resp.cap = resp.data ? 8192 : 0;
            if (resp.data) resp.data[0] = 0;
            usleep(1500000);
        }
        rc = curl_easy_perform(c);
        st = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &st);
        if (rc == CURLE_OK && st == 200) break;
        free(resp.data);
        resp.data = NULL;
    }
    curl_slist_free_all(hdr);
    curl_dispose(c);
    fclose(f);
    int ok = (rc == CURLE_OK && st == 200);
    if (ok && resp.data) {
        const char* u = strstr(resp.data, "\"url\":\"");
        char att[240] = "";
        if (u) {
            u += 7;
            size_t n = 0;
            while (u[n] && u[n] != '"' && n + 1 < sizeof att) { att[n] = u[n]; n++; }
            att[n] = 0;
        }
        pthread_mutex_lock(&g_diag_lock);
        snprintf(g_diag_last_info, sizeof g_diag_last_info, "uploaded %.120s%s%s", att[0] ? att : "ok",
                 att[0] ? "" : "", "");
        g_diag_last_ms = now_ms();
        pthread_mutex_unlock(&g_diag_lock);
        slog("diag: uploaded report attachment=%s", att[0] ? att : "(no url)");
    } else {
        slog("diag: upload failed rc=%d (%s) HTTP %ld", (int)rc, curl_easy_strerror(rc), st);
    }
    free(resp.data);
    return ok ? 0 : -1;
}

static void diag_upload_now(const char* reason_in) {
    (void)reason_in;
    return; /* NO-PR: personal build, logs stay on the console */
    const char* reason = (reason_in && *reason_in) ? reason_in : "api";
    if (__sync_lock_test_and_set(&g_diag_busy, 1)) return;
    long long now = now_ms();
    long long now_epoch = (long long)time(NULL);
    int error_reason = (!strcmp(reason, "crawl-empty") || !strcmp(reason, "crawl-incomplete") ||
                        strstr(reason, "error") != NULL);
    long long cooldown_s = error_reason ? 180LL : 1200LL;
    /* The app restarts switchd on every launch, so an in-memory timer alone
       uploaded a report on every launch. Remember the last successful upload
       on disk and hold off for 20 min (3 min for error reports). */
    long long last_epoch = 0;
    {
        FILE* lf = fopen(DIAG_LAST_FILE, "r");
        if (lf) {
            char line[512];
            if (fgets(line, sizeof line, lf)) {
                long long t = 0;
                int ok = 0;
                if (sscanf(line, "time=%lld reason=%*s ok=%d", &t, &ok) == 2 && ok && t > 0)
                    last_epoch = t;
            }
            fclose(lf);
        }
    }
    pthread_mutex_lock(&g_diag_lock);
    int too_soon = g_diag_last_ms > 0 && (now - g_diag_last_ms) < cooldown_s * 1000LL;
    int dup_empty = !strcmp(reason, "crawl-empty") && g_diag_empty_sent;
    pthread_mutex_unlock(&g_diag_lock);
    if (last_epoch > 0 && now_epoch >= last_epoch && (now_epoch - last_epoch) < cooldown_s) too_soon = 1;
    if (too_soon || dup_empty) {
        __sync_lock_release(&g_diag_busy);
        return;
    }
    if (!strcmp(reason, "crawl-empty")) g_diag_empty_sent = 1;

    int total = 0, visible = 0, excluded = 0, pending = 0;
    pthread_mutex_lock(&g_cat_lock);
    total = g_ngames;
    for (int i = 0; i < g_ngames; i++) {
        if (g_games[i].check == 2) excluded++;
        else visible++;
        if (g_games[i].check == 0 || g_games[i].check == 3) pending++;
    }
    pthread_mutex_unlock(&g_cat_lock);
    char upd_state[24] = "", upd_version[64] = "";
    pthread_mutex_lock(&g_upd_lock);
    snprintf(upd_state, sizeof upd_state, "%s", g_upd_state);
    snprintf(upd_version, sizeof upd_version, "%s", g_upd_version);
    pthread_mutex_unlock(&g_upd_lock);

    const char* install_id = install_id_get();
    char msg[2000];
    snprintf(msg, sizeof msg,
             "id=%s | v%s reason=%s | games visible=%d total=%d excluded=%d pending=%d | crawling=%d page=%d/%d err=%s | update=%s %s | "
             "full logs are in the attached report",
             install_id, SVC_VERSION, reason, visible, total, excluded, pending, g_crawling ? 1 : 0, g_crawl_page, g_crawl_pages,
             g_crawl_err[0] ? g_crawl_err : "-", upd_state[0] ? upd_state : "-", upd_version);

    mkdir_p(DATA_ROOT);
    FILE* out = fopen(DIAG_REPORT_FILE, "wb");
    if (!out) {
        slog("diag: cannot write %s", DIAG_REPORT_FILE);
        __sync_lock_release(&g_diag_busy);
        return;
    }
    time_t t = time(NULL);
    struct tm* tmv = localtime(&t);
    char ts[32] = "";
    if (tmv) strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", tmv);
    fprintf(out, "Action Man diagnostic report\nversion=%s install-id=%s reason=%s time=%s\n",
            SVC_VERSION, install_id, reason, ts);
    fprintf(out, "games: visible=%d total=%d excluded=%d pending=%d\n", visible, total, excluded, pending);
    fprintf(out, "crawl: running=%d page=%d/%d err=%s\nupdate: %s %s\n",
            g_crawling ? 1 : 0, g_crawl_page, g_crawl_pages, g_crawl_err, upd_state, upd_version);
    diag_append_tail(out, "App log", EGL_ROOT "/switchstore.log", 40000);
    diag_append_tail(out, "App log (previous)", EGL_ROOT "/switchstore.log.old", 20000);
    diag_append_tail(out, "App log (sandbox fallback)", "/download0/switchstore/app.log", 20000);
    diag_append_tail(out, "Service log", LOG_FILE, 120000);
    diag_append_tail(out, "Service log (previous)", LOG_FILE ".1", 40000);
    diag_append_tail(out, "Updater log", UPDATE_DIR "/updater.log", 12000);
    fclose(out);

    char fname[120];
    snprintf(fname, sizeof fname, "switchstore-%s-%ld.log", SVC_VERSION, (long)t);
    int rc = diag_upload_file(DIAG_REPORT_FILE, fname, "Action Man diagnostics", msg);
    pthread_mutex_lock(&g_diag_lock);
    if (rc != 0) snprintf(g_diag_last_info, sizeof g_diag_last_info, "failed (%s)", reason);
    pthread_mutex_unlock(&g_diag_lock);
    FILE* lf = fopen(DIAG_LAST_FILE, "w");
    if (lf) {
        fprintf(lf, "time=%lld reason=%s ok=%d info=%s\n", (long long)t, reason, rc == 0 ? 1 : 0, g_diag_last_info);
        fclose(lf);
    }
    __sync_lock_release(&g_diag_busy);
}

static void* diag_async_fn(void* arg) {
    char* reason = (char*)arg;
    diag_upload_now(reason);
    free(reason);
    return NULL;
}

static void diag_trigger_async(const char* reason) {
    char* r = malloc(64);
    if (!r) return;
    snprintf(r, 64, "%s", (reason && *reason) ? reason : "api");
    pthread_t th;
    if (pthread_create(&th, NULL, diag_async_fn, r) == 0) pthread_detach(th);
    else free(r);
}

static void* diag_loop_thread(void* arg) {
    (void)arg;
    for (int i = 0; i < 45; i++) sleep(1);
    diag_upload_now("boot");
    for (;;) {
        for (int i = 0; i < 6 * 60 * 60; i++) sleep(1);
        diag_upload_now("periodic");
    }
    return NULL;
}

/* ---- Switch keys & firmware (ported from OdobGames/switch-store, f492a8f, GPL-3.0-or-later) ----
   NO download URLs are bundled here. All input variables default to empty strings ("").
   You can supply URLs in any of three ways (later overrides earlier):
     1. Fill KEY_SRC_PROD / KEY_SRC_TITLE / KEY_SRC_ZIP / FW_SRC_URL / FW_DEFAULT_VER below (or via -D flags).
     2. Add lines to /data/switchstore/keys.conf:
          prod.keys <url>
          title.keys <url>
          keys.zip <url>
          firmware <url>
          firmware_ver <ver>
     3. Pass parameters directly to keys_fetch_async() / firmware_fetch_async()
        or in JSON to POST /api/keys/fetch ({prodUrl, titleUrl, zipUrl, force}) and
        POST /api/firmware/fetch ({url, version}).
   If a keys or firmware URL returns JSON containing "links": [{"label": "...", "href": "..."}]
   (plain http/https or Base64/URL-safe Base64), the matching label ("KEYS", "FIRMWARE",
   or "DOWNLOAD") is resolved and downloaded automatically. Firmware version is detected
   from the container's "text" field (e.g. first_row.text) when not explicitly set.
   If any keys URL downloads a .zip/archive, prod.keys and title.keys are extracted
   recursively from it before applying anti-downgrade / merge and EGL_USER_KEYS sync. */

#ifndef KEY_SRC_PROD
#define KEY_SRC_PROD ""
#endif
#ifndef KEY_SRC_TITLE
#define KEY_SRC_TITLE ""
#endif
#ifndef KEY_SRC_ZIP
#define KEY_SRC_ZIP ""
#endif
#ifndef FW_SRC_URL
#define FW_SRC_URL ""
#endif
#ifndef FW_DEFAULT_VER
#define FW_DEFAULT_VER "19.0.1"
#endif
#define FW_VER_FILE DATA_ROOT "/firmware.ver"
#define KEYS_VER_FILE DATA_ROOT "/keys.ver"
#define KEYS_HASH_FILE DATA_ROOT "/keys.hash"
#define FW_HASH_FILE DATA_ROOT "/firmware.hash"
#ifndef FW_MIN_NCAS
#define FW_MIN_NCAS 50
#endif
#ifndef FW_MIN_BYTES
#define FW_MIN_BYTES (10LL * 1024 * 1024)
#endif

typedef struct {
    char prod_keys[1024];
    char title_keys[1024];
    char keys_zip[1024];
    char firmware[1024];
    char firmware_ver[40];
    int fw_ver_explicit;
} keys_fw_urls_t;

typedef struct {
    int prod_ok;
    int title_ok;
    int has_header_key;
    int max_master_key;
    unsigned int master_mask;
    unsigned int titlekek_mask;
    long long prod_size;
    long long title_size;
    char (*rights)[33];
    int nrights;
    int rights_cap;
} keys_inv_t;

static pthread_mutex_t g_keys_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_keys_fetching = 0;
static int g_keys_last_ok = -1;
static char g_keys_state[24] = "idle";
static char g_keys_msg[200] = "";

static pthread_mutex_t g_fw_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_fw_fetching = 0;
static long long g_fw_got = 0;
static long long g_fw_total = 0;
static volatile int g_fw_extracted = 0;
static char g_fw_state[24] = "idle";
static char g_fw_msg[200] = "";

static int file_exists_min(const char* path, long long min_bytes) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode) && (long long)st.st_size >= min_bytes;
}

static void trim_ws(char* s) {
    char* p = s;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n'))
        s[--n] = 0;
}

static void resolve_keys_fw_urls(const char* prod_in, const char* title_in, const char* zip_in,
                                 const char* fw_in, const char* ver_in, keys_fw_urls_t* u) {
    memset(u, 0, sizeof *u);
    /* 1. Compile-time macros (empty by default). */
    if (url_is_http(KEY_SRC_PROD)) snprintf(u->prod_keys, sizeof u->prod_keys, "%s", KEY_SRC_PROD);
    if (url_is_http(KEY_SRC_TITLE)) snprintf(u->title_keys, sizeof u->title_keys, "%s", KEY_SRC_TITLE);
    if (url_is_http(KEY_SRC_ZIP)) snprintf(u->keys_zip, sizeof u->keys_zip, "%s", KEY_SRC_ZIP);
    if (url_is_http(FW_SRC_URL)) snprintf(u->firmware, sizeof u->firmware, "%s", FW_SRC_URL);
    if (FW_DEFAULT_VER[0]) snprintf(u->firmware_ver, sizeof u->firmware_ver, "%s", FW_DEFAULT_VER);
    u->fw_ver_explicit = 0;

    /* 2. OdobGames /data/switchstore/keys.conf format ("<name> <url>"). */
    FILE* cf = fopen(DATA_ROOT "/keys.conf", "r");
    if (cf) {
        char line[1200], name[80], val[1024];
        while (fgets(line, sizeof line, cf)) {
            trim_ws(line);
            if (!line[0] || line[0] == '#') continue;
            if (sscanf(line, "%79s %1023s", name, val) == 2) {
                if (!strcmp(name, "prod.keys") && url_is_http(val))
                    snprintf(u->prod_keys, sizeof u->prod_keys, "%s", val);
                else if (!strcmp(name, "title.keys") && url_is_http(val))
                    snprintf(u->title_keys, sizeof u->title_keys, "%s", val);
                else if (!strcmp(name, "keys.zip") && url_is_http(val))
                    snprintf(u->keys_zip, sizeof u->keys_zip, "%s", val);
                else if (!strcmp(name, "firmware") && url_is_http(val))
                    snprintf(u->firmware, sizeof u->firmware, "%s", val);
                else if (!strcmp(name, "firmware_ver")) {
                    snprintf(u->firmware_ver, sizeof u->firmware_ver, "%s", val);
                    u->fw_ver_explicit = 1;
                }
            }
        }
        fclose(cf);
    }

    /* 3. Explicit function/API input parameters. */
    if (prod_in && prod_in[0] && url_is_http(prod_in))
        snprintf(u->prod_keys, sizeof u->prod_keys, "%s", prod_in);
    if (title_in && title_in[0] && url_is_http(title_in))
        snprintf(u->title_keys, sizeof u->title_keys, "%s", title_in);
    if (zip_in && zip_in[0] && url_is_http(zip_in))
        snprintf(u->keys_zip, sizeof u->keys_zip, "%s", zip_in);
    if (fw_in && fw_in[0] && url_is_http(fw_in))
        snprintf(u->firmware, sizeof u->firmware, "%s", fw_in);
    if (ver_in && ver_in[0]) {
        snprintf(u->firmware_ver, sizeof u->firmware_ver, "%s", ver_in);
        u->fw_ver_explicit = 1;
    }
}

static void lowercase_str(char* s) {
    for (; *s; s++) *s = (char)tolower((unsigned char)*s);
}

static int parse_hex_bytes(const char* s, int nchars) {
    if (!s) return 0;
    for (int i = 0; i < nchars; i++)
        if (!is_hex(s[i])) return 0;
    return 1;
}

static void add_rights_id(keys_inv_t* inv, const char* rid32) {
    if (!parse_hex_bytes(rid32, 32)) return;
    char low[33];
    memcpy(low, rid32, 32);
    low[32] = 0;
    lowercase_str(low);
    for (int i = 0; i < inv->nrights; i++)
        if (!strcmp(inv->rights[i], low)) return;
    if (inv->nrights >= inv->rights_cap) {
        int nc = inv->rights_cap ? inv->rights_cap * 2 : 128;
        if (nc > 8192) return;
        char (*nr)[33] = realloc(inv->rights, (size_t)nc * sizeof(*inv->rights));
        if (!nr) return;
        inv->rights = nr;
        inv->rights_cap = nc;
    }
    memcpy(inv->rights[inv->nrights++], low, 33);
}

static void parse_title_keys_file(const char* path, keys_inv_t* inv, int* ok_flag, long long* sz_out) {
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size <= 0) return;
    if (ok_flag) *ok_flag = 1;
    if (sz_out) *sz_out = (long long)st.st_size;
    FILE* f = fopen(path, "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        char* p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == ';' || *p == '\r' || *p == '\n' || !*p) continue;
        char* eq = strchr(p, '=');
        if (!eq) continue;
        char* ke = eq;
        while (ke > p && (ke[-1] == ' ' || ke[-1] == '\t')) ke--;
        if ((int)(ke - p) == 32) {
            char* v = eq + 1;
            while (*v == ' ' || *v == '\t') v++;
            if (parse_hex_bytes(v, 32)) add_rights_id(inv, p);
        }
    }
    fclose(f);
}

static void parse_prod_keys_file(const char* path, keys_inv_t* inv) {
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size <= 0) return;
    inv->prod_ok = 1;
    inv->prod_size = (long long)st.st_size;
    FILE* f = fopen(path, "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        char* p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == ';' || *p == '\r' || *p == '\n' || !*p) continue;
        char* eq = strchr(p, '=');
        if (!eq) continue;
        char* ke = eq;
        while (ke > p && (ke[-1] == ' ' || ke[-1] == '\t')) ke--;
        *ke = 0;
        char* v = eq + 1;
        while (*v == ' ' || *v == '\t') v++;
        if (!strcasecmp(p, "header_key")) {
            if (parse_hex_bytes(v, 64)) inv->has_header_key = 1;
        } else if (!strncasecmp(p, "master_key_", 11) && strlen(p) == 13 && is_hex(p[11]) && is_hex(p[12])) {
            if (parse_hex_bytes(v, 32)) {
                int idx = hexv(p[11]) * 16 + hexv(p[12]);
                if (idx >= 0 && idx < 32) inv->master_mask |= (1u << idx);
                if (idx > inv->max_master_key) inv->max_master_key = idx;
            }
        } else if (!strncasecmp(p, "titlekek_", 9) && strlen(p) == 11 && is_hex(p[9]) && is_hex(p[10])) {
            if (parse_hex_bytes(v, 32)) {
                int idx = hexv(p[9]) * 16 + hexv(p[10]);
                if (idx >= 0 && idx < 32) inv->titlekek_mask |= (1u << idx);
            }
        }
    }
    fclose(f);
}

static void load_keys_inventory(keys_inv_t* inv) {
    memset(inv, 0, sizeof *inv);
    inv->max_master_key = -1;
    parse_prod_keys_file(EGL_KEYS "/prod.keys", inv);
    if (!inv->prod_ok) parse_prod_keys_file(EGL_USER_KEYS "/prod.keys", inv);
    parse_title_keys_file(EGL_KEYS "/title.keys", inv, &inv->title_ok, &inv->title_size);
    parse_title_keys_file(EGL_KEYS "/title.keys_autogenerated", inv, NULL, NULL);
    parse_title_keys_file(EGL_USER_KEYS "/title.keys", inv, &inv->title_ok, NULL);
    parse_title_keys_file(EGL_USER_KEYS "/title.keys_autogenerated", inv, NULL, NULL);
}

static void free_keys_inventory(keys_inv_t* inv) {
    if (!inv) return;
    free(inv->rights);
    inv->rights = NULL;
    inv->nrights = 0;
    inv->rights_cap = 0;
}

static int copy_small_file(const char* src, const char* dst) {
    FILE* in = fopen(src, "rb");
    if (!in) return -1;
    char tmp[600];
    snprintf(tmp, sizeof tmp, "%s.tmp", dst);
    FILE* out = fopen(tmp, "wb");
    if (!out) { fclose(in); return -1; }
    char* buf = malloc(8192);
    if (!buf) { fclose(in); fclose(out); unlink(tmp); return -1; }
    size_t n;
    int err = 0;
    while ((n = fread(buf, 1, 8192, in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) { err = 1; break; }
    }
    free(buf);
    fclose(in);
    if (fclose(out) != 0) err = 1;
    if (err) { unlink(tmp); return -1; }
    if (rename(tmp, dst) != 0) { unlink(tmp); return -1; }
    return 0;
}

static void merge_title_keys_files(const char* existing_path, const char* fetched_path, const char* out_path) {
    typedef struct { char line[128]; char rid[33]; } tk_line_t;
    int cap = 256, cnt = 0;
    tk_line_t* arr = calloc((size_t)cap, sizeof(tk_line_t));
    if (!arr) { copy_small_file(fetched_path, out_path); return; }
    const char* srcs[2] = {existing_path, fetched_path};
    for (int si = 0; si < 2; si++) {
        FILE* f = fopen(srcs[si], "r");
        if (!f) continue;
        char line[512];
        while (fgets(line, sizeof line, f)) {
            char* p = line;
            while (*p == ' ' || *p == '\t') p++;
            char* eq = strchr(p, '=');
            if (!eq) continue;
            char* ke = eq;
            while (ke > p && (ke[-1] == ' ' || ke[-1] == '\t')) ke--;
            if ((int)(ke - p) != 32 || !parse_hex_bytes(p, 32)) continue;
            char* v = eq + 1;
            while (*v == ' ' || *v == '\t') v++;
            if (!parse_hex_bytes(v, 32)) continue;
            char rid[33], key32[33];
            memcpy(rid, p, 32); rid[32] = 0; lowercase_str(rid);
            memcpy(key32, v, 32); key32[32] = 0; lowercase_str(key32);
            int dup = 0;
            for (int i = 0; i < cnt; i++) {
                if (!strcmp(arr[i].rid, rid)) { dup = 1; break; }
            }
            if (dup) continue;
            if (cnt >= cap) {
                if (cap >= 8192) continue;
                tk_line_t* na = realloc(arr, (size_t)(cap * 2) * sizeof(tk_line_t));
                if (!na) break;
                arr = na;
                cap *= 2;
            }
            memcpy(arr[cnt].rid, rid, 33);
            snprintf(arr[cnt].line, sizeof arr[cnt].line, "%s = %s", rid, key32);
            cnt++;
        }
        fclose(f);
    }
    char tmp[600];
    snprintf(tmp, sizeof tmp, "%s.tmp", out_path);
    FILE* out = fopen(tmp, "wb");
    if (out) {
        for (int i = 0; i < cnt; i++) fprintf(out, "%s\n", arr[i].line);
        if (fclose(out) != 0 || rename(tmp, out_path) != 0) unlink(tmp);
    }
    free(arr);
}

static void keys_set_state(const char* st, const char* msg) {
    pthread_mutex_lock(&g_keys_lock);
    snprintf(g_keys_state, sizeof g_keys_state, "%s", st ? st : "idle");
    snprintf(g_keys_msg, sizeof g_keys_msg, "%s", msg ? msg : "");
    pthread_mutex_unlock(&g_keys_lock);
}

static void kf_read_str(const char* path, char* out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = 0;
    FILE* f = fopen(path, "r");
    if (!f) return;
    if (fgets(out, (int)cap, f)) trim_ws(out);
    fclose(f);
}

static void kf_write_str(const char* path, const char* val) {
    if (!path || !val || !val[0]) return;
    mkdir_p(DATA_ROOT);
    FILE* f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "%s\n", val);
    fclose(f);
}

typedef struct {
    int checked;
    int checking;
    long long checked_ms;
    char keys_ver[40];
    char keys_hash[96];
    int keys_has_href;
    char fw_ver[40];
    char fw_hash[96];
    int fw_has_href;
} kf_remote_t;

static pthread_mutex_t g_kf_check_lock = PTHREAD_MUTEX_INITIALIZER;
static kf_remote_t g_kf_remote;

static void kf_remote_record(int is_fw, const char* ver, const char* hash) {
    pthread_mutex_lock(&g_kf_check_lock);
    if (is_fw) {
        if (ver && ver[0]) snprintf(g_kf_remote.fw_ver, sizeof g_kf_remote.fw_ver, "%s", ver);
        if (hash && hash[0]) snprintf(g_kf_remote.fw_hash, sizeof g_kf_remote.fw_hash, "%s", hash);
        g_kf_remote.fw_has_href = 1;
    } else {
        if (ver && ver[0]) snprintf(g_kf_remote.keys_ver, sizeof g_kf_remote.keys_ver, "%s", ver);
        if (hash && hash[0]) snprintf(g_kf_remote.keys_hash, sizeof g_kf_remote.keys_hash, "%s", hash);
        g_kf_remote.keys_has_href = 1;
    }
    g_kf_remote.checked = 1;
    g_kf_remote.checked_ms = now_ms();
    pthread_mutex_unlock(&g_kf_check_lock);
}

static void kf_compare_state(int installed, const char* inst_ver, const char* inst_hash,
                             int rem_checked, int rem_has_href, const char* rem_ver, const char* rem_hash,
                             int* upd_avail, int* up_to_date) {
    if (!installed) {
        *upd_avail = 0;
        *up_to_date = 0;
        return;
    }
    if (!rem_checked || !rem_has_href) {
        *upd_avail = 0;
        *up_to_date = 1;
        return;
    }
    if (rem_ver && rem_ver[0] && inst_ver && inst_ver[0]) {
        int cmp = update_ver_cmp(rem_ver, inst_ver);
        if (cmp > 0) {
            *upd_avail = 1;
            *up_to_date = 0;
        } else if (cmp < 0) {
            *upd_avail = 0;
            *up_to_date = 1;
        } else if (rem_hash && rem_hash[0] && inst_hash && inst_hash[0] && strcmp(rem_hash, inst_hash) != 0) {
            *upd_avail = 1;
            *up_to_date = 0;
        } else {
            *upd_avail = 0;
            *up_to_date = 1;
        }
        return;
    }
    if (rem_ver && rem_ver[0] && (!inst_ver || !inst_ver[0])) {
        if (rem_hash && rem_hash[0] && inst_hash && inst_hash[0]) {
            int diff = (strcmp(rem_hash, inst_hash) != 0);
            *upd_avail = diff;
            *up_to_date = !diff;
        } else {
            *upd_avail = 1;
            *up_to_date = 0;
        }
        return;
    }
    if (rem_hash && rem_hash[0] && inst_hash && inst_hash[0]) {
        int diff = (strcmp(rem_hash, inst_hash) != 0);
        *upd_avail = diff;
        *up_to_date = !diff;
        return;
    }
    *upd_avail = 0;
    *up_to_date = 1;
}

static int kf_url_looks_binary(const char* url) {
    if (!url || !url[0]) return 0;
    return ends_ci(url, ".zip") || ends_ci(url, ".rar") || ends_ci(url, ".7z") ||
           ends_ci(url, ".keys") || ends_ci(url, ".tar") || ends_ci(url, ".gz");
}

static void keys_status_json(cJSON* o) {
    keys_fw_urls_t u;
    resolve_keys_fw_urls(NULL, NULL, NULL, NULL, NULL, &u);
    keys_inv_t inv;
    load_keys_inventory(&inv);
    int cfg = (u.prod_keys[0] != 0 || u.title_keys[0] != 0 || u.keys_zip[0] != 0);
    int installed = (inv.prod_ok && inv.title_ok);
    char inst_ver[40] = {0}, inst_hash[96] = {0};
    if (installed) {
        kf_read_str(KEYS_VER_FILE, inst_ver, sizeof inst_ver);
        kf_read_str(KEYS_HASH_FILE, inst_hash, sizeof inst_hash);
    }
    kf_remote_t r;
    pthread_mutex_lock(&g_kf_check_lock);
    r = g_kf_remote;
    pthread_mutex_unlock(&g_kf_check_lock);
    int upd_avail = 0, up_to_date = 0;
    kf_compare_state(installed, inst_ver, inst_hash, r.checked, r.keys_has_href, r.keys_ver, r.keys_hash,
                     &upd_avail, &up_to_date);
    cJSON_AddBoolToObject(o, "prod", inv.prod_ok);
    cJSON_AddBoolToObject(o, "title", inv.title_ok);
    cJSON_AddBoolToObject(o, "hasHeaderKey", inv.has_header_key);
    cJSON_AddNumberToObject(o, "maxMasterKey", inv.max_master_key);
    cJSON_AddNumberToObject(o, "titleKeyCount", inv.nrights);
    cJSON_AddNumberToObject(o, "prodSize", (double)inv.prod_size);
    cJSON_AddNumberToObject(o, "titleSize", (double)inv.title_size);
    cJSON_AddBoolToObject(o, "configured", cfg);
    cJSON_AddStringToObject(o, "configPath", DATA_ROOT "/keys.conf");
    cJSON_AddStringToObject(o, "version", inst_ver);
    cJSON_AddStringToObject(o, "remoteVersion", r.keys_ver);
    cJSON_AddBoolToObject(o, "checking", r.checking);
    cJSON_AddBoolToObject(o, "updateAvailable", upd_avail);
    cJSON_AddBoolToObject(o, "upToDate", up_to_date);
    pthread_mutex_lock(&g_keys_lock);
    int stale_keys = (!inv.prod_ok && !inv.title_ok && !g_keys_fetching && strcmp(g_keys_state, "error") != 0);
    cJSON_AddBoolToObject(o, "fetching", g_keys_fetching);
    cJSON_AddStringToObject(o, "state", stale_keys ? "idle" : g_keys_state);
    cJSON_AddStringToObject(o, "message", stale_keys ? "" : g_keys_msg);
    pthread_mutex_unlock(&g_keys_lock);
    free_keys_inventory(&inv);
}

static int keys_file_is_archive(const char* path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    unsigned char b[264];
    ssize_t n = read(fd, b, sizeof b);
    close(fd);
    if (n >= 4 && b[0] == 'P' && b[1] == 'K' &&
        (b[2] == 3 || b[2] == 5 || b[2] == 7) && (b[3] == 4 || b[3] == 6 || b[3] == 8)) return 1;
    if (n >= 6 && !memcmp(b, "7z\xBC\xAF\x27\x1C", 6)) return 1;
    if (n >= 4 && !memcmp(b, "Rar!", 4)) return 1;
    if (n >= 2 && b[0] == 0x1F && b[1] == 0x8B) return 1;
    if (n >= 6 && !memcmp(b, "\xFD\x37\x7A\x58\x5A\x00", 6)) return 1;
    if (n >= 4 && !memcmp(b, "\x28\xB5\x2F\xFD", 4)) return 1;
    if (n >= 262 && !memcmp(b + 257, "ustar", 5)) return 1;
    return 0;
}

static int b64_val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

static size_t b64_decode_str(const char* in, char* out, size_t cap) {
    if (!in || !out || cap < 2) return 0;
    unsigned int acc = 0;
    int bits = 0;
    size_t n = 0;
    for (const unsigned char* p = (const unsigned char*)in; *p; p++) {
        unsigned char c = *p;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        if (c == '=') break;
        int v = b64_val(c);
        if (v < 0) { out[0] = 0; return 0; }
        acc = (acc << 6) | (unsigned int)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (n + 1 >= cap) { out[0] = 0; return 0; }
            out[n++] = (char)((acc >> bits) & 0xFFu);
        }
    }
    out[n] = 0;
    return n;
}

static int extract_ver_from_text(const char* text, char* out, size_t cap) {
    if (!text || !out || cap < 4) return 0;
    out[0] = 0;
    for (const char* p = text; *p; p++) {
        if (p > text && isalnum((unsigned char)p[-1])) continue;
        const char* s = p;
        if (*s == 'v' || *s == 'V') s++;
        if (!isdigit((unsigned char)*s)) continue;
        const char* q = s;
        while (isdigit((unsigned char)*q)) q++;
        if (*q != '.' || !isdigit((unsigned char)q[1])) continue;
        q++;
        while (isdigit((unsigned char)*q)) q++;
        if (*q == '.' && isdigit((unsigned char)q[1])) {
            q++;
            while (isdigit((unsigned char)*q)) q++;
        }
        size_t len = (size_t)(q - s);
        if (len >= 3 && len < cap) {
            memcpy(out, s, len);
            out[len] = 0;
            return 1;
        }
    }
    return 0;
}

static int json_find_links_container(cJSON* node, int depth, cJSON** links_out, const char** text_out) {
    if (!node || depth > 6) return 0;
    if (cJSON_IsObject(node)) {
        cJSON* links = cJSON_GetObjectItemCaseSensitive(node, "links");
        if (links && cJSON_IsArray(links)) {
            if (links_out) *links_out = links;
            if (text_out) *text_out = js(node, "text");
            return 1;
        }
        for (cJSON* ch = node->child; ch; ch = ch->next) {
            if (json_find_links_container(ch, depth + 1, links_out, text_out)) return 1;
        }
    } else if (cJSON_IsArray(node)) {
        for (cJSON* ch = node->child; ch; ch = ch->next) {
            if (json_find_links_container(ch, depth + 1, links_out, text_out)) return 1;
        }
    }
    return 0;
}

static int json_extract_links_href(const char* buf, size_t len, const char* prefer_label,
                                   char* out, size_t cap, char* ver_out, size_t ver_cap,
                                   char* hash_out, size_t hash_cap) {
    if (!buf || !len || !out || cap < 16) return 0;
    out[0] = 0;
    if (ver_out && ver_cap > 0) ver_out[0] = 0;
    if (hash_out && hash_cap > 0) hash_out[0] = 0;
    size_t i = 0;
    while (i < len && (buf[i] == ' ' || buf[i] == '\t' || buf[i] == '\r' || buf[i] == '\n')) i++;
    if (i >= len || (buf[i] != '{' && buf[i] != '[')) return 0;

    cJSON* root = cJSON_ParseWithLength(buf, len);
    if (!root) return 0;

    if (hash_out && hash_cap > 0 && cJSON_IsObject(root)) {
        const char* ch = js(root, "content_hash");
        if (ch && *ch) snprintf(hash_out, hash_cap, "%s", ch);
    }

    cJSON* links = NULL;
    const char* row_text = NULL;
    json_find_links_container(root, 0, &links, &row_text);
    if (ver_out && ver_cap > 0 && row_text && row_text[0])
        extract_ver_from_text(row_text, ver_out, ver_cap);

    const char* opp_label = NULL;
    if (prefer_label && !strcasecmp(prefer_label, "KEYS")) opp_label = "FIRMWARE";
    else if (prefer_label && !strcasecmp(prefer_label, "FIRMWARE")) opp_label = "KEYS";

    int found = 0;
    if (links && cJSON_IsArray(links)) {
        char dl_fallback[1024] = {0};
        char any_fallback[1024] = {0};
        cJSON* it = NULL;
        cJSON_ArrayForEach(it, links) {
            if (!cJSON_IsObject(it)) continue;
            const char* href = js(it, "href");
            const char* label = js(it, "label");
            if (!href || !*href) continue;
            char cleaned[1024];
            clean_url(href, cleaned, sizeof cleaned);
            if (!url_is_http(cleaned)) {
                char decoded[1024];
                if (b64_decode_str(href, decoded, sizeof decoded) > 0)
                    clean_url(decoded, cleaned, sizeof cleaned);
            }
            if (!cleaned[0] || !url_is_http(cleaned)) continue;
            if (prefer_label && prefer_label[0] && label && !strcasecmp(label, prefer_label)) {
                snprintf(out, cap, "%s", cleaned);
                found = 1;
                break;
            }
            if (label && !strcasecmp(label, "DOWNLOAD")) {
                if (!dl_fallback[0]) snprintf(dl_fallback, sizeof dl_fallback, "%s", cleaned);
                continue;
            }
            if (opp_label && label && !strcasecmp(label, opp_label)) continue;
            if (!any_fallback[0]) snprintf(any_fallback, sizeof any_fallback, "%s", cleaned);
        }
        if (!found && dl_fallback[0]) {
            snprintf(out, cap, "%s", dl_fallback);
            found = 1;
        } else if (!found && any_fallback[0]) {
            snprintf(out, cap, "%s", any_fallback);
            found = 1;
        }
    }

    cJSON_Delete(root);
    return found;
}

static int fetch_keys_file_ex(const char* url, const char* dest, char* ver_out, size_t ver_cap,
                              char* hash_out, size_t hash_cap) {
    if (ver_out && ver_cap > 0) ver_out[0] = 0;
    if (hash_out && hash_cap > 0) hash_out[0] = 0;
    if (!url || !*url) return -1;
    char* buf = NULL;
    size_t len = 0;
    long st = 0;
    if (curl_get_mem(url, &buf, &len, &st, 60, 16 * 1024 * 1024) != 0 || st != 200 || !buf || len == 0) {
        free(buf);
        return -1;
    }
    char next_url[1024];
    if (json_extract_links_href(buf, len, "KEYS", next_url, sizeof next_url, ver_out, ver_cap, hash_out, hash_cap)) {
        slog("keys: resolved download href from JSON response");
        free(buf);
        buf = NULL;
        len = 0;
        st = 0;
        if (curl_get_mem(next_url, &buf, &len, &st, 60, 16 * 1024 * 1024) != 0 || st != 200 || !buf) {
            free(buf);
            return -1;
        }
    }
    if (len < 64) {
        free(buf);
        return -1;
    }
    FILE* f = fopen(dest, "wb");
    if (!f) { free(buf); return -1; }
    size_t w = fwrite(buf, 1, len, f);
    if (fclose(f) != 0) w = 0;
    free(buf);
    return w == len ? 0 : -1;
}

static int fetch_keys_file(const char* url, const char* dest) {
    return fetch_keys_file_ex(url, dest, NULL, 0, NULL, 0);
}

static void* kf_check_thread(void* arg) {
    (void)arg;
    keys_fw_urls_t u;
    resolve_keys_fw_urls(NULL, NULL, NULL, NULL, NULL, &u);
    const char* keys_url = u.keys_zip[0] ? u.keys_zip : u.prod_keys;
    const char* fw_url = u.firmware;
    int do_keys = (keys_url[0] && !kf_url_looks_binary(keys_url));
    int do_fw = (fw_url[0] && !kf_url_looks_binary(fw_url));
    int same_url = (do_keys && do_fw && !strcmp(keys_url, fw_url));

    char k_ver[40] = {0}, k_hash[96] = {0}, k_href[1024] = {0};
    char f_ver[40] = {0}, f_hash[96] = {0}, f_href[1024] = {0};
    int k_ok = 0, f_ok = 0;
    int any_fetched = 0;

    if (do_keys) {
        char* buf = NULL;
        size_t len = 0;
        long st = 0;
        if (curl_get_mem(keys_url, &buf, &len, &st, 15, 256 * 1024) == 0 && st == 200 && buf && len > 0) {
            any_fetched = 1;
            k_ok = json_extract_links_href(buf, len, "KEYS", k_href, sizeof k_href,
                                           k_ver, sizeof k_ver, k_hash, sizeof k_hash);
            if (same_url) {
                f_ok = json_extract_links_href(buf, len, "FIRMWARE", f_href, sizeof f_href,
                                               f_ver, sizeof f_ver, f_hash, sizeof f_hash);
            }
        }
        free(buf);
    }

    if (do_fw && !same_url) {
        char* buf = NULL;
        size_t len = 0;
        long st = 0;
        if (curl_get_mem(fw_url, &buf, &len, &st, 15, 256 * 1024) == 0 && st == 200 && buf && len > 0) {
            any_fetched = 1;
            f_ok = json_extract_links_href(buf, len, "FIRMWARE", f_href, sizeof f_href,
                                           f_ver, sizeof f_ver, f_hash, sizeof f_hash);
        }
        free(buf);
    }

    pthread_mutex_lock(&g_kf_check_lock);
    if (any_fetched) {
        g_kf_remote.checked = 1;
        g_kf_remote.checked_ms = now_ms();
        if (do_keys) {
            g_kf_remote.keys_has_href = k_ok;
            snprintf(g_kf_remote.keys_ver, sizeof g_kf_remote.keys_ver, "%s", k_ver);
            snprintf(g_kf_remote.keys_hash, sizeof g_kf_remote.keys_hash, "%s", k_hash);
        }
        if (do_fw) {
            g_kf_remote.fw_has_href = f_ok;
            snprintf(g_kf_remote.fw_ver, sizeof g_kf_remote.fw_ver, "%s", f_ver);
            snprintf(g_kf_remote.fw_hash, sizeof g_kf_remote.fw_hash, "%s", f_hash);
        }
    }
    g_kf_remote.checking = 0;
    pthread_mutex_unlock(&g_kf_check_lock);
    if (any_fetched)
        slog("setup: remote check done (keys=%s fw=%s)", k_ver[0] ? k_ver : (k_ok ? "ok" : "none"),
             f_ver[0] ? f_ver : (f_ok ? "ok" : "none"));
    return NULL;
}

static int kf_check_async(int force) {
    keys_fw_urls_t u;
    resolve_keys_fw_urls(NULL, NULL, NULL, NULL, NULL, &u);
    const char* keys_url = u.keys_zip[0] ? u.keys_zip : u.prod_keys;
    const char* fw_url = u.firmware;
    int can_check = (keys_url[0] && !kf_url_looks_binary(keys_url)) ||
                    (fw_url[0] && !kf_url_looks_binary(fw_url));
    if (!can_check) return 0;

    long long now = now_ms();
    pthread_mutex_lock(&g_kf_check_lock);
    if (g_kf_remote.checking) {
        pthread_mutex_unlock(&g_kf_check_lock);
        return 0;
    }
    if (!force && g_kf_remote.checked && (now - g_kf_remote.checked_ms) < 5 * 60 * 1000LL) {
        pthread_mutex_unlock(&g_kf_check_lock);
        return 0;
    }
    g_kf_remote.checking = 1;
    pthread_mutex_unlock(&g_kf_check_lock);

    pthread_t th;
    if (pthread_create(&th, NULL, kf_check_thread, NULL) != 0) {
        pthread_mutex_lock(&g_kf_check_lock);
        g_kf_remote.checking = 0;
        pthread_mutex_unlock(&g_kf_check_lock);
        return -1;
    }
    pthread_detach(th);
    return 1;
}

static int install_prod_keys_tmp(const char* tmp_path, int* kept_newer) {
    keys_inv_t cur_inv, new_inv;
    memset(&cur_inv, 0, sizeof cur_inv); cur_inv.max_master_key = -1;
    memset(&new_inv, 0, sizeof new_inv); new_inv.max_master_key = -1;
    parse_prod_keys_file(EGL_KEYS "/prod.keys", &cur_inv);
    parse_prod_keys_file(tmp_path, &new_inv);
    int rc = 0;
    if (!new_inv.has_header_key) {
        rc = -1;
        unlink(tmp_path);
    } else if (!cur_inv.prod_ok || !cur_inv.has_header_key ||
               new_inv.max_master_key >= cur_inv.max_master_key) {
        if (rename(tmp_path, EGL_KEYS "/prod.keys") != 0) {
            rc = -1;
            unlink(tmp_path);
        }
    } else {
        /* Existing manual prod.keys covers newer master keys: keep it. */
        if (kept_newer) *kept_newer = 1;
        unlink(tmp_path);
    }
    free_keys_inventory(&cur_inv);
    free_keys_inventory(&new_inv);
    return rc;
}

static int install_title_keys_tmp(const char* tmp_path) {
    merge_title_keys_files(EGL_KEYS "/title.keys", tmp_path, EGL_KEYS "/title.keys");
    unlink(tmp_path);
    return 0;
}

static int install_keys_from_archive(const char* archive_path, int want_prod, int want_title,
                                     int* okp, int* okt, int* got_prod_out, int* got_title_out,
                                     int* kept_newer_prod) {
    int got_p = 0, got_t = 0;
    char err[200] = {0};
    int rc = extract_keys_archive(archive_path,
                                  want_prod ? EGL_KEYS "/prod.keys.tmp" : NULL,
                                  want_title ? EGL_KEYS "/title.keys.tmp" : NULL,
                                  &got_p, &got_t, err, sizeof err);
    unlink(archive_path);
    if (got_prod_out) *got_prod_out = got_p;
    if (got_title_out) *got_title_out = got_t;
    if (rc != 0) {
        slog("keys: archive extract failed (%s)", err[0] ? err : "no keys found");
        return -1;
    }
    if (got_p && okp) *okp = install_prod_keys_tmp(EGL_KEYS "/prod.keys.tmp", kept_newer_prod);
    if (got_t && okt) *okt = install_title_keys_tmp(EGL_KEYS "/title.keys.tmp");
    return (got_p || got_t) ? 0 : -1;
}

typedef struct {
    char prod_url[1024];
    char title_url[1024];
    char zip_url[1024];
    int force;
} keys_fetch_req_t;

static void* fetch_keys_thread(void* arg) {
    keys_fetch_req_t* req = (keys_fetch_req_t*)arg;
    keys_set_state("downloading", "Downloading keys...");
    mkdir_p(EGL_KEYS);
    mkdir_p(EGL_USER_KEYS);

    int okp = 1, okt = 1; /* 1 = skipped, 0 = updated, -1 = failed */
    int kept_newer_prod = 0;
    int want_prod = (req->force || !file_exists_min(EGL_KEYS "/prod.keys", 32));
    int want_title = (req->force || !file_exists_min(EGL_KEYS "/title.keys", 32));
    int got_prod_from_zip = 0, got_title_from_zip = 0;
    char resolved_ver[40] = {0}, resolved_hash[96] = {0};
    const char* arc_tmp = EGL_KEYS "/keys.archive.tmp";

    if (req->zip_url[0] && (want_prod || want_title)) {
        keys_set_state("downloading", "Downloading keys archive...");
        if (fetch_keys_file_ex(req->zip_url, arc_tmp, resolved_ver, sizeof resolved_ver,
                               resolved_hash, sizeof resolved_hash) == 0 && keys_file_is_archive(arc_tmp)) {
            keys_set_state("extracting", "Extracting keys from archive...");
            if (install_keys_from_archive(arc_tmp, want_prod, want_title,
                                          &okp, &okt, &got_prod_from_zip, &got_title_from_zip,
                                          &kept_newer_prod) != 0) {
                if (want_prod) okp = -1;
                if (want_title) okt = -1;
            }
        } else {
            unlink(arc_tmp);
            if (want_prod) okp = -1;
            if (want_title) okt = -1;
        }
    }

    if (req->prod_url[0] && want_prod && !got_prod_from_zip) {
        keys_set_state("downloading", "Downloading prod.keys...");
        char pv[40] = {0}, ph[96] = {0};
        okp = fetch_keys_file_ex(req->prod_url, EGL_KEYS "/prod.keys.tmp", pv, sizeof pv, ph, sizeof ph);
        if (pv[0] && !resolved_ver[0]) snprintf(resolved_ver, sizeof resolved_ver, "%s", pv);
        if (ph[0] && !resolved_hash[0]) snprintf(resolved_hash, sizeof resolved_hash, "%s", ph);
        if (okp == 0) {
            if (keys_file_is_archive(EGL_KEYS "/prod.keys.tmp")) {
                keys_set_state("extracting", "Extracting keys from archive...");
                if (rename(EGL_KEYS "/prod.keys.tmp", arc_tmp) == 0) {
                    int extract_t = want_title && !got_title_from_zip &&
                                    (!req->title_url[0] || !strcmp(req->title_url, req->prod_url));
                    int gp = 0, gt = 0;
                    if (install_keys_from_archive(arc_tmp, 1, extract_t,
                                                  &okp, &okt, &gp, &gt, &kept_newer_prod) == 0) {
                        if (gp) got_prod_from_zip = 1;
                        else okp = -1;
                        if (gt) got_title_from_zip = 1;
                    } else {
                        okp = -1;
                    }
                } else {
                    unlink(EGL_KEYS "/prod.keys.tmp");
                    okp = -1;
                }
            } else {
                okp = install_prod_keys_tmp(EGL_KEYS "/prod.keys.tmp", &kept_newer_prod);
            }
        }
    }

    if (req->title_url[0] && want_title && !got_title_from_zip) {
        keys_set_state("downloading", "Downloading title.keys...");
        okt = fetch_keys_file(req->title_url, EGL_KEYS "/title.keys.tmp");
        if (okt == 0) {
            if (keys_file_is_archive(EGL_KEYS "/title.keys.tmp")) {
                keys_set_state("extracting", "Extracting keys from archive...");
                if (rename(EGL_KEYS "/title.keys.tmp", arc_tmp) == 0) {
                    int extract_p = want_prod && !req->prod_url[0] && !got_prod_from_zip;
                    int gp = 0, gt = 0;
                    if (install_keys_from_archive(arc_tmp, extract_p, 1,
                                                  &okp, &okt, &gp, &gt, &kept_newer_prod) == 0) {
                        if (gt) got_title_from_zip = 1;
                        else okt = -1;
                        if (gp) got_prod_from_zip = 1;
                    } else {
                        okt = -1;
                    }
                } else {
                    unlink(EGL_KEYS "/title.keys.tmp");
                    okt = -1;
                }
            } else {
                okt = install_title_keys_tmp(EGL_KEYS "/title.keys.tmp");
            }
        }
    }

    /* Sync keys to /data/eglantineps5/user/keys as well. */
    copy_small_file(EGL_KEYS "/prod.keys", EGL_USER_KEYS "/prod.keys");
    copy_small_file(EGL_KEYS "/title.keys", EGL_USER_KEYS "/title.keys");

    keys_inv_t final_inv;
    load_keys_inventory(&final_inv);
    int any_err = (okp < 0 || okt < 0);
    char msg[200];
    if (!any_err && (okp == 0 || okt == 0)) {
        if (resolved_ver[0]) kf_write_str(KEYS_VER_FILE, resolved_ver);
        if (resolved_hash[0]) kf_write_str(KEYS_HASH_FILE, resolved_hash);
        if (resolved_ver[0] || resolved_hash[0]) kf_remote_record(0, resolved_ver, resolved_hash);
        if (final_inv.max_master_key >= 0) {
            snprintf(msg, sizeof msg, kept_newer_prod
                     ? "Kept newer prod.keys (mk00..%02x, %d title keys)"
                     : "Keys updated (mk00..%02x, %d title keys)",
                     final_inv.max_master_key, final_inv.nrights);
        } else {
            snprintf(msg, sizeof msg, "Keys updated (%d title keys)", final_inv.nrights);
        }
    } else if (!any_err) {
        snprintf(msg, sizeof msg, "Keys already present");
    } else if (final_inv.prod_ok && final_inv.max_master_key >= 0) {
        snprintf(msg, sizeof msg, "Using local keys (mk00..%02x, %d title keys)",
                 final_inv.max_master_key, final_inv.nrights);
    } else {
        snprintf(msg, sizeof msg, "Key download failed (%s/%s)",
                 okp < 0 ? "prod err" : (okp == 0 ? "prod ok" : "prod skip"),
                 okt < 0 ? "title err" : (okt == 0 ? "title ok" : "title skip"));
    }
    int last_ok = !any_err ? 1 : (final_inv.prod_ok ? 1 : 0);
    free_keys_inventory(&final_inv);
    slog("keys: prod.keys %s, title.keys %s (%s)",
         okp < 0 ? "FAILED" : (okp == 0 ? "ok" : "skip"),
         okt < 0 ? "FAILED" : (okt == 0 ? "ok" : "skip"), msg);

    pthread_mutex_lock(&g_keys_lock);
    g_keys_last_ok = last_ok;
    snprintf(g_keys_state, sizeof g_keys_state, "%s", any_err ? "error" : "done");
    snprintf(g_keys_msg, sizeof g_keys_msg, "%s", msg);
    g_keys_fetching = 0;
    pthread_mutex_unlock(&g_keys_lock);
    free(req);
    return NULL;
}

static int keys_fetch_async(const char* prod_url_in, const char* title_url_in, const char* zip_url_in,
                            int force, char* err, size_t errcap) {
    keys_fw_urls_t u;
    resolve_keys_fw_urls(prod_url_in, title_url_in, zip_url_in, NULL, NULL, &u);
    if (!u.prod_keys[0] && !u.title_keys[0] && !u.keys_zip[0]) {
        if (err && errcap)
            snprintf(err, errcap, "Set prod.keys / title.keys / keys.zip in %s/keys.conf", DATA_ROOT);
        return -1;
    }
    int has_both = file_exists_min(EGL_KEYS "/prod.keys", 32) && file_exists_min(EGL_KEYS "/title.keys", 32);
    int upd_avail = 0, up_to_date = 0;
    if (!force && has_both) {
        char inst_ver[40] = {0}, inst_hash[96] = {0};
        kf_read_str(KEYS_VER_FILE, inst_ver, sizeof inst_ver);
        kf_read_str(KEYS_HASH_FILE, inst_hash, sizeof inst_hash);
        kf_remote_t r;
        pthread_mutex_lock(&g_kf_check_lock);
        r = g_kf_remote;
        pthread_mutex_unlock(&g_kf_check_lock);
        kf_compare_state(1, inst_ver, inst_hash, r.checked, r.keys_has_href, r.keys_ver, r.keys_hash,
                         &upd_avail, &up_to_date);
    }
    int eff_force = force || (has_both && upd_avail);
    int need_prod = (u.prod_keys[0] || u.keys_zip[0]) && (eff_force || !file_exists_min(EGL_KEYS "/prod.keys", 32));
    int need_title = (u.title_keys[0] || u.keys_zip[0] || (u.prod_keys[0] && ends_ci(u.prod_keys, ".zip"))) &&
                     (eff_force || !file_exists_min(EGL_KEYS "/title.keys", 32));
    if (!need_prod && !need_title) {
        keys_set_state("done", "Keys already present");
        return 0;
    }
    pthread_mutex_lock(&g_keys_lock);
    if (g_keys_fetching) {
        pthread_mutex_unlock(&g_keys_lock);
        return 0;
    }
    g_keys_fetching = 1;
    snprintf(g_keys_state, sizeof g_keys_state, "downloading");
    snprintf(g_keys_msg, sizeof g_keys_msg, "Starting keys download...");
    pthread_mutex_unlock(&g_keys_lock);

    keys_fetch_req_t* req = calloc(1, sizeof *req);
    if (!req) {
        pthread_mutex_lock(&g_keys_lock);
        g_keys_fetching = 0;
        pthread_mutex_unlock(&g_keys_lock);
        if (err && errcap) snprintf(err, errcap, "out of memory");
        return -1;
    }
    snprintf(req->prod_url, sizeof req->prod_url, "%s", u.prod_keys);
    snprintf(req->title_url, sizeof req->title_url, "%s", u.title_keys);
    snprintf(req->zip_url, sizeof req->zip_url, "%s", u.keys_zip);
    req->force = eff_force;
    pthread_t th;
    if (pthread_create(&th, NULL, fetch_keys_thread, req) != 0) {
        free(req);
        pthread_mutex_lock(&g_keys_lock);
        g_keys_fetching = 0;
        pthread_mutex_unlock(&g_keys_lock);
        if (err && errcap) snprintf(err, errcap, "could not start keys thread");
        return -1;
    }
    pthread_detach(th);
    return 1;
}

#define KEYS_CONF_HEADER "# Action Man — Keys & Firmware configuration (v1)"

static void ensure_keys_conf(void) {
    mkdir_p(DATA_ROOT);
    const char* path = DATA_ROOT "/keys.conf";
    const char* tmp = DATA_ROOT "/keys.conf.tmp";

    keys_fw_urls_t u;
    memset(&u, 0, sizeof u);
    char custom[4096];
    custom[0] = 0;
    size_t custom_len = 0;
    int existed = 0;

    FILE* rf = fopen(path, "r");
    if (rf) {
        existed = 1;
        char line[1200];
        int first = 1;
        while (fgets(line, sizeof line, rf)) {
            if (first) {
                first = 0;
                if (!strncmp(line, KEYS_CONF_HEADER, strlen(KEYS_CONF_HEADER))) {
                    fclose(rf);
                    return; /* already on v1 format; leave manual edits untouched */
                }
            }
            trim_ws(line);
            if (!line[0] || line[0] == '#') continue;
            char name[80], val[1024];
            if (sscanf(line, "%79s %1023s", name, val) == 2) {
                if (!strcmp(name, "keys.zip") && url_is_http(val)) {
                    snprintf(u.keys_zip, sizeof u.keys_zip, "%s", val);
                    continue;
                }
                if (!strcmp(name, "firmware") && url_is_http(val)) {
                    snprintf(u.firmware, sizeof u.firmware, "%s", val);
                    continue;
                }
                if (!strcmp(name, "prod.keys") && url_is_http(val)) {
                    snprintf(u.prod_keys, sizeof u.prod_keys, "%s", val);
                    continue;
                }
                if (!strcmp(name, "title.keys") && url_is_http(val)) {
                    snprintf(u.title_keys, sizeof u.title_keys, "%s", val);
                    continue;
                }
                if (!strcmp(name, "firmware_ver")) {
                    snprintf(u.firmware_ver, sizeof u.firmware_ver, "%s", val);
                    u.fw_ver_explicit = 1;
                    continue;
                }
            }
            size_t llen = strlen(line);
            if (custom_len + llen + 2 < sizeof custom) {
                memcpy(custom + custom_len, line, llen);
                custom_len += llen;
                custom[custom_len++] = '\n';
                custom[custom_len] = 0;
            }
        }
        fclose(rf);
    }

    FILE* wf = fopen(tmp, "w");
    if (!wf) return;

    fprintf(wf,
        KEYS_CONF_HEADER "\n"
        "#\n"
        "# On PS5, created automatically on first launch at /data/switchstore/keys.conf.\n"
        "# Older configs without the (v1) header are migrated cleanly once, keeping\n"
        "# your existing values and commenting out unused options.\n"
        "#\n"
        "# Format: <name> <value> (one entry per line, separated by whitespace).\n"
        "# Lines starting with '#' and blank lines are ignored.\n"
        "# Re-read on every check/download — no rebuild or restart required.\n"
        "#\n"
        "# Uncomment and replace with your own URL(s):\n"
        "\n"
        "# Archive with prod.keys/title.keys, or JSON manifest with KEYS/DOWNLOAD link\n");
    if (u.keys_zip[0]) fprintf(wf, "keys.zip %s\n", u.keys_zip);
    else fputs("# keys.zip https://example.invalid/latest.json\n", wf);

    fputs("\n"
          "# Firmware ZIP, or JSON manifest with FIRMWARE/DOWNLOAD link\n"
          "# (When keys.zip and firmware share a URL, only one HTTP request is made.)\n", wf);
    if (u.firmware[0]) fprintf(wf, "firmware %s\n", u.firmware);
    else fputs("# firmware https://example.invalid/latest.json\n", wf);

    fputs("\n"
          "# Optional: direct separate URLs instead of keys.zip\n", wf);
    if (u.prod_keys[0]) fprintf(wf, "prod.keys %s\n", u.prod_keys);
    else fputs("# prod.keys https://example.invalid/prod.keys\n", wf);
    if (u.title_keys[0]) fprintf(wf, "title.keys %s\n", u.title_keys);
    else fputs("# title.keys https://example.invalid/title.keys\n", wf);

    fputs("\n"
          "# Optional: force a fixed firmware version string.\n"
          "# Leave commented out to detect dynamically from first_row.text.\n", wf);
    if (u.fw_ver_explicit && u.firmware_ver[0]) fprintf(wf, "firmware_ver %s\n", u.firmware_ver);
    else fputs("# firmware_ver 23.5.0\n", wf);

    fputs("\n"
          "# Expected JSON manifest structure (when using a manifest endpoint):\n"
          "# {\n"
          "#   \"available\": true,\n"
          "#   \"first_row\": {\n"
          "#     \"text\": \"v23.5.0 (Latest) DOWNLOAD\",\n"
          "#     \"links\": [\n"
          "#       { \"label\": \"KEYS\", \"href\": \"<url or base64 url>\" },\n"
          "#       { \"label\": \"FIRMWARE\", \"href\": \"<url or base64 url>\" }\n"
          "#     ]\n"
          "#   },\n"
          "#   \"content_hash\": \"<optional hash used for update detection>\"\n"
          "# }\n", wf);

    if (custom_len > 0) {
        fputs("\n# Preserved custom entries:\n", wf);
        fputs(custom, wf);
    }

    int err = ferror(wf);
    if (fclose(wf) != 0 || err) {
        unlink(tmp);
        return;
    }
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return;
    }
    slog("keys: %s %s", existed ? "migrated to v1 format" : "created template", path);
}

static void keys_boot_check(void) {
    ensure_keys_conf();
    keys_fw_urls_t u;
    resolve_keys_fw_urls(NULL, NULL, NULL, NULL, NULL, &u);
    int missing_prod = !file_exists_min(EGL_KEYS "/prod.keys", 32) && (u.prod_keys[0] || u.keys_zip[0]);
    int missing_title = !file_exists_min(EGL_KEYS "/title.keys", 32) &&
                        (u.title_keys[0] || u.keys_zip[0] || (u.prod_keys[0] && ends_ci(u.prod_keys, ".zip")));
    if (!missing_prod && !missing_title) return;
    char err[200] = {0};
    if (keys_fetch_async(NULL, NULL, NULL, 0, err, sizeof err) > 0)
        slog("keys: missing key file(s) - downloading from configured source");
}

static int count_firmware_ncas(void) {
    DIR* d = opendir(EGL_FW);
    if (!d) return 0;
    int n = 0;
    struct dirent* e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        if (!ends_ci(e->d_name, ".nca")) continue;
        char p[600];
        snprintf(p, sizeof p, "%s/%s", EGL_FW, e->d_name);
        struct stat st;
        if (stat(p, &st) == 0 && S_ISREG(st.st_mode)) n++;
    }
    closedir(d);
    return n;
}

static void read_fw_version(char* out, size_t cap) {
    out[0] = 0;
    FILE* f = fopen(FW_VER_FILE, "r");
    if (!f) return;
    if (fgets(out, (int)cap, f)) trim_ws(out);
    fclose(f);
}

static void fw_set_state(const char* st, const char* msg) {
    pthread_mutex_lock(&g_fw_lock);
    snprintf(g_fw_state, sizeof g_fw_state, "%s", st ? st : "idle");
    snprintf(g_fw_msg, sizeof g_fw_msg, "%s", msg ? msg : "");
    pthread_mutex_unlock(&g_fw_lock);
}

static void fw_status_json(cJSON* o) {
    keys_fw_urls_t u;
    resolve_keys_fw_urls(NULL, NULL, NULL, NULL, NULL, &u);
    int ncas = count_firmware_ncas();
    char ver[40] = {0}, inst_hash[96] = {0};
    if (ncas > 0) {
        read_fw_version(ver, sizeof ver);
        kf_read_str(FW_HASH_FILE, inst_hash, sizeof inst_hash);
    }
    kf_remote_t r;
    pthread_mutex_lock(&g_kf_check_lock);
    r = g_kf_remote;
    pthread_mutex_unlock(&g_kf_check_lock);
    int upd_avail = 0, up_to_date = 0;
    kf_compare_state(ncas > 0, ver, inst_hash, r.checked, r.fw_has_href, r.fw_ver, r.fw_hash,
                     &upd_avail, &up_to_date);
    cJSON_AddBoolToObject(o, "installed", ncas > 0);
    cJSON_AddNumberToObject(o, "ncaCount", ncas);
    cJSON_AddStringToObject(o, "version", ver);
    cJSON_AddStringToObject(o, "remoteVersion", r.fw_ver);
    cJSON_AddBoolToObject(o, "checking", r.checking);
    cJSON_AddBoolToObject(o, "updateAvailable", upd_avail);
    cJSON_AddBoolToObject(o, "upToDate", up_to_date);
    cJSON_AddBoolToObject(o, "configured", u.firmware[0] != 0);
    cJSON_AddStringToObject(o, "configPath", DATA_ROOT "/keys.conf");
    pthread_mutex_lock(&g_fw_lock);
    int stale_fw = (ncas == 0 && !g_fw_fetching && strcmp(g_fw_state, "error") != 0);
    cJSON_AddBoolToObject(o, "fetching", g_fw_fetching);
    cJSON_AddStringToObject(o, "state", stale_fw ? "idle" : g_fw_state);
    cJSON_AddStringToObject(o, "message", stale_fw ? "" : g_fw_msg);
    cJSON_AddNumberToObject(o, "got", (double)g_fw_got);
    cJSON_AddNumberToObject(o, "total", (double)g_fw_total);
    cJSON_AddNumberToObject(o, "extracted", g_fw_extracted);
    pthread_mutex_unlock(&g_fw_lock);
}

typedef struct {
    FILE* f;
    long long written;
    int write_err;
} fw_dl_t;

static size_t fw_write_cb(void* ptr, size_t size, size_t nmemb, void* ud) {
    fw_dl_t* d = (fw_dl_t*)ud;
    size_t n = size * nmemb;
    if (!n) return 0;
    size_t w = fwrite(ptr, 1, n, d->f);
    if (w != n) d->write_err = errno ? errno : EIO;
    d->written += (long long)w;
    pthread_mutex_lock(&g_fw_lock);
    g_fw_got = d->written;
    pthread_mutex_unlock(&g_fw_lock);
    return w;
}

static int fw_xfer_cb(void* p, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow) {
    (void)p; (void)ultotal; (void)ulnow;
    pthread_mutex_lock(&g_fw_lock);
    if (dltotal > 0) g_fw_total = (long long)dltotal;
    if (dlnow > 0) g_fw_got = (long long)dlnow;
    pthread_mutex_unlock(&g_fw_lock);
    return 0;
}

static void fw_clean_dir(const char* dir) {
    DIR* d = opendir(dir);
    if (d) {
        struct dirent* e;
        while ((e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            char p[700];
            snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
            unlink(p);
        }
        closedir(d);
    }
    rmdir(dir);
}

typedef struct {
    char fw_url[1024];
    char fw_ver[40];
    int fw_ver_explicit;
} fw_fetch_req_t;

static long long fw_download_to_file(const char* url, const char* dest, long* st_out,
                                     CURLcode* rc_out, int* write_err_out) {
    long st = 0;
    CURLcode rc = CURLE_FAILED_INIT;
    fw_dl_t d = {NULL, 0, 0};
    FILE* out = fopen(dest, "wb");
    char* vbuf = malloc(256 * 1024);
    if (out) {
        if (vbuf) setvbuf(out, vbuf, _IOFBF, 256 * 1024);
        d.f = out;
        CURL* c = curl_new();
        if (c) {
            curl_common(c, 900);
            curl_easy_setopt(c, CURLOPT_MAXREDIRS, 8L);
            curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 10240L);
            curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 45L);
            curl_easy_setopt(c, CURLOPT_URL, url);
            curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, fw_write_cb);
            curl_easy_setopt(c, CURLOPT_WRITEDATA, &d);
            curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
            curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, fw_xfer_cb);
            slog("firmware: downloading %s", url);
            rc = curl_easy_perform(c);
            curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &st);
            curl_dispose(c);
        }
        if (fclose(out) != 0 && !d.write_err) d.write_err = errno ? errno : EIO;
    }
    free(vbuf);
    if (st_out) *st_out = st;
    if (rc_out) *rc_out = rc;
    if (write_err_out) *write_err_out = d.write_err;
    struct stat fst;
    return (stat(dest, &fst) == 0) ? (long long)fst.st_size : 0;
}

static void* fetch_firmware_thread(void* arg) {
    fw_fetch_req_t* req = (fw_fetch_req_t*)arg;
    char fw_ver[40];
    snprintf(fw_ver, sizeof fw_ver, "%s", req->fw_ver[0] ? req->fw_ver : FW_DEFAULT_VER);
    char start_msg[200];
    snprintf(start_msg, sizeof start_msg, "Downloading firmware %s...", fw_ver);
    fw_set_state("downloading", start_msg);

    mkdir_p(DL_DIR);
    mkdir_p(EGL_FW);
    const char* zip_part = DL_DIR "/firmware.zip.part";
    const char* stage = EGL_FW ".staging";
    unlink(zip_part);
    fw_clean_dir(stage);

    long st = 0;
    CURLcode rc = CURLE_FAILED_INIT;
    int write_err = 0;
    char detected_hash[96] = {0};
    long long zsz = fw_download_to_file(req->fw_url, zip_part, &st, &rc, &write_err);

    if (rc == CURLE_OK && st == 200 && !write_err && zsz > 0 && zsz <= 256 * 1024 && !dl_file_magic_ok(zip_part)) {
        char* jbuf = malloc((size_t)zsz + 1);
        if (jbuf) {
            FILE* jf = fopen(zip_part, "rb");
            size_t jlen = jf ? fread(jbuf, 1, (size_t)zsz, jf) : 0;
            if (jf) fclose(jf);
            jbuf[jlen] = 0;
            char next_url[1024], detected_ver[40];
            if (json_extract_links_href(jbuf, jlen, "FIRMWARE", next_url, sizeof next_url,
                                        detected_ver, sizeof detected_ver,
                                        detected_hash, sizeof detected_hash)) {
                if (!req->fw_ver_explicit && detected_ver[0])
                    snprintf(fw_ver, sizeof fw_ver, "%s", detected_ver);
                slog("firmware: resolved download href from JSON response (ver=%s)", fw_ver);
                pthread_mutex_lock(&g_fw_lock);
                g_fw_got = 0;
                g_fw_total = 0;
                pthread_mutex_unlock(&g_fw_lock);
                snprintf(start_msg, sizeof start_msg, "Downloading firmware %s...", fw_ver);
                fw_set_state("downloading", start_msg);
                unlink(zip_part);
                zsz = fw_download_to_file(next_url, zip_part, &st, &rc, &write_err);
            }
            free(jbuf);
        }
    }

    if (rc != CURLE_OK || st != 200 || write_err || zsz < FW_MIN_BYTES) {
        char msg[200];
        snprintf(msg, sizeof msg, "Firmware download failed (%s HTTP %ld)", curl_easy_strerror(rc), st);
        slog("firmware: download failed rc=%d (%s) http=%ld err=%d size=%lld",
             (int)rc, curl_easy_strerror(rc), st, write_err, zsz);
        unlink(zip_part);
        fw_set_state("error", msg);
        goto done;
    }
    if (!dl_file_magic_ok(zip_part)) {
        unlink(zip_part);
        fw_set_state("error", "Downloaded file is not a valid archive");
        slog("firmware: downloaded file rejected by magic check");
        goto done;
    }

    g_fw_extracted = 0;
    fw_set_state("extracting", "Installing firmware NCAs...");
    slog("firmware: extracting %.1f MB archive", (double)zsz / (1024.0 * 1024.0));

    char err[200] = {0};
    int nca_cnt = extract_firmware_archive(zip_part, stage, &g_fw_extracted, err, sizeof err);
    unlink(zip_part);

    if (nca_cnt < FW_MIN_NCAS) {
        fw_clean_dir(stage);
        char msg[200];
        snprintf(msg, sizeof msg, "%s", err[0] ? err : "Firmware archive did not contain enough NCAs");
        slog("firmware: extract failed (%s, count=%d)", msg, nca_cnt);
        fw_set_state("error", msg);
        goto done;
    }

    /* Replace old NCAs with freshly staged NCAs atomically per directory. */
    DIR* oldd = opendir(EGL_FW);
    if (oldd) {
        struct dirent* e;
        while ((e = readdir(oldd))) {
            if (e->d_name[0] == '.' || !ends_ci(e->d_name, ".nca")) continue;
            char p[700];
            snprintf(p, sizeof p, "%s/%s", EGL_FW, e->d_name);
            unlink(p);
        }
        closedir(oldd);
    }

    int moved = 0;
    DIR* sd = opendir(stage);
    if (sd) {
        struct dirent* e;
        while ((e = readdir(sd))) {
            if (e->d_name[0] == '.' || !ends_ci(e->d_name, ".nca")) continue;
            char src[700], dst[700];
            snprintf(src, sizeof src, "%s/%s", stage, e->d_name);
            snprintf(dst, sizeof dst, "%s/%s", EGL_FW, e->d_name);
            if (rename(src, dst) == 0) moved++;
        }
        closedir(sd);
    }
    fw_clean_dir(stage);

    mkdir_p(DATA_ROOT);
    FILE* vf = fopen(FW_VER_FILE, "w");
    if (vf) {
        fprintf(vf, "%s\n", fw_ver);
        fclose(vf);
    }
    if (detected_hash[0]) kf_write_str(FW_HASH_FILE, detected_hash);
    if (fw_ver[0] || detected_hash[0]) kf_remote_record(1, fw_ver, detected_hash);
    {
        char msg[200];
        snprintf(msg, sizeof msg, "Firmware %s installed (%d NCAs)", fw_ver, moved);
        slog("firmware: installed %d NCAs into %s (version %s)", moved, EGL_FW, fw_ver);
        fw_set_state("done", msg);
    }
done:
    free(req);
    pthread_mutex_lock(&g_fw_lock);
    g_fw_fetching = 0;
    pthread_mutex_unlock(&g_fw_lock);
    return NULL;
}

static int firmware_fetch_async(const char* fw_url_in, const char* fw_ver_in, char* err, size_t errcap) {
    keys_fw_urls_t u;
    resolve_keys_fw_urls(NULL, NULL, NULL, fw_url_in, fw_ver_in, &u);
    if (!u.firmware[0]) {
        if (err && errcap)
            snprintf(err, errcap, "Set firmware in %s/keys.conf", DATA_ROOT);
        return -1;
    }
    pthread_mutex_lock(&g_fw_lock);
    if (g_fw_fetching) {
        pthread_mutex_unlock(&g_fw_lock);
        return 0;
    }
    g_fw_fetching = 1;
    g_fw_got = 0;
    g_fw_total = 0;
    g_fw_extracted = 0;
    snprintf(g_fw_state, sizeof g_fw_state, "downloading");
    snprintf(g_fw_msg, sizeof g_fw_msg, "Starting firmware download...");
    pthread_mutex_unlock(&g_fw_lock);

    fw_fetch_req_t* req = calloc(1, sizeof *req);
    if (!req) {
        pthread_mutex_lock(&g_fw_lock);
        g_fw_fetching = 0;
        pthread_mutex_unlock(&g_fw_lock);
        if (err && errcap) snprintf(err, errcap, "out of memory");
        return -1;
    }
    snprintf(req->fw_url, sizeof req->fw_url, "%s", u.firmware);
    snprintf(req->fw_ver, sizeof req->fw_ver, "%s", u.firmware_ver);
    req->fw_ver_explicit = u.fw_ver_explicit;
    pthread_t th;
    if (pthread_create(&th, NULL, fetch_firmware_thread, req) != 0) {
        free(req);
        pthread_mutex_lock(&g_fw_lock);
        g_fw_fetching = 0;
        pthread_mutex_unlock(&g_fw_lock);
        if (err && errcap) snprintf(err, errcap, "could not start firmware thread");
        return -1;
    }
    pthread_detach(th);
    return 1;
}

/* ------------------------------------------------------------------ HTTP server */

static int send_all_fd(int fd, const char* data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, data + off, len - off, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

/* Per-open-socket gzip flag (set by the connection thread before handle_api).
   A fixed table avoids TLS, which the title runtime does not provide. */
static unsigned char g_fd_gzip[4096];

static void respond(int fd, int status, const char* ctype, const char* body, size_t len) {
    unsigned char* gz = NULL;
    size_t gzlen = 0;
    int want_gzip = (fd >= 0 && fd < (int)sizeof g_fd_gzip && g_fd_gzip[fd]);
    /* Shrink JSON page responses (catalog/detail/status) when the caller
       advertises gzip. The app decompresses transparently. */
    if (want_gzip && status == 200 && body && len > 512 && ctype && strstr(ctype, "json")) {
        z_stream zs;
        memset(&zs, 0, sizeof zs);
        if (deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) == Z_OK) {
            uLong bound = deflateBound(&zs, (uLong)len);
            gz = (unsigned char*)malloc(bound ? bound : 1);
            if (gz) {
                zs.next_in = (Bytef*)body;
                zs.avail_in = (uInt)len;
                zs.next_out = gz;
                zs.avail_out = (uInt)bound;
                if (deflate(&zs, Z_FINISH) == Z_STREAM_END) gzlen = (size_t)zs.total_out;
                else { free(gz); gz = NULL; }
            }
            deflateEnd(&zs);
        }
    }
    char head[640];
    int hl;
    if (gz) {
        hl = snprintf(head, sizeof head,
                      "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Encoding: gzip\r\nContent-Length: %zu\r\nConnection: close\r\nCache-Control: no-store\r\n\r\n",
                      status, status == 200 ? "OK" : status == 404 ? "Not Found" : status == 400 ? "Bad Request" : "Error",
                      ctype, gzlen);
        send_all_fd(fd, head, (size_t)hl);
        if (gzlen) send_all_fd(fd, (const char*)gz, gzlen);
        free(gz);
    } else {
        hl = snprintf(head, sizeof head,
                      "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: close\r\nCache-Control: no-store\r\n\r\n",
                      status, status == 200 ? "OK" : status == 404 ? "Not Found" : status == 400 ? "Bad Request" : "Error",
                      ctype, len);
        send_all_fd(fd, head, (size_t)hl);
        if (len) send_all_fd(fd, body, len);
    }
}

static void respond_json(int fd, int status, cJSON* root) {
    char* s = cJSON_PrintUnformatted(root);
    respond(fd, status, "application/json", s ? s : "{}", s ? strlen(s) : 2);
    free(s);
}

static void respond_err(int fd, int status, const char* msg) {
    cJSON* o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "error", msg ? msg : "error");
    respond_json(fd, status, o);
    cJSON_Delete(o);
}

static char* query_param(const char* query, const char* key, char* out, size_t cap) {
    out[0] = 0;
    if (!query) return out;
    size_t kl = strlen(key);
    const char* p = query;
    while (p && *p) {
        if (!strncmp(p, key, kl) && p[kl] == '=') {
            const char* v = p + kl + 1;
            const char* e = strchr(v, '&');
            size_t n = e ? (size_t)(e - v) : strlen(v);
            if (n >= cap) n = cap - 1;
            memcpy(out, v, n);
            out[n] = 0;
            char dec[512];
            url_decode(out, dec, sizeof dec);
            snprintf(out, cap, "%s", dec);
            return out;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return out;
}

static void handle_api(int fd, const char* method, const char* path, const char* query, const char* body, size_t bodylen) {
    if (!strcmp(path, "/api/diag/status")) {
        cJSON* o = cJSON_CreateObject();
        pthread_mutex_lock(&g_diag_lock);
        cJSON_AddNumberToObject(o, "lastUploadMs", (double)g_diag_last_ms);
        cJSON_AddStringToObject(o, "info", g_diag_last_info);
        pthread_mutex_unlock(&g_diag_lock);
        cJSON_AddStringToObject(o, "topic", DIAG_TOPIC);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/diag/upload") && !strcmp(method, "POST")) {
        char reason[40] = "api";
        if (body && bodylen) {
            cJSON* root = cJSON_ParseWithLength(body, bodylen);
            if (root) {
                const char* r = js(root, "reason");
                if (r && *r) {
                    size_t n = 0;
                    for (; r[n] && n + 1 < sizeof reason; n++) {
                        char c = r[n];
                        reason[n] = ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                                     c == '-' || c == '_') ? c : '_';
                    }
                    reason[n] = 0;
                    if (!reason[0]) snprintf(reason, sizeof reason, "api");
                }
                cJSON_Delete(root);
            }
        }
        diag_trigger_async(reason);
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddBoolToObject(o, "started", 1);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/update/status")) {
        cJSON* o = cJSON_CreateObject();
        update_json_fields(o);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/update/check") && !strcmp(method, "POST")) {
        int started = update_trigger_check();
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "started", started ? 1 : 0);
        update_json_fields(o);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/update/install") && !strcmp(method, "POST")) {
        int accepted = update_trigger_install();
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", accepted ? 1 : 0);
        cJSON_AddBoolToObject(o, "started", accepted ? 1 : 0);
        if (!accepted) cJSON_AddStringToObject(o, "error", "no update ready to install");
        update_json_fields(o);
        respond_json(fd, accepted ? 200 : 409, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/jobs")) {
        cJSON* o = cJSON_CreateObject();
        cJSON* arr = cJSON_CreateArray();
        pthread_mutex_lock(&g_jobs_lock);
        for (int i = 0; i < MAX_JOBS; i++) {
            if (!g_jobs[i].used) continue;
            cJSON* jj = job_json_locked(&g_jobs[i]);
            cJSON_AddItemToArray(arr, jj);
        }
        pthread_mutex_unlock(&g_jobs_lock);
        cJSON_AddItemToObject(o, "jobs", arr);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/drives")) {
        if (!strcmp(method, "POST")) {
            cJSON* root = cJSON_ParseWithLength(body ? body : "", bodylen);
            drive_t d;
            int ok = root && drive_from_key(js(root, "default"), &d) == 0;
            cJSON_Delete(root);
            if (!ok) { respond_err(fd, 400, "unknown drive"); return; }
            if (!drive_online(&d)) { respond_err(fd, 409, "that drive is not connected"); return; }
            if (default_drive_set(d.key) != 0) { respond_err(fd, 500, "could not save the choice"); return; }
            slog("drives: downloads now go to %s (%s)", d.label, d.games);
        }
        drive_t def;
        default_drive_get(&def);
        cJSON* o = cJSON_CreateObject();
        cJSON* arr = cJSON_AddArrayToObject(o, "drives");
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddStringToObject(o, "default", def.key);
        cJSON_AddStringToObject(o, "defaultLabel", def.label);
        for (int i = 0; i < DRIVE_COUNT; i++) {
            drive_t d;
            if (drive_from_key(DRIVE_KEYS[i], &d) != 0 || !drive_online(&d)) continue;
            double free_b, total_b;
            drive_space(&d, &free_b, &total_b);
            cJSON* it = cJSON_CreateObject();
            cJSON_AddStringToObject(it, "key", d.key);
            cJSON_AddStringToObject(it, "label", d.label);
            cJSON_AddStringToObject(it, "path", d.games);
            cJSON_AddNumberToObject(it, "free", free_b);
            cJSON_AddNumberToObject(it, "total", total_b);
            cJSON_AddItemToArray(arr, it);
        }
        /* ?wp=&kind=&id=&title=: what that catalogue entry already has on disk */
        char wp_s[16], kind[12], id_s[20], title[800];
        int wp = atoi(query_param(query, "wp", wp_s, sizeof wp_s));
        query_param(query, "kind", kind, sizeof kind);
        lib_ref_t* refs = wp > 0 ? calloc(64, sizeof *refs) : NULL;
        if (refs) {
            cJSON* have = cJSON_AddArrayToObject(o, "existing");
            int can = 0, by_name;
            unsigned long long id = strtoull(query_param(query, "id", id_s, sizeof id_s), NULL, 16);
            query_param(query, "title", title, sizeof title);
            int n = lib_matches(wp, kind, id, title, refs, 64, &by_name);
            for (int i = 0; i < n; i++) {
                if (refs[i].id && !by_name) can = 1;
                cJSON* it = cJSON_CreateObject();
                cJSON_AddStringToObject(it, "name", refs[i].name);
                cJSON_AddStringToObject(it, "drive", refs[i].label);
                cJSON_AddItemToArray(have, it);
            }
            cJSON_AddBoolToObject(o, "canReplace", can);
            cJSON_AddBoolToObject(o, "byName", by_name);
            free(refs);
        }
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/shutdown")) {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
#ifdef SWITCHD_INPROC
        /* Inside the app process _exit() would kill the UI too. The title owns
           the service lifetime here, so shutdown is acknowledged and ignored. */
        slog("shutdown requested (in-process service stays with the app)");
#else
        slog("shutdown requested");
        _exit(0);
#endif
    }
    if (!strcmp(path, "/api/status")) {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "service", "switchd");
        cJSON_AddStringToObject(o, "version", SVC_VERSION);
        pthread_mutex_lock(&g_cat_lock);
        /* The catalogue is NOT gated on verification: a crawled game is visible
           immediately (check 0/3 pending, 1 verified) and only games proved
           undownloadable on the console (check 2) are hidden. Gating on
           check==1 left fresh consoles stuck on "Checking game links on
           console" with 0 games whenever the background check was slow or a
           source was rate-limiting. */
        int count = 0, pending = 0, excluded = 0, total = g_ngames;
        for (int i = 0; i < g_ngames; i++) {
            if (g_games[i].check == 2) excluded++;
            else count++;
            if (g_games[i].check == 0 || g_games[i].check == 3) pending++;
        }
        pthread_mutex_unlock(&g_cat_lock);
        cJSON_AddNumberToObject(o, "catalog", count);
        cJSON_AddNumberToObject(o, "catalogTotal", total);
        cJSON_AddNumberToObject(o, "verifyPending", pending);
        cJSON_AddNumberToObject(o, "verifyExcluded", excluded);
        cJSON_AddBoolToObject(o, "verifying", pending > 0);
        cJSON_AddBoolToObject(o, "crawling", g_crawling != 0);
        cJSON_AddNumberToObject(o, "crawlPage", g_crawl_page);
        cJSON_AddNumberToObject(o, "crawlPages", g_crawl_pages);
        cJSON_AddNumberToObject(o, "crawlTotal", g_crawl_total);
        cJSON_AddBoolToObject(o, "crawlRetrying", g_crawl_retrying != 0);
        cJSON_AddStringToObject(o, "crawlError", g_crawl_err);
        pthread_mutex_lock(&g_lib_lock);
        int inst = g_ninstalled;
        pthread_mutex_unlock(&g_lib_lock);
        cJSON_AddNumberToObject(o, "installed", inst);
        cJSON_AddNumberToObject(o, "freeBytes", g_free_bytes);
        cJSON_AddNumberToObject(o, "totalBytes", g_total_bytes);
        {
            pthread_mutex_lock(&g_upd_lock);
            int show_notes = !strcmp(g_upd_state, "available") || !strcmp(g_upd_state, "ready");
            cJSON_AddStringToObject(o, "updateState", g_upd_state);
            cJSON_AddStringToObject(o, "updateVersion", g_upd_version);
            cJSON_AddStringToObject(o, "updateMessage", g_upd_message);
            cJSON_AddNumberToObject(o, "updateGot", g_upd_got);
            cJSON_AddNumberToObject(o, "updateTotal", g_upd_total);
            /* Only ship the release notes while they are relevant (the status
               poll runs every few seconds). */
            cJSON_AddStringToObject(o, "updateNotes", show_notes ? g_upd_notes : "");
            pthread_mutex_unlock(&g_upd_lock);
        }
        {
            int busy = 0;
            pthread_mutex_lock(&g_jobs_lock);
            for (int bi = 0; bi < MAX_JOBS; bi++) {
                if (!g_jobs[bi].used) continue;
                int bs = g_jobs[bi].state;
                if (bs == JS_NONE || bs == JS_BROWSER || bs == JS_DOWNLOADING || bs == JS_EXTRACTING ||
                    bs == JS_PAUSED)
                    busy++;
            }
            pthread_mutex_unlock(&g_jobs_lock);
            cJSON_AddNumberToObject(o, "busyJobs", busy);
        }
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/categories")) {
        cJSON* o = cJSON_CreateObject();
        cJSON* arr = cJSON_CreateArray();
        int counts[CAT_COUNT] = {0};
        int total = 0;
        pthread_mutex_lock(&g_cat_lock);
        for (int i = 0; i < g_ngames; i++) {
            if (g_games[i].check == 2) continue; /* only proved-undownloadable games are hidden */
            total++;
            for (int b = 0; b < CAT_COUNT; b++)
                if (g_games[i].catmask & (1u << b)) counts[b]++;
        }
        pthread_mutex_unlock(&g_cat_lock);
        cJSON* all = cJSON_CreateObject();
        cJSON_AddNumberToObject(all, "id", 0);
        cJSON_AddStringToObject(all, "name", "All Games");
        cJSON_AddNumberToObject(all, "count", total);
        cJSON_AddItemToArray(arr, all);
        cJSON* recent = cJSON_CreateObject();
        cJSON_AddNumberToObject(recent, "id", -1);
        cJSON_AddStringToObject(recent, "name", "Recently Added");
        cJSON_AddNumberToObject(recent, "count", total);
        cJSON_AddItemToArray(arr, recent);
        for (int b = 0; b < CAT_COUNT; b++) {
            if (!counts[b]) continue;
            cJSON* c = cJSON_CreateObject();
            cJSON_AddNumberToObject(c, "id", g_cats[b].id);
            cJSON_AddStringToObject(c, "name", g_cats[b].name);
            cJSON_AddNumberToObject(c, "count", counts[b]);
            cJSON_AddItemToArray(arr, c);
        }
        cJSON_AddItemToObject(o, "items", arr);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/catalog")) {
        char cat_s[32], sort_s[16], off_s[16], lim_s[16], q[160];
        query_param(query, "cat", cat_s, sizeof cat_s);
        query_param(query, "sort", sort_s, sizeof sort_s);
        query_param(query, "offset", off_s, sizeof off_s);
        query_param(query, "limit", lim_s, sizeof lim_s);
        query_param(query, "q", q, sizeof q);
        int cat = cat_s[0] ? atoi(cat_s) : 0;
        int offset = off_s[0] ? atoi(off_s) : 0;
        int limit = lim_s[0] ? atoi(lim_s) : 60;
        if (limit <= 0 || limit > 120) limit = 60;
        if (offset < 0) offset = 0;
        int sortmode = 0; /* 0 az, 1 za, 2 new */
        if (!strcasecmp(sort_s, "za")) sortmode = 1;
        else if (!strcasecmp(sort_s, "new") || cat == -1) sortmode = 2;
        int bit = -1;
        if (cat > 0) bit = cat_bit(cat);
        int* idx = NULL;
        int nidx = 0;
        pthread_mutex_lock(&g_cat_lock);
        idx = malloc(sizeof(int) * (size_t)(g_ngames > 0 ? g_ngames : 1));
        if (idx) {
            for (int i = 0; i < g_ngames; i++) {
                if (g_games[i].check == 2) continue; /* hide only games proved undownloadable on console */
                if (bit >= 0 && !(g_games[i].catmask & (1u << bit))) continue;
                if (q[0] && !strcasestr(g_games[i].title, q)) continue;
                idx[nidx++] = i;
            }
        }
        /* sort with a simple global pointer for qsort (single-threaded under lock) */
        extern game_t* g_sort_games;
        g_sort_games = g_games;
        int cmpmode = sortmode;
        /* nested comparator via qsort_r is not portable; use insertion? 9.6k qsort with static globals protected by lock */
        struct cmp_ctx { int mode; } ctx = {cmpmode};
        (void)ctx;
        /* define comparator as file-static using globals: */
        extern int catalog_cmp(const void* a, const void* b);
        extern int g_catalog_sort_mode;
        g_catalog_sort_mode = cmpmode;
        qsort(idx, (size_t)nidx, sizeof(int), catalog_cmp);
        cJSON* o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "total", nidx);
        cJSON_AddNumberToObject(o, "offset", offset);
        cJSON* items = cJSON_CreateArray();
        for (int k = offset; k < nidx && k < offset + limit; k++) {
            game_t* g = &g_games[idx[k]];
            cJSON* it = cJSON_CreateObject();
            cJSON_AddNumberToObject(it, "id", g->wp_id);
            cJSON_AddNumberToObject(it, "media", g->media_id);
            cJSON_AddStringToObject(it, "title", g->title);
            cJSON_AddStringToObject(it, "date", g->date);
            cJSON_AddStringToObject(it, "fmt", g->formats);
            cJSON_AddStringToObject(it, "src", src_label(gid_src(g->wp_id)));
            cJSON_AddBoolToObject(it, "ready", g->installed != 0);
            cJSON_AddItemToArray(items, it);
        }
        cJSON_AddItemToObject(o, "items", items);
        pthread_mutex_unlock(&g_cat_lock);
        free(idx);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strncmp(path, "/api/cover/", 11)) {
        int media_id = atoi(path + 11);
        if (media_id <= 0) { respond_err(fd, 400, "bad cover id"); return; }
        char err[128] = {0};
        if (fetch_cover_to_cache(media_id, err, sizeof err) != 0) {
            respond_err(fd, 404, err);
            return;
        }
        char cpath[512];
        snprintf(cpath, sizeof cpath, "%s/%d.img", COVERS_DIR, media_id);
        FILE* f = fopen(cpath, "rb");
        if (!f) { respond_err(fd, 404, "cover missing"); return; }
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (sz <= 0 || sz > 8 * 1024 * 1024) { fclose(f); respond_err(fd, 404, "bad cover file"); return; }
        char* buf = malloc((size_t)sz);
        size_t rd = buf ? fread(buf, 1, (size_t)sz, f) : 0;
        fclose(f);
        if (!buf || rd != (size_t)sz) { free(buf); respond_err(fd, 500, "read cover failed"); return; }
        const char* ct = "image/webp";
        if (sz > 4 && buf[0] == (char)0x89 && buf[1] == 'P') ct = "image/png";
        else if (sz > 3 && buf[0] == (char)0xFF && buf[1] == (char)0xD8) ct = "image/jpeg";
        respond(fd, 200, ct, buf, (size_t)sz);
        free(buf);
        return;
    }
    if (!strncmp(path, "/api/game/", 10)) {
        int wp_id = atoi(path + 10);
        if (wp_id <= 0) { respond_err(fd, 400, "bad game id"); return; }
        int refresh = query && strstr(query, "refresh=1") != NULL;
        int status = 200;
        char* out = build_game_detail_json(wp_id, refresh, &status);
        if (!out) { respond_err(fd, status, "the game page could not be loaded"); return; }
        cJSON* parsed = cJSON_ParseWithLength(out, strlen(out));
        free(out);
        if (parsed) {
            cJSON_DeleteItemFromObjectCaseSensitive(parsed, "installed");
            cJSON_AddBoolToObject(parsed, "installed", is_installed(wp_id));
            /* also reorder options from older cached pages (written before
               game-first ordering existed) */
            cJSON* popts = cJSON_GetObjectItemCaseSensitive(parsed, "options");
            if (popts && cJSON_IsArray(popts)) {
                /* Drop options served from an old cached page that were parsed
                   before the console host filter existed (e.g. DataNodes-only
                   updates) - those can never be downloaded on the console and
                   only fail after the user taps them. */
                for (int i = cJSON_GetArraySize(popts) - 1; i >= 0; i--) {
                    cJSON* oit = cJSON_GetArrayItem(popts, i);
                    const char* oh = oit ? js(oit, "host") : NULL;
                    if (!oh || !host_console_ok(oh)) cJSON_DeleteItemFromArray(popts, i);
                }
                cJSON* dup = cJSON_Duplicate(popts, 1);
                if (dup) {
                    cJSON* ordered = order_options_game_first(dup);
                    if (ordered) cJSON_ReplaceItemInObjectCaseSensitive(parsed, "options", ordered);
                }
            }
            respond_json(fd, 200, parsed);
            cJSON_Delete(parsed);
        } else {
            respond_err(fd, 500, "bad detail json");
        }
        return;
    }
    if (!strcmp(path, "/api/download") && !strcmp(method, "POST")) {
        cJSON* root = cJSON_ParseWithLength(body ? body : "", bodylen);
        if (!root) { respond_err(fd, 400, "bad json"); return; }
        int wp_id = ji(root, "wpId", 0);
        const char* title = js(root, "title");
        const char* url = js(root, "url");
        const char* host = js(root, "host");
        const char* kind = js(root, "kind");
        const char* fname = js(root, "filename");
        char err[200] = {0};
        int id = create_job(wp_id, title, url, host, kind, fname, js(root, "drive"),
                            cJSON_IsTrue(cJSON_GetObjectItem(root, "replace")),
                            cJSON_GetObjectItemCaseSensitive(root, "fallbacks"), err, sizeof err);
        cJSON_Delete(root);
        if (id < 0) { respond_err(fd, 409, err); return; }
        cJSON* o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "id", id);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/test_capture") && !strcmp(method, "POST")) {
        cJSON* root = cJSON_ParseWithLength(body ? body : "", bodylen);
        if (!root) { respond_err(fd, 400, "bad json"); return; }
        const char* url = js(root, "url");
        const char* fname = js(root, "filename");
        char err[200] = {0};
        int id = create_job(900000, "Test capture", url, "test", "game", fname, "", 0, NULL, err, sizeof err);
        cJSON_Delete(root);
        if (id < 0) { respond_err(fd, 409, err); return; }
        cJSON* o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "id", id);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strncmp(path, "/api/job/", 9)) {
        int id = atoi(path + 9);
        const char* sub = strchr(path + 9, '/');
        int opened = sub && !strcmp(sub, "/opened");
        pthread_mutex_lock(&g_jobs_lock);
        job_t* j = job_by_id_locked(id);
        if (!j) { pthread_mutex_unlock(&g_jobs_lock); respond_err(fd, 404, "no such job"); return; }
        if (!strcmp(method, "POST") && opened) {
            j->dialog_opened = 1;
            pthread_mutex_unlock(&g_jobs_lock);
            cJSON* o = cJSON_CreateObject();
            cJSON_AddBoolToObject(o, "ok", 1);
            respond_json(fd, 200, o);
            cJSON_Delete(o);
            return;
        }
        cJSON* o = job_json_locked(j);
        pthread_mutex_unlock(&g_jobs_lock);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    /* forget finished downloads; the files stay where they are */
    if (!strcmp(path, "/api/jobs/clear") && !strcmp(method, "POST")) {
        pthread_mutex_lock(&g_jobs_lock);
        for (int i = 0; i < MAX_JOBS; i++) {
            int s = g_jobs[i].state;
            if (!g_jobs[i].thread_running && (s == JS_DONE || s == JS_FAILED || s == JS_CANCELLED)) g_jobs[i].used = 0;
        }
        pthread_mutex_unlock(&g_jobs_lock);
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strncmp(path, "/api/cancel/", 12)) {
        int id = atoi(path + 12);
        pthread_mutex_lock(&g_jobs_lock);
        job_t* j = job_by_id_locked(id);
        if (j) {
            j->cancel = 1;
            j->paused = 0;
            if (j->state == JS_BROWSER || j->state == JS_PAUSED || j->state == JS_NONE) {
                j->state = JS_CANCELLED;
                snprintf(j->message, sizeof j->message, "Cancelled");
            }
        }
        pthread_mutex_unlock(&g_jobs_lock);
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", j != NULL);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strncmp(path, "/api/pause/", 11)) {
        int id = atoi(path + 11);
        pthread_mutex_lock(&g_jobs_lock);
        job_t* j = job_by_id_locked(id);
        int ok = 0;
        if (j) {
            int s = j->state;
            if (s == JS_NONE || s == JS_BROWSER || s == JS_DOWNLOADING || s == JS_PAUSED) {
                j->paused = 1;
                if (s == JS_BROWSER || s == JS_DOWNLOADING) {
                    j->state = JS_PAUSED;
                    snprintf(j->message, sizeof j->message, "Paused");
                }
                ok = 1;
            }
        }
        pthread_mutex_unlock(&g_jobs_lock);
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", ok);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strncmp(path, "/api/resume/", 12)) {
        int id = atoi(path + 12);
        pthread_mutex_lock(&g_jobs_lock);
        job_t* j = job_by_id_locked(id);
        int ok = 0;
        if (j) {
            int s = j->state;
            if (s == JS_DONE || s == JS_FAILED || s == JS_CANCELLED) {
                ok = 0;
            } else if (j->paused) {
                j->paused = 0;
                if (s == JS_PAUSED) snprintf(j->message, sizeof j->message, "Resuming...");
                ok = 1;
            } else {
                ok = 1; /* already running */
            }
        }
        pthread_mutex_unlock(&g_jobs_lock);
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", ok);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/library/delete") && !strcmp(method, "POST")) {
        /* delete one file from the Eglantine roms/updates folder (Library tab) */
        cJSON* root = (body && bodylen) ? cJSON_ParseWithLength(body, bodylen) : NULL;
        if (!root) { respond_err(fd, 400, "bad json"); return; }
        const char* dir = js(root, "dir");
        const char* name = js(root, "name");
        char base[128], dtoken[16];
        drive_t drv;
        int dir_ok = lib_dir_resolve(dir, base, sizeof base, &drv) == 0;
        size_t nl = strlen(name);
        int name_ok = nl > 0 && nl < 200 && strcmp(name, ".") && strcmp(name, "..") &&
                      !strchr(name, '/') && !strchr(name, '\\');
        /* on other drives only listed game files can be deleted */
        if (dir_ok && strcmp(drv.key, "data") && (!is_rom_file(name) || !drive_online(&drv))) name_ok = 0;
        if (!dir_ok || !name_ok) {
            cJSON_Delete(root);
            respond_err(fd, 400, "bad library entry");
            return;
        }
        snprintf(dtoken, sizeof dtoken, "%s", dir);
        char p[700];
        snprintf(p, sizeof p, "%s/%s", base, name);
        struct stat st;
        if (stat(p, &st) != 0 || !S_ISREG(st.st_mode)) {
            cJSON_Delete(root);
            respond_err(fd, 404, "file not found");
            return;
        }
        /* never pull a file out from under an unpack that is writing this folder */
        int extracting = 0;
        pthread_mutex_lock(&g_jobs_lock);
        for (int i = 0; i < MAX_JOBS; i++)
            if (g_jobs[i].used && g_jobs[i].state == JS_EXTRACTING) { extracting = 1; break; }
        pthread_mutex_unlock(&g_jobs_lock);
        if (extracting) {
            cJSON_Delete(root);
            respond_err(fd, 409, "an unpack is in progress - wait for it to finish");
            return;
        }
        long long freed = (long long)st.st_size;
        if (unlink(p) != 0) {
            int e = errno;
            cJSON_Delete(root);
            char msg[160];
            snprintf(msg, sizeof msg, "could not delete: %s", strerror(e));
            respond_err(fd, 500, msg);
            return;
        }
        pthread_mutex_lock(&g_libmap_lock);
        lib_after_delete(dtoken, name);
        pthread_mutex_unlock(&g_libmap_lock);
        slog("library: deleted %s (%lld bytes)", p, freed);
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddStringToObject(o, "name", name);
        cJSON_AddStringToObject(o, "dir", dtoken);
        cJSON_AddNumberToObject(o, "freed", (double)freed);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        cJSON_Delete(root);
        return;
    }
    if (!strcmp(path, "/api/library")) {
        char chk[12] = {0};
        query_param(query, "check", chk, sizeof chk);
        if (!strcmp(chk, "force") || !strcmp(chk, "2")) kf_check_async(1);
        else if (!strcmp(chk, "1")) kf_check_async(0);
        /* simple scan of the two Eglantine folders and the games folder of
           every connected drive */
        cJSON* o = cJSON_CreateObject();
        cJSON* arr = cJSON_CreateArray();
        enum { NAMED_MAX = 240 }; /* what the app lists: 120 games and 120 updates */
        lib_ref_t* refs = calloc(NAMED_MAX, sizeof *refs);
        char (*titles)[200] = calloc(NAMED_MAX, 200);
        int named = 0;
        for (int di = -1; di < DRIVE_COUNT; di++) {
            const char* token = di < 0 ? "updates" : di == 0 ? "roms" : DRIVE_KEYS[di];
            char dir[128];
            drive_t drv;
            if (lib_dir_resolve(token, dir, sizeof dir, &drv) != 0 || !drive_online(&drv)) continue;
            DIR* d = opendir(dir);
            if (!d) continue;
            struct dirent* e;
            while ((e = readdir(d))) {
                if (e->d_name[0] == '.') continue;
                char p[600];
                if (di > 0 && !is_rom_file(e->d_name)) continue;
                snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
                struct stat st;
                if (stat(p, &st) != 0 || !S_ISREG(st.st_mode)) continue;
                cJSON* f = cJSON_CreateObject();
                cJSON_AddStringToObject(f, "name", e->d_name);
                cJSON_AddNumberToObject(f, "size", (double)st.st_size);
                cJSON_AddStringToObject(f, "dir", token);
                cJSON_AddStringToObject(f, "drive", drv.label);
                char id[20];
                char inside[200];
                unsigned long long tid = file_identify(p, e->d_name, &st, inside);
                snprintf(id, sizeof id, "%016llx", tid);
                cJSON_AddStringToObject(f, "titleId", id);
                cJSON_AddItemToArray(arr, f);
                if (refs && titles && named < NAMED_MAX) {
                    lib_ref_t* r = &refs[named++]; /* same order as arr */
                    snprintf(r->token, sizeof r->token, "%s", token);
                    snprintf(r->name, sizeof r->name, "%s", e->d_name);
                    r->mtime = (long long)st.st_mtime;
                    r->id = tid;
                    snprintf(r->title, sizeof r->title, "%s", inside);
                }
            }
            closedir(d);
        }
        if (named) {
            int* wp_ids = calloc((size_t)named, sizeof(int));
            lib_titles(refs, titles, named);
            if (wp_ids) lib_wp_ids(refs, titles, wp_ids, named);
            cJSON* row = arr->child;
            for (int i = 0; i < named; i++, row = row->next) {
                if (titles[i][0]) cJSON_AddStringToObject(row, "title", titles[i]);
                if (wp_ids && wp_ids[i] > 0) cJSON_AddNumberToObject(row, "wpId", wp_ids[i]);
            }
            free(wp_ids);
        }
        free(refs);
        free(titles);
        cJSON_AddItemToObject(o, "files", arr);
        {
            cJSON* ko = cJSON_CreateObject();
            keys_status_json(ko);
            cJSON_AddItemToObject(o, "keys", ko);
            cJSON* fo = cJSON_CreateObject();
            fw_status_json(fo);
            cJSON_AddItemToObject(o, "firmware", fo);
        }
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/keys")) {
        cJSON* o = cJSON_CreateObject();
        keys_status_json(o);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/keys/fetch") && !strcmp(method, "POST")) {
        int force = 1;
        char prod_url[1024] = {0}, title_url[1024] = {0}, zip_url[1024] = {0};
        if (body && bodylen) {
            cJSON* root = cJSON_ParseWithLength(body, bodylen);
            if (root) {
                cJSON* fv = cJSON_GetObjectItemCaseSensitive(root, "force");
                if (cJSON_IsBool(fv)) force = cJSON_IsTrue(fv);
                const char* pu = js(root, "prodUrl");
                const char* tu = js(root, "titleUrl");
                const char* zu = js(root, "zipUrl");
                if (pu && *pu) snprintf(prod_url, sizeof prod_url, "%s", pu);
                if (tu && *tu) snprintf(title_url, sizeof title_url, "%s", tu);
                if (zu && *zu) snprintf(zip_url, sizeof zip_url, "%s", zu);
                cJSON_Delete(root);
            }
        }
        char err[200] = {0};
        int rc = keys_fetch_async(prod_url[0] ? prod_url : NULL, title_url[0] ? title_url : NULL,
                                  zip_url[0] ? zip_url : NULL, force, err, sizeof err);
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", rc >= 0);
        cJSON_AddBoolToObject(o, "started", rc > 0);
        if (rc < 0) cJSON_AddStringToObject(o, "error", err);
        keys_status_json(o);
        respond_json(fd, rc >= 0 ? 200 : 409, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/firmware")) {
        cJSON* o = cJSON_CreateObject();
        fw_status_json(o);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/setup/check") && !strcmp(method, "POST")) {
        int force = 0;
        if (body && bodylen) {
            cJSON* root = cJSON_ParseWithLength(body, bodylen);
            if (root) {
                cJSON* fv = cJSON_GetObjectItemCaseSensitive(root, "force");
                if (cJSON_IsBool(fv)) force = cJSON_IsTrue(fv);
                cJSON_Delete(root);
            }
        }
        int started = kf_check_async(force);
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", started >= 0);
        cJSON_AddBoolToObject(o, "started", started > 0);
        cJSON* ko = cJSON_CreateObject();
        keys_status_json(ko);
        cJSON_AddItemToObject(o, "keys", ko);
        cJSON* fo = cJSON_CreateObject();
        fw_status_json(fo);
        cJSON_AddItemToObject(o, "firmware", fo);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/firmware/fetch") && !strcmp(method, "POST")) {
        int force = 1;
        char fw_url[1024] = {0}, fw_ver[40] = {0};
        if (body && bodylen) {
            cJSON* root = cJSON_ParseWithLength(body, bodylen);
            if (root) {
                cJSON* fv = cJSON_GetObjectItemCaseSensitive(root, "force");
                if (cJSON_IsBool(fv)) force = cJSON_IsTrue(fv);
                const char* fu = js(root, "url");
                const char* fver = js(root, "version");
                if (fu && *fu) snprintf(fw_url, sizeof fw_url, "%s", fu);
                if (fver && *fver) snprintf(fw_ver, sizeof fw_ver, "%s", fver);
                cJSON_Delete(root);
            }
        }
        if (!force && !fw_url[0]) {
            int ncas = count_firmware_ncas();
            if (ncas > 0) {
                char inst_ver[40] = {0}, inst_hash[96] = {0};
                read_fw_version(inst_ver, sizeof inst_ver);
                kf_read_str(FW_HASH_FILE, inst_hash, sizeof inst_hash);
                kf_remote_t r;
                pthread_mutex_lock(&g_kf_check_lock);
                r = g_kf_remote;
                pthread_mutex_unlock(&g_kf_check_lock);
                int upd_avail = 0, up_to_date = 0;
                kf_compare_state(1, inst_ver, inst_hash, r.checked, r.fw_has_href, r.fw_ver, r.fw_hash,
                                 &upd_avail, &up_to_date);
                if (!upd_avail) {
                    cJSON* o = cJSON_CreateObject();
                    cJSON_AddBoolToObject(o, "ok", 1);
                    cJSON_AddBoolToObject(o, "started", 0);
                    fw_status_json(o);
                    respond_json(fd, 200, o);
                    cJSON_Delete(o);
                    return;
                }
            }
        }
        char err[200] = {0};
        int rc = firmware_fetch_async(fw_url[0] ? fw_url : NULL, fw_ver[0] ? fw_ver : NULL,
                                      err, sizeof err);
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", rc >= 0);
        cJSON_AddBoolToObject(o, "started", rc > 0);
        if (rc < 0) cJSON_AddStringToObject(o, "error", err);
        fw_status_json(o);
        respond_json(fd, rc >= 0 ? 200 : 409, o);
        cJSON_Delete(o);
        return;
    }
    respond_err(fd, 404, "unknown endpoint");
}

/* comparators for catalogue sorting (protected by g_cat_lock) */
game_t* g_sort_games = NULL;
int g_catalog_sort_mode = 0;
int catalog_cmp(const void* pa, const void* pb) {
    int ia = *(const int*)pa, ib = *(const int*)pb;
    game_t* a = &g_sort_games[ia];
    game_t* b = &g_sort_games[ib];
    if (g_catalog_sort_mode == 2) {
        int c = strcmp(b->date, a->date);
        if (c) return c;
    } else {
        int c = strcasecmp(a->title, b->title);
        if (g_catalog_sort_mode == 1) c = -c;
        if (c) return c;
    }
    return strcmp(a->title, b->title);
}

static void* conn_thread(void* arg) {
    int fd = (int)(intptr_t)arg;
    struct timeval tv = {10, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    const size_t buf_cap = 256 * 1024;
    char* buf = malloc(buf_cap + 1);
    if (!buf) { close(fd); return NULL; }
    size_t got = 0;
    /* read headers */
    char* hdr_end = NULL;
    while (got < 64 * 1024) {
        ssize_t n = recv(fd, buf + got, 64 * 1024 - got, 0);
        if (n <= 0) break;
        got += (size_t)n;
        buf[got] = 0;
        hdr_end = strstr(buf, "\r\n\r\n");
        if (hdr_end) break;
    }
    if (!hdr_end) { free(buf); close(fd); return NULL; }
    size_t header_len = (size_t)(hdr_end - buf) + 4;
    size_t content_len = 0;
    char* cl = strcasestr(buf, "Content-Length:");
    if (cl && cl < hdr_end) content_len = (size_t)atol(cl + 15);
    if (content_len > 1024 * 1024) content_len = 1024 * 1024;
    while (got < buf_cap && got < header_len + content_len) {
        size_t want = buf_cap - got;
        if (got < header_len + content_len && want > header_len + content_len - got)
            want = header_len + content_len - got;
        ssize_t n = recv(fd, buf + got, want, 0);
        if (n <= 0) break;
        got += (size_t)n;
        buf[got] = 0;
    }
    if (got > buf_cap) got = buf_cap;
    buf[got] = 0;
    char method[16] = {0}, target[2048] = {0};
    sscanf(buf, "%15s %2047s", method, target);
    char* q = strchr(target, '?');
    const char* query = NULL;
    if (q) { *q = 0; query = q + 1; }
    const char* body = (got > header_len) ? buf + header_len : "";
    size_t bodylen = got > header_len ? got - header_len : 0;
    if (bodylen > content_len && content_len > 0) bodylen = content_len;
    int gz_ok = 0;
    {
        const char* ae = strcasestr(buf, "Accept-Encoding:");
        if (ae && ae < hdr_end) {
            const char* eol = strstr(ae, "\r\n");
            const char* gz = strcasestr(ae, "gzip");
            if (gz && (!eol || gz < eol)) gz_ok = 1;
        }
    }
    if (fd >= 0 && fd < (int)sizeof g_fd_gzip) g_fd_gzip[fd] = (unsigned char)gz_ok;
    handle_api(fd, method, target, query, body, bodylen);
    if (fd >= 0 && fd < (int)sizeof g_fd_gzip) g_fd_gzip[fd] = 0;
    free(buf);
    close(fd);
    return NULL;
}

/* ------------------------------------------------------------------ main */

int switchd_main(void) {
    signal(SIGPIPE, SIG_IGN);
    mkdir_p(DATA_ROOT);
    mkdir_p(COVERS_DIR);
    mkdir_p(POSTS_DIR);
    mkdir_p(DL_DIR);
    mkdir_p(EGL_ROOT);
    mkdir_p(EGL_ROMS);
    mkdir_p(EGL_UPD);

    /* Claim the service port BEFORE any cleanup or catalogue work. A second
       switchd (elfldr payload launched twice, or the app starting the service
       while an elfldr copy is still alive) used to run the startup sweeps
       first: sweep_download_dir() deleted the live service's in-progress
       job*.part files and sweep_archive_files() could delete an archive the
       live service had just downloaded and was about to unpack. A duplicate
       now exits here without touching anything. */
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) { slog("socket failed: %d", errno); return 1; }
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(SVC_PORT);
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(srv, (struct sockaddr*)&sa, sizeof sa) != 0) {
        slog("bind 127.0.0.1:%d failed: %d - another service instance is already running, exiting", SVC_PORT, errno);
        close(srv);
        return 0;
    }
    if (listen(srv, 32) != 0) { slog("listen failed: %d", errno); close(srv); return 1; }

    slog("switchd %s starting", SVC_VERSION);
    install_id_get();
    /* Only our own work folders are swept on other drives: the games folder of
       a USB drive belongs to the user and is never cleaned or rearranged. */
    for (int i = 0; i < DRIVE_COUNT; i++) {
        drive_t d;
        if (drive_from_key(DRIVE_KEYS[i], &d) == 0 && drive_online(&d)) sweep_download_dir(d.work);
    }
    sweep_archive_files(EGL_ROMS);
    sweep_archive_files(EGL_UPD);
    migrate_eglantine_layout();
    cleanup_legacy_switchstore();
    refresh_space();
    curl_global_init(CURL_GLOBAL_DEFAULT);
    keys_boot_check();
    load_catalog();
    load_library();
    /* Bring back the release announced before a service restart so a prompt
       the app is still showing can be confirmed right away. */
    if (update_restore_pending()) slog("update: restored staged release %s from disk", g_upd_version);
    slog("listening on 127.0.0.1:%d", SVC_PORT);

    /* Mark crawling before the verifier threads start: they wait on this
       flag, and without it they could slip past while the crawl thread has
       not been scheduled yet and verify during the crawl. */
    g_crawling = 1;
    pthread_t crawler;
    if (pthread_create(&crawler, NULL, crawl_thread, NULL) != 0) slog("crawl thread failed");
    else pthread_detach(crawler);

    for (int i = 0; i < 4; i++) {
        pthread_t vt;
        if (pthread_create(&vt, NULL, verify_thread_fn, NULL) == 0) pthread_detach(vt);
        else slog("verify thread %d failed", i);
    }

    pthread_t updt;
    if (pthread_create(&updt, NULL, update_loop_thread, NULL) == 0) pthread_detach(updt);
    else slog("update thread failed");

    pthread_t diagt;
    if (pthread_create(&diagt, NULL, diag_loop_thread, NULL) == 0) pthread_detach(diagt);
    else slog("diag thread failed");

    for (;;) {
        struct sockaddr_in ca;
        socklen_t cl = sizeof ca;
        int cfd = accept(srv, (struct sockaddr*)&ca, &cl);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            usleep(100000);
            continue;
        }
        pthread_t th;
        if (pthread_create(&th, NULL, conn_thread, (void*)(intptr_t)cfd) == 0) pthread_detach(th);
        else close(cfd);
    }
    return 0;
}

#ifndef SWITCHD_INPROC
int main(void) { return switchd_main(); }
#endif
