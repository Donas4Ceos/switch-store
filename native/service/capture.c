// Browser link capture: while the in-app PS5 browser dialog is showing a file
// host page, scan the WebKit network process memory (read-only, the same way
// Orbit Store / BlackBox do on a jailbroken console) for the ready download
// URL, then validate it with a 16-byte ranged request before using it.
// Structure follows Orbit Store's browser_platform.c / browser_scan.c
// (GPL-3.0-or-later) - rewritten for the Switch Store service.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "svc.h"
#include "ca.h"
#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <time.h>
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <ps5/kernel.h>

#define PROBE_CHUNK 65536u
#define PROBE_OVERLAP 4096u
#define PROBE_MATCH_MAX 2048u
#define SCAN_SLEEP_NS 6000000L

typedef struct {
    int pid;
    uint64_t cursor;
} target_t;

static int is_net_name(const char* name) {
    return !strcmp(name, "SceNKNetworkProcess") || !strcmp(name, "SceNKNetworkProc");
}

static int find_targets(target_t* out, int cap) {
    size_t size = 0;
    int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    if (sysctl(mib, 4, NULL, &size, NULL, 0) || !size || size > 8u * 1024u * 1024u) return -1;
    unsigned char* mem = calloc(1, size);
    if (!mem) return -1;
    size_t got = size;
    if (sysctl(mib, 4, mem, &got, NULL, 0)) { free(mem); return -1; }
    int n = 0;
    for (size_t off = 0; off < got;) {
        int len = 0;
        memcpy(&len, mem + off, 4);
        if (len < 4 || (size_t)len > got - off) break;
        struct kinfo_proc kp;
        memset(&kp, 0, sizeof kp);
        size_t cp = (size_t)len < sizeof kp ? (size_t)len : sizeof kp;
        memcpy(&kp, mem + off, cp);
        if (kp.ki_pid > 0 && kp.ki_pid != getpid() && is_net_name(kp.ki_comm)) {
            if (n < cap) { out[n].pid = kp.ki_pid; out[n].cursor = 0; n++; }
        }
        off += (size_t)len;
    }
    free(mem);
    return n;
}

static int pid_alive(int pid) {
    int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, pid};
    struct kinfo_proc kp;
    size_t size = sizeof kp;
    memset(&kp, 0, sizeof kp);
    if (sysctl(mib, 4, &kp, &size, NULL, 0)) return 0;
    return kp.ki_pid == pid && is_net_name(kp.ki_comm);
}

/* The in-app WebBrowserDialog uses its own WebKit store (common_dialog/webbrowser);
 * prefer the network process that owns those maps so stale URLs in the system
 * browser's process are not captured. */
static int pid_has_dialog_maps(int pid) {
    size_t size = 0;
    int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, pid};
    if (sysctl(mib, 4, NULL, &size, NULL, 0) || !size || size > 4u * 1024u * 1024u) return 0;
    unsigned char* mem = calloc(1, size);
    if (!mem) return 0;
    size_t got = size;
    if (sysctl(mib, 4, mem, &got, NULL, 0)) { free(mem); return 0; }
    int found = 0;
    for (size_t off = 0; off < got;) {
        int len = 0;
        memcpy(&len, mem + off, 4);
        if (len < 4 || (size_t)len > got - off) break;
        struct kinfo_vmentry ev;
        memset(&ev, 0, sizeof ev);
        size_t cp = (size_t)len < sizeof ev ? (size_t)len : sizeof ev;
        memcpy(&ev, mem + off, cp);
        if (ev.kve_path[0] && strstr(ev.kve_path, "common_dialog/webbrowser")) { found = 1; break; }
        off += (size_t)len;
    }
    free(mem);
    return found;
}

/* ---------------- candidate validation ---------------- */

typedef struct {
    char type[160];
    char disposition[512];
    char etag[256];
    char lastmod[160];
    char content_range[160];
    long long clength;
    unsigned char head[64];
    size_t head_len;
    size_t received;
    int aborted;
} val_t;

static size_t val_head(char* data, size_t size, size_t n, void* ud) {
    val_t* v = (val_t*)ud;
    size_t len = size * n;
    char line[1200];
    size_t take = len < sizeof line - 1 ? len : sizeof line - 1;
    memcpy(line, data, take);
    line[take] = 0;
    char* colon = strchr(line, ':');
    if (colon) {
        *colon = 0;
        char* val = colon + 1;
        while (*val == ' ' || *val == '\t') val++;
        char* end = val + strlen(val);
        while (end > val && (end[-1] == '\r' || end[-1] == '\n' || end[-1] == ' ')) *--end = 0;
        if (!strcasecmp(line, "Content-Type")) snprintf(v->type, sizeof v->type, "%s", val);
        else if (!strcasecmp(line, "Content-Disposition")) snprintf(v->disposition, sizeof v->disposition, "%s", val);
        else if (!strcasecmp(line, "Content-Length")) v->clength = atoll(val);
        else if (!strcasecmp(line, "Content-Range")) snprintf(v->content_range, sizeof v->content_range, "%s", val);
        else if (!strcasecmp(line, "ETag")) snprintf(v->etag, sizeof v->etag, "%s", val);
        else if (!strcasecmp(line, "Last-Modified")) snprintf(v->lastmod, sizeof v->lastmod, "%s", val);
    }
    return len;
}

static size_t val_write(char* data, size_t size, size_t n, void* ud) {
    val_t* v = (val_t*)ud;
    size_t len = size * n;
    if (v->head_len < sizeof v->head) {
        size_t room = sizeof v->head - v->head_len;
        size_t take = len < room ? len : room;
        memcpy(v->head + v->head_len, data, take);
        v->head_len += take;
    }
    v->received += len;
    if (v->received > 512 * 1024) { /* never stream a whole game during validation */
        v->aborted = 1;
        return 0;
    }
    return len;
}

static int magic_ok(const unsigned char* b, size_t n, const char* name) {
    if (n >= 8 && !memcmp(b, "Rar!\x1a\x07\x00", 7)) return 1;
    if (n >= 8 && !memcmp(b, "Rar!\x1a\x07\x01\x00", 8)) return 1;
    if (n >= 4 && b[0] == 'P' && b[1] == 'K' && (b[2] == 3 || b[2] == 5 || b[2] == 7)) return 1;
    if (n >= 6 && !memcmp(b, "7z\xbc\xaf\x27\x1c", 6)) return 1;
    if (n >= 4 && !memcmp(b, "PFS0", 4)) return 1; /* .nsp */
    if (n >= 4 && !memcmp(b, "NSO0", 4)) return 1;
    if (name && (ends_ci(name, ".nsp") || ends_ci(name, ".xci") || ends_ci(name, ".nsz") || ends_ci(name, ".nup")))
        return 1;
    return 0;
}

static void disposition_name(const char* disp, char* out, size_t cap) {
    out[0] = 0;
    if (!disp || !*disp) return;
    const char* p = NULL;
    for (const char* s = disp; *s; s++) {
        if (!strncasecmp(s, "filename*=", 10)) { p = s; break; }
    }
    if (p) {
        p += 10;
        const char* q = strstr(p, "''");
        if (q) {
            q += 2;
            size_t n = strcspn(q, ";");
            char tmp[600];
            size_t t = n < sizeof tmp - 1 ? n : sizeof tmp - 1;
            memcpy(tmp, q, t);
            tmp[t] = 0;
            url_decode(tmp, out, cap);
            if (out[0]) return;
        }
    }
    p = NULL;
    for (const char* s = disp; *s; s++) {
        if (!strncasecmp(s, "filename=", 9)) { p = s; break; }
    }
    if (!p) return;
    p += 9;
    if (*p == '"') {
        p++;
        const char* e = strchr(p, '"');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n >= cap) n = cap - 1;
        memcpy(out, p, n);
        out[n] = 0;
    } else {
        size_t n = strcspn(p, "; ");
        if (n >= cap) n = cap - 1;
        memcpy(out, p, n);
        out[n] = 0;
    }
}

/* Returns 1 when url is a real binary download; fills effective url/filename/size. */
static int validate_candidate(const char* url, const char* expected, char* out_url, size_t out_cap,
                              char* out_name, size_t name_cap, long long* out_size) {
    CURL* c = curl_easy_init();
    if (!c) return 0;
    val_t v;
    memset(&v, 0, sizeof v);
    v.clength = -1;
    struct curl_blob blob = {(void*)orbit_ca_pem, orbit_ca_pem_len, CURL_BLOB_COPY};
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_CAINFO_BLOB, &blob);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(c, CURLOPT_USERAGENT,
                     "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(c, CURLOPT_RANGE, "0-15");
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 12L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, val_head);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, &v);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, val_write);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &v);
    cookies_apply_browser(c, url);
    CURLcode rc = curl_easy_perform(c);
    long status = 0;
    char* eff = NULL;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &eff);
    int ok = 0;
    if ((rc == CURLE_OK || rc == CURLE_WRITE_ERROR) && (status == 200 || status == 206)) {
        int texty = 0;
        if (v.type[0] && (contains_ci(v.type, "text/") || contains_ci(v.type, "json") || contains_ci(v.type, "xml") ||
                          contains_ci(v.type, "html")))
            texty = 1;
        char fname[256];
        disposition_name(v.disposition, fname, sizeof fname);
        char urlbase[256] = {0};
        {
            const char* u = (eff && *eff) ? eff : url;
            const char* q = strchr(u, '?');
            const char* e = q ? q : u + strlen(u);
            const char* seg = e;
            while (seg > u && seg[-1] != '/') seg--;
            size_t sl = (size_t)(e - seg);
            if (sl > 0 && sl < sizeof urlbase) {
                memcpy(urlbase, seg, sl);
                urlbase[sl] = 0;
                if (strlen(urlbase) < 4) urlbase[0] = 0; /* "download" style segments are not filenames */
            }
            if (urlbase[0] && !strchr(urlbase, '.')) urlbase[0] = 0;
        }
        long long total = -1;
        if (status == 206) {
            const char* slash = strrchr(v.content_range, '/');
            if (slash && slash[1] && slash[1] != '*') total = atoll(slash + 1);
            else if (v.clength > 0) total = v.clength;
        } else if (v.clength > 0) {
            total = v.clength;
        } else {
            curl_off_t cl = 0;
            if (curl_easy_getinfo(c, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &cl) == CURLE_OK && cl > 0) total = (long long)cl;
        }
        int magic = magic_ok(v.head, v.head_len, fname[0] ? fname : urlbase);
        int type_binary = !texty && v.type[0] &&
                          (contains_ci(v.type, "rar") || contains_ci(v.type, "zip") || contains_ci(v.type, "7z") ||
                           contains_ci(v.type, "octet-stream") || contains_ci(v.type, "nsp") || contains_ci(v.type, "xci"));
        int name_ok = 0;
        if (expected && *expected) {
            if (fname[0] && !strcasecmp(fname, expected)) name_ok = 1;
            if (urlbase[0] && !strcasecmp(urlbase, expected)) name_ok = 1;
        }
        int expected_ok = 1;
        if (expected && *expected && (fname[0] || urlbase[0])) {
            expected_ok = name_ok;
            if (!expected_ok && fname[0] && !strcasecmp(fname, expected)) expected_ok = 1;
            if (!expected_ok && urlbase[0] && !strcasecmp(urlbase, expected)) expected_ok = 1;
        }
        if (expected_ok && !texty && (magic || (type_binary && (name_ok || total > 200000))) &&
            (total < 0 || total >= 200000)) {
            if (total > 80LL * 1024 * 1024 * 1024) total = -1;
            ok = 1;
            snprintf(out_url, out_cap, "%s", (eff && *eff) ? eff : url);
            if (fname[0]) snprintf(out_name, name_cap, "%s", fname);
            else if (urlbase[0]) url_decode(urlbase, out_name, name_cap);
            else if (expected && *expected) snprintf(out_name, name_cap, "%s", expected);
            else out_name[0] = 0;
            *out_size = total;
        }
    }
    curl_easy_cleanup(c);
    return ok;
}

/* ---------------- matcher ---------------- */

typedef struct {
    capture_req_t* req;
    char rejected[48][2048];
    int nrejected;
    int tried;
    int found;
} match_t;

static int boundary(unsigned char c) {
    return c == 0 || c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '"' || c == '\'' || c == '<' ||
           c == '>' || c == ')';
}

static int asset_ext(const char* url) {
    const char* q = strchr(url, '?');
    size_t len = q ? (size_t)(q - url) : strlen(url);
    static const char* exts[] = {".js", ".css", ".png", ".jpg", ".jpeg", ".gif", ".webp", ".svg", ".ico",
                                 ".woff", ".woff2", ".ttf", ".json", ".html", ".htm", ".php", ".map", ".xml"};
    for (size_t i = 0; i < sizeof exts / sizeof exts[0]; i++) {
        size_t l = strlen(exts[i]);
        if (len > l && !strncasecmp(url + len - l, exts[i], l)) return 1;
    }
    return 0;
}

static int host_of(const char* url, char* out, size_t cap) {
    const char* p = strstr(url, "://");
    if (!p) return -1;
    p += 3;
    const char* e = p;
    while (*e && *e != '/' && *e != '?' && *e != '#' && *e != ':') e++;
    size_t n = (size_t)(e - p);
    if (!n || n >= cap) return -1;
    memcpy(out, p, n);
    out[n] = 0;
    return 0;
}

static int known_provider_host(const char* host) {
    return strcasestr(host, "dlproxy") || strcasestr(host, "tunnel") || strcasestr(host, "datanodes") ||
           strcasestr(host, "filekeeper") || strcasestr(host, "vikingfile") || strcasestr(host, "vik1ngf1le") ||
           strcasestr(host, "akirabox") || strcasestr(host, "1fichier") || strcasestr(host, "cloudflarestorage") ||
           strcasestr(host, "ovh.net") || strcasestr(host, "gofile") || strcasestr(host, "buzzheavier") ||
           strcasestr(host, "pixeldrain") || strcasestr(host, "mediafire") || strcasestr(host, "mega.nz") ||
           strcasestr(host, "terabox") || strcasestr(host, "sharer") || strcasestr(host, "fileditch");
}

static int host_suffix_match(const char* host, const char* base) {
    size_t hl = strlen(host), bl = strlen(base);
    if (hl < bl || !bl) return 0;
    if (hl == bl) return !strcasecmp(host, base);
    return host[hl - bl - 1] == '.' && !strcasecmp(host + hl - bl, base);
}

static int score_candidate(match_t* m, const char* url) {
    capture_req_t* req = m->req;
    if (strncasecmp(url, "https://", 8) && strncasecmp(url, "http://", 7)) return 0;
    size_t ulen = strlen(url);
    if (ulen < 12 || ulen >= 2048) return 0;
    if (req->page_url && *req->page_url && !strcmp(url, req->page_url)) return 0;
    if (strcasestr(url, "romslab.com")) return 0;
    if (strcasestr(url, "google") || strcasestr(url, "facebook") || strcasestr(url, "gstatic") ||
        strcasestr(url, "challenges.cloudflare") || strcasestr(url, "doubleclick") ||
        strcasestr(url, "github.com") || strcasestr(url, "githubusercontent") || strcasestr(url, "discord"))
        return 0;
    if (asset_ext(url)) return 0;
    char host[160];
    if (host_of(url, host, sizeof host) != 0) return 0;
    if (req->provider_host && *req->provider_host && !strcasecmp(host, req->provider_host)) {
        const char* h = strstr(url, "://");
        const char* path = h ? strchr(h + 3, '/') : NULL;
        if (path && (!strncmp(path, "/download", 9) || path[1] == 0 || !strncmp(path, "/d/", 3))) {
            if (!strchr(url, '?')) return 0;
        }
    }
    int score = 0;
    char dec[2048];
    url_decode(url, dec, sizeof dec);
    int provider = known_provider_host(host);
    int same_host = req->provider_host && *req->provider_host && host_suffix_match(host, req->provider_host);
    int signedish = strcasestr(url, "sig=") || strcasestr(url, "expires=") || strcasestr(url, "md5=") ||
                    strcasestr(url, "token=") || strcasestr(url, "key=") || strcasestr(url, "hash=");
    int name_match = 0;
    if (req->expected_filename && *req->expected_filename) {
        const char* base = strrchr(req->expected_filename, '/');
        base = base ? base + 1 : req->expected_filename;
        if (*base && strcasestr(dec, base)) name_match = 1;
    }
    /* Identity gate: never validate unrelated archive URLs that happen to sit in
       old browser memory. Either the exact filename appears in the URL, or the
       host belongs to the configured file host / provider gateway. */
    if (req->expected_filename && *req->expected_filename) {
        if (!name_match && !provider && !signedish) return 0;
    } else {
        if (!provider && !same_host) return 0;
    }
    if (name_match) score += 3;
    if (strcasestr(url, ".rar") || strcasestr(url, ".zip") || strcasestr(url, ".7z") || strcasestr(url, ".nsp") ||
        strcasestr(url, ".xci") || strcasestr(url, ".nsz") || strcasestr(url, ".nup"))
        score += 2;
    if (provider) score += 2;
    if (signedish) score += 1;
    return score;
}

static int on_candidate(match_t* m, const char* url) {
    if (m->found) return 1;
    for (int i = 0; i < m->nrejected; i++)
        if (!strcmp(m->rejected[i], url)) return 0;
    int score = score_candidate(m, url);
    if (score < 2) return 0;
    if (m->tried >= 80) return 0;
    m->tried++;
    char out_url[2048] = {0}, out_name[256] = {0};
    long long size = -1;
    slog("capture: validating candidate (score %d) %.140s", score, url);
    if (validate_candidate(url, m->req->expected_filename, out_url, sizeof out_url, out_name, sizeof out_name, &size)) {
        snprintf(m->req->out_url, sizeof m->req->out_url, "%s", out_url);
        snprintf(m->req->out_filename, sizeof m->req->out_filename, "%s", out_name);
        m->req->out_size = size;
        m->found = 1;
        slog("capture: matched %s (%lld bytes, name=%s)", out_url, size, out_name);
        return 1;
    }
    if (m->nrejected < 48) {
        snprintf(m->rejected[m->nrejected], sizeof m->rejected[0], "%s", url);
        m->nrejected++;
    }
    return 0;
}

static int match_prefix(match_t* m, const unsigned char* bytes, size_t len, const char* prefix) {
    size_t plen = strlen(prefix);
    for (size_t step = 1; step <= 2; step++) {
        for (size_t i = 0; i + (plen + 1) * step <= len; i++) {
            if (bytes[i] != (unsigned char)prefix[0]) continue;
            if (i >= step && !boundary(bytes[i - step])) continue;
            int valid = 1;
            size_t pos = i;
            for (size_t j = 0; j < plen; j++) {
                if (pos + step > len) { valid = 0; break; }
                unsigned char c = bytes[pos];
                pos += step;
                if (c != (unsigned char)prefix[j]) { valid = 0; break; }
            }
            if (!valid) continue;
            char cand[PROBE_MATCH_MAX];
            size_t cl = plen;
            memcpy(cand, prefix, plen);
            for (;;) {
                if (pos + step > len) { cl = 0; break; }
                unsigned char c = bytes[pos];
                if (step == 2 && bytes[pos + 1] != 0) { cl = 0; break; }
                pos += step;
                if (c == '\\') {
                    if (pos + step > len || bytes[pos] != '/' || (step == 2 && bytes[pos + 1] != 0)) { cl = 0; break; }
                    pos += step;
                    c = '/';
                }
                if (boundary(c)) break;
                if (c < 0x21 || c > 0x7e || cl + 2 >= sizeof cand) { cl = 0; break; }
                cand[cl++] = (char)c;
            }
            if (cl > plen && cl < sizeof cand) {
                cand[cl] = 0;
                if (on_candidate(m, cand)) return 1;
            }
            if (cl > plen) i += cl * step - 1;
        }
    }
    return 0;
}

/* JSON answers carry URLs escaped ("https:\/\/host\/x") or fully percent-encoded
   ("https%3A%2F%2Fhost%2Fx", DataNodes' download2 reply). Build a normalized
   copy so match_prefix sees them as plain URLs. Returns the new length. */
static int hexv(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static size_t normalize_urls(const unsigned char* in, size_t len, unsigned char* out) {
    size_t o = 0;
    int decoding = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = in[i];
        if (!decoding && (c == 'h' || c == 'H') && i + 12 < len &&
            (!strncasecmp((const char*)in + i, "https%3A", 8) || !strncasecmp((const char*)in + i, "http%3A", 7)))
            decoding = 1;
        if (c == '\\' && i + 1 < len && in[i + 1] == '/') { out[o++] = '/'; i++; continue; }
        if (decoding) {
            if (boundary(c)) decoding = 0;
            else if (c == '%' && i + 2 < len && hexv(in[i + 1]) >= 0 && hexv(in[i + 2]) >= 0) {
                out[o++] = (unsigned char)(hexv(in[i + 1]) * 16 + hexv(in[i + 2]));
                i += 2;
                continue;
            }
        }
        out[o++] = c;
    }
    return o;
}

/* ---------------- memory scan ---------------- */

static int scan_region(match_t* m, int pid, uint64_t* pos_io, uint64_t end, uint64_t* budget) {
    unsigned char* buf = malloc(PROBE_CHUNK + PROBE_OVERLAP);
    if (!buf) return 0;
    unsigned char* nbuf = malloc(PROBE_CHUNK + PROBE_OVERLAP);
    size_t carried = 0;
    uint64_t pos = *pos_io < 0x4000 ? 0x4000 : *pos_io;
    int rc_result = 0;
    while (pos < end) {
        if (m->req->cancel && *m->req->cancel) { rc_result = 2; break; }
        if (m->found) { rc_result = 1; break; }
        if (*budget == 0) break;
        uint64_t left = end - pos;
        size_t take = left < PROBE_CHUNK ? (size_t)left : PROBE_CHUNK;
        if (take > *budget) take = (size_t)*budget;
        *budget -= take;
        int rc = kernel_proc_copyout(pid, (intptr_t)pos, buf + carried, take);
        if (rc != 0) {
            carried = 0;
        } else {
            size_t avail = carried + take;
            if (match_prefix(m, buf, avail, "https://") || match_prefix(m, buf, avail, "http://")) {
                rc_result = 1;
                break;
            }
            if (nbuf) {
                size_t nl = normalize_urls(buf, avail, nbuf);
                if (nl != avail && (match_prefix(m, nbuf, nl, "https://") || match_prefix(m, nbuf, nl, "http://"))) {
                    rc_result = 1;
                    break;
                }
            }
            carried = avail < PROBE_OVERLAP ? avail : PROBE_OVERLAP;
            memmove(buf, buf + avail - carried, carried);
        }
        pos += take;
        struct timespec ts = {0, SCAN_SLEEP_NS};
        nanosleep(&ts, NULL);
    }
    *pos_io = pos;
    free(buf);
    free(nbuf);
    return rc_result;
}

static unsigned long long g_scan_total = 0;
static unsigned long long g_scan_regions = 0;

static int scan_pid_slice(match_t* m, target_t* t) {
    size_t size = 0;
    int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, t->pid};
    if (sysctl(mib, 4, NULL, &size, NULL, 0) || !size || size > 4u * 1024u * 1024u) return 0;
    unsigned char* mem = calloc(1, size);
    if (!mem) return 0;
    size_t got = size;
    if (sysctl(mib, 4, mem, &got, NULL, 0)) { free(mem); return 0; }
    uint64_t budget = 4u * 1024u * 1024u;
    int result = 0;
    int wrapped = 0;
    int any_after = 0;
    for (size_t off = 0; off < got && !result && budget > 0;) {
        int len = 0;
        memcpy(&len, mem + off, 4);
        if (len < 4 || (size_t)len > got - off) break;
        struct kinfo_vmentry ev;
        memset(&ev, 0, sizeof ev);
        size_t cp = (size_t)len < sizeof ev ? (size_t)len : sizeof ev;
        memcpy(&ev, mem + off, cp);
        off += (size_t)len;
        int eligible = (ev.kve_type == KVME_TYPE_DEFAULT || ev.kve_type == KVME_TYPE_SWAP) &&
                       (ev.kve_protection & (KVME_PROT_READ | KVME_PROT_WRITE)) == (KVME_PROT_READ | KVME_PROT_WRITE) &&
                       !(ev.kve_protection & KVME_PROT_EXEC) &&
                       !(ev.kve_flags & KVME_FLAG_NOCOREDUMP) &&
                       !ev.kve_path[0] &&
                       ev.kve_start >= 0x4000 && ev.kve_start < ev.kve_end;
        if (!eligible) continue;
        if (ev.kve_end <= t->cursor) continue;
        any_after = 1;
        uint64_t pos = t->cursor > ev.kve_start ? t->cursor : ev.kve_start;
        uint64_t before = budget;
        result = scan_region(m, t->pid, &pos, ev.kve_end, &budget);
        g_scan_total += (before - budget);
        if (result) break;
        t->cursor = pos;
        g_scan_regions++;
        if (t->cursor >= ev.kve_end) t->cursor = ev.kve_end;
        if (budget == 0) break;
    }
    if (!result) {
        if (!any_after) {
            if (wrapped) {
                /* completed a full pass; start again from the beginning */
                t->cursor = 0;
                wrapped = 0;
            } else {
                wrapped = 1;
                t->cursor = 0;
            }
        } else {
            /* if we reached the end of the last mapped region, wrap next call */
            size_t last_end = 0;
            for (size_t off = 0; off < got;) {
                int len = 0;
                memcpy(&len, mem + off, 4);
                if (len < 4 || (size_t)len > got - off) break;
                struct kinfo_vmentry ev;
                memset(&ev, 0, sizeof ev);
                size_t cp = (size_t)len < sizeof ev ? (size_t)len : sizeof ev;
                memcpy(&ev, mem + off, cp);
                if (ev.kve_start >= 0x4000 && ev.kve_end > last_end) last_end = ev.kve_end;
                off += (size_t)len;
            }
            if (t->cursor >= last_end) t->cursor = 0;
        }
    }
    free(mem);
    return result;
}

static pthread_mutex_t g_capture_lock = PTHREAD_MUTEX_INITIALIZER;

int capture_find_url(capture_req_t* req) {
    match_t* m = calloc(1, sizeof(match_t));
    if (!m) return -1;
    pthread_mutex_lock(&g_capture_lock);
    m->req = req;
    time_t deadline = time(NULL) + (req->timeout_sec > 0 ? req->timeout_sec : 180);
    target_t targets[4];
    int ntargets = 0;
    time_t last_find = 0;
    time_t last_log = 0;
    int rc = -1;
    g_scan_total = 0;
    g_scan_regions = 0;
    slog("capture: start scanning (page=%.100s, name=%s)", req->page_url ? req->page_url : "",
         req->expected_filename ? req->expected_filename : "");
    while (time(NULL) < deadline) {
        if (req->cancel && *req->cancel) { rc = -1; goto done; }
        if (m->found) { rc = 0; goto done; }
        time_t now = time(NULL);
        if (now - last_log >= 5) {
            last_log = now;
            slog("capture: scanned %.1f MB (%llu regions) targets=%d tried=%d rejected=%d",
                 (double)g_scan_total / 1048576.0, g_scan_regions, ntargets, m->tried, m->nrejected);
        }
        if (now - last_find >= 2 || ntargets == 0) {
            target_t all[4];
            int nall = find_targets(all, 4);
            if (nall < 0) nall = 0;
            target_t fresh[4];
            int nf = 0;
            for (int i = 0; i < nall; i++)
                if (pid_has_dialog_maps(all[i].pid)) fresh[nf++] = all[i];
            if (nf == 0) {
                nf = nall;
                memcpy(fresh, all, sizeof(target_t) * (size_t)nall);
            }
            /* keep each target's scan cursor across refreshes */
            for (int i = 0; i < nf; i++) {
                for (int k = 0; k < ntargets; k++)
                    if (targets[k].pid == fresh[i].pid) { fresh[i].cursor = targets[k].cursor; break; }
            }
            ntargets = nf;
            memcpy(targets, fresh, sizeof(target_t) * (size_t)nf);
            last_find = now;
        }
        for (int i = 0; i < ntargets; i++) {
            if (m->found) break;
            if (req->cancel && *req->cancel) { rc = -1; goto done; }
            int r = scan_pid_slice(m, &targets[i]);
            if (r == 2) { rc = -1; goto done; }
            if (r == 1 || m->found) { rc = 0; goto done; }
        }
        usleep(30000);
    }
    rc = -1;
done:
    if (rc == 0) {
        slog("capture: done url=%s size=%lld name=%s", req->out_url, req->out_size, req->out_filename);
    } else {
        slog("capture: %s (tried=%d rejected=%d)", (req->cancel && *req->cancel) ? "cancelled" : "timed out", m->tried,
             m->nrejected);
    }
    free(m);
    pthread_mutex_unlock(&g_capture_lock);
    return rc;
}

/* ------------------------------------------------------------------ datanodes automatic resolution
 * The datanodes.to free flow (Dec 2026) is:
 *   1. auto-submitted POST /download (op=download1) -> step-2 page served by the browser
 *   2. step-2 page runs a Cloudflare Turnstile widget; the token lands in
 *      <input name="cf-turnstile-response"> inside the page DOM
 *   3. pressing "Free download" would POST op=download2 (X-Dn-Dl: 1) and the
 *      JSON answer carries the signed tunnel URL
 * The service does steps 1 and 3 itself; the in-app browser only exists to
 * run the Turnstile widget. This scanner pulls the page's rand / dl-token
 * attributes and the Turnstile token out of the live browser processes so no
 * button press on the console is needed.
 * ------------------------------------------------------------------ */

static int dn_tokchar(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
}
static int dn_hexc(unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}
static int dn_is_browser_name(const char* name) {
    if (!name) return 0;
    if (is_net_name(name)) return 1;
    if (!strcmp(name, "SceNKUIProcess")) return 1;
    if (strstr(name, "WebProcess") || strstr(name, "WebContent") || strstr(name, "WebKit")) return 1;
    if (!strncmp(name, "SceNK", 5)) return 1;
    return 0;
}
static int find_browser_targets(int* pids, int cap) {
    size_t size = 0;
    int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    if (sysctl(mib, 4, NULL, &size, NULL, 0) || !size || size > 8u * 1024u * 1024u) return 0;
    unsigned char* mem = calloc(1, size);
    if (!mem) return 0;
    size_t got = size;
    if (sysctl(mib, 4, mem, &got, NULL, 0)) { free(mem); return 0; }
    int n = 0;
    for (size_t off = 0; off < got;) {
        int len = 0;
        memcpy(&len, mem + off, 4);
        if (len < 4 || (size_t)len > got - off) break;
        struct kinfo_proc kp;
        memset(&kp, 0, sizeof kp);
        size_t cp = (size_t)len < sizeof kp ? (size_t)len : sizeof kp;
        memcpy(&kp, mem + off, cp);
        if (kp.ki_pid > 0 && kp.ki_pid != getpid() && dn_is_browser_name(kp.ki_comm)) {
            if (n < cap) pids[n++] = kp.ki_pid;
        }
        off += (size_t)len;
    }
    free(mem);
    return n;
}

static int dn_gch(const unsigned char* buf, size_t len, size_t k, int step, unsigned char* out) {
    size_t o = k * (size_t)step;
    if (o + (size_t)step > len) return 0;
    if (step == 2 && buf[o + 1] != 0) return 0;
    *out = buf[o];
    return 1;
}

static void dn_add_token(dn_capture_t* out, const char* tok) {
    for (int i = 0; i < out->ntokens; i++)
        if (!strcmp(out->tokens[i], tok)) return;
    if (out->ntokens >= (int)(sizeof(out->tokens) / sizeof(out->tokens[0]))) return;
    snprintf(out->tokens[out->ntokens], sizeof out->tokens[0], "%s", tok);
    out->ntokens++;
}

/* Turnstile response tokens observed on datanodes: "<d>.<base64url ~700>.<hex64>"
 * (773 chars total). Handle both UTF-8 and UTF-16LE copies in memory. */
static void dn_collect_tokens(const unsigned char* buf, size_t len, dn_capture_t* out) {
    for (int step = 1; step <= 2; step++) {
        size_t n = step == 1 ? len : len / 2;
        if (n < 240) continue;
        size_t k = 0;
        while (k + 120 < n) {
            unsigned char c;
            if (!dn_gch(buf, len, k, step, &c)) { k++; continue; }
            if (c < '0' || c > '9') { k++; continue; }
            unsigned char nx;
            if (!dn_gch(buf, len, k + 1, step, &nx) || nx != '.') { k++; continue; }
            if (k > 0) {
                unsigned char prev;
                if (!dn_gch(buf, len, k - 1, step, &prev)) { k++; continue; }
                if (dn_tokchar(prev) || prev == '.') { k++; continue; }
            }
            size_t j = k + 2, plen = 0;
            while (j < n && plen < 1600) {
                unsigned char d;
                if (!dn_gch(buf, len, j, step, &d) || !dn_tokchar(d)) break;
                plen++;
                j++;
            }
            if (plen < 200) { k++; continue; }
            unsigned char dot2;
            if (!dn_gch(buf, len, j, step, &dot2) || dot2 != '.') { k++; continue; }
            j++;
            size_t hlen = 0;
            while (j < n && hlen < 160) {
                unsigned char h;
                if (!dn_gch(buf, len, j, step, &h) || !dn_hexc(h)) break;
                hlen++;
                j++;
            }
            if (hlen < 32) { k++; continue; }
            if (j < n) {
                unsigned char after;
                if (dn_gch(buf, len, j, step, &after) && (dn_tokchar(after) || after == '.')) { k++; continue; }
            }
            size_t total = j - k;
            if (total < 240 || total >= 2040) { k++; continue; }
            char tok[2048];
            size_t t = 0;
            int bad = 0;
            for (size_t q = k; q < j; q++) {
                unsigned char cc;
                if (!dn_gch(buf, len, q, step, &cc) || t + 1 >= sizeof tok) { bad = 1; break; }
                tok[t++] = (char)cc;
            }
            tok[t] = 0;
            if (!bad) dn_add_token(out, tok);
            k = j;
        }
    }
}

static int dn_attr_at(const unsigned char* buf, size_t len, size_t pos, const char* name, char* out, size_t cap) {
    size_t nl = strlen(name);
    if (pos + nl + 2 > len) return 0;
    if (memcmp(buf + pos, name, nl) != 0) return 0;
    if (buf[pos + nl] != '=' || buf[pos + nl + 1] != '"') return 0;
    size_t s = pos + nl + 2, e = s;
    while (e < len && buf[e] != '"' && buf[e] != '<' && buf[e] != '\n' && e - s < 500) e++;
    if (e >= len || buf[e] != '"') return 0;
    size_t n = e - s;
    if (n == 0 || n >= cap) return 0;
    memcpy(out, buf + s, n);
    out[n] = 0;
    return (int)n;
}

/* Pull rand / referer / dl-token from the step-2 page HTML. The newest
 * dl-token timestamp wins so stale page copies from earlier attempts are
 * ignored. */
static void dn_collect_attrs(const unsigned char* buf, size_t len, dn_capture_t* out) {
    static const char needle[] = "dl-token=\"";
    const size_t nl = sizeof needle - 1;
    for (size_t i = 0; i + nl < len; i++) {
        if (buf[i] != 'd' || memcmp(buf + i, needle, nl) != 0) continue;
        size_t s = i + nl, e = s;
        while (e < len && buf[e] != '"' && e - s < 80) e++;
        if (e >= len || buf[e] != '"') continue;
        size_t vl = e - s;
        if (vl < 8 || vl > 72) continue;
        char dlt[128];
        memcpy(dlt, buf + s, vl);
        dlt[vl] = 0;
        int ok = 1;
        size_t dots = 0;
        for (size_t q = 0; q < vl; q++) {
            char c = dlt[q];
            if (c == '.') { dots++; continue; }
            if (dots < 2) { if (c < '0' || c > '9') { ok = 0; break; } }
            else if (!dn_hexc((unsigned char)c)) { ok = 0; break; }
        }
        if (!ok || dots != 2) continue;
        long long ts = atoll(dlt);
        if (ts <= out->best_ts) continue;
        size_t bstart = i > 4500 ? i - 4500 : 0;
        char randv[128] = {0}, refv[320] = {0}, codev[64] = {0};
        for (size_t p = i; p > bstart + 10; p--) {
            size_t q = p - 1;
            if (!randv[0] && buf[q] == 'r' && q + 6 <= len) dn_attr_at(buf, len, q, "rand", randv, sizeof randv);
            if (!refv[0] && buf[q] == 'r' && q + 9 <= len) dn_attr_at(buf, len, q, "referer", refv, sizeof refv);
            if (!codev[0] && buf[q] == 'c' && q + 6 <= len) dn_attr_at(buf, len, q, "code", codev, sizeof codev);
            if (randv[0] && refv[0] && codev[0]) break;
        }
        if (!randv[0]) continue;
        size_t rl = strlen(randv);
        if (rl < 12 || rl > 96) continue;
        int rok = 1;
        for (size_t q = 0; q < rl; q++) {
            unsigned char c = (unsigned char)randv[q];
            if (!(dn_tokchar(c))) { rok = 0; break; }
        }
        if (!rok) continue;
        if (out->code && *out->code && codev[0] && strcasecmp(codev, out->code) != 0) continue;
        out->best_ts = ts;
        snprintf(out->dl_token, sizeof out->dl_token, "%s", dlt);
        snprintf(out->rand, sizeof out->rand, "%s", randv);
        if (refv[0]) snprintf(out->referer, sizeof out->referer, "%s", refv);
        else out->referer[0] = 0;
    }
}

static void dn_scan_pid(dn_capture_t* out, int pid, long long* scanned) {
    size_t size = 0;
    int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, pid};
    if (sysctl(mib, 4, NULL, &size, NULL, 0) || !size) return;
    if (size > 32u * 1024u * 1024u) {
        slog("datanodes: pid %d vmmap too large (%zu bytes), skipped", pid, size);
        return;
    }
    unsigned char* mem = calloc(1, size);
    if (!mem) return;
    size_t got = size;
    if (sysctl(mib, 4, mem, &got, NULL, 0)) { free(mem); return; }
    const size_t CH = 262144, OV = 8192;
    unsigned char* buf = malloc(CH + OV);
    if (!buf) { free(mem); return; }
    for (size_t off = 0; off < got;) {
        int len = 0;
        memcpy(&len, mem + off, 4);
        if (len < 4 || (size_t)len > got - off) break;
        struct kinfo_vmentry ev;
        memset(&ev, 0, sizeof ev);
        size_t cp = (size_t)len < sizeof ev ? (size_t)len : sizeof ev;
        memcpy(&ev, mem + off, cp);
        off += (size_t)len;
        if (out->cancel && *out->cancel) break;
        int eligible = (ev.kve_type == KVME_TYPE_DEFAULT || ev.kve_type == KVME_TYPE_SWAP) &&
                       (ev.kve_protection & (KVME_PROT_READ | KVME_PROT_WRITE)) == (KVME_PROT_READ | KVME_PROT_WRITE) &&
                       !(ev.kve_protection & KVME_PROT_EXEC) &&
                       !(ev.kve_flags & KVME_FLAG_NOCOREDUMP) &&
                       !ev.kve_path[0] &&
                       ev.kve_start >= 0x4000 && ev.kve_start < ev.kve_end;
        if (!eligible) continue;
        uint64_t pos = ev.kve_start, end = ev.kve_end;
        size_t carried = 0;
        while (pos < end) {
            if (out->cancel && *out->cancel) break;
            uint64_t left = end - pos;
            size_t take = left < CH ? (size_t)left : CH;
            int rc = kernel_proc_copyout(pid, (intptr_t)pos, buf + carried, take);
            if (rc != 0) {
                carried = 0;
            } else {
                size_t avail = carried + take;
                *scanned += (long long)take;
                dn_collect_attrs(buf, avail, out);
                dn_collect_tokens(buf, avail, out);
                carried = avail < OV ? avail : OV;
                memmove(buf, buf + avail - carried, carried);
            }
            pos += take;
        }
    }
    free(buf);
    free(mem);
}

int capture_datanodes(dn_capture_t* out) {
    if (!out) return -1;
    time_t start = time(NULL);
    time_t deadline = start + (out->timeout_sec > 0 ? out->timeout_sec : 120);
    time_t last_log = 0;
    pthread_mutex_lock(&g_capture_lock);
    int tok_before = out->ntokens;
    slog("datanodes: scanning browser memory (code=%s)", out->code ? out->code : "");
    int rc = -1;
    while (time(NULL) < deadline) {
        if (out->cancel && *out->cancel) goto done;
        int pids[8];
        int np = find_browser_targets(pids, 8);
        long long scanned = 0;
        for (int i = 0; i < np && !(out->cancel && *out->cancel); i++) {
            long long before = scanned;
            int tb = out->ntokens;
            dn_scan_pid(out, pids[i], &scanned);
            slog("datanodes: pid %d scanned %.1fMB tokens=%d(+%d)", pids[i], (double)(scanned - before) / 1048576.0,
                 out->ntokens, out->ntokens - tb);
        }
        time_t now = time(NULL);
        if (now - last_log >= 4) {
            last_log = now;
            slog("datanodes: pass procs=%d scanned=%.1fMB tokens=%d rand=%s dltok=%s", np, (double)scanned / 1048576.0,
                 out->ntokens, out->rand[0] ? "yes" : "no", out->dl_token[0] ? "yes" : "no");
        }
        if (out->ntokens > tok_before && out->rand[0] && out->dl_token[0]) { rc = 0; break; }
        usleep(200000);
    }
done:
    slog("datanodes: probe %s tokens=%d rand=%s dltok=%s", rc == 0 ? "found" : (out->cancel && *out->cancel ? "cancelled" : "timeout"),
         out->ntokens, out->rand[0] ? "yes" : "no", out->dl_token[0] ? "yes" : "no");
    pthread_mutex_unlock(&g_capture_lock);
    return rc;
}
