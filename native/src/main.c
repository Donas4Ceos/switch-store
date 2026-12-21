// Action Man - native PS5 app (PPSA99422)
//
// A console-only storefront for Switch games: the bundled service payload
// (switchd.elf, started through the console's ELF loader) fetches the romslab
// catalogue, covers, download pages and games directly on the console. This
// app is the TV interface: category sidebar, cover grid, game details and
// download progress. Every download is unpacked on the console: games into
// /data/eglantineps5/roms, updates into /data/eglantineps5/updates, and the
// archive is deleted afterwards.
#define _GNU_SOURCE
#include <SDL2/SDL.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdarg.h>
#include <unistd.h>
#include <dirent.h>
#include <ctype.h>
#include <math.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <time.h>
#include <errno.h>
#include <fcntl.h>

#include "ui.h"
#include "net.h"
#include "json.h"
#include "browser_dialog.h"
#include "audio.h"
#include "brand_am.h"

#define APP_VERSION "2.9.19-mods.12" /* NO-PR: must match SVC_VERSION */
#define SERVICE_BASE "http://127.0.0.1:34279"
/* The title's own package is mounted read-only at /app0 on every loader
   (ShadowMountPlus, fake apps), so the bundled payloads live there. /data is
   only visible inside the sandbox when the loader mounts it (e.g.
   ShadowMountPlus fakelib); keep those paths as fallbacks. */
#define SERVICE_ELF_APP "/app0/switchd.elf"
#define SERVICE_ELF_1 "/data/homebrew/PPSA99422/switchd.elf"
#define SERVICE_ELF_2 "/data/switchstore/switchd.elf"
/* Prefer the updater.elf that came with the downloaded release: the installed
   package's own updater.elf is the previous version's code. */
#define UPDATER_ELF_STAGE "/data/switchstore/update/stage/PPSA99422/updater.elf"
#define UPDATER_ELF_APP "/app0/updater.elf"
#define UPDATER_ELF_1 "/data/homebrew/PPSA99422/updater.elf"
#define UPDATER_ELF_2 "/data/switchstore/updater.elf"
#define CONF_FILE "/data/switchstore.conf"
/* /download0 is the title's persistent writable mount even when the loader
   gives the sandbox no /data. Log there when /data cannot be opened. */
#define LOG_FILE "/data/eglantineps5/switchstore.log"
#define LOG_FALLBACK_DIR "/download0/switchstore"
#define LOG_FALLBACK_FILE LOG_FALLBACK_DIR "/app.log"
#define EGL_ROOT "/data/eglantineps5"
#define EGL_ROMS "/data/eglantineps5/roms"
#define EGL_UPD "/data/eglantineps5/updates"

#define COLS 6
#define VIS_ROWS 2
#define PAGE_SIZE 60
#define MAX_ITEMS 8192
#define CAT_PAGE_MAX 60
/* fetch the next catalogue page while the selection is this close to the end of
   what is loaded, so scrolling through the whole list never stalls on a seam */
#define PREFETCH_ITEMS 18
#define MAX_OPTIONS 16
#define COVER_CACHE 96
#define LIB_VIS_ROWS 8 /* library list rows on screen at once */

/* self-update prompt */
#define UPD_NOTES_MAX 8192
#define UPD_LINES_MAX 160
#define UPD_LINE_LEN 256
#define UPD_VIS_LINES 13

/* ------------------------------------------------------------------ colors
   Orbit Store-like palette: black layers, white type, tonal fields and
   coloured DualSense face symbols. */
#define C_BG0     0xFF050506u
#define C_BG1     0xFF0C0C10u
#define C_PANEL   0xFF151518u
#define C_PANEL2  0xFF1F1F24u
#define C_LINE    0x24FFFFFFu
#define C_LINE2   0x14FFFFFFu
#define C_TEXT    0xFFFFFFFFu
#define C_TEXT2   0xFFD0D0D0u
#define C_TEXT3   0xFFA1A1A1u
#define C_SOFT    0xFFC7CEDBu
#define C_MUTED   0xFF6C6C76u
#define C_FIELD   0x14FFFFFFu
#define C_FIELD_OPEN 0x24FFFFFFu
#define C_WHITE   0xFFF4F4F4u
#define C_DARK    0xFF080808u
#define C_RED     0xFFFF7A1Au   /* Action Man fire-orange accent (was Switch red) */
#define C_RED2    0xFFFFB057u
#define C_GREEN   0xFF46D6B0u
#define C_AMBER   0xFFF5C451u
#define C_BLUE    0xFF7FA7FFu
#define C_PURPLE  0xFFE98FD8u

#define HINT_CROSS    C_BLUE
#define HINT_CIRCLE   C_RED2
#define HINT_SQUARE   C_PURPLE
#define HINT_TRIANGLE C_GREEN

/* ------------------------------------------------------------------ types */

typedef struct {
    int id, media;
    char title[230];
    char date[16];
    char fmt[24];
    int ready;
} cat_item_t;

typedef struct {
    char url[2400];
    char label[200];
    char host[40];
    char kind[12];
    char filename[200];
    int mirror;
} option_t;

typedef struct {
    int id, media, installed;
    char title[230], date[16], formats[32], cover[320];
    char source[40];
    option_t opts[MAX_OPTIONS];
    int nopts;
    char err[200];
} detail_t;

typedef struct {
    int id;
    char name[64];
    int count;
} category_t;

typedef struct {
    int media;
    void* tex;
    int w, h;
    unsigned int last_used;
    unsigned int born; /* SDL ticks when the texture arrived (fade-in) */
} cover_entry_t;

typedef struct {
    int id, wp;
    char title[200];
    char kind[12];
    char host[40];
    char state[24];
    char message[260];
    char error[260];
    char saved[240];
    char drive[32];
    double got, total, elapsed;
    double prev_got;
    unsigned int prev_ms;
    double speed;
    char speed_state[24]; /* state the speed was measured in (reset on change) */
} dl_item_t;

typedef struct {
    char name[200];
    long long size;
    char dir[12];
    char drive[32];
    unsigned long long id; /* title id the service found inside the file or in its name */
    char title[200];       /* real name when the file name does not say it */
    int wp_id;             /* catalogue id for opening the game's store page */
} egl_entry_t;

typedef struct { char key[12]; char label[32]; char path[96]; double free_b, total_b; } drive_item_t;
#define DRIVES_MAX 11

typedef enum {
    J_NONE = 0, J_STATUS, J_CATS, J_CATALOG, J_COVER, J_DETAIL, J_START_DL, J_START_TEST, J_JOB, J_JOBS,
    J_CANCEL, J_PAUSE, J_RESUME, J_CLEAR, J_OPENED, J_START_SVC, J_STOP_SVC, J_LIB, J_LIB_DEL, J_APPLY_UPD, J_UPD_CHECK,
    J_UPD_INSTALL, J_DIAG, J_DRIVES, J_FETCH_KEYS, J_FETCH_FW, J_KF_CHECK
} jkind_t;

typedef struct job {
    int kind;
    /* params */
    int a, b, c;
    char s1[16384], s2[256], s3[300];
    unsigned long long title_id;
    int gen, append, offset;

    /* results */
    volatile int done;
    int ok;
    char err[256];

    /* status */
    int s_catalog, s_crawling, s_cpage, s_cpages, s_ctotal, s_installed;
    int s_cretyring;
    int s_verifying, s_vpending, s_cattotal;
    char s_version[24];
    double s_free, s_total;
    char s_cerr[200];
    char s_upd_state[24], s_upd_version[64], s_upd_msg[200];
    char s_upd_notes[UPD_NOTES_MAX];
    double s_upd_got, s_upd_total;
    int s_busy_jobs;

    /* library listing from the service (authoritative /data/eglantineps5 scan) */
    egl_entry_t l_roms[120];
    egl_entry_t l_upd[120];
    int l_roms_n, l_upd_n;
    int l_keys_prod, l_keys_title, l_keys_cfg, l_keys_upd, l_keys_utd;
    char l_keys_ver[40], l_keys_rver[40], l_keys_state[24], l_keys_msg[200];
    int l_fw_installed, l_fw_ncas, l_fw_cfg, l_fw_extracted, l_fw_upd, l_fw_utd, l_kf_checking;
    char l_fw_ver[40], l_fw_rver[40], l_fw_state[24], l_fw_msg[200];
    double l_fw_got, l_fw_total;

    /* download destinations */
    drive_item_t drives[DRIVES_MAX];
    int drives_n;
    char drive_def[12], drive_def_label[32];
    int have_n, have_replace;
    char have[300];

    /* categories */
    category_t c_cats[20];
    int c_n;

    /* catalog */
    int cat_total, cat_n;
    cat_item_t cat_items[CAT_PAGE_MAX];

    /* cover */
    int cover_media;
    unsigned char* cover_buf;
    size_t cover_len;

    /* detail */
    detail_t detail;

    /* start/download job response */
    int new_job_id;

    /* job poll */
    char r_state[24], r_msg[260], r_err[260], r_browser[1200], r_saved[260];
    double r_got, r_total;
    int r_state_code;
    int r_dialog_opened;
    int r_http;

    /* jobs list */
    dl_item_t jobs[12];
    int jobs_n;
} job_t;

enum { SCR_CATALOG = 0, SCR_DETAIL = 1, SCR_LIBRARY = 2, SCR_DOWNLOADS = 3 };

typedef struct {
    int screen;
    int online;
    int status_fails;
    char conn_err[200];
    char svc_msg[200];
    char svc_err[240];
    unsigned int last_status_try, last_svc_try;
    unsigned int svc_sent_ms; /* when the payload was handed to the ELF loader */
    int inproc_tried;
    int inproc_started;
    int force_inproc; /* /data/switchstore.conf: inproc=1 (diagnostics) */
    char svc_version[24];
    int svc_restart_tried;
    int svc_restart_pending;
    unsigned int svc_restart_at;

    /* status */
    int catalog_count, crawling, crawl_page, crawl_pages, crawl_total, installed_count;
    int crawl_retrying;
    int verifying, verify_pending, catalog_total;
    char crawl_err[200];
    double free_bytes, total_bytes;
    int free_known;

    /* categories */
    category_t cats[20];
    int ncats;
    int cats_loaded;
    unsigned int cats_last_try; /* retry backoff while the first load fails */
    int cat_sel; /* index into cats */

    /* catalogue */
    int sort_idx; /* 0 az, 1 za, 2 new */
    int gen, gen_loaded;
    int total, offset, n;
    cat_item_t items[MAX_ITEMS];
    int sel, top_row;
    int cat_pending, cat_pending_offset, cat_pending_append;
    int cat_done; /* server has no more items (or the array is full) */
    char cat_err[200];
    int reload_keep_id;

    /* search (catalogue filter + on-screen keyboard overlay) */
    char search[64];
    char search_edit[64];
    int search_open;
    int search_kr, search_kc;

    /* covers */
    cover_entry_t covers[COVER_CACHE];
    unsigned int cover_tick;
    int cover_pending_media;
    int cover_bad[32]; /* media ids whose image could not be decoded */
    int ncover_bad;

    /* detail */
    detail_t d;
    int detail_pending;
    int detail_need;
    int detail_need_refresh; /* the queued detail request should bypass the cache */
    int detail_id;

    /* active download job */
    int job_id;
    int job_wp;
    char job_state[24];
    char job_msg[260];
    char job_err[260];
    char job_browser[1200];
    char job_saved[240];
    double job_got, job_total;
    double job_speed;
    double job_prev_got;
    unsigned int job_prev_ms;
    int job_speed_code; /* state code the speed was measured in */
    unsigned int job_last_poll;
    int job_dialog_attempted;
    int dialog_cancel_sent;
    int dialog_active;
    int dialog_running;
    int dialog_close_requested;
    int dialog_close_attempts;
    unsigned int dialog_opened_ms;
    unsigned int dialog_close_next_ms;
    int dialog_failed;
    int job_post_pending;
    int job_pending_wp; /* game id of the start request currently in flight */
    int job_poll_fails;
    int start_dl_queued; /* Cross pressed; start as soon as the request slot is free */

    /* options */
    int opt_sel;

    /* download destination window: 0 closed, 1 choose for this download,
       2 choose the general default (Library), 3 an update or DLC: shown only
       when there is already one */
    unsigned int drv_shown_ms; /* when the drive list appeared */
    int drv_open;
    int drv_sel, drv_loading;
    drive_item_t drives[DRIVES_MAX];
    int ndrives;
    char drv_def[12], drv_def_label[32];
    char drv_err[200];
    char dl_drive[12]; /* destination of the queued download */
    int dl_replace;    /* delete the older copy when it is saved */
    int have_n, have_replace; /* files the chosen title already has */
    char have[300];

    /* library: 0 = Games (roms), 1 = Updates & DLC (updates), 2 = Keys & Firmware;
       one cursor and scroll position per section */
    int lib_sec;
    int lib_sel[3];
    int lib_top[3];
    int keys_prod, keys_title, keys_cfg, keys_upd, keys_utd;
    char keys_ver[40], keys_rver[40], keys_state[24], keys_msg[200];
    int fw_installed, fw_ncas, fw_cfg, fw_extracted, fw_upd, fw_utd, kf_checking;
    char fw_ver[40], fw_rver[40], fw_state[24], fw_msg[200];
    double fw_got, fw_total;
    int kf_confirm, kf_confirm_sel; /* 0 none, 1 keys up-to-date modal, 2 firmware up-to-date modal */
    int kf_check_pending; /* force remote check once each time Keys & Firmware tab is entered */
    int lib_pending;
    unsigned int lib_last_poll;
    int lib_confirm; /* 0 none, 1 confirm delete, 2 delete request in flight */
    char lib_del_dir[16];
    char lib_del_drive[32];
    char lib_del_name[200];
    char lib_del_label[420]; /* the same file as the list shows it */
    char lib_note[220]; /* last delete result, shown next to the section tabs */
    int lib_note_err;
    unsigned int lib_note_ms;

    /* auto-update (service stages, app applies through updater.elf) */
    char upd_state[24], upd_version[64], upd_msg[200];
    int busy_jobs;
    unsigned int upd_apply_last;
    unsigned int upd_apply_at; /* ticks when the updater payload was sent */
    int upd_apply_sent;
    unsigned int upd_install_at; /* ticks of the last install POST (rate limit) */

    /* self-update prompt: release notes + explicit user confirmation */
    char upd_notes[UPD_NOTES_MAX];
    double upd_got, upd_total;
    int upd_check_sent;
    char upd_dismissed_version[64];
    int upd_prompt_open, upd_prompt_mode; /* mode 0 = ask, 1 = installing */
    char upd_prompt_version[64];
    int upd_notes_scroll, upd_nlines;
    char upd_lines[UPD_LINES_MAX][UPD_LINE_LEN];
    unsigned char upd_line_head[UPD_LINES_MAX];
    char upd_action_err[200];
    int upd_consent, upd_install_sent, upd_install_pending, upd_install_seen_active;
    unsigned int upd_check_at; /* SDL ticks when the last update check was requested */
    unsigned int upd_retry_at; /* when to retry a failed update check (0 = not scheduled) */
    int upd_check_retries;

    /* downloads window (all service jobs) */
    dl_item_t dl[12];
    int ndl;
    int ndl_active;
    int dl_pending;
    unsigned int dl_last_poll;
    int dl_sel_id;

    /* queued control actions (pause/resume/cancel) when another request is busy */
    int ctl_q_kind[8];
    int ctl_q_id[8];
    int ctl_q_head, ctl_q_tail;

    /* autotest */
    char autotest_url[300];
    char autotest_file[140];
    int autotest_started;
    int autotest_mode;

    /* cover/detail for selected */
    unsigned int last_cover_req_ms;
} app_t;

static app_t app;
static job_t* g_job = NULL;        /* foreground request: catalog/detail/start/update/control */
static job_t* g_status_job = NULL; /* background pollers never starve the UI request slot */
static job_t* g_cover_job = NULL;
static job_t* g_jobs_job = NULL;
static job_t* g_lib_job = NULL;
static job_t* g_drives_job = NULL;
static job_t* g_jobpoll_job = NULL;
static job_t* g_diag_job = NULL;
static int g_diag_ready_sent = 0;
static int g_diag_error_sent = 0;
static void* g_brand_tex = NULL;   /* embedded Action Man brand mark */
static int g_brand_w = 0, g_brand_h = 0;
static char g_last_crawl_err_logged[200] = ""; /* avoid logging the same crawl error every poll */
static volatile int g_running = 1;
static int g_catalog_shown = -1; /* total reported by the last loaded catalogue page */

static egl_entry_t g_egl_roms[120];
static int g_egl_roms_n;
static egl_entry_t g_egl_upd[120];
static int g_egl_upd_n;

/* "Real Name - file1.nsp", or just the file name when it already says it. */
static const char* egl_label(const egl_entry_t* e, char* out, size_t cap) {
    if (e->title[0]) snprintf(out, cap, "%s  —  %s", e->title, e->name);
    else snprintf(out, cap, "%s", e->name);
    return out;
}

static void sort_egl_entries(egl_entry_t* out, int n) {
    for (int i = 1; i < n; i++) {
        egl_entry_t key = out[i];
        int k = i - 1;
        while (k >= 0 && strcasecmp(out[k].title[0] ? out[k].title : out[k].name, key.title[0] ? key.title : key.name) > 0) { out[k + 1] = out[k]; k--; }
        out[k + 1] = key;
    }
}

/* ------------------------------------------------------------------ logging */

static SDL_SpinLock g_log_spin = 0;
static char g_log_path[160] = ""; /* first writable log destination (under g_log_spin) */

static int log_write_line(const char* path, const char* line) {
    FILE* f = fopen(path, "a");
    if (!f) return 0;
    time_t t = time(NULL);
    struct tm* tmv = localtime(&t);
    if (tmv) fprintf(f, "[%02d:%02d:%02d] ", tmv->tm_hour, tmv->tm_min, tmv->tm_sec);
    fputs(line, f);
    fputc('\n', f);
    fclose(f);
    return 1;
}

void logmsg(const char* fmt, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    SDL_AtomicLock(&g_log_spin);
    if (!g_log_path[0]) {
        if (log_write_line(LOG_FILE, line)) snprintf(g_log_path, sizeof g_log_path, "%s", LOG_FILE);
        else if (log_write_line(LOG_FALLBACK_FILE, line))
            snprintf(g_log_path, sizeof g_log_path, "%s", LOG_FALLBACK_FILE);
    } else if (!log_write_line(g_log_path, line)) {
        const char* alt = !strcmp(g_log_path, LOG_FILE) ? LOG_FALLBACK_FILE : LOG_FILE;
        if (log_write_line(alt, line)) snprintf(g_log_path, sizeof g_log_path, "%s", alt);
    }
    SDL_AtomicUnlock(&g_log_spin);
}

static const char* log_path(void) { return g_log_path[0] ? g_log_path : LOG_FILE; }

/* ------------------------------------------------------------------ helpers */

static void fmt_bytes(double b, char* out, size_t cap) {
    const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    int i = 0;
    while (b >= 1024.0 && i < 4) { b /= 1024.0; i++; }
    if (i == 0) snprintf(out, cap, "%.0f %s", b, units[i]);
    else if (b >= 100.0) snprintf(out, cap, "%.0f %s", b, units[i]);
    else snprintf(out, cap, "%.1f %s", b, units[i]);
}

/* Remaining time from bytes left and a bytes/sec speed (download or unpack).
   Writes "45s left", "3m 20s left" or "1h 05m left"; returns 0 and leaves
   out empty when there is no usable estimate. */
static int fmt_eta(double left_bytes, double speed, char* out, size_t cap) {
    if (out && cap) out[0] = 0;
    if (!out || cap < 8 || left_bytes <= 0 || speed <= 0) return 0;
    double secs = left_bytes / speed;
    if (secs < 0.5) secs = 0.5;
    if (secs > 99.0 * 3600.0) return 0;
    int s = (int)(secs + 0.5);
    if (s < 60) {
        snprintf(out, cap, "%ds left", s);
    } else if (s < 3600) {
        int m = s / 60, r = s % 60;
        if (r) snprintf(out, cap, "%dm %ds left", m, r);
        else snprintf(out, cap, "%dm left", m);
    } else {
        int h = s / 3600, m = (s % 3600) / 60;
        if (m) snprintf(out, cap, "%dh %dm left", h, m);
        else snprintf(out, cap, "%dh left", h);
    }
    return 1;
}

static const char* MONTHS[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
static void pretty_date(const char* iso, char* out, size_t cap) {
    int y = 0, m = 0, d = 0;
    if (iso && sscanf(iso, "%d-%d-%d", &y, &m, &d) == 3 && m >= 1 && m <= 12)
        snprintf(out, cap, "%d %s %d", d, MONTHS[m - 1], y);
    else snprintf(out, cap, "%s", iso ? iso : "");
}

static int str_ends_ci(const char* s, const char* suf) {
    size_t ls = strlen(s), lf = strlen(suf);
    if (ls < lf) return 0;
    return strcasecmp(s + ls - lf, suf) == 0;
}

static void json_escape_str(const char* in, char* out, size_t cap) {
    size_t n = 0;
    for (const unsigned char* p = (const unsigned char*)(in ? in : ""); *p && n + 8 < cap; p++) {
        unsigned char c = *p;
        if (c == '"' || c == '\\') { out[n++] = '\\'; out[n++] = (char)c; }
        else if (c == '\n') { out[n++] = '\\'; out[n++] = 'n'; }
        else if (c == '\r') { out[n++] = '\\'; out[n++] = 'r'; }
        else if (c == '\t') { out[n++] = '\\'; out[n++] = 't'; }
        else if (c < 0x20) n += (size_t)snprintf(out + n, cap - n, "\\u%04x", c);
        else out[n++] = (char)c;
    }
    out[n] = 0;
}

/* First 16-digit title id in a file name or link, 0 when it has none. */
static unsigned long long name_title_id(const char* name) {
    for (const char* p = name; *p; p++) {
        if (!isxdigit((unsigned char)*p)) continue;
        size_t n = strspn(p, "0123456789abcdefABCDEF");
        if (n == 16 && p[0] == '0' && p[1] == '1') {
            char hex[17];
            memcpy(hex, p, 16);
            hex[16] = 0;
            return strtoull(hex, NULL, 16);
        }
        p += n - 1;
    }
    return 0;
}

static void url_encode_q(const char* in, char* out, size_t cap) {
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

static void mkdir_p_simple(const char* path) {
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/') { *p = 0; mkdir(tmp, 0777); *p = '/'; }
    }
    mkdir(tmp, 0777);
}

static void load_conf(void) {
    FILE* f = fopen(CONF_FILE, "r");
    if (!f) return;
    char line[400];
    while (fgets(line, sizeof line, f)) {
        char* nl = strpbrk(line, "\r\n");
        if (nl) *nl = 0;
        if (!strncmp(line, "autotest=", 9)) {
            char* sep = strchr(line + 9, '|');
            if (sep) {
                *sep = 0;
                snprintf(app.autotest_url, sizeof app.autotest_url, "%s", line + 9);
                snprintf(app.autotest_file, sizeof app.autotest_file, "%s", sep + 1);
            } else {
                snprintf(app.autotest_url, sizeof app.autotest_url, "%s", line + 9);
            }
        } else if (!strncmp(line, "inproc=", 7)) {
            app.force_inproc = atoi(line + 7) != 0;
        }
    }
    fclose(f);
}

/* read remaining child output after writing all data (elfldr closes its side) */
static void drain_socket(int fd) {
    char tmp[256];
    struct timeval tv = {2, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    while (recv(fd, tmp, sizeof tmp, 0) > 0) {
    }
}

static __attribute__((noinline)) int stream_file_to_loader(const char* path, char* err, size_t errcap) {
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size < 1000) {
        snprintf(err, errcap, "payload file missing: %s", path);
        return -1;
    }
    char last[240] = {0};
    /* 9021 is the standard elfldr port (nexHEN / etaHEN / ps5-payload-sdk);
       9020 is the bootstrap loader some exploits leave listening. */
    const int ports[2] = {9021, 9020};
    for (int pi = 0; pi < 2; pi++) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) { snprintf(err, errcap, "socket failed (%d)", errno); return -1; }
        struct timeval tv = {5, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof sa);
        sa.sin_family = AF_INET;
        sa.sin_port = htons((unsigned short)ports[pi]);
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (connect(fd, (struct sockaddr*)&sa, sizeof sa) != 0) {
            snprintf(last, sizeof last,
                     "no ELF loader on port %d (enable ELF Loader / elfldr in your HEN)", ports[pi]);
            close(fd);
            continue;
        }
        FILE* f = fopen(path, "rb");
        if (!f) { snprintf(err, errcap, "cannot open payload: %s", path); close(fd); return -1; }
        char* buf = malloc(65536);
        if (!buf) { fclose(f); close(fd); snprintf(err, errcap, "out of memory"); return -1; }
        size_t n;
        int bad = 0;
        while ((n = fread(buf, 1, 65536, f)) > 0) {
            size_t off = 0;
            while (off < n) {
                ssize_t w = send(fd, buf + off, n - off, 0);
                if (w <= 0) { bad = 1; break; }
                off += (size_t)w;
            }
            if (bad) break;
        }
        free(buf);
        fclose(f);
        if (bad) { snprintf(err, errcap, "ELF loader stopped taking the payload"); close(fd); return -1; }
        shutdown(fd, SHUT_WR);
        drain_socket(fd);
        close(fd);
        return 0;
    }
    snprintf(err, errcap, "%s", last[0] ? last
             : "no ELF loader on port 9021 (enable ELF Loader / elfldr in your HEN)");
    return -1;
}

static const char* job_state_of(int code) {
    switch (code) {
        case 1: return "browser";
        case 3: return "downloading";
        case 4: return "extracting";
        case 5: return "done";
        case 6: return "failed";
        case 7: return "cancelled";
        case 8: return "paused";
        default: return "idle";
    }
}
static int state_code(const char* s) {
    if (!s) return 0;
    if (!strcmp(s, "browser")) return 1;
    if (!strcmp(s, "downloading")) return 3;
    if (!strcmp(s, "extracting")) return 4;
    if (!strcmp(s, "done")) return 5;
    if (!strcmp(s, "failed")) return 6;
    if (!strcmp(s, "cancelled")) return 7;
    if (!strcmp(s, "paused")) return 8;
    return 0;
}
static int job_terminal(const char* s) {
    return !strcmp(s, "done") || !strcmp(s, "failed") || !strcmp(s, "cancelled");
}
static int job_active_now(void) { return app.job_id > 0 && app.job_state[0] && !job_terminal(app.job_state); }

/* ------------------------------------------------------------------ cover cache */

static cover_entry_t* cover_find(int media) {
    for (int i = 0; i < COVER_CACHE; i++)
        if (app.covers[i].tex && app.covers[i].media == media) {
            app.covers[i].last_used = ++app.cover_tick;
            return &app.covers[i];
        }
    return NULL;
}

static void cover_put(int media, void* tex, int w, int h) {
    int slot = -1, oldest = 0;
    unsigned int oldest_used = 0xFFFFFFFFu;
    for (int i = 0; i < COVER_CACHE; i++) {
        if (!app.covers[i].tex) { slot = i; break; }
        if (app.covers[i].last_used < oldest_used) { oldest_used = app.covers[i].last_used; oldest = i; }
    }
    if (slot < 0) {
        slot = oldest;
        if (app.covers[slot].tex) ui_img_free(app.covers[slot].tex);
    }
    app.covers[slot].media = media;
    app.covers[slot].tex = tex;
    app.covers[slot].w = w;
    app.covers[slot].h = h;
    app.covers[slot].last_used = ++app.cover_tick;
    app.covers[slot].born = SDL_GetTicks() ? SDL_GetTicks() : 1u;
}

static void cover_clear_all(void) {
    for (int i = 0; i < COVER_CACHE; i++) {
        if (app.covers[i].tex) ui_img_free(app.covers[i].tex);
        app.covers[i].tex = NULL;
        app.covers[i].media = 0;
    }
}

/* Unsupported cover formats (e.g. AVIF) must not be re-requested forever. */
static int cover_is_bad(int media) {
    for (int i = 0; i < app.ncover_bad; i++)
        if (app.cover_bad[i] == media) return 1;
    return 0;
}

static void cover_mark_bad(int media) {
    if (media <= 0 || cover_is_bad(media)) return;
    if (app.ncover_bad < 32) app.cover_bad[app.ncover_bad++] = media;
}

/* ------------------------------------------------------------------ workers */

static int start_job(job_t* j);
static void request_diag_upload(const char* reason);

static int thread_main(void* arg) {
    job_t* j = (job_t*)arg;
    char url[1800], err[256] = {0};
    http_resp r;

    if (j->kind == J_STATUS) {
        snprintf(url, sizeof url, "%s/api/status", SERVICE_BASE);
        if (http_request("GET", url, NULL, NULL, &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else if (r.status != 200 || !r.body) { snprintf(j->err, sizeof j->err, "service HTTP %d", r.status); http_resp_free(&r); }
        else {
            jval* root = json_parse(r.body);
            http_resp_free(&r);
            if (!root) snprintf(j->err, sizeof j->err, "bad status JSON");
            else {
                snprintf(j->s_version, sizeof j->s_version, "%s", jstr(jget(root, "version"), ""));
                j->s_catalog = jint(jget(root, "catalog"), 0);
                j->s_crawling = jbool(jget(root, "crawling"), 0);
                j->s_cretyring = jbool(jget(root, "crawlRetrying"), 0);
                j->s_cpage = jint(jget(root, "crawlPage"), 0);
                j->s_cpages = jint(jget(root, "crawlPages"), 0);
                j->s_ctotal = jint(jget(root, "crawlTotal"), 0);
                j->s_installed = jint(jget(root, "installed"), 0);
                j->s_verifying = jbool(jget(root, "verifying"), 0);
                j->s_vpending = jint(jget(root, "verifyPending"), 0);
                j->s_cattotal = jint(jget(root, "catalogTotal"), 0);
                j->s_free = jnum(jget(root, "freeBytes"), 0);
                j->s_total = jnum(jget(root, "totalBytes"), 0);
                snprintf(j->s_cerr, sizeof j->s_cerr, "%s", jstr(jget(root, "crawlError"), ""));
                j->s_busy_jobs = jint(jget(root, "busyJobs"), 0);
                snprintf(j->s_upd_state, sizeof j->s_upd_state, "%s", jstr(jget(root, "updateState"), ""));
                snprintf(j->s_upd_version, sizeof j->s_upd_version, "%s", jstr(jget(root, "updateVersion"), ""));
                snprintf(j->s_upd_msg, sizeof j->s_upd_msg, "%s", jstr(jget(root, "updateMessage"), ""));
                snprintf(j->s_upd_notes, sizeof j->s_upd_notes, "%s", jstr(jget(root, "updateNotes"), ""));
                j->s_upd_got = jnum(jget(root, "updateGot"), 0);
                j->s_upd_total = jnum(jget(root, "updateTotal"), 0);
                json_free(root);
                j->ok = 1;
            }
        }
    } else if (j->kind == J_CATS) {
        snprintf(url, sizeof url, "%s/api/categories", SERVICE_BASE);
        if (http_request("GET", url, NULL, NULL, &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else if (r.status != 200 || !r.body) { snprintf(j->err, sizeof j->err, "HTTP %d", r.status); http_resp_free(&r); }
        else {
            jval* root = json_parse(r.body);
            http_resp_free(&r);
            if (!root) snprintf(j->err, sizeof j->err, "bad categories JSON");
            else {
                jval* items = jget(root, "items");
                int n = jlen(items);
                j->c_n = 0;
                for (int i = 0; i < n && j->c_n < 20; i++) {
                    jval* it = jat(items, i);
                    category_t* c = &j->c_cats[j->c_n];
                    c->id = jint(jget(it, "id"), 0);
                    snprintf(c->name, sizeof c->name, "%s", jstr(jget(it, "name"), "?"));
                    c->count = jint(jget(it, "count"), 0);
                    j->c_n++;
                }
                json_free(root);
                j->ok = 1;
            }
        }
    } else if (j->kind == J_CATALOG) {
        const char* sorts[] = {"az", "za", "new"};
        char qenc[220] = {0};
        if (j->s2[0]) url_encode_q(j->s2, qenc, sizeof qenc);
        snprintf(url, sizeof url, "%s/api/catalog?cat=%d&sort=%s&offset=%d&limit=%d%s%s", SERVICE_BASE, j->a,
                 sorts[j->b % 3], j->offset, PAGE_SIZE, qenc[0] ? "&q=" : "", qenc);
        if (http_request("GET", url, NULL, NULL, &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else if (r.status != 200 || !r.body) { snprintf(j->err, sizeof j->err, "HTTP %d", r.status); http_resp_free(&r); }
        else {
            jval* root = json_parse(r.body);
            http_resp_free(&r);
            if (!root) snprintf(j->err, sizeof j->err, "bad catalog JSON");
            else {
                j->cat_total = jint(jget(root, "total"), 0);
                jval* items = jget(root, "items");
                int n = jlen(items);
                if (n > CAT_PAGE_MAX) n = CAT_PAGE_MAX;
                for (int i = 0; i < n; i++) {
                    jval* it = jat(items, i);
                    cat_item_t* c = &j->cat_items[i];
                    memset(c, 0, sizeof *c);
                    c->id = jint(jget(it, "id"), 0);
                    c->media = jint(jget(it, "media"), 0);
                    snprintf(c->title, sizeof c->title, "%s", jstr(jget(it, "title"), ""));
                    snprintf(c->date, sizeof c->date, "%.10s", jstr(jget(it, "date"), ""));
                    snprintf(c->fmt, sizeof c->fmt, "%s", jstr(jget(it, "fmt"), "NSP"));
                    c->ready = jbool(jget(it, "ready"), 0);
                }
                j->cat_n = n;
                json_free(root);
                j->ok = 1;
            }
        }
    } else if (j->kind == J_COVER) {
        snprintf(url, sizeof url, "%s/api/cover/%d", SERVICE_BASE, j->a);
        if (http_request("GET", url, NULL, NULL, &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else if (r.status != 200 || !r.body || r.len < 64) { snprintf(j->err, sizeof j->err, "cover HTTP %d", r.status); http_resp_free(&r); }
        else {
            j->cover_media = j->a;
            j->cover_buf = (unsigned char*)r.body;
            j->cover_len = r.len;
            r.body = NULL;
            j->ok = 1;
        }
    } else if (j->kind == J_DETAIL) {
        snprintf(url, sizeof url, "%s/api/game/%d%s", SERVICE_BASE, j->a, j->b ? "?refresh=1" : "");
        if (http_request("GET", url, NULL, NULL, &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else if (r.status != 200 || !r.body) { snprintf(j->err, sizeof j->err, "HTTP %d", r.status); http_resp_free(&r); }
        else {
            jval* root = json_parse(r.body);
            http_resp_free(&r);
            if (!root) snprintf(j->err, sizeof j->err, "bad detail JSON");
            else {
                detail_t* d = &j->detail;
                memset(d, 0, sizeof *d);
                d->id = jint(jget(root, "id"), j->a);
                d->media = jint(jget(root, "media"), 0);
                d->installed = jbool(jget(root, "installed"), 0);
                snprintf(d->title, sizeof d->title, "%s", jstr(jget(root, "title"), ""));
                snprintf(d->date, sizeof d->date, "%.10s", jstr(jget(root, "date"), ""));
                snprintf(d->formats, sizeof d->formats, "%s", jstr(jget(root, "formats"), "NSP"));
                snprintf(d->cover, sizeof d->cover, "%s", jstr(jget(root, "cover"), ""));
                snprintf(d->source, sizeof d->source, "%s", jstr(jget(root, "source"), "romslab.com"));
                jval* opts = jget(root, "options");
                int n = jlen(opts);
                for (int i = 0; i < n && d->nopts < MAX_OPTIONS; i++) {
                    jval* o = jat(opts, i);
                    option_t* op = &d->opts[d->nopts++];
                    memset(op, 0, sizeof *op);
                    snprintf(op->url, sizeof op->url, "%s", jstr(jget(o, "url"), ""));
                    snprintf(op->label, sizeof op->label, "%s", jstr(jget(o, "label"), "Download"));
                    snprintf(op->host, sizeof op->host, "%s", jstr(jget(o, "host"), ""));
                    snprintf(op->kind, sizeof op->kind, "%s", jstr(jget(o, "kind"), "game"));
                    snprintf(op->filename, sizeof op->filename, "%s", jstr(jget(o, "filename"), ""));
                    op->mirror = jbool(jget(o, "mirror"), 0);
                }
                json_free(root);
                j->ok = 1;
            }
        }
    } else if (j->kind == J_START_DL || j->kind == J_START_TEST) {
        snprintf(url, sizeof url, "%s/api/%s", SERVICE_BASE, j->kind == J_START_DL ? "download" : "test_capture");
        if (http_request("POST", url, NULL, j->s1, &r, err, sizeof err) != 0) {
            snprintf(j->err, sizeof j->err, "%s", err);
        } else if (r.status != 200 || !r.body) {
            if (r.body) {
                jval* root = json_parse(r.body);
                snprintf(j->err, sizeof j->err, "%s", root ? jstr(jget(root, "error"), "service refused the download") : "service refused the download");
                if (root) json_free(root);
            } else snprintf(j->err, sizeof j->err, "HTTP %d", r.status);
            http_resp_free(&r);
        } else {
            jval* root = json_parse(r.body);
            http_resp_free(&r);
            if (!root) snprintf(j->err, sizeof j->err, "bad start JSON");
            else {
                j->new_job_id = jint(jget(root, "id"), 0);
                json_free(root);
                j->ok = j->new_job_id > 0;
                if (!j->ok) snprintf(j->err, sizeof j->err, "service returned no job id");
            }
        }
    } else if (j->kind == J_JOB) {
        snprintf(url, sizeof url, "%s/api/job/%d", SERVICE_BASE, j->a);
        if (http_request("GET", url, NULL, NULL, &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else if (r.status != 200 || !r.body) { j->r_http = (int)r.status; snprintf(j->err, sizeof j->err, "HTTP %d", r.status); http_resp_free(&r); }
        else {
            jval* root = json_parse(r.body);
            http_resp_free(&r);
            if (!root) snprintf(j->err, sizeof j->err, "bad job JSON");
            else {
                snprintf(j->r_state, sizeof j->r_state, "%s", jstr(jget(root, "state"), "idle"));
                snprintf(j->r_msg, sizeof j->r_msg, "%s", jstr(jget(root, "message"), ""));
                snprintf(j->r_err, sizeof j->r_err, "%s", jstr(jget(root, "error"), ""));
                snprintf(j->r_browser, sizeof j->r_browser, "%s", jstr(jget(root, "browserUrl"), ""));
                snprintf(j->r_saved, sizeof j->r_saved, "%s", jstr(jget(root, "savedName"), ""));
                j->r_got = jnum(jget(root, "got"), 0);
                j->r_total = jnum(jget(root, "total"), 0);
                j->r_dialog_opened = jbool(jget(root, "dialogOpened"), 0);
                j->r_state_code = 0;
                if (!strcmp(j->r_state, "browser")) j->r_state_code = 1;
                else if (!strcmp(j->r_state, "downloading")) j->r_state_code = 3;
                else if (!strcmp(j->r_state, "extracting")) j->r_state_code = 4;
                else if (!strcmp(j->r_state, "done")) j->r_state_code = 5;
                else if (!strcmp(j->r_state, "failed")) j->r_state_code = 6;
                else if (!strcmp(j->r_state, "cancelled")) j->r_state_code = 7;
                else if (!strcmp(j->r_state, "paused")) j->r_state_code = 8;
                json_free(root);
                j->ok = 1;
            }
        }
    } else if (j->kind == J_JOBS) {
        snprintf(url, sizeof url, "%s/api/jobs", SERVICE_BASE);
        if (http_request("GET", url, NULL, NULL, &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else if (r.status != 200 || !r.body) { snprintf(j->err, sizeof j->err, "HTTP %d", r.status); http_resp_free(&r); }
        else {
            jval* root = json_parse(r.body);
            http_resp_free(&r);
            if (!root) snprintf(j->err, sizeof j->err, "bad jobs JSON");
            else {
                jval* arr = jget(root, "jobs");
                int n = jlen(arr);
                j->jobs_n = 0;
                for (int i = 0; i < n && j->jobs_n < 12; i++) {
                    jval* it = jat(arr, i);
                    dl_item_t* d = &j->jobs[j->jobs_n++];
                    memset(d, 0, sizeof *d);
                    d->id = jint(jget(it, "id"), 0);
                    d->wp = jint(jget(it, "wpId"), 0);
                    snprintf(d->title, sizeof d->title, "%s", jstr(jget(it, "title"), ""));
                    snprintf(d->kind, sizeof d->kind, "%s", jstr(jget(it, "kind"), "game"));
                    snprintf(d->host, sizeof d->host, "%s", jstr(jget(it, "host"), ""));
                    snprintf(d->state, sizeof d->state, "%s", jstr(jget(it, "state"), "idle"));
                    snprintf(d->message, sizeof d->message, "%s", jstr(jget(it, "message"), ""));
                    snprintf(d->error, sizeof d->error, "%s", jstr(jget(it, "error"), ""));
                    snprintf(d->saved, sizeof d->saved, "%s", jstr(jget(it, "savedName"), ""));
                    snprintf(d->drive, sizeof d->drive, "%s", jstr(jget(it, "drive"), ""));
                    d->got = jnum(jget(it, "got"), 0);
                    d->total = jnum(jget(it, "total"), 0);
                    d->elapsed = jnum(jget(it, "elapsedMs"), 0);
                }
                json_free(root);
                j->ok = 1;
            }
        }
    } else if (j->kind == J_OPENED) {
        snprintf(url, sizeof url, "%s/api/job/%d/opened", SERVICE_BASE, j->a);
        if (http_request("POST", url, NULL, "{}", &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else { http_resp_free(&r); j->ok = 1; }
    } else if (j->kind == J_CANCEL || j->kind == J_PAUSE || j->kind == J_RESUME || j->kind == J_CLEAR) {
        const char* ep = j->kind == J_CANCEL ? "cancel" : j->kind == J_PAUSE ? "pause" : j->kind == J_CLEAR ? "clear" : "resume";
        if (j->kind == J_CLEAR) snprintf(url, sizeof url, "%s/api/jobs/clear", SERVICE_BASE);
        else snprintf(url, sizeof url, "%s/api/%s/%d", SERVICE_BASE, ep, j->a);
        if (http_request("POST", url, NULL, "{}", &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else {
            int ok = r.status == 200;
            if (r.body) {
                jval* root = json_parse(r.body);
                if (root) {
                    ok = jbool(jget(root, "ok"), ok);
                    json_free(root);
                }
            }
            http_resp_free(&r);
            j->ok = ok;
            if (!ok) snprintf(j->err, sizeof j->err, "service refused the %s", ep);
        }
    } else if (j->kind == J_START_SVC) {
        char e[240] = {0};
        char last_err[240] = {0};
        const char* paths[3] = {SERVICE_ELF_APP, SERVICE_ELF_1, SERVICE_ELF_2};
        int rc = -1;
        for (int i = 0; i < 3 && rc != 0; i++) {
            struct stat st;
            if (stat(paths[i], &st) != 0 || st.st_size < 1000) continue;
            rc = stream_file_to_loader(paths[i], e, sizeof e);
            if (rc == 0) snprintf(j->s1, sizeof j->s1, "%s", paths[i]);
            else snprintf(last_err, sizeof last_err, "%s", e);
        }
        if (rc == 0) {
            j->ok = 1;
            /* give elfldr a moment to spawn and bind the service port */
            SDL_Delay(1200);
        } else {
            snprintf(j->err, sizeof j->err, "%s",
                     last_err[0] ? last_err : "no bundled switchd.elf found (app0 / data)");
        }
    } else if (j->kind == J_STOP_SVC) {
        snprintf(url, sizeof url, "%s/api/shutdown", SERVICE_BASE);
        if (http_request("POST", url, NULL, "{}", &r, err, sizeof err) == 0) http_resp_free(&r);
        else logmsg("service shutdown request: %s", err);
        SDL_Delay(800);
        j->ok = 1;
    } else if (j->kind == J_LIB) {
        snprintf(url, sizeof url, "%s/api/library%s", SERVICE_BASE,
                 j->a == 2 ? "?check=force" : (j->a == 1 ? "?check=1" : ""));
        if (http_request("GET", url, NULL, NULL, &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else if (r.status != 200 || !r.body) { snprintf(j->err, sizeof j->err, "HTTP %d", r.status); http_resp_free(&r); }
        else {
            jval* root = json_parse(r.body);
            http_resp_free(&r);
            if (!root) snprintf(j->err, sizeof j->err, "bad library JSON");
            else {
                jval* files = jget(root, "files");
                int n = jlen(files);
                j->l_roms_n = 0;
                j->l_upd_n = 0;
                for (int i = 0; i < n; i++) {
                    jval* it = jat(files, i);
                    const char* name = jstr(jget(it, "name"), "");
                    if (!name[0]) continue;
                    int is_upd = !strcmp(jstr(jget(it, "dir"), "roms"), "updates");
                    egl_entry_t* dst;
                    if (is_upd) {
                        if (j->l_upd_n >= 120) continue;
                        dst = &j->l_upd[j->l_upd_n++];
                    } else {
                        if (j->l_roms_n >= 120) continue;
                        dst = &j->l_roms[j->l_roms_n++];
                    }
                    memset(dst, 0, sizeof *dst);
                    snprintf(dst->name, sizeof dst->name, "%s", name);
                    dst->size = (long long)jnum(jget(it, "size"), 0);
                    snprintf(dst->dir, sizeof dst->dir, "%s", jstr(jget(it, "dir"), "roms"));
                    snprintf(dst->drive, sizeof dst->drive, "%s", jstr(jget(it, "drive"), ""));
                    dst->id = strtoull(jstr(jget(it, "titleId"), "0"), NULL, 16);
                    snprintf(dst->title, sizeof dst->title, "%s", jstr(jget(it, "title"), ""));
                    dst->wp_id = jint(jget(it, "wpId"), 0);
                }
                jval* ko = jget(root, "keys");
                if (ko) {
                    j->l_keys_prod = jbool(jget(ko, "prod"), 0);
                    j->l_keys_title = jbool(jget(ko, "title"), 0);
                    j->l_keys_cfg = jbool(jget(ko, "configured"), 0);
                    j->l_keys_upd = jbool(jget(ko, "updateAvailable"), 0);
                    j->l_keys_utd = jbool(jget(ko, "upToDate"), 0);
                    if (jbool(jget(ko, "checking"), 0)) j->l_kf_checking = 1;
                    snprintf(j->l_keys_ver, sizeof j->l_keys_ver, "%s", jstr(jget(ko, "version"), ""));
                    snprintf(j->l_keys_rver, sizeof j->l_keys_rver, "%s", jstr(jget(ko, "remoteVersion"), ""));
                    snprintf(j->l_keys_state, sizeof j->l_keys_state, "%s", jstr(jget(ko, "state"), "idle"));
                    snprintf(j->l_keys_msg, sizeof j->l_keys_msg, "%s", jstr(jget(ko, "message"), ""));
                }
                jval* fo = jget(root, "firmware");
                if (fo) {
                    j->l_fw_installed = jbool(jget(fo, "installed"), 0);
                    j->l_fw_ncas = jint(jget(fo, "ncaCount"), 0);
                    j->l_fw_cfg = jbool(jget(fo, "configured"), 0);
                    j->l_fw_extracted = jint(jget(fo, "extracted"), 0);
                    j->l_fw_upd = jbool(jget(fo, "updateAvailable"), 0);
                    j->l_fw_utd = jbool(jget(fo, "upToDate"), 0);
                    if (jbool(jget(fo, "checking"), 0)) j->l_kf_checking = 1;
                    snprintf(j->l_fw_ver, sizeof j->l_fw_ver, "%s", jstr(jget(fo, "version"), ""));
                    snprintf(j->l_fw_rver, sizeof j->l_fw_rver, "%s", jstr(jget(fo, "remoteVersion"), ""));
                    snprintf(j->l_fw_state, sizeof j->l_fw_state, "%s", jstr(jget(fo, "state"), "idle"));
                    snprintf(j->l_fw_msg, sizeof j->l_fw_msg, "%s", jstr(jget(fo, "message"), ""));
                    j->l_fw_got = jnum(jget(fo, "got"), 0);
                    j->l_fw_total = jnum(jget(fo, "total"), 0);
                }
                json_free(root);
                j->ok = 1;
            }
        }
    } else if (j->kind == J_FETCH_KEYS || j->kind == J_FETCH_FW) {
        int is_fw = (j->kind == J_FETCH_FW);
        snprintf(url, sizeof url, "%s/api/%s/fetch", SERVICE_BASE, is_fw ? "firmware" : "keys");
        if (http_request("POST", url, NULL, "{}", &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else {
            if (r.body) {
                jval* root = json_parse(r.body);
                if (root) {
                    const char* e = jstr(jget(root, "error"), "");
                    if (e && *e) snprintf(j->err, sizeof j->err, "%s", e);
                    json_free(root);
                }
            }
            j->ok = (r.status == 200);
            if (!j->ok && !j->err[0]) snprintf(j->err, sizeof j->err, "HTTP %d", r.status);
            http_resp_free(&r);
        }
    } else if (j->kind == J_KF_CHECK) {
        snprintf(url, sizeof url, "%s/api/setup/check", SERVICE_BASE);
        const char* body = j->a ? "{\"force\":true}" : "{}";
        if (http_request("POST", url, NULL, body, &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else {
            j->ok = (r.status == 200);
            http_resp_free(&r);
        }
    } else if (j->kind == J_DRIVES) {
        /* s1 empty = read the drives, else the body that saves the default */
        if (j->a > 0) {
            char title[760];
            url_encode_q(j->s3, title, sizeof title);
            snprintf(url, sizeof url, "%s/api/drives?wp=%d&kind=%s&id=%016llx&title=%s", SERVICE_BASE, j->a, j->s2,
                     j->title_id, title);
        }
        else snprintf(url, sizeof url, "%s/api/drives", SERVICE_BASE);
        if (http_request(j->s1[0] ? "POST" : "GET", url, NULL, j->s1[0] ? j->s1 : NULL, &r, err, sizeof err) != 0) {
            snprintf(j->err, sizeof j->err, "%s", err);
        } else {
            int status = (int)r.status;
            jval* root = r.body ? json_parse(r.body) : NULL;
            http_resp_free(&r);
            if (status != 200 || !root) {
                snprintf(j->err, sizeof j->err, "%s", jstr(jget(root, "error"), "could not read the drives"));
            } else {
                jval* arr = jget(root, "drives");
                int n = jlen(arr);
                for (int i = 0; i < n && j->drives_n < DRIVES_MAX; i++) {
                    jval* it = jat(arr, i);
                    drive_item_t* d = &j->drives[j->drives_n++];
                    snprintf(d->key, sizeof d->key, "%s", jstr(jget(it, "key"), ""));
                    snprintf(d->label, sizeof d->label, "%s", jstr(jget(it, "label"), ""));
                    snprintf(d->path, sizeof d->path, "%s", jstr(jget(it, "path"), ""));
                    d->free_b = jnum(jget(it, "free"), -1);
                    d->total_b = jnum(jget(it, "total"), -1);
                }
                snprintf(j->drive_def, sizeof j->drive_def, "%s", jstr(jget(root, "default"), "data"));
                snprintf(j->drive_def_label, sizeof j->drive_def_label, "%s", jstr(jget(root, "defaultLabel"), ""));
                jval* have = jget(root, "existing");
                j->have_n = have ? jlen(have) : 0;
                j->have_replace = jbool(jget(root, "canReplace"), 0);
                if (j->have_n > 0) {
                    jval* it = jat(have, 0);
                    char more[24] = "";
                    if (j->have_n > 1) snprintf(more, sizeof more, " (+%d more)", j->have_n - 1);
                    snprintf(j->have, sizeof j->have, "%s %s%s: %s",
                             jbool(jget(root, "byName"), 0) ? "You may already have this on" : "Already on", jstr(jget(it, "drive"), ""), more,
                             jstr(jget(it, "name"), ""));
                }
                j->ok = 1;
            }
            if (root) json_free(root);
        }
    } else if (j->kind == J_LIB_DEL) {
        snprintf(url, sizeof url, "%s/api/library/delete", SERVICE_BASE);
        if (http_request("POST", url, NULL, j->s1, &r, err, sizeof err) != 0) {
            snprintf(j->err, sizeof j->err, "%s", err);
        } else {
            int ok = r.status == 200;
            int status = (int)r.status;
            if (r.body) {
                jval* root = json_parse(r.body);
                if (root) {
                    ok = jbool(jget(root, "ok"), ok);
                    if (!ok) snprintf(j->err, sizeof j->err, "%s", jstr(jget(root, "error"), "service refused the delete"));
                    json_free(root);
                }
            }
            http_resp_free(&r);
            j->ok = ok;
            if (!ok && !j->err[0]) snprintf(j->err, sizeof j->err, "service refused the delete (HTTP %d)", status);
        }
    } else if (j->kind == J_APPLY_UPD) {
        char e[240] = {0};
        const char* paths[4] = {UPDATER_ELF_STAGE, UPDATER_ELF_APP, UPDATER_ELF_1, UPDATER_ELF_2};
        int rc = -1;
        for (int i = 0; i < 4 && rc != 0; i++) {
            struct stat st;
            if (stat(paths[i], &st) != 0 || st.st_size < 1000) continue;
            rc = stream_file_to_loader(paths[i], e, sizeof e);
            if (rc == 0) snprintf(j->s1, sizeof j->s1, "%s", paths[i]);
        }
        if (rc == 0) j->ok = 1;
        else snprintf(j->err, sizeof j->err, "%s", e[0] ? e : "cannot send updater to elfldr");
    } else if (j->kind == J_UPD_CHECK) {
        snprintf(url, sizeof url, "%s/api/update/check", SERVICE_BASE);
        if (http_request("POST", url, NULL, "{}", &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else {
            j->ok = r.status == 200;
            if (!j->ok) snprintf(j->err, sizeof j->err, "update check HTTP %d", r.status);
            else if (r.body) {
                /* the check response is a full update status snapshot: use it
                   right away instead of waiting for the next /api/status poll */
                jval* root = json_parse(r.body);
                if (root) {
                    snprintf(j->s_upd_state, sizeof j->s_upd_state, "%s", jstr(jget(root, "state"), ""));
                    snprintf(j->s_upd_version, sizeof j->s_upd_version, "%s", jstr(jget(root, "version"), ""));
                    snprintf(j->s_upd_msg, sizeof j->s_upd_msg, "%s", jstr(jget(root, "message"), ""));
                    snprintf(j->s_upd_notes, sizeof j->s_upd_notes, "%s", jstr(jget(root, "notes"), ""));
                    j->s_upd_got = jnum(jget(root, "got"), 0);
                    j->s_upd_total = jnum(jget(root, "total"), 0);
                    json_free(root);
                }
            }
            http_resp_free(&r);
        }
    } else if (j->kind == J_UPD_INSTALL) {
        snprintf(url, sizeof url, "%s/api/update/install", SERVICE_BASE);
        if (http_request("POST", url, NULL, "{}", &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else {
            int ok = r.status == 200;
            if (r.body) {
                jval* root = json_parse(r.body);
                if (root) {
                    ok = jbool(jget(root, "ok"), ok);
                    if (!ok) snprintf(j->err, sizeof j->err, "%s", jstr(jget(root, "error"), "service refused the update install"));
                    /* the install response also carries the fresh update snapshot */
                    snprintf(j->s_upd_state, sizeof j->s_upd_state, "%s", jstr(jget(root, "state"), ""));
                    snprintf(j->s_upd_version, sizeof j->s_upd_version, "%s", jstr(jget(root, "version"), ""));
                    snprintf(j->s_upd_msg, sizeof j->s_upd_msg, "%s", jstr(jget(root, "message"), ""));
                    snprintf(j->s_upd_notes, sizeof j->s_upd_notes, "%s", jstr(jget(root, "notes"), ""));
                    j->s_upd_got = jnum(jget(root, "got"), 0);
                    j->s_upd_total = jnum(jget(root, "total"), 0);
                    json_free(root);
                }
            }
            http_resp_free(&r);
            j->ok = ok;
            if (!ok && !j->err[0]) snprintf(j->err, sizeof j->err, "service refused the update install");
        }
    } else if (j->kind == J_DIAG) {
        snprintf(url, sizeof url, "%s/api/diag/upload", SERVICE_BASE);
        char body[200];
        snprintf(body, sizeof body, "{\"reason\":\"%s\"}", j->s2[0] ? j->s2 : "app");
        if (http_request("POST", url, NULL, body, &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else {
            j->ok = r.status == 200;
            http_resp_free(&r);
        }
    }
    __sync_synchronize();
    j->done = 1;
    return 0;
}

static int start_job_slot(job_t** slot, job_t* j) {
    if (*slot) { free(j); return 0; }
    j->done = 0;
    *slot = j;
    SDL_Thread* th = SDL_CreateThreadWithStackSize(thread_main, "job", 512 * 1024, j);
    if (!th) { logmsg("SDL_CreateThread failed"); *slot = NULL; free(j); return 0; }
    /* Threads are joinable by default; without detaching, every request leaks
       a thread handle and after enough requests SDL_CreateThread fails for
       good (the app froze after a few minutes of catalogue/cover requests). */
    SDL_DetachThread(th);
    return 1;
}

static int start_job(job_t* j) { return start_job_slot(&g_job, j); }

/* ------------------------------------------------------------------ input */

enum {
    PB_A = 0, PB_B, PB_X, PB_Y,
    PB_UP, PB_DOWN, PB_LEFT, PB_RIGHT,
    PB_L1, PB_R1, PB_L2, PB_R2, PB_START, PB_L3,
    PB_COUNT
};

static SDL_GameController* g_pad = NULL;
static int g_prev[PB_COUNT];
static Uint32 g_hold_start[PB_COUNT];
static Uint32 g_last_rep[PB_COUNT];
static int g_hits[PB_COUNT];

static int pad_raw(int b) {
    if (!g_pad) return 0;
    switch (b) {
        case PB_A: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_A);
        case PB_B: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_B);
        case PB_X: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_X);
        case PB_Y: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_Y);
        case PB_UP: {
            int d = SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_DPAD_UP);
            int a = SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_LEFTY) < -14000;
            return d || a;
        }
        case PB_DOWN: {
            int d = SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_DPAD_DOWN);
            int a = SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_LEFTY) > 14000;
            return d || a;
        }
        case PB_LEFT: {
            int d = SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_DPAD_LEFT);
            int a = SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_LEFTX) < -14000;
            return d || a;
        }
        case PB_RIGHT: {
            int d = SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_DPAD_RIGHT);
            int a = SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_LEFTX) > 14000;
            return d || a;
        }
        case PB_L1: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_LEFTSHOULDER);
        case PB_R1: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER);
        case PB_L2: return SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 8000;
        case PB_R2: return SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 8000;
        case PB_START: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_START);
        case PB_L3: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_LEFTSTICK);
    }
    return 0;
}

static void pad_open(void) {
    int n = SDL_NumJoysticks();
    for (int i = 0; i < n; i++) {
        if (!g_pad && SDL_IsGameController(i)) g_pad = SDL_GameControllerOpen(i);
    }
    if (g_pad) logmsg("pad opened: %s", SDL_GameControllerName(g_pad));
    else logmsg("no game controller opened");
}

static void input_update(Uint32 now) {
    SDL_GameControllerUpdate();
    for (int b = 0; b < PB_COUNT; b++) {
        int v = pad_raw(b);
        if (v && !g_prev[b]) {
            g_hits[b] = 1;
            g_hold_start[b] = now;
            g_last_rep[b] = now;
        } else if (v && g_prev[b] && (b == PB_UP || b == PB_DOWN || b == PB_LEFT || b == PB_RIGHT)) {
            if (now - g_hold_start[b] > 420 && now - g_last_rep[b] > 105) {
                g_hits[b] = 1;
                g_last_rep[b] = now;
            }
        }
        g_prev[b] = v;
    }
}

static void search_append(const char* s);
static void search_backspace(void);
static void search_apply(void);
static void search_close(void);

static void pump_events(void) {
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_QUIT) g_running = 0;
        if (e.type == SDL_CONTROLLERDEVICEADDED && !g_pad) g_pad = SDL_GameControllerOpen(e.cdevice.which);
        if (e.type == SDL_CONTROLLERDEVICEREMOVED && g_pad) { SDL_GameControllerClose(g_pad); g_pad = NULL; }
        if (e.type == SDL_TEXTINPUT && app.search_open) {
            search_append(e.text.text);
            continue;
        }
        if (e.type == SDL_KEYDOWN && !e.key.repeat) {
            if (app.search_open) {
                if (e.key.keysym.sym == SDLK_BACKSPACE) search_backspace();
                else if (e.key.keysym.sym == SDLK_RETURN || e.key.keysym.sym == SDLK_KP_ENTER) search_apply();
                else if (e.key.keysym.sym == SDLK_ESCAPE) search_close();
                else if (e.key.keysym.sym == SDLK_UP) g_hits[PB_UP] = 1;
                else if (e.key.keysym.sym == SDLK_DOWN) g_hits[PB_DOWN] = 1;
                else if (e.key.keysym.sym == SDLK_LEFT) g_hits[PB_LEFT] = 1;
                else if (e.key.keysym.sym == SDLK_RIGHT) g_hits[PB_RIGHT] = 1;
                /* letters/digits arrive through SDL_TEXTINPUT */
                continue;
            }
            switch (e.key.keysym.sym) {
                case SDLK_UP: g_hits[PB_UP] = 1; break;
                case SDLK_DOWN: g_hits[PB_DOWN] = 1; break;
                case SDLK_LEFT: g_hits[PB_LEFT] = 1; break;
                case SDLK_RIGHT: g_hits[PB_RIGHT] = 1; break;
                case SDLK_RETURN: g_hits[PB_A] = 1; break;
                case SDLK_BACKSPACE:
                case SDLK_ESCAPE: g_hits[PB_B] = 1; break;
                case SDLK_x: g_hits[PB_X] = 1; break;
                case SDLK_y: g_hits[PB_Y] = 1; break;
                case SDLK_q: g_hits[PB_L1] = 1; break;
                case SDLK_e: g_hits[PB_R1] = 1; break;
                case SDLK_TAB: g_hits[PB_START] = 1; break;
                case SDLK_f:
                case SDLK_SLASH: g_hits[PB_L3] = 1; break;
            }
        }
    }
}

/* ------------------------------------------------------------------ requests */

static void trigger_catalog_reload(void) {
    app.gen++;
    app.n = 0;
    app.total = 0;
    app.offset = 0;
    app.sel = 0;
    app.top_row = 0;
    app.cat_done = 0;
    app.cat_err[0] = 0;
    app.gen_loaded = 0;
}

/* ---- search helpers ---- */
static const char* const KB_ROWS[4][10] = {
    {"1", "2", "3", "4", "5", "6", "7", "8", "9", "0"},
    {"Q", "W", "E", "R", "T", "Y", "U", "I", "O", "P"},
    {"A", "S", "D", "F", "G", "H", "J", "K", "L", "-"},
    {"Z", "X", "C", "V", "B", "N", "M", ".", "'", "DEL"},
};
static const char* const KB_BOTTOM[3] = {"SPACE", "CLEAR", "SEARCH"};

static void search_append(const char* s) {
    if (!s || !*s) return;
    size_t cur = strlen(app.search_edit);
    for (const unsigned char* p = (const unsigned char*)s; *p && cur + 1 < sizeof app.search_edit; p++) {
        unsigned char c = *p;
        if (c < 0x20) continue;
        if (c >= 'a' && c <= 'z') c = (unsigned char)(c - 32);
        app.search_edit[cur++] = (char)c;
    }
    app.search_edit[cur] = 0;
}

static void search_backspace(void) {
    size_t n = strlen(app.search_edit);
    if (!n) return;
    n--;
    while (n > 0 && ((unsigned char)app.search_edit[n] & 0xC0) == 0x80) n--;
    app.search_edit[n] = 0;
}

static void search_close(void) {
    app.search_open = 0;
    SDL_StopTextInput();
}

static void search_apply(void) {
    char* s = app.search_edit;
    while (*s == ' ') s++;
    size_t n = strlen(s);
    while (n > 0 && s[n - 1] == ' ') s[--n] = 0;
    snprintf(app.search, sizeof app.search, "%s", s);
    app.search_open = 0;
    SDL_StopTextInput();
    if (app.search[0]) app.cat_sel = 0; /* search runs across every category */
    app.reload_keep_id = 0;
    trigger_catalog_reload();
    logmsg("search: '%s'", app.search);
}

static void search_open_overlay(void) {
    if (!app.online) return;
    snprintf(app.search_edit, sizeof app.search_edit, "%s", app.search);
    app.search_open = 1;
    app.search_kr = 2;
    app.search_kc = 0;
    SDL_StartTextInput();
}

static void request_status(void) {
    if (g_status_job) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_STATUS;
    app.last_status_try = SDL_GetTicks();
    start_job_slot(&g_status_job, j);
}

static void request_categories(void) {
    if (g_job) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_CATS;
    start_job(j);
}

static void request_catalog(int offset, int append) {
    if (!app.online || app.cat_pending || g_job) return;
    /* Never ask for a page that cannot be stored: when the list was full and
       the cursor sat at the end, the app used to request the next page every
       frame (15 req/s forever) and starve the service. */
    if (append && (app.cat_done || app.n >= MAX_ITEMS)) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_CATALOG;
    j->gen = app.gen;
    j->a = (app.cat_sel >= 0 && app.cat_sel < app.ncats) ? app.cats[app.cat_sel].id : 0;
    j->b = app.sort_idx;
    j->offset = offset;
    j->append = append;
    snprintf(j->s2, sizeof j->s2, "%s", app.search);
    app.cat_pending = 1;
    app.cat_pending_offset = offset;
    app.cat_pending_append = append;
    if (!start_job(j)) app.cat_pending = 0;
}

static void request_cover(int media) {
    if (g_cover_job || media <= 0 || app.cover_pending_media || cover_is_bad(media)) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_COVER;
    j->a = media;
    app.cover_pending_media = media;
    if (!start_job_slot(&g_cover_job, j)) app.cover_pending_media = 0;
}

static void request_detail_ex(int wp_id, int refresh) {
    if (wp_id <= 0) return;
    if (g_job || app.detail_pending) {
        app.detail_need = wp_id;
        app.detail_need_refresh = refresh;
        return;
    }
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_DETAIL;
    j->a = wp_id;
    j->b = refresh;
    app.detail_pending = wp_id;
    app.detail_need = 0;
    app.detail_need_refresh = 0;
    if (!start_job(j)) {
        app.detail_pending = 0;
        app.detail_need = wp_id;
        app.detail_need_refresh = refresh;
    }
}

static void request_detail(int wp_id) { request_detail_ex(wp_id, 0); }

/* A failed start must never be silent: the detail screen only drew d->err
   when there were no options, so a rejected/timed-out POST looked like
   "nothing happened" whenever the game had download options. */
static void fail_download_start(const char* msg) {
    const char* m = (msg && *msg) ? msg : "could not start the download";
    app.job_id = 0;
    app.job_post_pending = 0;
    snprintf(app.job_state, sizeof app.job_state, "failed");
    app.job_msg[0] = 0;
    snprintf(app.job_err, sizeof app.job_err, "%s", m);
    snprintf(app.d.err, sizeof app.d.err, "%s", m);
    logmsg("download start failed: %s", app.job_err);
    if (!g_diag_error_sent) { g_diag_error_sent = 1; request_diag_upload("download-start-error"); }
}

/* The console service lost this job (restarted / slot recycled): stop holding
   the detail screen in a fake active state so Cross can start it again. */
static void job_lost(void) {
    int id = app.job_id;
    app.job_id = 0;
    app.job_poll_fails = 0;
    snprintf(app.job_state, sizeof app.job_state, "failed");
    snprintf(app.job_msg, sizeof app.job_msg, "%s", "The console service restarted and lost this download.");
    snprintf(app.job_err, sizeof app.job_err, "%s", "The console service restarted - press Cross to start it again.");
    logmsg("job %d lost (service restarted)", id);
}

static void send_start_download(void) {
    if (g_job || app.job_post_pending) return;
    detail_t* d = &app.d;
    int wp = app.autotest_mode ? 900000 : d->id;
    if (!app.autotest_mode) {
        if (app.opt_sel < 0 || app.opt_sel >= d->nopts) {
            fail_download_start("no download option selected");
            return;
        }
    }
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) { fail_download_start("out of memory"); return; }
    /* Build the JSON body directly into s1 (the single-request thread reads it
       verbatim). s1 is 8 KB: long signed URLs no longer truncate the body and
       make the service answer "bad json". */
    char e_url[5600], e_title[1500], e_host[240], e_kind[40], e_fn[1400];
    int bn = -1;
    if (app.autotest_mode) {
        json_escape_str(app.autotest_url, e_url, sizeof e_url);
        snprintf(e_title, sizeof e_title, "Capture Test");
        snprintf(e_host, sizeof e_host, "test");
        snprintf(e_kind, sizeof e_kind, "game");
        e_fn[0] = 0;
        j->kind = J_START_TEST;
        if (app.autotest_file[0]) {
            char e_fn2[300];
            json_escape_str(app.autotest_file, e_fn2, sizeof e_fn2);
            bn = snprintf(j->s1, sizeof j->s1, "{\"url\":\"%s\",\"filename\":\"%s\"}", e_url, e_fn2);
        } else {
            bn = snprintf(j->s1, sizeof j->s1, "{\"url\":\"%s\"}", e_url);
        }
    } else {
        option_t* o = &d->opts[app.opt_sel];
        json_escape_str(o->url, e_url, sizeof e_url);
        json_escape_str(d->title, e_title, sizeof e_title);
        json_escape_str(o->host, e_host, sizeof e_host);
        json_escape_str(o->kind, e_kind, sizeof e_kind);
        json_escape_str(o->filename, e_fn, sizeof e_fn);
        bn = snprintf(j->s1, sizeof j->s1,
                      "{\"wpId\":%d,\"title\":\"%s\",\"url\":\"%s\",\"host\":\"%s\",\"kind\":\"%s\",\"filename\":\"%s\",\"drive\":\"%s\",\"replace\":%s",
                      wp, e_title, e_url, e_host, e_kind, e_fn, app.dl_drive,
                      app.dl_replace ? "true" : "false");
        if (bn > 0 && (size_t)bn + 2 < sizeof j->s1) {
            int nfb = 0;
            size_t pos = (size_t)bn;
            for (int i = 0; i < d->nopts && nfb < 3; i++) {
                if (i == app.opt_sel) continue;
                option_t* alt = &d->opts[i];
                if (strcmp(alt->kind, o->kind) != 0 || !strcmp(alt->url, o->url)) continue;
                char a_url[5600], a_host[240], a_fn[1400], entry[7400];
                json_escape_str(alt->url, a_url, sizeof a_url);
                json_escape_str(alt->host, a_host, sizeof a_host);
                json_escape_str(alt->filename, a_fn, sizeof a_fn);
                int en = snprintf(entry, sizeof entry, "%s{\"url\":\"%s\",\"host\":\"%s\",\"filename\":\"%s\"}",
                                  nfb == 0 ? ",\"fallbacks\":[" : ",", a_url, a_host, a_fn);
                if (en < 0 || pos + (size_t)en + 4 >= sizeof j->s1) break;
                memcpy(j->s1 + pos, entry, (size_t)en);
                pos += (size_t)en;
                nfb++;
            }
            if (nfb > 0 && pos + 2 < sizeof j->s1) {
                j->s1[pos++] = ']';
            }
            j->s1[pos++] = '}';
            j->s1[pos] = 0;
            bn = (int)pos;
        } else {
            bn = -1;
        }
        j->kind = J_START_DL;
        logmsg("download start requested: wp=%d opt=%d host=%s kind=%s drive=%s (%s)", wp, app.opt_sel, o->host,
               o->kind, app.dl_drive[0] ? app.dl_drive : "default", o->label);
    }
    if (bn < 0 || (size_t)bn >= sizeof j->s1) {
        free(j);
        fail_download_start("download request is too large");
        return;
    }
    app.job_pending_wp = wp;
    app.job_post_pending = 1;
    if (!start_job(j)) fail_download_start("could not start the request thread");
}

static void request_job_poll(void) {
    if (g_jobpoll_job || app.job_id <= 0) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_JOB;
    j->a = app.job_id;
    start_job_slot(&g_jobpoll_job, j);
}

/* Send one control request (pause/resume/cancel). If another network request
   is in flight, remember it and dispatch as soon as that one finishes — the
   user's button press must never be silently dropped. */
static void enqueue_job_ctl(int kind, int id) {
    int next = (app.ctl_q_tail + 1) % 8;
    if (next == app.ctl_q_head) return; /* full: drop oldest? keep latest is fine */
    app.ctl_q_kind[app.ctl_q_tail] = kind;
    app.ctl_q_id[app.ctl_q_tail] = id;
    app.ctl_q_tail = next;
}

static void dispatch_job_ctl(int kind, int id) {
    if (id <= 0) return;
    if (g_job) {
        enqueue_job_ctl(kind, id);
        return;
    }
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = kind;
    j->a = id;
    if (!start_job(j)) enqueue_job_ctl(kind, id);
}

static void request_job_ctl(int kind, int id) {
    if (id <= 0) return;
    dispatch_job_ctl(kind, id);
    /* refresh job lists as soon as the control call lands */
    app.dl_last_poll = 0;
    app.job_last_poll = 0;
}

static void request_cancel_job(void) {
    if (app.job_id > 0) request_job_ctl(J_CANCEL, app.job_id);
}

static void request_pause_job(int id) {
    if (id > 0) request_job_ctl(J_PAUSE, id);
}

static void request_resume_job(int id) {
    if (id > 0) request_job_ctl(J_RESUME, id);
}

static void request_opened(int job_id) {
    if (g_job) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_OPENED;
    j->a = job_id;
    start_job(j);
}

static void request_jobs(void) {
    if (g_jobs_job || app.dl_pending) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_JOBS;
    app.dl_pending = 1;
    app.dl_last_poll = SDL_GetTicks();
    if (!start_job_slot(&g_jobs_job, j)) app.dl_pending = 0;
}

static void request_library(void) {
    if (!app.online || g_lib_job || app.lib_pending) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    int force_check = (app.screen == SCR_LIBRARY && app.lib_sec == 2 && app.kf_check_pending) ? 1 : 0;
    j->kind = J_LIB;
    j->a = force_check ? 2 : 0;
    app.lib_pending = 1;
    app.lib_last_poll = SDL_GetTicks();
    if (!start_job_slot(&g_lib_job, j)) app.lib_pending = 0;
    else if (force_check) app.kf_check_pending = 0;
}

/* Open the destination window. key = NULL reads the drives, else saves that
   drive as the general default. Uses its own slot like the other pollers. */
static void request_drives(const char* key) {
    if (g_drives_job) return;
    app.drv_err[0] = 0;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) { snprintf(app.drv_err, sizeof app.drv_err, "out of memory"); return; }
    j->kind = J_DRIVES;
    if (app.drv_open != 2 && app.opt_sel >= 0 && app.opt_sel < app.d.nopts) {
        j->a = app.detail_id;
        snprintf(j->s2, sizeof j->s2, "%s", app.d.opts[app.opt_sel].kind);
        snprintf(j->s3, sizeof j->s3, "%s", app.d.title);
        j->title_id = name_title_id(app.d.opts[app.opt_sel].filename);
        if (!j->title_id) j->title_id = name_title_id(app.d.opts[app.opt_sel].url);
    }
    if (key) snprintf(j->s1, sizeof j->s1, "{\"default\":\"%s\"}", key);
    app.drv_loading = 1;
    if (!start_job_slot(&g_drives_job, j)) {
        app.drv_loading = 0;
        snprintf(app.drv_err, sizeof app.drv_err, "could not start the request");
    }
}

static void open_drives(int mode) {
    app.drv_open = mode;
    app.drv_sel = 0;
    app.ndrives = 0;
    app.have_n = 0;
    request_drives(NULL);
}

static void request_fetch_keys(void) {
    if (g_job) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_FETCH_KEYS;
    start_job(j);
}

static void request_fetch_fw(void) {
    if (g_job) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_FETCH_FW;
    start_job(j);
}

static void request_kf_check(int force) {
    if (g_job) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_KF_CHECK;
    j->a = force ? 1 : 0;
    start_job(j);
}

/* Ask the service to delete the file currently confirmed in the Library tab.
   Runs on the foreground slot like any other user action; the reply is handled
   in consume_job (J_LIB_DEL) and the list is refreshed right away. */
static void request_library_delete(void) {
    if (g_job || app.lib_confirm != 1) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) {
        snprintf(app.lib_note, sizeof app.lib_note, "Could not delete: out of memory");
        app.lib_note_err = 1;
        app.lib_note_ms = SDL_GetTicks();
        app.lib_confirm = 0;
        return;
    }
    j->kind = J_LIB_DEL;
    char edir[32], ename[900];
    json_escape_str(app.lib_del_dir, edir, sizeof edir);
    json_escape_str(app.lib_del_name, ename, sizeof ename);
    int bn = snprintf(j->s1, sizeof j->s1, "{\"dir\":\"%s\",\"name\":\"%s\"}", edir, ename);
    if (bn < 0 || (size_t)bn >= sizeof j->s1) {
        free(j);
        snprintf(app.lib_note, sizeof app.lib_note, "Could not delete: filename too long");
        app.lib_note_err = 1;
        app.lib_note_ms = SDL_GetTicks();
        app.lib_confirm = 0;
        return;
    }
    app.lib_confirm = 2; /* request in flight: the overlay ignores input until it answers */
    if (!start_job(j)) app.lib_confirm = 1;
}

/* Ask the console service to upload a combined app+service+updater diagnostic
   report. It runs on its own slot and the service rate-limits uploads. */
static void request_diag_upload(const char* reason) {
    if (!app.online || g_diag_job) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_DIAG;
    snprintf(j->s2, sizeof j->s2, "%s", reason ? reason : "app");
    start_job_slot(&g_diag_job, j);
}

static void request_apply_update(void) {
    if (g_job || app.upd_apply_sent) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_APPLY_UPD;
    app.upd_apply_last = SDL_GetTicks();
    start_job(j);
}

static int request_update_check(void) {
    if (g_job) return 0;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return 0;
    j->kind = J_UPD_CHECK;
    if (!start_job(j)) return 0;
    return 1;
}

static void request_update_install(void) {
    if (g_job || app.upd_install_pending) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_UPD_INSTALL;
    app.upd_install_pending = 1;
    app.upd_install_at = SDL_GetTicks();
    if (!start_job(j)) app.upd_install_pending = 0;
}

static void request_start_service(void) {
    if (g_job) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_START_SVC;
    app.last_svc_try = SDL_GetTicks();
    start_job(j);
}

static int request_stop_service(void) {
    if (g_job) return 0;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return 0;
    j->kind = J_STOP_SVC;
    if (!start_job(j)) {
        app.svc_restart_pending = 1;
        app.svc_restart_at = SDL_GetTicks();
    }
    return 1;
}

/* In-process service fallback.
   The console-side service is normally a separate payload started through the
   jailbreak's ELF loader (elfldr, port 9021). When no loader answers, the same
   switchd code is compiled into this title and run here instead. It needs the
   title sandbox to see /data (e.g. ShadowMountPlus's fakelib /data overlay),
   which is verified before starting the thread. */
extern int switchd_main(void);

static int inproc_svc_thread(void* arg) {
    (void)arg;
    switchd_main();
    return 0;
}

static int data_dir_writable_for_service(void) {
    mkdir("/data/switchstore", 0777);
    int fd = open("/data/switchstore/.inproc_probe", O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return 0;
    close(fd);
    unlink("/data/switchstore/.inproc_probe");
    return 1;
}

static void try_start_inproc_service(void) {
    if (app.inproc_tried) return;
    app.inproc_tried = 1;
    if (!data_dir_writable_for_service()) {
        logmsg("in-process service skipped: /data is not writable from the app sandbox");
        return;
    }
    SDL_Thread* th = SDL_CreateThreadWithStackSize(inproc_svc_thread, "switchd", 1024 * 1024, NULL);
    if (!th) { logmsg("in-process service thread failed"); return; }
    SDL_DetachThread(th);
    app.inproc_started = 1;
    logmsg("in-process service starting");
}

/* ------------------------------------------------------------------ update notes */

/* Break the GitHub release notes into pre-wrapped display lines so the prompt
   can scroll them without re-measuring text every frame. Light markdown
   (headings, bold/italic stars, inline code ticks) is stripped. */
static void upd_build_lines(void) {
    app.upd_nlines = 0;
    app.upd_notes_scroll = 0;
    const int maxw = 1120;
    const char* p = app.upd_notes;
    while (*p && app.upd_nlines < UPD_LINES_MAX) {
        const char* e = p;
        while (*e && *e != '\n' && *e != '\r') e++;
        char raw[UPD_LINE_LEN];
        size_t rn = (size_t)(e - p);
        if (rn >= sizeof raw) rn = sizeof raw - 1;
        memcpy(raw, p, rn);
        raw[rn] = 0;
        p = e;
        while (*p == '\n' || *p == '\r') p++;

        char clean[UPD_LINE_LEN];
        size_t cn = 0;
        int head = 0;
        const char* s = raw;
        while (*s == ' ' || *s == '\t') s++;
        if (*s == '#') {
            head = 1;
            while (*s == '#') s++;
            while (*s == ' ') s++;
        }
        for (; *s && cn + 1 < sizeof clean; s++) {
            char c = *s;
            if (c == '*' || c == '`') continue;
            if (c == '\t') c = ' ';
            clean[cn++] = c;
        }
        while (cn > 0 && (clean[cn - 1] == ' ' || clean[cn - 1] == '\t')) cn--;
        clean[cn] = 0;

        int style = head ? F_MED : F_SM;
        if (!clean[0]) {
            if (app.upd_nlines > 0 && app.upd_lines[app.upd_nlines - 1][0]) {
                app.upd_lines[app.upd_nlines][0] = 0;
                app.upd_line_head[app.upd_nlines] = 0;
                app.upd_nlines++;
            }
            continue;
        }
        const char* w = clean;
        while (*w && app.upd_nlines < UPD_LINES_MAX) {
            char line[UPD_LINE_LEN];
            size_t ln = 0;
            line[0] = 0;
            while (*w) {
                while (*w == ' ') w++;
                if (!*w) break;
                const char* we = w;
                while (*we && *we != ' ') we++;
                size_t wl = (size_t)(we - w);
                if (ln + wl + 2 >= sizeof line) break;
                char cand[UPD_LINE_LEN];
                size_t cl = ln;
                if (cl) memcpy(cand, line, cl);
                if (cl) cand[cl++] = ' ';
                memcpy(cand + cl, w, wl);
                cl += wl;
                cand[cl] = 0;
                if (ln > 0 && ui_text_w(style, cand) > maxw) break;
                memcpy(line, cand, cl + 1);
                ln = cl;
                w = we;
                while (*w == ' ') w++;
            }
            if (ln == 0) break;
            snprintf(app.upd_lines[app.upd_nlines], UPD_LINE_LEN, "%s", line);
            app.upd_line_head[app.upd_nlines] = (unsigned char)(head ? 1 : 0);
            app.upd_nlines++;
        }
    }
}

/* ------------------------------------------------------------------ consume */

static void show_brief_error(const char* msg) {
    if (msg && *msg) logmsg("ui: %s", msg);
}

/* Version compare for update announcements ("v2.9.5", "2.9.5", ...). */
static int upd_parse_ver(const char* s, int v[3]) {
    v[0] = v[1] = v[2] = 0;
    if (!s) return 0;
    while (*s && !isdigit((unsigned char)*s)) s++;
    if (!*s) return 0;
    return sscanf(s, "%d.%d.%d", &v[0], &v[1], &v[2]) >= 1;
}

static int upd_ver_cmp(const char* a, const char* b) {
    int va[3] = {0, 0, 0}, vb[3] = {0, 0, 0};
    upd_parse_ver(a, va);
    upd_parse_ver(b, vb);
    for (int i = 0; i < 3; i++)
        if (va[i] != vb[i]) return va[i] < vb[i] ? -1 : 1;
    return 0;
}

/* Retry delay for a failing update check: 15 s, 30 s, 60 s, 120 s, 240 s. */
static unsigned int upd_retry_delay(int retries) {
    unsigned int d = 15000u << (retries > 4 ? 4 : (retries > 0 ? retries - 1 : 0));
    return d > 240000u ? 240000u : d;
}

/* Fold an update snapshot (from /api/status or POST /api/update/check) into
   the app state: opens the self-update prompt for any announced release that
   is newer than this app build, once per version. */
static void apply_update_status(const char* state, const char* version, const char* msg, const char* notes,
                                double got, double total) {
    snprintf(app.upd_state, sizeof app.upd_state, "%s", state ? state : "");
    snprintf(app.upd_version, sizeof app.upd_version, "%s", version ? version : "");
    snprintf(app.upd_msg, sizeof app.upd_msg, "%s", msg ? msg : "");
    app.upd_got = got;
    app.upd_total = total;
    if (notes && notes[0]) snprintf(app.upd_notes, sizeof app.upd_notes, "%s", notes);

    unsigned int now = SDL_GetTicks();
    int is_error = !strcmp(app.upd_state, "error");
    if (is_error) {
        if (!app.upd_retry_at) app.upd_retry_at = now + upd_retry_delay(app.upd_check_retries);
    } else {
        app.upd_retry_at = 0;
        if (strcmp(app.upd_state, "checking") != 0) app.upd_check_retries = 0;
    }

    if (app.upd_consent && (!strcmp(app.upd_state, "downloading") ||
                            !strcmp(app.upd_state, "extracting") ||
                            !strcmp(app.upd_state, "ready")))
        app.upd_install_seen_active = 1;
    /* an install the user confirmed failed -> show the prompt again with the reason */
    if (app.upd_consent && is_error &&
        (app.upd_install_sent || app.upd_install_seen_active)) {
        app.upd_consent = 0;
        app.upd_install_sent = 0;
        app.upd_install_seen_active = 0;
        app.upd_prompt_mode = 0;
        app.upd_prompt_open = 1;
        snprintf(app.upd_action_err, sizeof app.upd_action_err, "%s",
                 app.upd_msg[0] ? app.upd_msg : "Update failed");
        logmsg("update: install failed: %s", app.upd_action_err);
    }

    /* Only ask for a version that is newer than this app build: a stale
       console service from the previous version would otherwise announce the
       update we are already running. */
    int newer = app.upd_version[0] && upd_ver_cmp(app.upd_version, APP_VERSION) > 0;
    if ((!strcmp(app.upd_state, "available") || !strcmp(app.upd_state, "ready")) &&
        newer && strcmp(app.upd_version, app.upd_dismissed_version) != 0 &&
        !app.upd_prompt_open && !app.upd_consent) {
        snprintf(app.upd_prompt_version, sizeof app.upd_prompt_version, "%s", app.upd_version);
        app.upd_prompt_mode = 0;
        app.upd_prompt_open = 1;
        app.upd_action_err[0] = 0;
        app.upd_install_seen_active = 0;
        upd_build_lines();
        logmsg("update: prompt shown for %s (%s) notes=%d lines", app.upd_version, app.upd_state,
               app.upd_nlines);
    } else if ((!strcmp(app.upd_state, "available") || !strcmp(app.upd_state, "ready")) &&
               app.upd_version[0] && !newer) {
        static char last_ignored[64];
        if (strcmp(last_ignored, app.upd_version) != 0) {
            snprintf(last_ignored, sizeof last_ignored, "%s", app.upd_version);
            logmsg("update: ignoring %s (app is already %s)", app.upd_version, APP_VERSION);
        }
    }
}

static void consume_job(job_t* j) {
    if (j->kind == J_STATUS) {
        if (j->ok) {
            if (!app.online) logmsg("service online: catalog=%d crawling=%d", j->s_catalog, j->s_crawling);
            app.online = 1;
            app.status_fails = 0;
            app.conn_err[0] = 0;
            app.svc_err[0] = 0;
            app.svc_sent_ms = 0;
            int prev_catalog_count = app.catalog_count;
            app.catalog_count = j->s_catalog;
            app.crawling = j->s_crawling;
            app.crawl_retrying = j->s_cretyring;
            app.crawl_page = j->s_cpage;
            app.crawl_pages = j->s_cpages;
            app.crawl_total = j->s_ctotal;
            app.installed_count = j->s_installed;
            app.verifying = j->s_verifying;
            app.verify_pending = j->s_vpending;
            app.catalog_total = j->s_cattotal;
            snprintf(app.crawl_err, sizeof app.crawl_err, "%s", j->s_cerr);
            app.busy_jobs = j->s_busy_jobs;
            apply_update_status(j->s_upd_state, j->s_upd_version, j->s_upd_msg, j->s_upd_notes,
                                j->s_upd_got, j->s_upd_total);
            /* New games became playable (verification / crawl added games):
               refresh sidebar counts and the grid quickly so they show up as
               the console verifies them instead of after a long wait. */
            if (app.cats_loaded && app.screen == SCR_CATALOG && !job_active_now() &&
                !app.cat_pending && prev_catalog_count != app.catalog_count) {
                static unsigned int last_auto_cat_ms = 0;
                unsigned int now_ms = SDL_GetTicks();
                if (last_auto_cat_ms == 0 || now_ms - last_auto_cat_ms > 3500) {
                    last_auto_cat_ms = now_ms;
                    request_categories();
                }
            }
            if (j->s_free > 0) {
                app.free_bytes = j->s_free;
                app.total_bytes = j->s_total;
                app.free_known = 1;
            }
            if (j->s_cerr[0]) {
                if (strcmp(g_last_crawl_err_logged, j->s_cerr) != 0) {
                    snprintf(g_last_crawl_err_logged, sizeof g_last_crawl_err_logged, "%s", j->s_cerr);
                    logmsg("crawl error: %s", j->s_cerr);
                }
            } else {
                g_last_crawl_err_logged[0] = 0;
            }
            /* An app update replaces the package on disk, but an elfldr-spawned
               switchd keeps running until it is told to stop, so a fresh app
               could still be talking to the previous service version (and its
               old download bugs). Restart it once when versions differ — before
               anything else starts a request and takes the single job slot. */
            if (j->s_version[0]) snprintf(app.svc_version, sizeof app.svc_version, "%s", j->s_version);
            if (app.svc_version[0] && strcmp(app.svc_version, APP_VERSION) != 0 &&
                !app.svc_restart_tried && !app.inproc_started && app.busy_jobs == 0 &&
                !app.svc_restart_pending && !job_active_now()) {
                app.svc_restart_tried = 1;
                logmsg("service version %s != app %s - restarting the console service", app.svc_version, APP_VERSION);
                if (!request_stop_service()) app.svc_restart_tried = 0;
            }
            if (!app.cats_loaded) request_categories();
        } else {
            app.status_fails++;
            /* The first polls at app boot land before switchd has bound its
               port; that is not a failure, so do not log it as "status failed"
               (v2.9.18 reports carried ~500 of those per batch as noise). */
            if (app.online) logmsg("service lost (%d): %s", app.status_fails, j->err);
            else if (app.status_fails <= 2) logmsg("waiting for the console service (%d): %s", app.status_fails, j->err);
            app.online = 0;
            snprintf(app.conn_err, sizeof app.conn_err, "%s", j->err);
        }
    } else if (j->kind == J_START_SVC) {
        if (j->ok) {
            snprintf(app.svc_msg, sizeof app.svc_msg, "Service sent to the console's ELF loader");
            app.svc_sent_ms = SDL_GetTicks();
            app.svc_err[0] = 0;
            logmsg("service started from %s", j->s1);
        } else {
            snprintf(app.svc_err, sizeof app.svc_err, "%s", j->err);
            snprintf(app.conn_err, sizeof app.conn_err, "%s", j->err);
            logmsg("service start failed: %s", j->err);
            if (!g_diag_error_sent) { g_diag_error_sent = 1; request_diag_upload("service-start-error"); }
            try_start_inproc_service();
        }
    } else if (j->kind == J_STOP_SVC) {
        app.svc_restart_pending = 1;
        app.svc_restart_at = SDL_GetTicks();
        app.online = 0; /* service is down on purpose until the new payload binds */
        app.status_fails = 0;
        logmsg("service stopped for restart");
    } else if (j->kind == J_CATS) {
        if (j->ok) {
            int was_loaded = app.cats_loaded;
            int old_cat_id = -2;
            int old_ncats = app.ncats;
            if (was_loaded && app.cat_sel >= 0 && app.cat_sel < app.ncats)
                old_cat_id = app.cats[app.cat_sel].id;
            app.ncats = j->c_n;
            memcpy(app.cats, j->c_cats, sizeof(category_t) * (size_t)j->c_n);
            app.cats_loaded = 1;
            int sel = 0;
            if (was_loaded && old_cat_id != -2) {
                sel = -1;
                for (int i = 0; i < app.ncats; i++)
                    if (app.cats[i].id == old_cat_id) { sel = i; break; }
                if (sel < 0) sel = 0;
            }
            app.cat_sel = sel;
            int cat_changed = was_loaded && old_cat_id != -2 && app.cats[app.cat_sel].id != old_cat_id;
            int need_initial = (app.gen_loaded != app.gen);
            int need_empty = (app.n == 0 && app.screen == SCR_CATALOG);
            /* Counts updating while the background crawl/verify runs must not
               wipe the grid the user is browsing: only reload when the list
               really has nothing to show yet (or the category disappeared). */
            if (!was_loaded || cat_changed || need_initial || need_empty) {
                if (app.screen == SCR_CATALOG && app.n > 0 && app.sel >= 0 && app.sel < app.n)
                    app.reload_keep_id = app.items[app.sel].id;
                trigger_catalog_reload();
            }
            if (!was_loaded || old_ncats != app.ncats)
                logmsg("categories loaded: %d", app.ncats);
        } else {
            logmsg("categories failed: %s", j->err);
        }
    } else if (j->kind == J_CATALOG) {
        app.cat_pending = 0;
        if (j->gen == app.gen) {
            if (j->ok) {
                app.cat_err[0] = 0;
                if (!j->append) {
                    app.n = j->cat_n;
                    memcpy(app.items, j->cat_items, sizeof(cat_item_t) * (size_t)j->cat_n);
                    app.total = j->cat_total;
                    g_catalog_shown = j->cat_total;
                    app.offset = 0;
                    app.cat_done = (j->cat_n == 0);
                    app.gen_loaded = j->gen;
                    if (app.reload_keep_id > 0) {
                        for (int i = 0; i < app.n; i++) {
                            if (app.items[i].id == app.reload_keep_id) { app.sel = i; break; }
                        }
                        app.reload_keep_id = 0;
                    }
                    if (app.sel >= app.n) app.sel = app.n > 0 ? app.n - 1 : 0;
                    if (app.sel < 0) app.sel = 0;
                    app.top_row = app.sel / COLS;
                } else {
                    int room = MAX_ITEMS - app.n;
                    int add = j->cat_n < room ? j->cat_n : room;
                    if (add > 0) memcpy(app.items + app.n, j->cat_items, sizeof(cat_item_t) * (size_t)add);
                    if (add == 0) app.cat_done = 1; /* nothing more to store */
                    app.n += add;
                    app.total = j->cat_total;
                    g_catalog_shown = j->cat_total;
                }
                logmsg("catalog: n=%d total=%d cat=%d", app.n, app.total, app.cat_sel);
            } else {
                snprintf(app.cat_err, sizeof app.cat_err, "%s", j->err);
                if (!g_diag_error_sent) { g_diag_error_sent = 1; request_diag_upload("catalog-error"); }
            }
        }
    } else if (j->kind == J_COVER) {
        if (j->cover_media && j->cover_buf) {
            int w = 0, h = 0;
            void* tex = ui_img_load(j->cover_buf, j->cover_len, &w, &h);
            if (tex) cover_put(j->cover_media, tex, w, h);
            else cover_mark_bad(j->cover_media);
        } else {
            cover_mark_bad(j->a);
        }
        free(j->cover_buf);
        j->cover_buf = NULL;
        if (app.cover_pending_media == j->a) app.cover_pending_media = 0;
    } else if (j->kind == J_DETAIL) {
        app.detail_pending = 0;
        if (app.detail_need == j->a) {
            app.detail_need = 0;
            app.detail_need_refresh = 0;
        }
        if (j->a == app.detail_id) {
            if (j->ok) {
                app.d = j->detail;
                app.d.err[0] = 0;
                /* Default to the base GAME option: romslab posts sometimes list
                   an "Update" button first that is actually a PC/emulator .rar,
                   and pressing Cross on it downloaded the wrong file and failed
                   unpacking instead of downloading the game. */
                app.opt_sel = 0;
                for (int k = 0; k < app.d.nopts; k++)
                    if (!strcmp(app.d.opts[k].kind, "game")) { app.opt_sel = k; break; }
                logmsg("detail loaded: id=%d opts=%d sel=%d", app.d.id, app.d.nopts, app.opt_sel);
                /* show game cover in the detail view too */
                if (!cover_find(app.d.media) && app.d.media > 0) request_cover(app.d.media);
            } else {
                app.d.err[0] = 0;
                snprintf(app.d.err, sizeof app.d.err, "%s", j->err);
                app.d.nopts = 0;
                if (!g_diag_error_sent) { g_diag_error_sent = 1; request_diag_upload("detail-error"); }
            }
        }
    } else if (j->kind == J_START_DL || j->kind == J_START_TEST) {
        app.job_post_pending = 0;
        int pending_wp = app.job_pending_wp;
        app.job_pending_wp = 0;
        /* The request belongs to the game the user pressed Cross on; if they
           already navigated to another detail screen, leave it untracked here
           (it still shows in the Downloads list). */
        int on_that_detail = app.autotest_mode ||
                             (app.screen == SCR_DETAIL && pending_wp > 0 && app.detail_id == pending_wp);
        if (j->ok && j->new_job_id > 0) {
            app.job_id = j->new_job_id;
            snprintf(app.job_state, sizeof app.job_state, "browser");
            snprintf(app.job_msg, sizeof app.job_msg, "Starting…");
            app.job_err[0] = 0;
            app.job_browser[0] = 0;
            app.job_saved[0] = 0;
            app.job_got = 0;
            app.job_total = 0;
            app.job_speed = 0;
            app.job_prev_got = 0;
            app.job_speed_code = 0;
            app.job_prev_ms = SDL_GetTicks();
            app.job_last_poll = 0;
            app.job_poll_fails = 0;
            app.job_dialog_attempted = 0;
            app.dialog_cancel_sent = 0;
            app.dialog_failed = 0;
            app.dialog_running = 0;
            app.dialog_close_requested = 0;
            app.dialog_close_attempts = 0;
            app.job_wp = app.autotest_mode ? 900000 : (pending_wp > 0 ? pending_wp : app.d.id);
            app.dl_last_poll = 0;
            if (!on_that_detail) {
                /* don't show another game's job on this detail screen */
                app.job_id = 0;
                app.job_state[0] = 0;
            }
            logmsg("download job %d started (wp=%d)", j->new_job_id, app.job_wp);
        } else {
            if (app.autotest_mode) app.autotest_started = 0;
            else if (on_that_detail) fail_download_start(j->err);
            else logmsg("download start failed for wp=%d: %s", pending_wp, j->err);
        }
    } else if (j->kind == J_JOB) {
        if (j->ok && j->a == app.job_id) {
            app.job_poll_fails = 0;
            snprintf(app.job_state, sizeof app.job_state, "%s", j->r_state);
            snprintf(app.job_msg, sizeof app.job_msg, "%s", j->r_msg);
            snprintf(app.job_err, sizeof app.job_err, "%s", j->r_err);
            if (j->r_browser[0]) snprintf(app.job_browser, sizeof app.job_browser, "%s", j->r_browser);
            if (j->r_saved[0]) snprintf(app.job_saved, sizeof app.job_saved, "%s", j->r_saved);
            unsigned int now = SDL_GetTicks();
            if (j->r_state_code == 3 || j->r_state_code == 4) {
                if (app.job_speed_code != j->r_state_code) {
                    app.job_speed_code = j->r_state_code;
                    app.job_speed = 0;
                    app.job_prev_got = j->r_got;
                    app.job_prev_ms = now;
                }
                double dt = (now - app.job_prev_ms) / 1000.0;
                if (dt > 0.2) {
                    double speed = (j->r_got - app.job_prev_got) / dt;
                    if (speed < 0) speed = 0;
                    app.job_speed = app.job_speed > 0 ? (app.job_speed * 0.6 + speed * 0.4) : speed;
                    app.job_prev_got = j->r_got;
                    app.job_prev_ms = now;
                }
            } else {
                app.job_speed_code = 0;
                app.job_speed = 0;
            }
            app.job_got = j->r_got;
            app.job_total = j->r_total;
            if (job_terminal(app.job_state)) {
                logmsg("job %d %s: %s %s", app.job_id, app.job_state, app.job_msg, app.job_err);
                app.lib_last_poll = 0;
                if (!strcmp(app.job_state, "done") && app.job_wp > 0 && app.job_wp != 900000) {
                    for (int i = 0; i < app.n; i++)
                        if (app.items[i].id == app.job_wp) app.items[i].ready = 1;
                    app.d.installed = 1;
                }
            }
        } else if (j->a == app.job_id && app.job_id > 0) {
            /* a lost job must not leave the detail screen stuck "active":
               after a service restart the job id no longer exists and pressing
               Cross used to do nothing at all. */
            if (j->r_http == 404) {
                job_lost();
            } else if (++app.job_poll_fails >= 5) {
                logmsg("job poll failing for job %d: %s", app.job_id, j->err);
                job_lost();
            }
        }
    } else if (j->kind == J_JOBS) {
        app.dl_pending = 0;
        if (j->ok) {
            unsigned int now = SDL_GetTicks();
            int n = j->jobs_n;
            for (int i = 1; i < n; i++) {
                dl_item_t key = j->jobs[i];
                int k = i - 1;
                while (k >= 0 && j->jobs[k].id < key.id) { j->jobs[k + 1] = j->jobs[k]; k--; }
                j->jobs[k + 1] = key;
            }
            int active = 0;
            for (int i = 0; i < n; i++) {
                dl_item_t* src = &j->jobs[i];
                dl_item_t* old = NULL;
                for (int k = 0; k < app.ndl; k++)
                    if (app.dl[k].id == src->id) { old = &app.dl[k]; break; }
                if (old) {
                    src->prev_got = old->prev_got;
                    src->prev_ms = old->prev_ms;
                    src->speed = old->speed;
                    snprintf(src->speed_state, sizeof src->speed_state, "%s", old->speed_state);
                    int moving = (!strcmp(src->state, "downloading") || !strcmp(src->state, "extracting"));
                    if (moving && !strcmp(old->speed_state, src->state)) {
                        double dt = (now - src->prev_ms) / 1000.0;
                        if (dt > 0.2) {
                            double sp = (src->got - src->prev_got) / dt;
                            if (sp < 0) sp = 0;
                            src->speed = src->speed > 0 ? (src->speed * 0.55 + sp * 0.45) : sp;
                            src->prev_got = src->got;
                            src->prev_ms = now;
                        }
                    } else {
                        src->speed = 0;
                        src->prev_ms = now;
                        src->prev_got = src->got;
                        snprintf(src->speed_state, sizeof src->speed_state, "%s", moving ? src->state : "");
                    }
                } else {
                    src->prev_got = src->got;
                    src->prev_ms = now;
                    src->speed = 0;
                    snprintf(src->speed_state, sizeof src->speed_state, "%s",
                             (!strcmp(src->state, "downloading") || !strcmp(src->state, "extracting")) ? src->state : "");
                }
                if (strcmp(src->state, "done") && strcmp(src->state, "failed") && strcmp(src->state, "cancelled"))
                    active++;
            }
            memcpy(app.dl, j->jobs, sizeof(dl_item_t) * (size_t)n);
            app.ndl = n;
            app.ndl_active = active;
        }
    } else if (j->kind == J_OPENED) {
        logmsg("dialog opened reported for job %d", j->a);
    } else if (j->kind == J_CANCEL || j->kind == J_PAUSE || j->kind == J_RESUME || j->kind == J_CLEAR) {
        const char* what = j->kind == J_CANCEL ? "cancel" : j->kind == J_PAUSE ? "pause" : j->kind == J_CLEAR ? "clear" : "resume";
        if (j->ok) logmsg("%s sent for job %d", what, j->a);
        else logmsg("%s failed for job %d: %s", what, j->a, j->err);
        app.job_last_poll = 0;
        app.dl_last_poll = 0;
    } else if (j->kind == J_LIB) {
        app.lib_pending = 0;
        if (j->ok) {
            int prev_roms = g_egl_roms_n, prev_upd = g_egl_upd_n;
            sort_egl_entries(j->l_roms, j->l_roms_n);
            sort_egl_entries(j->l_upd, j->l_upd_n);
            memcpy(g_egl_roms, j->l_roms, sizeof(egl_entry_t) * (size_t)j->l_roms_n);
            memcpy(g_egl_upd, j->l_upd, sizeof(egl_entry_t) * (size_t)j->l_upd_n);
            g_egl_roms_n = j->l_roms_n;
            g_egl_upd_n = j->l_upd_n;
            app.keys_prod = j->l_keys_prod;
            app.keys_title = j->l_keys_title;
            app.keys_cfg = j->l_keys_cfg;
            app.keys_upd = j->l_keys_upd;
            app.keys_utd = j->l_keys_utd;
            snprintf(app.keys_ver, sizeof app.keys_ver, "%s", j->l_keys_ver);
            snprintf(app.keys_rver, sizeof app.keys_rver, "%s", j->l_keys_rver);
            snprintf(app.keys_state, sizeof app.keys_state, "%s", j->l_keys_state);
            snprintf(app.keys_msg, sizeof app.keys_msg, "%s", j->l_keys_msg);
            app.fw_installed = j->l_fw_installed;
            app.fw_ncas = j->l_fw_ncas;
            app.fw_cfg = j->l_fw_cfg;
            app.fw_extracted = j->l_fw_extracted;
            app.fw_upd = j->l_fw_upd;
            app.fw_utd = j->l_fw_utd;
            app.kf_checking = j->l_kf_checking;
            snprintf(app.fw_ver, sizeof app.fw_ver, "%s", j->l_fw_ver);
            snprintf(app.fw_rver, sizeof app.fw_rver, "%s", j->l_fw_rver);
            snprintf(app.fw_state, sizeof app.fw_state, "%s", j->l_fw_state);
            snprintf(app.fw_msg, sizeof app.fw_msg, "%s", j->l_fw_msg);
            app.fw_got = j->l_fw_got;
            app.fw_total = j->l_fw_total;
            if (prev_roms != g_egl_roms_n || prev_upd != g_egl_upd_n)
                logmsg("library: %d game(s), %d update(s) on disk%s%s", g_egl_roms_n, g_egl_upd_n,
                       g_egl_roms_n > 0 ? " - " : "", g_egl_roms_n > 0 ? g_egl_roms[0].name : "");
        } else {
            logmsg("library refresh failed: %s", j->err);
        }
    } else if (j->kind == J_FETCH_KEYS || j->kind == J_FETCH_FW) {
        int is_fw = (j->kind == J_FETCH_FW);
        if (j->ok) {
            snprintf(app.lib_note, sizeof app.lib_note, "%s", is_fw ? "Firmware download started" : "Keys download started");
            app.lib_note_err = 0;
        } else {
            snprintf(app.lib_note, sizeof app.lib_note, "%s", j->err[0] ? j->err : "Set URLs in /data/switchstore/keys.conf");
            app.lib_note_err = 1;
        }
        app.lib_note_ms = SDL_GetTicks();
        app.lib_last_poll = 0;
    } else if (j->kind == J_KF_CHECK) {
        app.lib_last_poll = 0;
    } else if (j->kind == J_DRIVES) {
        app.drv_loading = 0;
        /* the window was closed and opened for something else meanwhile */
        if (!j->s1[0] && (app.drv_open == 1 || app.drv_open == 3) &&
            (j->a != app.detail_id || strcmp(j->s2, app.d.opts[app.opt_sel].kind))) {
            request_drives(NULL);
            return;
        }
        if (j->ok) {
            memcpy(app.drives, j->drives, sizeof app.drives);
            app.ndrives = j->drives_n;
            app.drv_shown_ms = SDL_GetTicks();
            snprintf(app.drv_def, sizeof app.drv_def, "%s", j->drive_def);
            snprintf(app.drv_def_label, sizeof app.drv_def_label, "%s", j->drive_def_label);
            app.drv_sel = 0;
            for (int i = 0; i < app.ndrives; i++)
                if (!strcmp(app.drives[i].key, app.drv_def)) app.drv_sel = i;
            app.have_n = j->have_n;
            app.have_replace = j->have_replace;
            snprintf(app.have, sizeof app.have, "%s", j->have);
            if (app.drv_open == 3) {
                /* updates and DLC have a single destination: ask only about the old file */
                app.ndrives = 1;
                app.drv_sel = 0;
                snprintf(app.drives[0].path, sizeof app.drives[0].path, "/data/eglantineps5/updates");
                if (app.have_n == 0) {
                    app.drv_open = 0;
                    app.dl_drive[0] = 0;
                    app.dl_replace = 0;
                    app.start_dl_queued = 1;
                }
            }
            if (j->s1[0]) {
                if (app.drv_open == 2) app.drv_open = 0;
                snprintf(app.lib_note, sizeof app.lib_note, "Downloads now go to %s", app.drv_def_label);
                app.lib_note_err = 0;
                app.lib_note_ms = SDL_GetTicks();
                logmsg("drives: default is now %s", app.drv_def);
            }
        } else {
            snprintf(app.drv_err, sizeof app.drv_err, "%s", j->err[0] ? j->err : "could not read the drives");
            logmsg("drives: %s", app.drv_err);
        }
    } else if (j->kind == J_LIB_DEL) {
        app.lib_confirm = 0;
        if (j->ok) {
            snprintf(app.lib_note, sizeof app.lib_note, "Deleted %s", app.lib_del_name);
            app.lib_note_err = 0;
            logmsg("library: deleted %s/%s", app.lib_del_dir, app.lib_del_name);
            app.lib_last_poll = 0; /* fetch the fresh list right away */
        } else {
            snprintf(app.lib_note, sizeof app.lib_note, "Could not delete: %s",
                     j->err[0] ? j->err : "the console service refused");
            app.lib_note_err = 1;
            logmsg("library delete failed (%s/%s): %s", app.lib_del_dir, app.lib_del_name,
                   j->err[0] ? j->err : "unknown");
        }
        app.lib_note_ms = SDL_GetTicks();
    } else if (j->kind == J_APPLY_UPD) {
        if (j->ok) {
            app.upd_apply_sent = 1;
            app.upd_apply_at = SDL_GetTicks();
            logmsg("update: updater sent to elfldr from %s - the app will restart", j->s1);
        } else {
            app.upd_consent = 0;
            app.upd_prompt_mode = 0;
            app.upd_prompt_open = 1;
            snprintf(app.upd_action_err, sizeof app.upd_action_err, "%s",
                     j->err[0] ? j->err : "cannot send updater to elfldr");
            app.upd_install_sent = 0;
            app.upd_install_seen_active = 0;
            logmsg("update: could not start updater: %s", j->err);
        }
    } else if (j->kind == J_UPD_CHECK) {
        if (j->ok) {
            logmsg("update: check requested (%s%s%s)", j->s_upd_state[0] ? j->s_upd_state : "no state",
                   j->s_upd_version[0] ? " " : "", j->s_upd_version);
            if (j->s_upd_state[0])
                apply_update_status(j->s_upd_state, j->s_upd_version, j->s_upd_msg, j->s_upd_notes,
                                    j->s_upd_got, j->s_upd_total);
        } else {
            logmsg("update: check request failed: %s", j->err);
            if (!app.upd_retry_at) app.upd_retry_at = SDL_GetTicks() + upd_retry_delay(app.upd_check_retries);
        }
    } else if (j->kind == J_UPD_INSTALL) {
        app.upd_install_pending = 0;
        if (j->ok) {
            app.upd_install_sent = 1;
            app.upd_install_at = SDL_GetTicks();
            logmsg("update: install requested for %s", app.upd_prompt_version);
            if (j->s_upd_state[0])
                apply_update_status(j->s_upd_state, j->s_upd_version, j->s_upd_msg, j->s_upd_notes,
                                    j->s_upd_got, j->s_upd_total);
            else if (!strcmp(app.upd_state, "available") || !strcmp(app.upd_state, "checking") ||
                     !app.upd_state[0]) {
                /* the service accepted the request; treat it as downloading until
                   /api/status reports the real state, so the app does not send
                   the install POST again on every loop iteration */
                snprintf(app.upd_state, sizeof app.upd_state, "downloading");
                snprintf(app.upd_msg, sizeof app.upd_msg, "Downloading update");
                snprintf(app.upd_version, sizeof app.upd_version, "%s", app.upd_prompt_version);
            }
        } else {
            app.upd_consent = 0;
            app.upd_install_sent = 0;
            app.upd_install_seen_active = 0;
            app.upd_prompt_mode = 0;
            app.upd_prompt_open = 1;
            snprintf(app.upd_action_err, sizeof app.upd_action_err, "%s",
                     j->err[0] ? j->err : "install request failed");
            logmsg("update: install request failed: %s", j->err);
            request_diag_upload("update-error");
        }
    } else if (j->kind == J_DIAG) {
        if (j->ok) logmsg("diagnostics upload requested (%s)", j->s2[0] ? j->s2 : "app");
        else logmsg("diagnostics upload request failed: %s", j->err);
    }
}

/* ------------------------------------------------------------------ drawing helpers */

static void fmt_int_commas(long long n, char* out, size_t cap) {
    char tmp[32];
    snprintf(tmp, sizeof tmp, "%lld", n < 0 ? -n : n);
    int len = (int)strlen(tmp);
    size_t o = 0;
    if (n < 0 && o + 1 < cap) out[o++] = '-';
    for (int i = 0; i < len && o + 1 < cap; i++) {
        if (i > 0 && (len - i) % 3 == 0 && o + 1 < cap) out[o++] = ',';
        out[o++] = tmp[i];
    }
    out[o] = 0;
}

static double now_sec(void) { return (double)SDL_GetTicks() / 1000.0; }

static void draw_soft_orb(float cx, float cy, float r, uint32_t rgb, int alpha) {
    for (int i = 0; i < 5; i++) {
        float rr = r * (1.0f - (float)i * 0.18f);
        int a = (int)((double)alpha * (double)(i + 1) / 5.0);
        if (rr <= 1.0f || a <= 0) continue;
        ui_circle(cx, cy, rr, ((uint32_t)a << 24) | rgb);
    }
}

static void draw_background(void) {
    ui_gradient_v(0, 0, 1920, 1080, C_BG1, C_BG0);
    /* faint top sheen + whisper of the warm Action Man accent in the corner */
    ui_gradient_v(0, 0, 1920, 240, 0x0DFFFFFF, 0x00FFFFFF);
    ui_gradient_h(1360, 0, 560, 260, 0x00FF7A1A, 0x0FFF7A1A);
    /* slow drifting ambient orbs */
    double t = now_sec();
    draw_soft_orb(1580.0f + (float)cos(t * 0.13) * 170.0f, 220.0f + (float)sin(t * 0.17) * 90.0f, 320.0f, 0xFF7A1A,
                  0x12);
    draw_soft_orb(230.0f + (float)cos(t * 0.10 + 1.7) * 150.0f, 860.0f + (float)sin(t * 0.12 + 0.6) * 100.0f,
                  280.0f, 0x3B4BE8, 0x10);
}

/* Low-alpha cover wash behind a screen; the veil keeps the UI readable. */
static void draw_ambient_cover(int media, int alpha, uint32_t veil_top, uint32_t veil_bottom) {
    cover_entry_t* ce = media > 0 ? cover_find(media) : NULL;
    if (ce && ce->tex) ui_img_draw_cover_alpha(ce->tex, ce->w, ce->h, 0, 0, 1920, 1080, alpha);
    ui_gradient_v(0, 0, 1920, 1080, veil_top, veil_bottom);
}

static void draw_cover_placeholder(int x, int y, int w, int h, const char* title) {
    ui_round_rect_grad(x, y, w, h, 10, 0xFF25252Au, 0xFF141416u);
    /* slow moving sheen while the real cover is still loading */
    {
        double ph = fmod(now_sec() * 0.35 + (double)((x * 7 + y * 13) % 97) / 97.0, 1.0);
        int sw = 54;
        int sx = x - sw + (int)((double)(w + sw) * ph);
        int x0 = sx < x + 6 ? x + 6 : sx;
        int x1 = sx + sw > x + w - 6 ? x + w - 6 : sx + sw;
        if (x1 > x0 + 2 && h > 24) ui_rect(x0, y + 10, x1 - x0, h - 20, 0x09FFFFFFu);
    }
    char initial[8];
    initial[0] = 0;
    const char* p = title ? title : "";
    while (*p == ' ') p++;
    if (*p) {
        unsigned char c = (unsigned char)*p;
        if (c >= 'a' && c <= 'z') c = (unsigned char)(c - 32);
        initial[0] = (char)c;
        initial[1] = 0;
    }
    if (initial[0]) {
        int tw = ui_text_w(F_LIGHT, initial);
        int th = ui_text_h(F_LIGHT);
        ui_text(F_LIGHT, x + (w - tw) / 2, y + (h - th) / 2 - 4, initial, 0x30FFFFFFu);
    }
}

static void draw_focus_glow(int x, int y, int w, int h, int r) {
    /* gentle breathing pulse on the selection halo */
    double p = 0.5 + 0.5 * sin(now_sec() * 2.4);
    int a1 = 0x0A + (int)(0x06 * p);
    int a2 = 0x15 + (int)(0x0B * p);
    ui_round_rect_outline(x - 16, y - 16, w + 32, h + 32, r + 12, 10, ((uint32_t)a1 << 24) | 0xFFFFFFu);
    ui_round_rect_outline(x - 10, y - 10, w + 20, h + 20, r + 7, 6, ((uint32_t)a2 << 24) | 0xFFFFFFu);
}

static void draw_focus_ring(int x, int y, int w, int h, int r) {
    ui_round_rect_outline(x - 3, y - 3, w + 6, h + 6, r + 3, 3, 0xFFFFFFFFu);
}

static void draw_progress_pill(int x, int y, int w, int h, double frac, uint32_t col) {
    if (w <= 0 || h <= 0) return;
    if (frac < 0) frac = 0;
    if (frac > 1) frac = 1;
    ui_round_rect(x, y, w, h, h / 2, 0x24FFFFFFu);
    int fw = (int)((double)w * frac + 0.5);
    if (fw > 0) {
        if (fw < h) fw = h;
        if (fw > w) fw = w;
        ui_round_rect(x, y, fw, h, h / 2, col);
        if (frac < 1.0 && h >= 6 && fw > 12) {
            /* travelling sheen inside the filled part */
            int sw = fw < 90 ? fw : 90;
            double t = fmod(now_sec() * 0.55, 1.0);
            int sx = x + (int)((double)fw * t) - sw / 2;
            if (sx < x) sx = x;
            if (sx + sw > x + fw) sx = x + fw - sw;
            if (sw > 6 && sx >= x) ui_round_rect(sx, y + 1, sw, h - 2, (h - 2) / 2, 0x2EFFFFFFu);
        }
    }
}

/* Indeterminate progress: a soft pill sliding inside the track. Used while
   the browser is waiting on the service/retrying rather than advancing pages,
   so it never looks like a frozen 100%-full bar. */
static void draw_progress_indeterminate(int x, int y, int w, int h, uint32_t col) {
    if (w <= 0 || h <= 0) return;
    ui_round_rect(x, y, w, h, h / 2, 0x24FFFFFFu);
    int sw = w / 3;
    if (sw < h * 2) sw = h * 2;
    if (sw > w) sw = w;
    int span = w - sw;
    double t = 0.5 - 0.5 * cos(now_sec() * 2.4);
    int sx = x + (int)((double)span * t + 0.5);
    ui_round_rect(sx, y, sw, h, h / 2, col);
}

/* ------------------------------------------------------------------ controller glyphs + hints */

enum {
    BTN_NONE = 0, BTN_CROSS, BTN_CIRCLE, BTN_SQUARE, BTN_TRIANGLE,
    BTN_L1, BTN_R1, BTN_L2, BTN_R2, BTN_OPTIONS, BTN_DPAD,
    BTN_LSTICK, BTN_RSTICK, BTN_L3, BTN_R3
};

typedef struct {
    int btn;
    int second;
    const char* label;
} hint_t;

static float button_width(int b, float size) {
    switch (b) {
        case BTN_L1: case BTN_R1: return size * 1.45f;
        case BTN_L2: case BTN_R2: return size * 1.30f;
        case BTN_OPTIONS: case BTN_L3: case BTN_R3: return size * 1.05f;
        case BTN_NONE: return 0.0f;
        default: return size;
    }
}

static void glyph_text_center(int style, float cx, float cy, const char* s, uint32_t col) {
    int tw = ui_text_w(style, s);
    int th = ui_text_h(style);
    ui_text(style, (int)lroundf(cx - tw * 0.5f), (int)lroundf(cy - th * 0.5f) - 1, s, col);
}

static void draw_glyph(int b, float x, float cy, float size) {
    if (b == BTN_NONE) return;
    const uint32_t body = 0xF011131Fu;
    const uint32_t edge = 0x5C6C7196u;
    const uint32_t ink = 0xFFE4E3F5u;
    const float w = button_width(b, size);
    const float cx = x + w * 0.5f;
    if (b == BTN_CROSS || b == BTN_CIRCLE || b == BTN_SQUARE || b == BTN_TRIANGLE || b == BTN_DPAD) {
        ui_circle(cx, cy, size * 0.5f, body);
        ui_ring(cx, cy, size * 0.5f - 0.75f, 1.5f, edge);
        const float inner = size * 0.5f * 0.52f;
        const float stroke = size * 0.11f;
        uint32_t col = ink;
        switch (b) {
            case BTN_CROSS:
                col = HINT_CROSS;
                ui_line(cx - inner, cy - inner, cx + inner, cy + inner, stroke, col);
                ui_line(cx - inner, cy + inner, cx + inner, cy - inner, stroke, col);
                break;
            case BTN_CIRCLE:
                col = HINT_CIRCLE;
                ui_ring(cx, cy, inner + stroke * 0.3f, stroke, col);
                break;
            case BTN_SQUARE: {
                col = HINT_SQUARE;
                float s = inner * 1.7f;
                int thick = (int)lroundf(stroke * 0.8f);
                if (thick < 2) thick = 2;
                ui_round_rect_outline((int)lroundf(cx - s * 0.5f), (int)lroundf(cy - s * 0.5f),
                                      (int)lroundf(s), (int)lroundf(s), 2, thick, col);
                break;
            }
            case BTN_TRIANGLE:
                col = HINT_TRIANGLE;
                {
                    float tw = inner * 2.1f, th = inner * 1.85f;
                    float ax = cx, ay = cy - th * 0.52f;
                    float bx = cx - tw * 0.5f, by = cy + th * 0.46f;
                    float dx = cx + tw * 0.5f, dy = cy + th * 0.46f;
                    ui_line(ax, ay, bx, by, stroke, col);
                    ui_line(bx, by, dx, dy, stroke, col);
                    ui_line(dx, dy, ax, ay, stroke, col);
                }
                break;
            case BTN_DPAD: {
                float arm = size * 0.30f, t = size * 0.17f;
                ui_round_rect((int)lroundf(cx - t * 0.5f), (int)lroundf(cy - arm), (int)lroundf(t),
                              (int)lroundf(arm * 2), (int)lroundf(t * 0.3f), ink);
                ui_round_rect((int)lroundf(cx - arm), (int)lroundf(cy - t * 0.5f), (int)lroundf(arm * 2),
                              (int)lroundf(t), (int)lroundf(t * 0.3f), ink);
                ui_circle(cx, cy, t * 0.22f, body);
                break;
            }
            default: break;
        }
        return;
    }
    if (b == BTN_L1 || b == BTN_R1) {
        const float h = size * 0.74f;
        ui_round_rect((int)lroundf(x), (int)lroundf(cy - h * 0.5f), (int)lroundf(w), (int)lroundf(h),
                      (int)lroundf(h * 0.34f), body);
        ui_round_rect_outline((int)lroundf(x), (int)lroundf(cy - h * 0.5f), (int)lroundf(w),
                              (int)lroundf(h), (int)lroundf(h * 0.34f), 1, edge);
        ui_line(x + h * 0.45f, cy - h * 0.5f + 4.0f, x + w - h * 0.45f, cy - h * 0.5f + 4.0f, 2.0f, 0x66FFFFFFu);
        glyph_text_center(F_TINY, cx, cy, b == BTN_L1 ? "L1" : "R1", ink);
        return;
    }
    if (b == BTN_L2 || b == BTN_R2) {
        const float h = size * 0.92f;
        ui_round_rect((int)lroundf(x), (int)lroundf(cy - h * 0.5f), (int)lroundf(w), (int)lroundf(h),
                      (int)lroundf(h * 0.32f), body);
        ui_round_rect_outline((int)lroundf(x), (int)lroundf(cy - h * 0.5f), (int)lroundf(w),
                              (int)lroundf(h), (int)lroundf(h * 0.32f), 1, edge);
        ui_round_rect((int)lroundf(x + 5), (int)lroundf(cy - h * 0.5f + 5), (int)lroundf(w - 10),
                      (int)lroundf(h * 0.22f), (int)lroundf(h * 0.11f), 0x22FFFFFFu);
        glyph_text_center(F_TINY, cx, cy + 1, b == BTN_L2 ? "L2" : "R2", ink);
        return;
    }
    if (b == BTN_OPTIONS) {
        const float h = size * 0.70f;
        ui_round_rect((int)lroundf(x), (int)lroundf(cy - h * 0.5f), (int)lroundf(w), (int)lroundf(h),
                      (int)lroundf(h * 0.5f), body);
        ui_round_rect_outline((int)lroundf(x), (int)lroundf(cy - h * 0.5f), (int)lroundf(w),
                              (int)lroundf(h), (int)lroundf(h * 0.5f), 1, edge);
        float half = w * 0.20f;
        float stroke = size * 0.07f;
        for (int i = -1; i <= 1; i++)
            ui_line(cx - half, cy + (float)i * size * 0.13f, cx + half, cy + (float)i * size * 0.13f, stroke, ink);
        return;
    }
    if (b == BTN_L3 || b == BTN_R3) {
        const float h = size * 0.74f;
        ui_round_rect((int)lroundf(x), (int)lroundf(cy - h * 0.5f), (int)lroundf(w), (int)lroundf(h),
                      (int)lroundf(h * 0.34f), body);
        ui_round_rect_outline((int)lroundf(x), (int)lroundf(cy - h * 0.5f), (int)lroundf(w),
                              (int)lroundf(h), (int)lroundf(h * 0.34f), 1, edge);
        glyph_text_center(F_TINY, cx, cy, b == BTN_L3 ? "L3" : "R3", ink);
        return;
    }
    /* falls back to a small labelled cap */
    ui_circle(cx, cy, size * 0.5f, body);
    ui_ring(cx, cy, size * 0.5f - 0.75f, 1.5f, edge);
}

static float hints_width(const hint_t* h, int n) {
    const float size = 36.0f;
    float total = 0.0f;
    for (int i = 0; i < n; i++) {
        total += button_width(h[i].btn, size) + 12.0f + (float)ui_text_w(F_SM, h[i].label);
        if (h[i].second != BTN_NONE) total += 6.0f + button_width(h[i].second, size);
        if (i + 1 < n) total += 34.0f;
    }
    return total;
}

static void draw_footer_fade(void) {
    ui_gradient_v(0, 984, 1920, 46, 0x00000000u, 0xF2050506u);
    ui_rect(0, 1030, 1920, 50, 0xF5050506u);
}

static void draw_hints(const hint_t* h, int n) {
    draw_footer_fade();
    if (!h || n <= 0) return;
    const float size = 36.0f;
    const float cy = 1040.0f;
    float cursor = 1820.0f - hints_width(h, n);
    int ty = (int)lroundf(cy - (float)ui_text_h(F_SM) * 0.5f) - 1;
    for (int i = 0; i < n; i++) {
        draw_glyph(h[i].btn, cursor, cy, size);
        cursor += button_width(h[i].btn, size);
        if (h[i].second != BTN_NONE) {
            cursor += 6.0f;
            draw_glyph(h[i].second, cursor, cy, size);
            cursor += button_width(h[i].second, size);
        }
        cursor += 12.0f;
        ui_text(F_SM, (int)lroundf(cursor), ty, h[i].label, 0xDCF5F3FFu);
        cursor += (float)ui_text_w(F_SM, h[i].label) + 34.0f;
    }
}

/* ------------------------------------------------------------------ top bar */

static void draw_brand_mark(int x, int y, int s) {
    if (g_brand_tex) {
        ui_img_draw(g_brand_tex, x, y, s, s);
        return;
    }
    ui_round_rect(x, y, s, s, s / 4, C_RED);
    ui_circle((float)(x + s / 2), (float)(y + s / 2), (float)(s * 18 / 100), C_WHITE);
}

static int draw_tab(int x, int y, int h, const char* label, int active, int count) {
    char cnt[16];
    cnt[0] = 0;
    if (count > 0) snprintf(cnt, sizeof cnt, "%d", count);
    int tw = ui_text_w(F_MED, label);
    int cw = cnt[0] ? ui_text_w(F_TINY, cnt) + 18 : 0;
    int w = 24 + tw + (cw ? 10 + cw : 0) + 24;
    if (active) {
        ui_round_rect(x, y, w, h, h / 2, 0x1FFFFFFFu);
        ui_round_rect_outline(x, y, w, h, h / 2, 1, 0x2EFFFFFFu);
    }
    ui_text(F_MED, x + 24, y + (h - ui_text_h(F_MED)) / 2 - 1, label, active ? C_TEXT : C_TEXT2);
    if (cw) {
        int px = x + 24 + tw + 10;
        int py = y + (h - 24) / 2;
        ui_round_rect(px, py, cw, 24, 12, C_WHITE);
        ui_text_center(F_TINY, px + cw / 2, py + (24 - ui_text_h(F_TINY)) / 2 - 1, cnt, C_DARK);
    }
    return w;
}

static void draw_topbar(void) {
    /* hairline accent fading out from the top-left corner */
    ui_gradient_h(0, 0, 560, 2, 0xD9FF7A1Au, 0x00FF7A1Au);
    /* brand */
    draw_brand_mark(100, 30, 40);
    ui_text(F_MED, 154, 31, "Action Man", C_TEXT);
    int bw = ui_text_w(F_MED, "Action Man");
    int bx = 154 + bw + 14;
    char badge[32];
    snprintf(badge, sizeof badge, "PS5  ·  v%s", APP_VERSION);
    int ps5w = ui_text_w(F_TINY, badge) + 20;
    ui_round_rect_outline(bx, 36, ps5w, 26, 7, 1, 0x99FFFFFFu);
    ui_text_center(F_TINY, bx + ps5w / 2, 36 + (26 - ui_text_h(F_TINY)) / 2 - 1, badge, C_TEXT);

    /* Store / Library / Downloads tabs */
    int tx = bx + ps5w + 46;
    int store_active = (app.screen == SCR_CATALOG || app.screen == SCR_DETAIL);
    tx += draw_tab(tx, 28, 46, "Store", store_active, 0);
    tx += 10;
    tx += draw_tab(tx, 28, 46, "Library", app.screen == SCR_LIBRARY, app.installed_count);
    tx += 10;
    int dl_badge = app.ndl_active;
    if (job_active_now() && dl_badge < 1) dl_badge = 1;
    draw_tab(tx, 28, 46, "Downloads", app.screen == SCR_DOWNLOADS, dl_badge);

    /* status cluster, right aligned */
    char l1[128], l2[256];
    uint32_t dot = C_GREEN;
    int dl_active = 0;
    if (app.online) {
        char num[32];
        fmt_int_commas(app.catalog_count, num, sizeof num);
        if (app.crawling) {
            dot = C_AMBER;
            snprintf(l1, sizeof l1, "SYNCING  ·  PAGE %d / %d", app.crawl_page, app.crawl_pages);
            if (app.crawl_retrying)
                snprintf(l2, sizeof l2, "catalogue connection problem - retrying automatically");
            else
                snprintf(l2, sizeof l2, "fetching the console catalogue");
        } else if (app.verifying && app.verify_pending > 0) {
            dot = C_AMBER;
            snprintf(l1, sizeof l1, "ONLINE  ·  %s GAMES", num);
            snprintf(l2, sizeof l2, "checking game links on console  ·  %d left", app.verify_pending);
        } else if (app.job_state[0] && !strcmp(app.job_state, "downloading") && app.job_total > 0) {
            dl_active = 1;
            snprintf(l1, sizeof l1, "ONLINE  ·  %s GAMES", num);
            char eta[32] = "";
            fmt_eta(app.job_total - app.job_got, app.job_speed, eta, sizeof eta);
            if (eta[0])
                snprintf(l2, sizeof l2, "downloading on console  ·  %d%%  ·  %s", (int)(100.0 * app.job_got / app.job_total), eta);
            else
                snprintf(l2, sizeof l2, "downloading on console  ·  %d%%", (int)(100.0 * app.job_got / app.job_total));
        } else if (app.job_state[0] && !strcmp(app.job_state, "paused")) {
            snprintf(l1, sizeof l1, "ONLINE  ·  %s GAMES", num);
            snprintf(l2, sizeof l2, "download paused  ·  open Downloads to resume or cancel");
        } else {
            snprintf(l1, sizeof l1, "ONLINE  ·  %s GAMES", num);
            if (app.free_known && app.free_bytes > 0) {
                char fb[24];
                fmt_bytes(app.free_bytes, fb, sizeof fb);
                snprintf(l2, sizeof l2, "playable catalogue · links resolved on console  ·  %s free", fb);
            } else {
                snprintf(l2, sizeof l2, "playable catalogue · links resolved on console");
            }
        }
    } else {
        dot = C_RED2;
        snprintf(l1, sizeof l1, "STARTING SERVICE…");
        snprintf(l2, sizeof l2, "console service · port 34279");
    }
    {
        char usuf[96] = "";
        if (!strcmp(app.upd_state, "ready") && app.upd_version[0])
            snprintf(usuf, sizeof usuf, "  ·  update %s ready", app.upd_version);
        else if (!strcmp(app.upd_state, "downloading") && app.upd_version[0])
            snprintf(usuf, sizeof usuf, "  ·  downloading update %s", app.upd_version);
        else if (!strcmp(app.upd_state, "extracting") && app.upd_version[0])
            snprintf(usuf, sizeof usuf, "  ·  unpacking update %s", app.upd_version);
        else if (!strcmp(app.upd_state, "available") && app.upd_version[0])
            snprintf(usuf, sizeof usuf, "  ·  update %s available", app.upd_version);
        else if (!strcmp(app.upd_state, "checking"))
            snprintf(usuf, sizeof usuf, "  ·  checking for updates");
        if (usuf[0]) strncat(l2, usuf, sizeof l2 - strlen(l2) - 1);
    }
    int w1 = ui_text_w(F_SM, l1);
    ui_text_right(F_SM, 1820, 25, l1, C_TEXT2);
    ui_circle((float)(1820 - w1 - 16), 25.0f + (float)ui_text_h(F_SM) * 0.5f + 1.0f, 5.0f, dot);
    ui_text_right(F_SMALL, 1820, 58, l2, C_TEXT3);
    if (app.online && app.crawling && app.crawl_pages > 0 && !app.crawl_retrying &&
        app.crawl_page < app.crawl_pages) {
        int pw = 420, px = 1820 - pw, py = 86;
        draw_progress_pill(px, py, pw, 4, (double)app.crawl_page / (double)app.crawl_pages, C_WHITE);
    } else if (app.online && app.crawling) {
        int pw = 420, px = 1820 - pw, py = 86;
        draw_progress_indeterminate(px, py, pw, 4, C_WHITE);
    } else if (dl_active) {
        int pw = 420, px = 1820 - pw, py = 86;
        draw_progress_pill(px, py, pw, 4, app.job_got / app.job_total, C_GREEN);
    }
    ui_rect(0, 100, 1920, 1, C_LINE);
}

/* ------------------------------------------------------------------ catalog screen */

static void draw_catalog_sidebar(int x, int y, int w) {
    ui_text(F_TINY, x + 6, y, "BROWSE", C_TEXT3);
    int iy = y + 32;
    for (int i = 0; i < app.ncats; i++) {
        if (iy + 44 > 990) break;
        int sel = (i == app.cat_sel);
        if (sel) {
            /* soft accent halo behind the active pill, then a small accent tick */
            ui_round_rect(x - 6, iy - 4, w + 12, 50, 25, 0x1FFF7A1Au);
            ui_round_rect(x, iy, w, 42, 21, C_WHITE);
            ui_round_rect(x + 9, iy + 13, 3, 16, 2, C_RED);
        }
        ui_text_clip(F_MED, x + (sel ? 24 : 22), iy + (42 - ui_text_h(F_MED)) / 2 - 1, w - 22 - 62, app.cats[i].name,
                     sel ? C_DARK : C_TEXT2);
        char cnt[24];
        snprintf(cnt, sizeof cnt, "%d", app.cats[i].count);
        ui_text_right(F_SMALL, x + w - 22, iy + (42 - ui_text_h(F_SMALL)) / 2 - 1, cnt,
                      sel ? 0xB3080808u : C_TEXT3);
        iy += 46;
    }
}

static void draw_cover_art(int media, const char* title, int x, int y, int w, int h, int sel) {
    cover_entry_t* ce = media > 0 ? cover_find(media) : NULL;
    if (ce && ce->tex) {
        /* covers fade in over ~240 ms instead of popping in at full brightness */
        unsigned int age = SDL_GetTicks() - ce->born;
        if (ce->born && age < 240u) {
            int a = (int)(255u * age / 240u);
            if (a < 0) a = 0;
            ui_img_draw_cover_alpha(ce->tex, ce->w, ce->h, x, y, w, h, a);
        } else {
            ui_img_draw_cover(ce->tex, ce->w, ce->h, x, y, w, h);
        }
        ui_rect(x, y, w, 1, 0x1FFFFFFFu);
        ui_rect(x, y + h - 1, w, 1, 0x1FFFFFFFu);
        ui_rect(x, y, 1, h, 0x1FFFFFFFu);
        ui_rect(x + w - 1, y, 1, h, 0x1FFFFFFFu);
    } else {
        draw_cover_placeholder(x, y, w, h, title);
    }
    if (!sel) ui_rect(x, y, w, h, 0x1A000000u);
}

static void draw_format_badge(int x, int y, const char* fmt, int reserve_top_right) {
    char fshort[8];
    const char* src = fmt[0] ? fmt : "NSP";
    size_t n = 0;
    while (src[n] && src[n] != ' ' && n + 1 < sizeof fshort) {
        fshort[n] = src[n];
        n++;
    }
    fshort[n] = 0;
    int fw = ui_text_w(F_TINY, fshort) + 18;
    int bx = reserve_top_right ? x - fw : x;
    ui_round_rect(bx, y, fw, 26, 8, 0xCC08080Au);
    ui_text(F_TINY, bx + (fw - ui_text_w(F_TINY, fshort)) / 2,
            y + (26 - ui_text_h(F_TINY)) / 2 - 1, fshort, C_TEXT);
}

static void draw_skeleton_catalog(void) {
    const int mx = 440, mw = 1380;
    const int gap_x = 20;
    const int card_w = (mw - gap_x * (COLS - 1)) / COLS;
    const int cover_h = 300;
    double t = fmod(now_sec(), 1.2) / 1.2;
    double pulse = sin(t * 3.14159265);
    uint32_t a_top = (uint32_t)(0x14 + (int)(0x0C * pulse)) << 24 | 0xFFFFFFu;
    uint32_t a_bot = (uint32_t)(0x08 + (int)(0x06 * pulse)) << 24 | 0xFFFFFFu;
    for (int r = 0; r < VIS_ROWS; r++) {
        for (int c = 0; c < COLS; c++) {
            int x = mx + c * (card_w + gap_x);
            int y = 224 + r * (cover_h + 70);
            ui_round_rect_grad(x, y, card_w, cover_h, 12, a_top, a_bot);
            ui_round_rect(x, y + cover_h + 10, card_w * 3 / 4, 14, 7, a_bot);
            ui_round_rect(x, y + cover_h + 34, card_w / 2, 11, 5, a_bot);
        }
    }
}

static void draw_service_starting(void) {
    double t = now_sec();
    float cx = 960.0f, cy = 330.0f, r = 38.0f;
    ui_ring(cx, cy, r, 4.0f, 0x24FFFFFFu);
    for (int i = 0; i < 10; i++) {
        double a = t * 4.2 + (double)i * 0.45;
        float px = cx + (float)cos(a) * r;
        float py = cy + (float)sin(a) * r;
        int alpha = 35 + (225 * i) / 9;
        uint32_t col = ((uint32_t)alpha << 24) | 0xFFFFFFu;
        ui_circle(px, py, 3.6f, col);
    }
    ui_text_center(F_H1, 960, 408, app.inproc_started ? "Starting the store service on this console" : "Starting the store service", C_TEXT);
    if (app.svc_err[0]) {
        ui_text_center(F_SM, 960, 482, app.svc_err, C_AMBER);
        ui_text_center(F_SMALL, 960, 518,
                       "nexHEN/etaHEN: keep ELF Loader (elfldr, port 9021) enabled, or add switchd.elf to autoload.",
                       C_TEXT3);
    } else {
        ui_text_center(F_SM, 960, 482, "The console-side service is launched automatically on this console.", C_TEXT2);
    }
    if (app.svc_msg[0]) ui_text_center(F_SMALL, 960, app.svc_err[0] ? 550 : 528, app.svc_msg, C_GREEN);
    if (app.conn_err[0] && strcmp(app.conn_err, app.svc_err) != 0)
        ui_text_center(F_SMALL, 960, app.svc_err[0] ? 578 : 560, app.conn_err, C_TEXT3);
    {
        char lb[420];
        snprintf(lb, sizeof lb, "app log: %s  ·  service log: /data/switchstore/service.log", log_path());
        ui_text_center(F_SMALL, 960, 640, lb, C_MUTED);
    }
    hint_t hints[] = {
        {BTN_CROSS, BTN_NONE, "Retry"},
        {BTN_OPTIONS, BTN_NONE, "Library"},
        {BTN_SQUARE, BTN_NONE, "Downloads"},
    };
    draw_hints(hints, 3);
}

static void draw_catalog(void) {
    draw_background();
    /* the selected game's cover washes the backdrop, so moving across the grid
       changes the mood of the whole screen */
    if (app.online && app.n > 0 && app.sel >= 0 && app.sel < app.n)
        draw_ambient_cover(app.items[app.sel].media, 0x50, 0x99050506u, 0xDB050506u);
    draw_topbar();

    if (!app.online) {
        draw_service_starting();
        return;
    }

    draw_catalog_sidebar(100, 136, 310);

    const int mx = 440, mw = 1380;
    const char* cat_name = app.cat_sel < app.ncats ? app.cats[app.cat_sel].name : "All Games";
    char heading[160];
    if (app.search[0]) snprintf(heading, sizeof heading, "Search: %s", app.search);
    else snprintf(heading, sizeof heading, "%s", cat_name);
    ui_text_clip(F_H1, mx, 120, 1120, heading, C_TEXT);
    char num[32], sub[160];
    fmt_int_commas(app.total, num, sizeof num);
    if (app.search[0]) {
        snprintf(sub, sizeof sub, "%s result%s for \"%s\"", num, app.total == 1 ? "" : "s", app.search);
    } else if (app.n > 0 && app.n < app.total) {
        char loaded[32];
        fmt_int_commas(app.n, loaded, sizeof loaded);
        snprintf(sub, sizeof sub, "%s games  ·  %s loaded so far", num, loaded);
    } else {
        snprintf(sub, sizeof sub, "%s games", num);
    }
    ui_text_clip(F_SM, mx + 2, 184, 1120, sub, C_TEXT3);

    /* sort pill (Triangle cycles) */
    const char* sort_lbl = app.sort_idx == 1 ? "Z → A" : app.sort_idx == 2 ? "NEWEST" : "A → Z";
    int pw = 238, ph = 52, px = 1820 - pw, py = 132;
    ui_round_rect(px, py, pw, ph, 26, C_FIELD);
    ui_round_rect_outline(px, py, pw, ph, 26, 1, 0x22FFFFFFu);
    ui_text(F_SM, px + 24, py + (ph - ui_text_h(F_SM)) / 2 - 1, "Sort", C_TEXT3);
    ui_text(F_MED, px + 84, py + (ph - ui_text_h(F_MED)) / 2 - 1, sort_lbl, C_TEXT);
    {
        float cx2 = (float)(px + pw - 30), cy2 = (float)(py + ph / 2);
        ui_line(cx2 - 6.0f, cy2 - 3.0f, cx2, cy2 + 3.0f, 2.0f, C_TEXT2);
        ui_line(cx2, cy2 + 3.0f, cx2 + 6.0f, cy2 - 3.0f, 2.0f, C_TEXT2);
    }
    /* search pill (L3 opens the on-screen keyboard) */
    {
        int qw = 320, qx = px - qw - 14;
        ui_round_rect(qx, py, qw, ph, 26, C_FIELD);
        ui_round_rect_outline(qx, py, qw, ph, 26, 1, 0x22FFFFFFu);
        ui_ring((float)(qx + 27), (float)(py + ph / 2 - 1), 7.0f, 2.0f, C_TEXT3);
        ui_line((float)(qx + 32), (float)(py + ph / 2 + 4), (float)(qx + 38), (float)(py + ph / 2 + 10), 2.0f, C_TEXT3);
        if (app.search[0]) ui_text_clip(F_MED, qx + 52, py + (ph - ui_text_h(F_MED)) / 2 - 1, qw - 72, app.search, C_TEXT);
        else ui_text(F_SM, qx + 52, py + (ph - ui_text_h(F_SM)) / 2 - 1, "Press L3 to search", C_TEXT3);
    }
    if (app.cat_pending && app.n > 0)
        ui_text_right(F_SMALL, 1820, 192, "Loading more…", C_TEXT3);

    hint_t hints[8];
    int nh = 0;

    if (app.n == 0) {
        if (app.cat_err[0]) {
            ui_text_center(F_TITLE, 960, 470, "Could not load the catalogue", C_TEXT);
            ui_text_center(F_SM, 960, 520, app.cat_err, C_TEXT3);
        } else if (app.search[0] && app.gen_loaded == app.gen && !app.cat_pending) {
            ui_text_center(F_H1, 1110, 460, "No games match your search", C_TEXT);
            ui_text_center(F_SM, 1110, 528, "Press L3 to change or clear the search.", C_TEXT3);
        } else if (app.catalog_count == 0 && app.crawling) {
            ui_text_center(F_H1, 1110, 430, "Building the console catalogue", C_TEXT);
            if (app.crawl_retrying) {
                ui_text_center(F_SM, 1110, 500,
                               app.crawl_err[0] ? "Connection problem - retrying automatically" : "Retrying...",
                               C_TEXT2);
                if (app.crawl_err[0])
                    ui_text_center(F_SMALL, 1110, 536, app.crawl_err, C_AMBER);
                draw_progress_indeterminate(810, 590, 600, 10, C_WHITE);
                ui_text_center(F_SMALL, 1110, 640, "The store retries by itself - no need to restart the app.", C_TEXT3);
            } else if (app.crawl_pages > 0 && app.crawl_page < app.crawl_pages) {
                char line[128];
                snprintf(line, sizeof line, "page %d / %d", app.crawl_page, app.crawl_pages);
                ui_text_center(F_SM, 1110, 500, line, C_TEXT2);
                draw_progress_pill(810, 550, 600, 10, (double)app.crawl_page / app.crawl_pages, C_WHITE);
                if (app.crawl_err[0]) ui_text_center(F_SMALL, 1110, 584, app.crawl_err, C_AMBER);
                else ui_text_center(F_SMALL, 1110, 584, "Games and cover art are fetched directly on the console.", C_TEXT3);
            } else {
                ui_text_center(F_SM, 1110, 500, "starting the sources...", C_TEXT2);
                draw_progress_indeterminate(810, 550, 600, 10, C_WHITE);
                ui_text_center(F_SMALL, 1110, 584, "Games and cover art are fetched directly on the console.", C_TEXT3);
            }
        } else if (app.catalog_count == 0 && (app.verifying || app.verify_pending > 0)) {
            ui_text_center(F_H1, 1110, 430, "Checking game links on console", C_TEXT);
            char line[128];
            snprintf(line, sizeof line, "%d games still being checked", app.verify_pending);
            ui_text_center(F_SM, 1110, 500, line, C_TEXT2);
            draw_progress_pill(810, 550, 600, 10,
                               app.catalog_total > 0 ? (double)(app.catalog_total - app.verify_pending) / app.catalog_total : 0,
                               C_WHITE);
            ui_text_center(F_SMALL, 1110, 584, "Only games with an automatic console download are kept.", C_TEXT3);
        } else if (app.catalog_count == 0 && app.crawl_err[0]) {
            ui_text_center(F_H1, 1110, 430, "Catalogue could not refresh", C_TEXT);
            ui_text_center(F_SM, 1110, 500, app.crawl_err, C_TEXT3);
            ui_text_center(F_SMALL, 1110, 560, "The store retries automatically - check the console's internet connection.", C_TEXT3);
        } else if (app.gen_loaded == app.gen) {
            ui_text_center(F_H1, 1110, 460, "Nothing in this category yet", C_TEXT);
            ui_text_center(F_SM, 1110, 528, "Pick another category on the left.", C_TEXT3);
        } else {
            draw_skeleton_catalog();
        }
        hints[nh++] = (hint_t){BTN_CROSS, BTN_NONE, "Open game"};
        hints[nh++] = (hint_t){BTN_L1, BTN_R1, "Category"};
        hints[nh++] = (hint_t){BTN_TRIANGLE, BTN_NONE, "Sort"};
        hints[nh++] = (hint_t){BTN_L3, BTN_NONE, "Search"};
        hints[nh++] = (hint_t){BTN_OPTIONS, BTN_NONE, "Library"};
        hints[nh++] = (hint_t){BTN_SQUARE, BTN_NONE, "Downloads"};
        draw_hints(hints, nh);
        return;
    }

    /* 6 x 2 cover grid */
    const int gap_x = 20;
    const int card_w = (mw - gap_x * (COLS - 1)) / COLS;
    const int cover_h = 300;
    const int caption_h = 56;
    const int row_step = cover_h + caption_h + 14;
    const int gy0 = 224;

    for (int r = 0; r < VIS_ROWS; r++) {
        for (int c = 0; c < COLS; c++) {
            int idx = (app.top_row + r) * COLS + c;
            if (idx >= app.n) break;
            cat_item_t* it = &app.items[idx];
            int x = mx + c * (card_w + gap_x);
            int y = gy0 + r * row_step;
            int sel = (idx == app.sel);
            /* the focused tile lifts out of the grid a few pixels with a soft
               drop shadow underneath, like it floats above its neighbours */
            int ex = sel ? 4 : 0;
            if (sel) {
                ui_round_rect(x - ex - 6, y - ex + 10, card_w + ex * 2 + 12, cover_h + ex * 2, 22, 0x36000000u);
                draw_focus_glow(x - ex, y - ex, card_w + ex * 2, cover_h + ex * 2, 14);
            }
            draw_cover_art(it->media, it->title, x - ex, y - ex, card_w + ex * 2, cover_h + ex * 2, sel);
            if (sel) draw_focus_ring(x - ex, y - ex, card_w + ex * 2, cover_h + ex * 2, 14);
            draw_format_badge(x - ex + 10, y - ex + 10, it->fmt[0] ? it->fmt : "NSP", 0);

            int ty = y + cover_h + 11;
            ui_text_clip(F_SM, x, ty, card_w, it->title, sel ? C_TEXT : C_TEXT2);

            char line2[96] = {0};
            uint32_t l2col = C_TEXT3;
            if (app.job_id > 0 && app.job_wp == it->id && app.job_state[0] && !job_terminal(app.job_state)) {
                if (!strcmp(app.job_state, "browser"))
                    snprintf(line2, sizeof line2, "Resolving link…");
                else if (!strcmp(app.job_state, "downloading")) {
                    int pct = app.job_total > 0 ? (int)(100.0 * app.job_got / app.job_total) : 0;
                    char eta[32] = "";
                    fmt_eta(app.job_total - app.job_got, app.job_speed, eta, sizeof eta);
                    if (eta[0]) snprintf(line2, sizeof line2, "Downloading  %d%%  ·  %s", pct, eta);
                    else snprintf(line2, sizeof line2, "Downloading  %d%%", pct);
                } else if (!strcmp(app.job_state, "extracting"))
                    snprintf(line2, sizeof line2, "Unpacking…");
                else if (!strcmp(app.job_state, "paused"))
                    snprintf(line2, sizeof line2, "Paused");
                l2col = C_TEXT2;
            } else if (it->ready) {
                snprintf(line2, sizeof line2, "In Eglantine");
                l2col = C_GREEN;
            } else if (it->date[0]) {
                pretty_date(it->date, line2, sizeof line2);
            }
            if (line2[0]) {
                if (l2col == C_GREEN) {
                    ui_circle((float)(x + 4), (float)(ty + 36 + 9), 3.5f, C_GREEN);
                    ui_text(F_SMALL, x + 14, ty + 34, line2, l2col);
                } else {
                    ui_text(F_SMALL, x, ty + 34, line2, l2col);
                }
            }
        }
    }

    /* slim scroll rail on the right edge of the grid: position in the whole
       list (bright thumb) and how much of the catalogue is loaded (faint bar) */
    if (app.total > VIS_ROWS * COLS) {
        const int rx = 1842, rw = 4;
        const int ry = gy0, rh = cover_h + row_step;
        int rows_total = (app.total + COLS - 1) / COLS;
        if (rows_total < VIS_ROWS) rows_total = VIS_ROWS;
        ui_round_rect(rx, ry, rw, rh, rw / 2, 0x1CFFFFFFu);
        int loaded_h = (int)((double)rh * (double)app.n / (double)app.total);
        if (loaded_h > rh) loaded_h = rh;
        if (loaded_h > 6) ui_round_rect(rx, ry, rw, loaded_h, rw / 2, 0x33FFFFFFu);
        int thumb_h = (int)((double)rh * (double)VIS_ROWS / (double)rows_total);
        if (thumb_h < 34) thumb_h = 34;
        if (thumb_h > rh) thumb_h = rh;
        int max_top = rows_total - VIS_ROWS;
        if (max_top < 1) max_top = 1;
        int tr = app.top_row;
        if (tr < 0) tr = 0;
        if (tr > max_top) tr = max_top;
        int ty = ry + (int)((double)(rh - thumb_h) * (double)tr / (double)max_top);
        ui_round_rect(rx - 2, ty, rw + 4, thumb_h, (rw + 4) / 2, 0xE6FFFFFFu);
    }

    hints[nh++] = (hint_t){BTN_CROSS, BTN_NONE, "Open game"};
    hints[nh++] = (hint_t){BTN_DPAD, BTN_NONE, "Navigate"};
    hints[nh++] = (hint_t){BTN_L1, BTN_R1, "Category"};
    hints[nh++] = (hint_t){BTN_TRIANGLE, BTN_NONE, "Sort"};
    hints[nh++] = (hint_t){BTN_L3, BTN_NONE, "Search"};
    hints[nh++] = (hint_t){BTN_OPTIONS, BTN_NONE, "Library"};
    hints[nh++] = (hint_t){BTN_SQUARE, BTN_NONE, "Downloads"};
    draw_hints(hints, nh);
}

static void draw_search_overlay(void) {
    ui_rect(0, 0, 1920, 1080, 0xB8050506u);
    int px = 260, py = 170, pw = 1400, ph = 740;
    ui_round_rect_grad(px, py, pw, ph, 26, 0xFF1C1C20u, 0xFF101012u);
    ui_round_rect_outline(px, py, pw, ph, 26, 1, C_LINE);

    ui_text(F_TINY, px + 54, py + 32, "SEARCH GAMES", C_TEXT3);
    ui_text(F_TITLE, px + 54, py + 52, "Find a game", C_TEXT);

    const int fx = px + 54, fy = py + 102, fw = pw - 108, fh = 64;
    ui_round_rect(fx, fy, fw, fh, 18, C_FIELD_OPEN);
    ui_round_rect_outline(fx, fy, fw, fh, 18, 1, 0x30FFFFFFu);
    if (app.search_edit[0]) {
        ui_text_clip(F_TITLE, fx + 26, fy + (fh - ui_text_h(F_TITLE)) / 2 - 1, fw - 60, app.search_edit, C_TEXT);
    } else {
        ui_text(F_MED, fx + 26, fy + (fh - ui_text_h(F_MED)) / 2 - 1, "Type a game name below", C_MUTED);
    }
    if ((SDL_GetTicks() / 500) % 2 == 0 || !app.search_edit[0]) {
        int qw = app.search_edit[0] ? ui_text_w(F_TITLE, app.search_edit) : 0;
        int cx = fx + 26 + qw + 3;
        if (cx > fx + fw - 26) cx = fx + fw - 26;
        ui_rect(cx, fy + 14, 2, fh - 28, C_WHITE);
    }

    const int kw = 120, kh = 66, gx = 10, gy = 10;
    const int grid_w = 10 * kw + 9 * gx;
    const int kx0 = px + (pw - grid_w) / 2;
    const int ky0 = py + 196;
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 10; c++) {
            const char* k = KB_ROWS[r][c];
            int x = kx0 + c * (kw + gx);
            int y = ky0 + r * (kh + gy);
            int sel = (app.search_kr == r && app.search_kc == c);
            int is_del = !strcmp(k, "DEL");
            if (sel) ui_round_rect(x - 3, y - 3, kw + 6, kh + 6, 18, 0xFFFFFFFFu);
            ui_round_rect(x, y, kw, kh, 15, sel ? C_WHITE : (is_del ? 0x22FF7A1Au : C_FIELD));
            if (!sel) ui_round_rect_outline(x, y, kw, kh, 15, 1, 0x22FFFFFFu);
            uint32_t col = sel ? C_DARK : (is_del ? C_RED2 : C_TEXT);
            int tw = ui_text_w(F_MED, k);
            ui_text(F_MED, x + (kw - tw) / 2, y + (kh - ui_text_h(F_MED)) / 2 - 1, k, col);
        }
    }

    const int by = ky0 + 4 * (kh + gy) + 8;
    const int bw[3] = {600, 290, 380};
    int bx = kx0;
    for (int c = 0; c < 3; c++) {
        int sel = (app.search_kr == 4 && app.search_kc == c);
        if (sel) ui_round_rect(bx - 3, by - 3, bw[c] + 6, kh + 6, 18, 0xFFFFFFFFu);
        ui_round_rect(bx, by, bw[c], kh, 15, sel ? C_WHITE : (c == 2 ? 0x2B46D6B0u : C_FIELD));
        if (!sel) ui_round_rect_outline(bx, by, bw[c], kh, 15, 1, c == 2 ? 0x8046D6B0u : 0x22FFFFFFu);
        uint32_t col = sel ? C_DARK : (c == 2 ? C_GREEN : C_TEXT);
        int tw = ui_text_w(F_MED, KB_BOTTOM[c]);
        ui_text(F_MED, bx + (bw[c] - tw) / 2, by + (kh - ui_text_h(F_MED)) / 2 - 1, KB_BOTTOM[c], col);
        bx += bw[c] + gx;
    }

    hint_t hints[] = {
        {BTN_CROSS, BTN_NONE, "Select"},
        {BTN_SQUARE, BTN_NONE, "Delete"},
        {BTN_TRIANGLE, BTN_NONE, "Space"},
        {BTN_CIRCLE, BTN_NONE, "Close"},
    };
    draw_hints(hints, 4);
}

/* ------------------------------------------------------------------ detail screen */

static void draw_option_row(int x, int y, int w, int h, option_t* o, int sel) {
    if (sel) draw_focus_glow(x, y, w, h, 16);
    ui_round_rect(x, y, w, h, 16, sel ? C_FIELD_OPEN : C_FIELD);
    if (sel) draw_focus_ring(x, y, w, h, 16);

    const char* klabel = "GAME";
    uint32_t kcol = C_RED;
    if (!strcmp(o->kind, "update")) { klabel = "UPDATE"; kcol = C_AMBER; }
    else if (!strcmp(o->kind, "dlc")) { klabel = "DLC"; kcol = C_PURPLE; }

    int kw = ui_text_w(F_TINY, klabel) + 22;
    int kx = x + 22, ky = y + (h - 28) / 2;
    ui_round_rect(kx, ky, kw, 28, 8, (kcol & 0x00FFFFFFu) | 0x2B000000u);
    ui_round_rect_outline(kx, ky, kw, 28, 8, 1, (kcol & 0x00FFFFFFu) | 0x99000000u);
    ui_text(F_TINY, kx + (kw - ui_text_w(F_TINY, klabel)) / 2, ky + (28 - ui_text_h(F_TINY)) / 2 - 1, klabel, kcol);

    char host[64];
    const char* hs = o->host[0] ? o->host : "LINK";
    size_t hl = strlen(hs);
    if (hl >= sizeof host) hl = sizeof host - 1;
    for (size_t i = 0; i < hl; i++) host[i] = (char)toupper((unsigned char)hs[i]);
    host[hl] = 0;

    int hx = kx + kw + 18;
    ui_text(F_TITLE, hx, y + 10, host, C_TEXT);
    if (o->mirror) {
        int hw = ui_text_w(F_TITLE, host);
        const char* ml = "MIRROR";
        int mw = ui_text_w(F_TINY, ml) + 18;
        int mxp = hx + hw + 12;
        ui_round_rect_outline(mxp, y + 17, mw, 24, 7, 1, 0x33FFFFFFu);
        ui_text(F_TINY, mxp + (mw - ui_text_w(F_TINY, ml)) / 2, y + 17 + (24 - ui_text_h(F_TINY)) / 2 - 1, ml, C_TEXT3);
    }

    char sub[320];
    snprintf(sub, sizeof sub, "%s%s%s", o->label,
             (o->filename[0] && strcasecmp(o->label, o->filename)) ? "  ·  " : "",
             o->filename[0] && strcasecmp(o->label, o->filename) ? o->filename : "");
    int right_reserve = sel ? 200 : 24;
    int avail = (x + w - right_reserve) - hx;
    if (avail < 40) avail = 40;
    ui_text_clip(F_SMALL, hx, y + 47, avail, sub, C_TEXT3);

    if (sel) {
        const char* lbl = "Download";
        int pw = ui_text_w(F_MED, lbl) + 52;
        if (pw < 150) pw = 150;
        int ph = 44;
        int px = x + w - 22 - pw;
        int py = y + (h - ph) / 2;
        ui_round_rect(px, py, pw, ph, 22, C_WHITE);
        ui_text(F_MED, px + (pw - ui_text_w(F_MED, lbl)) / 2, py + (ph - ui_text_h(F_MED)) / 2 - 1, lbl, C_DARK);
    }
}

static void draw_job_panel(int x, int y, int w, int h) {
    const char* st = app.job_state;
    uint32_t accent = C_TEXT;
    if (!strcmp(st, "browser")) accent = C_BLUE;
    else if (!strcmp(st, "downloading")) accent = C_WHITE;
    else if (!strcmp(st, "extracting")) accent = C_AMBER;
    else if (!strcmp(st, "paused")) accent = C_AMBER;
    else if (!strcmp(st, "done")) accent = C_GREEN;
    else if (!strcmp(st, "failed")) accent = C_RED2;
    else if (!strcmp(st, "cancelled")) accent = C_MUTED;

    ui_round_rect_grad(x, y, w, h, 20, 0xFF1C1C20u, 0xFF111113u);
    ui_round_rect_outline(x, y, w, h, 20, 1, C_LINE);
    ui_round_rect(x + 18, y + 20, 5, h - 40, 3, accent);

    int tx = x + 46, ty = y + 20;
    int innerw = w - 46 - 32;
    char line[512];

    if (!strcmp(st, "browser")) {
        ui_text(F_TITLE, tx, ty, "Resolving link", C_TEXT);
        ui_text_clip(F_SM, tx, ty + 44, innerw, app.job_msg[0] ? app.job_msg : "Resolving the download link automatically — no input needed.", C_TEXT2);
        ui_text_clip(F_SMALL, tx, ty + 82, innerw, "The signed download link is being fetched now; the download starts by itself.", C_TEXT3);
        if (app.dialog_failed)
            ui_text_clip(F_SMALL, tx, ty + 110, innerw, "The browser window could not open on this console.", C_RED2);
    } else if (!strcmp(st, "downloading")) {
        ui_text(F_TITLE, tx, ty, "Downloading on console", C_TEXT);
        int pct = app.job_total > 0 ? (int)(100.0 * app.job_got / app.job_total) : 0;
        char pb[32];
        snprintf(pb, sizeof pb, "%d%%", pct);
        ui_text_right(F_TITLE, x + w - 32, ty, pb, C_TEXT);
        draw_progress_pill(tx, y + 106, innerw, 12, app.job_total > 0 ? app.job_got / app.job_total : 0, C_WHITE);
        char a[32], b[32];
        fmt_bytes(app.job_got, a, sizeof a);
        fmt_bytes(app.job_total, b, sizeof b);
        if (app.job_speed > 0) {
            char sp[32], eta[32] = "";
            fmt_bytes(app.job_speed, sp, sizeof sp);
            fmt_eta(app.job_total - app.job_got, app.job_speed, eta, sizeof eta);
            snprintf(line, sizeof line, "%s  ·  %s / %s  ·  %s/s%s%s", app.job_saved[0] ? app.job_saved : "Downloading",
                     a, b, sp, eta[0] ? "  ·  " : "", eta);
        } else {
            snprintf(line, sizeof line, "%s  ·  %s / %s", app.job_saved[0] ? app.job_saved : "Downloading", a, b);
        }
        ui_text_clip(F_SMALL, tx, y + 132, innerw, line, C_TEXT3);
    } else if (!strcmp(st, "extracting")) {
        ui_text(F_TITLE, tx, ty, "Unpacking archive", C_TEXT);
        double got = app.job_got, total = app.job_total;
        if (total > 0 && got >= total) got = total * 0.98;
        int pct = total > 0 ? (int)(100.0 * got / total) : 0;
        char pb[32];
        snprintf(pb, sizeof pb, "%d%%", pct);
        ui_text_right(F_TITLE, x + w - 32, ty, pb, C_TEXT);
        draw_progress_pill(tx, y + 106, innerw, 12, total > 0 ? got / total : 0, C_AMBER);
        char a[32], b[32];
        fmt_bytes(app.job_got, a, sizeof a);
        fmt_bytes(app.job_total, b, sizeof b);
        char eta[32] = "";
        fmt_eta(app.job_total - app.job_got, app.job_speed, eta, sizeof eta);
        snprintf(line, sizeof line, "%s  ·  %s / %s%s%s", app.job_saved[0] ? app.job_saved : "Unpacking", a, b,
                 eta[0] ? "  ·  " : "", eta);
        ui_text_clip(F_SMALL, tx, y + 132, innerw, line, C_TEXT3);
    } else if (!strcmp(st, "paused")) {
        ui_text(F_TITLE, tx, ty, "Paused", C_AMBER);
        int pct = app.job_total > 0 ? (int)(100.0 * app.job_got / app.job_total) : 0;
        char pb[32];
        snprintf(pb, sizeof pb, "%d%%", pct);
        ui_text_right(F_TITLE, x + w - 32, ty, pb, C_AMBER);
        draw_progress_pill(tx, y + 106, innerw, 12, app.job_total > 0 ? app.job_got / app.job_total : 0, C_AMBER);
        char a[32], b[32];
        fmt_bytes(app.job_got, a, sizeof a);
        fmt_bytes(app.job_total, b, sizeof b);
        snprintf(line, sizeof line, "%s  ·  %s / %s  ·  Cross to resume  ·  Circle to cancel",
                 app.job_saved[0] ? app.job_saved : "Download", a, b);
        ui_text_clip(F_SMALL, tx, y + 132, innerw, line, C_TEXT3);
    } else if (!strcmp(st, "done")) {
        ui_text(F_TITLE, tx, ty, "In Eglantine", C_GREEN);
        ui_text(F_SM, tx, ty + 44, "Reopen EglantinePS5 and open its Library.", C_TEXT2);
        if (app.job_saved[0]) ui_text_clip(F_SMALL, tx, ty + 86, innerw, app.job_saved, C_TEXT3);
        ui_text_clip(F_SMALL, tx, ty + 116, innerw, app.job_msg, C_TEXT3);
    } else if (!strcmp(st, "failed")) {
        ui_text(F_TITLE, tx, ty, "Download failed", C_RED2);
        ui_text_wrap(F_SM, tx, ty + 44, innerw, 2, app.job_err[0] ? app.job_err : app.job_msg, C_TEXT2);
        ui_text(F_SMALL, tx, ty + 126, "Press Cross on a download option to try again.", C_AMBER);
    } else if (!strcmp(st, "cancelled")) {
        ui_text(F_TITLE, tx, ty, "Cancelled", C_TEXT2);
        ui_text(F_SM, tx, ty + 44, "Press Cross on a download option to start again.", C_TEXT3);
    } else {
        ui_text(F_SM, tx, ty + 16, app.job_msg[0] ? app.job_msg : "Starting…", C_TEXT3);
    }
}

static int draw_chip(int x, int y, const char* text, uint32_t fg) {
    int tw = ui_text_w(F_SMALL, text);
    int w = tw + 30, h = 34;
    ui_round_rect(x, y, w, h, 17, 0x16FFFFFFu);
    ui_round_rect_outline(x, y, w, h, 17, 1, 0x24FFFFFFu);
    ui_text(F_SMALL, x + 15, y + (h - ui_text_h(F_SMALL)) / 2 - 1, text, fg);
    return w;
}

/* Destination window, used before a download and for the general default. */
static void draw_drives(void) {
    if (app.drv_open == 3 && app.ndrives == 0 && !app.drv_err[0]) return; /* still checking */
    const int have = app.have_n > 0 && app.drv_open != 2;
    const int rows = app.ndrives > 0 ? app.ndrives : 1;
    const int vis = rows > 6 ? 6 : rows;
    const int rh = 84, gap = 10;
    const int pw = 1100, ph = 250 + vis * (rh + gap) + (have ? 76 : 0);
    const int px = (1920 - pw) / 2, py = (1000 - ph) / 2;
    const int ix = px + 48, iw = pw - 96;
    ui_rect(0, 0, 1920, 1080, 0xCC050506u);
    ui_round_rect_grad(px, py, pw, ph, 28, 0xFF1E1E23u, 0xFF0F0F12u);
    ui_round_rect_outline(px, py, pw, ph, 28, 1, 0x38FFFFFFu);
    ui_text(F_TINY, ix, py + 34, app.drv_open == 2 ? "SETTINGS" : "DOWNLOAD", C_RED2);
    ui_text(F_H1, ix, py + 56, app.drv_open == 2 ? "Default download drive" : app.drv_open == 3 ? "Download again?" : "Where to download?", C_TEXT);

    int def_here = 0;
    for (int i = 0; i < app.ndrives; i++)
        if (!strcmp(app.drives[i].key, app.drv_def)) def_here = 1;
    const int y0 = py + 136 + (have ? 76 : 0);
    if (have) {
        ui_text_clip(F_SM, ix, py + 130, iw, app.have, C_AMBER);
        ui_text_clip(F_SM, ix, py + 162, iw,
                     app.have_replace ? "Replace deletes the old file as soon as the download starts, to use its space."
                                      : "Its title ID cannot be confirmed, so it will not be deleted.",
                     C_TEXT2);
    }
    if (app.ndrives == 0) {
        ui_text_clip(F_MED, ix, y0 + 24, iw, app.drv_err[0] ? app.drv_err : "Looking for drives...",
                     app.drv_err[0] ? C_RED2 : C_TEXT2);
    }
    int first = app.drv_sel >= vis ? app.drv_sel - vis + 1 : 0;
    for (int r = 0; r < vis && first + r < app.ndrives; r++) {
        drive_item_t* d = &app.drives[first + r];
        int sel = first + r == app.drv_sel, y = y0 + r * (rh + gap);
        if (sel) draw_focus_glow(ix, y, iw, rh, 16);
        ui_round_rect_grad(ix, y, iw, rh, 16, sel ? 0xFF23232Au : 0xFF1B1B20u, 0xFF111113u);
        ui_round_rect_outline(ix, y, iw, rh, 16, sel ? 2 : 1, sel ? 0xFFFFFFFFu : C_LINE);
        char name[64], fb[32] = "", sp[48] = "";
        snprintf(name, sizeof name, "%s%s", d->label, !strcmp(d->key, app.drv_def) ? "  (default)" : "");
        ui_text(F_MED, ix + 24, y + 12, name, C_TEXT);
        ui_text_clip(F_SMALL, ix + 24, y + 48, iw - 300, d->path, C_TEXT3);
        if (d->free_b >= 0) {
            fmt_bytes(d->free_b, fb, sizeof fb);
            snprintf(sp, sizeof sp, "%s free", fb);
            ui_text_right(F_MED, ix + iw - 24, y + (rh - ui_text_h(F_MED)) / 2 - 1, sp, C_TEXT2);
        }
    }

    const char* note = "Updates and DLC always go to console storage: EglantinePS5 reads them only there.";
    uint32_t nc = C_TEXT3;
    char miss[160];
    if (app.ndrives > 0 && app.drv_err[0]) {
        note = app.drv_err;
        nc = C_RED2;
    } else if (app.ndrives > 0 && !strncmp(app.drives[app.drv_sel].key, "ext", 3)) {
        note = "EglantinePS5 shows these games only if its Game files folder is on this drive.";
        nc = C_AMBER;
    } else if (app.ndrives > 0 && !def_here && app.drv_open != 3) {
        snprintf(miss, sizeof miss, "Your default, %s, is not connected. Choose another drive.", app.drv_def_label);
        note = miss;
        nc = C_AMBER;
    }
    ui_text_wrap(F_SM, ix, py + ph - 96, iw, 2, note, nc);

    hint_t hints[4];
    int nh = 0;
    if (app.ndrives > 0)
        hints[nh++] = (hint_t){BTN_CROSS, BTN_NONE, app.drv_open == 2 ? "Use this drive" : !have ? "Download here"
                                                    : app.have_replace ? "Download and replace" : "Download anyway"};
    if (app.ndrives > 0 && have && app.have_replace) hints[nh++] = (hint_t){BTN_SQUARE, BTN_NONE, "Keep both"};
    else if (app.drv_err[0])
        hints[nh++] = (hint_t){BTN_CROSS, BTN_NONE, "Try again"};
    if (app.ndrives > 1) hints[nh++] = (hint_t){BTN_DPAD, BTN_NONE, "Choose drive"};
    hints[nh++] = (hint_t){BTN_CIRCLE, BTN_NONE, "Back"};
    draw_hints(hints, nh);
}

static void draw_detail(void) {
    detail_t* d = &app.d;
    draw_background();
    draw_ambient_cover(d->media, 0x6E, 0xB4050506u, 0xE0050506u);
    draw_topbar();

    /* left cover panel with a soft drop shadow and glass rim */
    const int cx = 100, cy = 146, cw = 400, ch = 600;
    ui_round_rect(cx - 8, cy + 4, cw + 16, ch + 18, 26, 0x30000000u);
    ui_round_rect_outline(cx - 10, cy - 10, cw + 20, ch + 20, 20, 8, 0x08FFFFFFu);
    draw_cover_art(d->media, d->title, cx, cy, cw, ch, 0);
    draw_format_badge(cx + 12, cy + 12, d->formats[0] ? d->formats : "NSP", 0);
    if (d->installed) {
        const char* lbl = "IN EGLANTINE";
        int pw = ui_text_w(F_SMALL, lbl) + 50;
        int px = cx, py = cy + ch + 22;
        ui_round_rect(px, py, pw, 38, 19, 0x1F46D6B0u);
        ui_round_rect_outline(px, py, pw, 38, 19, 1, 0x6646D6B0u);
        ui_circle((float)(px + 20), (float)(py + 19), 4.0f, C_GREEN);
        ui_text(F_SMALL, px + 32, py + (38 - ui_text_h(F_SMALL)) / 2 - 1, lbl, C_GREEN);
    }

    /* right column */
    const int x = 560, w = 1260;
    ui_round_rect(x - 18, 145, 4, 15, 2, C_RED);
    ui_text(F_TINY, x, 142, "GAME DETAILS", C_TEXT3);
    int ty = 164;
    int th = ui_text_wrap(F_H1, x, ty, w, 2, d->title, C_TEXT);
    int my = ty + th + 8;

    /* meta chips: date · format · source */
    {
        char pd[32];
        pretty_date(d->date, pd, sizeof pd);
        int px = x, py = my - 2;
        if (pd[0]) px += draw_chip(px, py, pd, C_TEXT2) + 10;
        px += draw_chip(px, py, d->formats[0] ? d->formats : "NSP", C_TEXT2) + 10;
        draw_chip(px, py, d->source[0] ? d->source : "romslab.com", C_TEXT2);
    }

    int div_y = my + 40;
    ui_rect(x, div_y, w, 1, C_LINE2);
    int oy = div_y + 22;
    ui_text(F_TINY, x, oy, "DOWNLOAD OPTIONS", C_TEXT3);
    {
        char obuf[64];
        snprintf(obuf, sizeof obuf, "%d source%s", d->nopts, d->nopts == 1 ? "" : "s");
        ui_text_right(F_SMALL, x + w, oy + 1, obuf, C_TEXT3);
    }
    int list_y = oy + 34;

    if (d->nopts == 0) {
        int ph = 86;
        ui_round_rect(x, list_y, w, ph, 16, C_FIELD);
        int loading = (app.detail_pending == d->id || app.detail_need == d->id);
        const char* msg = loading ? "Loading the download links…"
                          : d->err[0] ? d->err
                                      : "No console-downloadable links on this game's page.";
        uint32_t mc = (d->err[0] && !loading) ? C_AMBER : C_TEXT2;
        ui_text(F_SM, x + 28, list_y + (ph - ui_text_h(F_SM)) / 2 - 1, msg, mc);
        if (loading) {
            /* spinner dots while waiting */
            double t = now_sec();
            for (int i = 0; i < 3; i++) {
                int a = 70 + (int)(185.0 * (0.5 + 0.5 * sin(t * 6.0 - (double)i * 0.8)));
                ui_circle((float)(x + w - 52 + i * 12), (float)(list_y + ph / 2), 3.2f,
                          ((uint32_t)a << 24) | 0xFFFFFFu);
            }
        }
    } else {
        const int max_show = 5;
        const int row_h = 74, row_gap = 10;
        int first = 0;
        if (app.opt_sel >= max_show) first = app.opt_sel - max_show + 1;
        for (int r = 0; r < max_show && first + r < d->nopts; r++) {
            draw_option_row(x, list_y + r * (row_h + row_gap), w, row_h, &d->opts[first + r],
                            first + r == app.opt_sel);
        }
    }

    if (app.job_state[0]) draw_job_panel(x, 808, w, 174);

    if (app.dialog_active) return;
    if (app.drv_open) {
        draw_drives();
        return;
    }

    hint_t hints[6];
    int nh = 0;
    int active_job = job_active_now();
    if (active_job) {
        if (!strcmp(app.job_state, "paused"))
            hints[nh++] = (hint_t){BTN_CROSS, BTN_NONE, "Resume"};
        hints[nh++] = (hint_t){BTN_CIRCLE, BTN_NONE, "Cancel job"};
        hints[nh++] = (hint_t){BTN_OPTIONS, BTN_NONE, "Library"};
        hints[nh++] = (hint_t){BTN_SQUARE, BTN_NONE, "Downloads"};
    } else {
        int loading_opts = (app.detail_pending == d->id || app.detail_need == d->id);
        const char* cross_lbl = (app.start_dl_queued || app.job_post_pending)
                                    ? "Starting…"
                                    : (d->nopts == 0 && !loading_opts ? "Retry" : "Download");
        hints[nh++] = (hint_t){BTN_CROSS, BTN_NONE, cross_lbl};
        if (d->nopts > 0) hints[nh++] = (hint_t){BTN_DPAD, BTN_NONE, "Choose link"};
        hints[nh++] = (hint_t){BTN_CIRCLE, BTN_NONE, "Back"};
        hints[nh++] = (hint_t){BTN_OPTIONS, BTN_NONE, "Library"};
        hints[nh++] = (hint_t){BTN_SQUARE, BTN_NONE, "Downloads"};
    }
    draw_hints(hints, nh);
}

/* ------------------------------------------------------------------ library screen */

static int scan_dir(const char* dir, egl_entry_t* out, int max) {
    int n = 0;
    DIR* d = opendir(dir);
    if (!d) return 0;
    struct dirent* e;
    while ((e = readdir(d)) && n < max) {
        if (e->d_name[0] == '.') continue;
        char path[600];
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        snprintf(out[n].name, sizeof out[n].name, "%s", e->d_name);
        out[n].size = (long long)st.st_size;
        n++;
    }
    closedir(d);
    for (int i = 1; i < n; i++) {
        egl_entry_t key = out[i];
        int k = i - 1;
        while (k >= 0 && strcasecmp(out[k].name, key.name) > 0) { out[k + 1] = out[k]; k--; }
        out[k + 1] = key;
    }
    return n;
}

static void rescan_egl(void) {
    g_egl_roms_n = scan_dir(EGL_ROMS, g_egl_roms, 120);
    g_egl_upd_n = scan_dir(EGL_UPD, g_egl_upd, 120);
}

static void open_library(void) {
    app.screen = SCR_LIBRARY;
    app.lib_confirm = 0;
    if (!app.online) rescan_egl(); /* the service also lists the other drives */
    if (app.lib_sec == 2) app.kf_check_pending = 1;
    app.lib_last_poll = 0; /* force a fresh /api/library request */
}

static int draw_lib_segment(int x, int y, int h, const char* label, int count, int active) {
    char cnt[24];
    snprintf(cnt, sizeof cnt, "%d", count);
    int tw = ui_text_w(F_MED, label);
    int cw = ui_text_w(F_TINY, cnt) + 20;
    int w = 26 + tw + 12 + cw + 24;
    if (active) {
        ui_round_rect(x - 4, y - 4, w + 8, h + 8, (h + 8) / 2, 0x1FFFFFFFu);
        ui_round_rect(x, y, w, h, h / 2, C_WHITE);
    } else {
        ui_round_rect(x, y, w, h, h / 2, C_FIELD);
        ui_round_rect_outline(x, y, w, h, h / 2, 1, 0x26FFFFFFu);
    }
    ui_text(F_MED, x + 26, y + (h - ui_text_h(F_MED)) / 2 - 1, label, active ? C_DARK : C_TEXT2);
    int px = x + 26 + tw + 12;
    int py = y + (h - 24) / 2;
    ui_round_rect(px, py, cw, 24, 12, active ? C_DARK : 0x26FFFFFFu);
    ui_text_center(F_TINY, px + cw / 2, py + (24 - ui_text_h(F_TINY)) / 2 - 1, cnt, active ? C_WHITE : C_TEXT2);
    return w;
}

/* Delete confirmation for the Library tab: Cross deletes, Circle keeps it. */
static void draw_library_confirm(void) {
    ui_rect(0, 0, 1920, 1080, 0xCC050506u);
    const int pw = 1000, ph = 430;
    const int px = (1920 - pw) / 2, py = 300;
    ui_round_rect_grad(px, py, pw, ph, 28, 0xFF1E1E23u, 0xFF0F0F12u);
    ui_round_rect_outline(px, py, pw, ph, 28, 1, 0x38FFFFFFu);
    const int ix = px + 56, iw = pw - 112;
    int deleting = app.lib_confirm == 2;
    ui_text(F_TINY, ix, py + 38, "LIBRARY  ·  DELETE FILE", C_RED2);
    ui_text(F_H1, ix, py + 60, deleting ? "Deleting…" : "Delete this file?", C_TEXT);

    ui_round_rect(ix, py + 146, iw, 88, 16, 0x14FFFFFFu);
    ui_round_rect_outline(ix, py + 146, iw, 88, 16, 1, 0x22FFFFFFu);
    ui_text_clip(F_MED, ix + 24, py + 146 + (88 - ui_text_h(F_MED)) / 2 - 1, iw - 48, app.lib_del_label, C_TEXT);

    char sub[300];
    snprintf(sub, sizeof sub, "It will be removed from %s%s. EglantinePS5 will no longer see it and this cannot be undone.",
             app.lib_del_drive[0] ? app.lib_del_drive : "/data/eglantineps5/", app.lib_del_drive[0] ? "" : app.lib_del_dir);
    ui_text_wrap(F_SM, ix, py + 252, iw, 2, sub, C_TEXT3);

    if (!deleting) {
        const char* lbl = "Delete file";
        int bw = ui_text_w(F_MED, lbl) + 76;
        if (bw < 280) bw = 280;
        const int bh = 56;
        int bx = px + pw - 56 - bw, by = py + ph - 92;
        ui_round_rect(bx, by, bw, bh, 28, C_WHITE);
        draw_glyph(BTN_CROSS, (float)(bx + 20), (float)(by + bh / 2), 30.0f);
        ui_text(F_MED, bx + 58, by + (bh - ui_text_h(F_MED)) / 2 - 1, lbl, C_DARK);
    } else {
        double t = now_sec();
        for (int i = 0; i < 3; i++) {
            int a = 70 + (int)(185.0 * (0.5 + 0.5 * sin(t * 6.0 - (double)i * 0.8)));
            ui_circle((float)(px + pw - 84 + i * 14), (float)(py + ph - 64), 4.0f,
                      ((uint32_t)a << 24) | 0xFFFFFFu);
        }
    }

    hint_t hints[2];
    int nh = 0;
    if (!deleting) {
        hints[nh++] = (hint_t){BTN_CROSS, BTN_NONE, "Delete file"};
        hints[nh++] = (hint_t){BTN_CIRCLE, BTN_NONE, "Keep it"};
    } else {
        hints[nh++] = (hint_t){BTN_DPAD, BTN_NONE, "Please wait"};
    }
    draw_hints(hints, nh);
}

/* Title id in a file name. Returns the id shared by a game, its update and its
   DLC (0 = none); kind: 0 game, 1 update, 2 DLC. */
static unsigned long long egl_title(const egl_entry_t* e, int* kind) {
    unsigned long long id = e->id ? e->id : name_title_id(e->name);
    *kind = !(id & 0xFFF) ? 0 : (id & 0xFFF) == 0x800 ? 1 : 2;
    return id & ~0x1FFFULL;
}

/* Version in a "[v393216]" or "[393216]" tag, -1 when the name has none. */
static long egl_version(const char* name) {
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

/* What the library has for a row: a game's update and DLC; for an update/DLC,
   whether its game is missing or a newer update is there too. Empty when the
   file name has no title id. */
static uint32_t egl_extras(const egl_entry_t* e, int is_upd, char* out, size_t cap) {
    int own, kind, upd = 0, dlc = 0, has_game = 0;
    long ver = -1;
    out[0] = 0;
    unsigned long long id = egl_title(e, &own);
    if (!id) return C_TEXT3;
    for (int i = 0; i < g_egl_upd_n; i++) {
        if (egl_title(&g_egl_upd[i], &kind) != id) continue;
        if (kind == 2) { dlc++; continue; }
        long v = egl_version(g_egl_upd[i].name);
        if (v > ver) ver = v;
        upd++;
    }
    if (is_upd) {
        for (int i = 0; i < g_egl_roms_n; i++)
            if (egl_title(&g_egl_roms[i], &kind) == id) has_game = 1;
        long mine = egl_version(e->name);
        if (!has_game) snprintf(out, cap, "Game not found");
        else if (own == 1 && mine >= 0 && mine < ver) snprintf(out, cap, "Older update");
        return C_AMBER;
    }
    char u[32] = "";
    if (upd > 1) snprintf(u, sizeof u, "%d updates", upd);
    else if (upd && ver >= 0) snprintf(u, sizeof u, "Update v%ld", ver);
    else if (upd) snprintf(u, sizeof u, "Update");
    if (dlc) snprintf(out, cap, "%s%s%d DLC", u, upd ? " + " : "", dlc);
    else snprintf(out, cap, "%s", u);
    return upd > 1 ? C_AMBER : C_GREEN;
}

static void draw_kf_confirm(void);

static void draw_library(void) {
    draw_background();
    draw_topbar();
    ui_round_rect(82, 144, 4, 30, 2, C_RED);
    ui_text(F_H1, 100, 126, "Library", C_TEXT);
    ui_text(F_SM, 102, 188, "Games from every connected drive. Updates & DLC: /data/eglantineps5/updates", C_TEXT3);
    if (app.upd_apply_sent) {
        char up[220];
        snprintf(up, sizeof up, "Auto-update  ·  installing %s  ·  the app will restart",
                 app.upd_version[0] ? app.upd_version : "update");
        ui_text(F_SM, 102, 214, up, C_GREEN);
    } else if (!strcmp(app.upd_state, "ready") || !strcmp(app.upd_state, "downloading") ||
               !strcmp(app.upd_state, "extracting") || !strcmp(app.upd_state, "checking") ||
               !strcmp(app.upd_state, "available")) {
        char up[220];
        if (app.upd_version[0])
            snprintf(up, sizeof up, "Auto-update  ·  %s  ·  %s",
                     app.upd_msg[0] ? app.upd_msg : app.upd_state, app.upd_version);
        else
            snprintf(up, sizeof up, "Auto-update  ·  %s", app.upd_msg[0] ? app.upd_msg : app.upd_state);
        ui_text(F_SM, 102, 214, up, C_AMBER);
    } else {
        char st[220];
        snprintf(st, sizeof st, "Keys: %s / %s  ·  Firmware: %s",
                 app.keys_prod ? "prod.keys" : "no prod.keys",
                 app.keys_title ? "title.keys" : "no title.keys",
                 app.fw_installed ? (app.fw_ver[0] ? app.fw_ver : "installed") : "missing");
        ui_text(F_SM, 102, 214, st, (app.keys_prod && app.fw_installed) ? C_GREEN : C_TEXT3);
    }

    if (app.free_known && app.free_bytes > 0) {
        char tmp[32], fb[64];
        fmt_bytes(app.free_bytes, tmp, sizeof tmp);
        snprintf(fb, sizeof fb, "%s free", tmp);
        int w = ui_text_w(F_SM, fb) + 62;
        int x = 1820 - w, y = 134;
        ui_round_rect(x, y, w, 52, 26, C_FIELD);
        ui_round_rect_outline(x, y, w, 52, 26, 1, 0x22FFFFFFu);
        ui_circle((float)(x + 25), (float)(y + 26), 4.0f, C_GREEN);
        ui_text(F_SM, x + 40, y + (52 - ui_text_h(F_SM)) / 2 - 1, fb, C_TEXT);
        if (app.total_bytes > 0) {
            double used = (app.total_bytes - app.free_bytes) / app.total_bytes;
            if (used < 0) used = 0;
            if (used > 1) used = 1;
            int bw = w - 16;
            uint32_t ucol = used > 0.90 ? C_RED2 : used > 0.75 ? C_AMBER : C_GREEN;
            ui_round_rect(x + 8, y + 62, bw, 8, 4, 0x24FFFFFFu);
            int fw = (int)((double)bw * used + 0.5);
            if (fw > 0) ui_round_rect(x + 8, y + 62, fw, 8, 4, ucol);
            char ub[64];
            snprintf(ub, sizeof ub, "%.0f%% of storage used", used * 100.0);
            ui_text_right(F_TINY, 1820, y + 76, ub, C_TEXT3);
        }
    }

    /* section tabs: Games | Updates & DLC | Keys & Firmware (L1/R1 or left/right) */
    int sec = app.lib_sec;
    if (sec < 0) sec = 0;
    if (sec > 2) sec = 2;
    egl_entry_t* list = sec == 1 ? g_egl_upd : g_egl_roms;
    int n = sec == 2 ? 2 : (sec == 1 ? g_egl_upd_n : g_egl_roms_n);
    int missing_kf = ((!app.keys_prod || !app.keys_title || app.keys_upd) ? 1 : 0) +
                     ((!app.fw_installed || app.fw_upd) ? 1 : 0);

    const int sy = 258, sh = 50;
    int sx = 100;
    sx += draw_lib_segment(sx, sy, sh, "Games", g_egl_roms_n, sec == 0) + 14;
    sx += draw_lib_segment(sx, sy, sh, "Updates & DLC", g_egl_upd_n, sec == 1) + 14;
    draw_lib_segment(sx, sy, sh, "Keys & Firmware", missing_kf, sec == 2);

    /* right side of the tab row: latest note (5 s) or the section total */
    int trow = sy + (sh - ui_text_h(F_SM)) / 2 - 1;
    if (app.lib_note[0] && (unsigned int)(SDL_GetTicks() - app.lib_note_ms) < 5000u) {
        ui_text_right_clip(F_SM, 1820, trow, 760, app.lib_note, app.lib_note_err ? C_RED2 : C_GREEN);
    } else if (sec < 2) {
        double total = 0;
        for (int i = 0; i < n; i++) total += (double)list[i].size;
        char tb[32];
        fmt_bytes(total, tb, sizeof tb);
        char line[96];
        snprintf(line, sizeof line, "%d file%s  ·  %s", n, n == 1 ? "" : "s", tb);
        ui_text_right(F_SM, 1820, trow, line, C_TEXT3);
    } else {
        int sel2 = app.lib_sel[2] == 1 ? 1 : 0;
        const char* rt = "Press Cross to download";
        if (app.kf_checking) rt = "Checking for updates...";
        else if (!app.keys_cfg && !app.fw_cfg) rt = "/data/switchstore/keys.conf";
        else if (sel2 == 0 ? app.keys_upd : app.fw_upd) rt = "Update available  ·  Cross to update";
        else if (sel2 == 0 ? (app.keys_prod && app.keys_title && app.keys_utd)
                           : (app.fw_installed && app.fw_utd)) rt = "Up to date  ·  Cross for options";
        ui_text_right(F_SM, 1820, trow, rt, app.kf_checking ? C_AMBER : C_TEXT3);
    }

    /* list panel */
    const int px = 100, py = 320, pw = 1720, ph = 648;
    ui_round_rect_grad(px, py, pw, ph, 20, 0xFF1A1A1Eu, 0xFF101012u);
    ui_round_rect_outline(px, py, pw, ph, 20, 1, C_LINE);

    if (sec == 2) {
        int sel = app.lib_sel[2];
        if (sel < 0) sel = 0;
        if (sel > 1) sel = 1;
        app.lib_sel[2] = sel;
        const int rx = 116, rw = 1688, rh = 118, gap = 14, y0 = py + 24;
        for (int r = 0; r < 2; r++) {
            int is_sel = (r == sel);
            int y = y0 + r * (rh + gap);
            if (is_sel) draw_focus_glow(rx, y, rw, rh, 16);
            ui_round_rect_grad(rx, y, rw, rh, 16, is_sel ? 0xFF23232Au : 0xFF1B1B20u, 0xFF111113u);
            ui_round_rect_outline(rx, y, rw, rh, 16, is_sel ? 2 : 1, is_sel ? 0xFFFFFFFFu : C_LINE);
            uint32_t acc = r == 0 ? ((app.keys_prod && app.keys_title && !app.keys_upd) ? C_GREEN : C_AMBER)
                                  : ((app.fw_installed && !app.fw_upd) ? C_GREEN : C_AMBER);
            ui_round_rect(rx + 18, y + 20, 5, rh - 40, 2, acc);
            const char* title = r == 0 ? "Download Keys (prod.keys & title.keys)" : "Download Firmware";
            ui_text(F_TITLE, rx + 42, y + 22, title, C_TEXT);
            char detail[320], badge[64];
            uint32_t bcol = C_TEXT2;
            if (r == 0) {
                char status_extra[120] = "";
                if (app.keys_upd && app.keys_rver[0])
                    snprintf(status_extra, sizeof status_extra, "  ·  Update available: v%s", app.keys_rver);
                else if (app.keys_upd)
                    snprintf(status_extra, sizeof status_extra, "  ·  Update available");
                else if (app.keys_utd && !app.keys_msg[0])
                    snprintf(status_extra, sizeof status_extra, "  ·  Latest version installed");
                snprintf(detail, sizeof detail, "prod.keys: %s  ·  title.keys: %s%s%s%s%s%s",
                         app.keys_prod ? "present" : "missing",
                         app.keys_title ? "present" : "missing",
                         app.keys_ver[0] ? "  ·  v" : "", app.keys_ver,
                         app.keys_msg[0] ? "  ·  " : "", app.keys_msg, status_extra);
                if (!strcmp(app.keys_state, "downloading")) { snprintf(badge, sizeof badge, "Downloading..."); bcol = C_AMBER; }
                else if (!strcmp(app.keys_state, "extracting")) { snprintf(badge, sizeof badge, "Extracting..."); bcol = C_AMBER; }
                else if (app.keys_upd) {
                    if (app.keys_rver[0]) snprintf(badge, sizeof badge, "Update v%s", app.keys_rver);
                    else snprintf(badge, sizeof badge, "Update");
                    bcol = C_AMBER;
                }
                else if (app.keys_prod && app.keys_title && app.keys_utd) { snprintf(badge, sizeof badge, "Up to date"); bcol = C_GREEN; }
                else if (app.keys_prod && app.keys_title) { snprintf(badge, sizeof badge, "Installed"); bcol = C_GREEN; }
                else if (!app.keys_cfg) { snprintf(badge, sizeof badge, "No URL"); bcol = C_TEXT3; }
                else { snprintf(badge, sizeof badge, "Missing"); bcol = C_AMBER; }
            } else {
                char extra[160] = "";
                if (!strcmp(app.fw_state, "downloading") && app.fw_total > 0)
                    snprintf(extra, sizeof extra, "  ·  %.0f%%", (app.fw_got / app.fw_total) * 100.0);
                else if (!strcmp(app.fw_state, "extracting"))
                    snprintf(extra, sizeof extra, "  ·  %d NCAs", app.fw_extracted);
                else if (app.fw_upd && app.fw_rver[0])
                    snprintf(extra, sizeof extra, "  ·  Update available: v%s", app.fw_rver);
                else if (app.fw_upd)
                    snprintf(extra, sizeof extra, "  ·  Update available");
                else if (app.fw_utd && !app.fw_msg[0])
                    snprintf(extra, sizeof extra, "  ·  Latest version installed");
                snprintf(detail, sizeof detail, "%d NCA file(s)%s%s%s%s%s",
                         app.fw_ncas,
                         app.fw_ver[0] ? "  ·  v" : "", app.fw_ver,
                         app.fw_msg[0] ? "  ·  " : "", app.fw_msg, extra);
                if (!strcmp(app.fw_state, "downloading")) { snprintf(badge, sizeof badge, "Downloading"); bcol = C_AMBER; }
                else if (!strcmp(app.fw_state, "extracting")) { snprintf(badge, sizeof badge, "Extracting"); bcol = C_AMBER; }
                else if (app.fw_upd) {
                    if (app.fw_rver[0]) snprintf(badge, sizeof badge, "Update v%s", app.fw_rver);
                    else snprintf(badge, sizeof badge, "Update");
                    bcol = C_AMBER;
                }
                else if (app.fw_installed && app.fw_utd) { snprintf(badge, sizeof badge, "Up to date"); bcol = C_GREEN; }
                else if (app.fw_installed) { snprintf(badge, sizeof badge, "Installed"); bcol = C_GREEN; }
                else if (!app.fw_cfg) { snprintf(badge, sizeof badge, "No URL"); bcol = C_TEXT3; }
                else { snprintf(badge, sizeof badge, "Missing"); bcol = C_AMBER; }
            }
            ui_text_clip(F_SM, rx + 42, y + 68, rw - 280, detail,
                         (r == 0 ? !strcmp(app.keys_state, "error") : !strcmp(app.fw_state, "error")) ? C_RED2 : C_TEXT3);
            ui_text_right(F_MED, rx + rw - 32, y + (rh - ui_text_h(F_MED)) / 2 - 1, badge, bcol);
        }
        if (!app.keys_cfg && !app.fw_cfg) {
            const int ny = y0 + 2 * (rh + gap) + 28;
            ui_round_rect(rx, ny, rw, 170, 16, 0xFF141418u);
            ui_round_rect_outline(rx, ny, rw, 170, 16, 1, C_LINE);
            ui_text(F_TINY, rx + 28, ny + 22, "USER CONFIGURATION", C_RED2);
            ui_text_clip(F_SM, rx + 28, ny + 52, rw - 56,
                         "No keys or firmware URLs are included. Add URLs in KEY_SRC_* / FW_SRC_URL or /data/switchstore/keys.conf:",
                         C_TEXT2);
            ui_text_clip(F_SM, rx + 28, ny + 90, rw - 56,
                         "prod.keys <url>    title.keys <url>    firmware <url>    firmware_ver 19.0.1",
                         C_TEXT3);
            ui_text_clip(F_SM, rx + 28, ny + 124, rw - 56,
                         "Missing keys are also downloaded automatically on startup when their URL is configured. Existing keys are kept.",
                         C_TEXT3);
        }
    } else if (n == 0) {
        const char* et = sec ? "No updates or DLC yet" : "No games yet";
        const char* es = sec ? "Updates and DLC are unpacked into this folder."
                             : "Pick a game in the store and download it.";
        ui_circle((float)(px + pw / 2), (float)(py + ph / 2 - 60), 26.0f, 0x12FFFFFFu);
        ui_ring((float)(px + pw / 2), (float)(py + ph / 2 - 60), 26.0f, 2.0f, 0x40FFFFFFu);
        ui_text_center(F_TITLE, px + pw / 2, py + ph / 2 - 10, et, C_TEXT2);
        ui_text_center(F_SM, px + pw / 2, py + ph / 2 + 34, es, C_TEXT3);
    } else {
        int sel = app.lib_sel[sec];
        if (sel < 0) sel = 0;
        if (sel >= n) sel = n - 1;
        app.lib_sel[sec] = sel;
        int top = app.lib_top[sec];
        if (sel < top) top = sel;
        if (sel >= top + LIB_VIS_ROWS) top = sel - LIB_VIS_ROWS + 1;
        int max_top = n - LIB_VIS_ROWS;
        if (max_top < 0) max_top = 0;
        if (top > max_top) top = max_top;
        if (top < 0) top = 0;
        app.lib_top[sec] = top;

        const int rx = 116, rw = 1648, rh = 72, gap = 8;
        const int y0 = py + 8;
        for (int r = 0; r < LIB_VIS_ROWS; r++) {
            int i = top + r;
            if (i >= n) break;
            egl_entry_t* e = &list[i];
            int is_sel = (i == sel);
            int y = y0 + r * (rh + gap);
            if (is_sel) draw_focus_glow(rx, y, rw, rh, 16);
            ui_round_rect_grad(rx, y, rw, rh, 16, is_sel ? 0xFF23232Au : 0xFF1B1B20u, 0xFF111113u);
            ui_round_rect_outline(rx, y, rw, rh, 16, is_sel ? 2 : 1, is_sel ? 0xFFFFFFFFu : C_LINE);
            ui_round_rect(rx + 16, y + 16, 4, rh - 32, 2, sec ? C_AMBER : C_RED);

            char sz[32];
            fmt_bytes((double)e->size, sz, sizeof sz);
            int sw = ui_text_w(F_MED, sz);
            ui_text_right(F_MED, rx + rw - 26, y + (rh - ui_text_h(F_MED)) / 2 - 1, sz, is_sel ? C_TEXT : C_TEXT2);
            int name_w = rw - 40 - 26 - sw - 30;
            if (name_w < 120) name_w = 120;
            if (e->drive[0]) {
                int dw = ui_text_w(F_SMALL, e->drive);
                ui_text_right(F_SMALL, rx + rw - 26 - sw - 30, y + (rh - ui_text_h(F_SMALL)) / 2 - 1, e->drive, C_TEXT3);
                name_w -= dw + 30;
            }
            char extras[40], label[420];
            uint32_t ecol = egl_extras(e, sec, extras, sizeof extras);
            if (extras[0]) {
                ui_text_right(F_SMALL, rx + 34 + name_w, y + (rh - ui_text_h(F_SMALL)) / 2 - 1, extras, ecol);
                name_w -= ui_text_w(F_SMALL, extras) + 30;
            }
            ui_text_clip(F_BODY, rx + 34, y + (rh - ui_text_h(F_BODY)) / 2 - 1, name_w, egl_label(e, label, sizeof label), C_TEXT);
        }

        /* scroll rail: position in the section + how many rows are on screen */
        if (n > LIB_VIS_ROWS) {
            const int tx = 1790, tw = 4, ty0 = py + 16, th = ph - 32;
            ui_round_rect(tx, ty0, tw, th, tw / 2, 0x1CFFFFFFu);
            int thumb_h = (int)((double)th * (double)LIB_VIS_ROWS / (double)n);
            if (thumb_h < 40) thumb_h = 40;
            if (thumb_h > th) thumb_h = th;
            int my = ty0 + (int)((double)(th - thumb_h) * (double)top / (double)max_top);
            ui_round_rect(tx - 2, my, tw + 4, thumb_h, (tw + 4) / 2, 0xE6FFFFFFu);
        }
    }

    if (app.kf_confirm) {
        draw_kf_confirm();
        return;
    }
    if (app.lib_confirm) {
        draw_library_confirm();
        return;
    }
    if (app.drv_open) {
        draw_drives();
        return;
    }

    hint_t hints[10];
    int nh = 0;
    if (sec == 2) {
        int sel2 = app.lib_sel[2] == 1 ? 1 : 0;
        const char* xact = (sel2 == 0 ? app.keys_upd : app.fw_upd) ? "Update"
                         : (sel2 == 0 ? (app.keys_prod && app.keys_title) : app.fw_installed) ? "Options"
                         : "Download";
        hints[nh++] = (hint_t){BTN_CROSS, BTN_NONE, xact};
        hints[nh++] = (hint_t){BTN_DPAD, BTN_NONE, "Select"};
        if (app.online) hints[nh++] = (hint_t){BTN_L3, BTN_NONE, "Check updates"};
    } else {
        hints[nh++] = (hint_t){BTN_CROSS, BTN_NONE, "Delete file"};
        if (n > 0) hints[nh++] = (hint_t){BTN_DPAD, BTN_NONE, "Select"};
        if (n > 0 && app.online) {
            int hsel = app.lib_sel[sec];
            if (hsel < 0) hsel = 0;
            if (hsel >= n) hsel = n - 1;
            egl_entry_t* he = sec ? &g_egl_upd[hsel] : &g_egl_roms[hsel];
            hints[nh++] = (hint_t){BTN_L3, BTN_NONE, he->wp_id > 0 ? "Store page" : "Find in store"};
        }
    }
    hints[nh++] = (hint_t){BTN_L1, BTN_R1, "Section"};
    hints[nh++] = (hint_t){BTN_TRIANGLE, BTN_NONE, "Download drive"};
    if (sec < 2 && n > LIB_VIS_ROWS) hints[nh++] = (hint_t){BTN_L2, BTN_R2, "Page"};
    hints[nh++] = (hint_t){BTN_CIRCLE, BTN_NONE, "Back"};
    hints[nh++] = (hint_t){BTN_SQUARE, BTN_NONE, "Downloads"};
    hints[nh++] = (hint_t){BTN_OPTIONS, BTN_NONE, "Store"};
    draw_hints(hints, nh);
}

static void draw_kf_confirm(void) {
    int is_fw = (app.kf_confirm == 2);
    const char* ver = is_fw ? app.fw_ver : app.keys_ver;
    const int pw = 1100, ph = 490;
    const int px = (1920 - pw) / 2, py = (1000 - ph) / 2;
    const int ix = px + 48, iw = pw - 96;
    ui_rect(0, 0, 1920, 1080, 0xCC050506u);
    ui_round_rect_grad(px, py, pw, ph, 28, 0xFF1E1E23u, 0xFF0F0F12u);
    ui_round_rect_outline(px, py, pw, ph, 28, 1, 0x38FFFFFFu);
    ui_text(F_TINY, ix, py + 34, "KEYS & FIRMWARE", C_RED2);
    ui_text(F_H1, ix, py + 56, is_fw ? "Firmware already up to date" : "Keys already up to date", C_TEXT);

    char msg[200];
    if (ver[0])
        snprintf(msg, sizeof msg, "You already have the latest %s (v%s).", is_fw ? "firmware" : "keys", ver);
    else
        snprintf(msg, sizeof msg, "You already have the latest %s installed.", is_fw ? "firmware" : "keys");
    ui_text_clip(F_SM, ix, py + 130, iw, msg, C_GREEN);
    ui_text_clip(F_SM, ix, py + 162, iw, "No new version was found on the server. Force a fresh download anyway?", C_TEXT2);

    const int y0 = py + 212, rh = 84, gap = 10;
    const char* titles[2] = { "Keep current", "Force re-download" };
    const char* subs[2] = {
        "Close this dialog without downloading again",
        is_fw ? "Download and reinstall firmware from the configured source"
              : "Download and reinstall keys from the configured source"
    };
    for (int r = 0; r < 2; r++) {
        int sel = (r == app.kf_confirm_sel);
        int y = y0 + r * (rh + gap);
        if (sel) draw_focus_glow(ix, y, iw, rh, 16);
        ui_round_rect_grad(ix, y, iw, rh, 16, sel ? 0xFF23232Au : 0xFF1B1B20u, 0xFF111113u);
        ui_round_rect_outline(ix, y, iw, rh, 16, sel ? 2 : 1, sel ? 0xFFFFFFFFu : C_LINE);
        ui_text(F_MED, ix + 24, y + 12, titles[r], C_TEXT);
        ui_text_clip(F_SMALL, ix + 24, y + 48, iw - 48, subs[r], C_TEXT3);
    }

    hint_t hints[3];
    int nh = 0;
    hints[nh++] = (hint_t){BTN_CROSS, BTN_NONE, "Confirm"};
    hints[nh++] = (hint_t){BTN_DPAD, BTN_NONE, "Choose"};
    hints[nh++] = (hint_t){BTN_CIRCLE, BTN_NONE, "Back"};
    draw_hints(hints, nh);
}

/* ------------------------------------------------------------------ update prompt */

static void draw_update_prompt(void) {
    ui_rect(0, 0, 1920, 1080, 0xCC050506u);
    const int px = 300, py = 118, pw = 1320, ph = 840;
    ui_round_rect_grad(px, py, pw, ph, 28, 0xFF1E1E23u, 0xFF0F0F12u);
    ui_round_rect_outline(px, py, pw, ph, 28, 1, 0x38FFFFFFu);
    const int ix = px + 64, iw = pw - 128;

    ui_text(F_TINY, ix, py + 40, "SOFTWARE UPDATE", C_RED2);
    char vtag[96];
    snprintf(vtag, sizeof vtag, "%s",
             app.upd_prompt_version[0] ? app.upd_prompt_version : app.upd_version);
    if (!vtag[0]) snprintf(vtag, sizeof vtag, "new version");
    {
        int vw = ui_text_w(F_MED, vtag) + 44;
        int vx = px + pw - 64 - vw, vy = py + 56;
        ui_round_rect(vx, vy, vw, 44, 22, 0x1FFFFFFFu);
        ui_round_rect_outline(vx, vy, vw, 44, 22, 1, 0x38FFFFFFu);
        ui_text(F_MED, vx + 22, vy + (44 - ui_text_h(F_MED)) / 2 - 1, vtag, C_TEXT);
    }

    int ready = !strcmp(app.upd_state, "ready");

    if (app.upd_prompt_mode == 0) {
        const char* title = ready ? "Update ready to install" : "Update available";
        if (app.upd_action_err[0] && !ready) title = "Update failed";
        ui_text(F_H1, ix, py + 64, title, C_TEXT);

        char sub[240];
        if (ready)
            snprintf(sub, sizeof sub, "You are on v%s  ·  %s is downloaded and waiting to be installed",
                     APP_VERSION, vtag);
        else
            snprintf(sub, sizeof sub, "You are on v%s  ·  %s is available from GitHub", APP_VERSION, vtag);
        ui_text_clip(F_SM, ix, py + 134, iw, sub, C_TEXT3);
        ui_rect(ix, py + 176, iw, 1, C_LINE2);

        ui_text(F_TINY, ix, py + 196, "WHAT CHANGED", C_TEXT3);
        const int ny = py + 232, line_h = 34;
        int maxs = app.upd_nlines - UPD_VIS_LINES;
        if (maxs < 0) maxs = 0;
        int top = app.upd_notes_scroll;
        if (top > maxs) top = maxs;
        if (top < 0) top = 0;
        if (app.upd_nlines == 0) {
            ui_text(F_SM, ix, ny, "No release notes were published for this update.", C_TEXT3);
        } else {
            for (int i = 0; i < UPD_VIS_LINES && top + i < app.upd_nlines; i++) {
                const char* ln = app.upd_lines[top + i];
                if (!ln || !ln[0]) continue;
                int head = app.upd_line_head[top + i] ? 1 : 0;
                ui_text_clip(head ? F_MED : F_SM, ix, ny + i * line_h, iw - 26, ln,
                             head ? C_TEXT : C_TEXT2);
            }
            if (maxs > 0) {
                const int sbx = px + pw - 44;
                ui_round_rect(sbx, ny, 6, UPD_VIS_LINES * line_h, 3, 0x1AFFFFFFu);
                int thumb = (UPD_VIS_LINES * line_h) * UPD_VIS_LINES / app.upd_nlines;
                if (thumb < 34) thumb = 34;
                int ty = ny + ((UPD_VIS_LINES * line_h) - thumb) * top / maxs;
                ui_round_rect(sbx, ty, 6, thumb, 3, 0xB8FFFFFFu);
            }
        }
        if (app.upd_action_err[0])
            ui_text_clip(F_SM, ix, py + ph - 146, iw, app.upd_action_err, C_AMBER);
        if (maxs > 0)
            ui_text(F_SMALL, ix, py + ph - 62, "D-pad Up / Down scrolls the release notes", C_TEXT3);
        else if (ready)
            ui_text(F_SMALL, ix, py + ph - 62, "The console will restart into the new version", C_TEXT3);

        /* prominent in-panel install button */
        {
            const char* lbl = ready ? "Install update" : "Download & install";
            int bw = ui_text_w(F_MED, lbl) + 72;
            if (bw < 260) bw = 260;
            const int bh = 56;
            int bx = px + pw - 64 - bw, by = py + ph - 106;
            ui_round_rect(bx, by, bw, bh, 28, C_WHITE);
            draw_glyph(BTN_CROSS, (float)(bx + 20), (float)(by + bh / 2), 30.0f);
            ui_text(F_MED, bx + 58, by + (bh - ui_text_h(F_MED)) / 2 - 1, lbl, C_DARK);
        }

        hint_t hints[4];
        int nh = 0;
        hints[nh++] = (hint_t){BTN_CROSS, BTN_NONE, ready ? "Install update" : "Download & install"};
        hints[nh++] = (hint_t){BTN_CIRCLE, BTN_NONE, "Later"};
        if (maxs > 0) hints[nh++] = (hint_t){BTN_DPAD, BTN_NONE, "Scroll"};
        draw_hints(hints, nh);
        return;
    }

    /* ---- mode 1: installing ---- */
    const char* state = app.upd_state;
    const char* title = "Preparing update";
    if (app.upd_apply_sent) title = "Installing update";
    else if (!strcmp(state, "downloading")) title = "Downloading update";
    else if (!strcmp(state, "extracting")) title = "Unpacking update";
    else if (ready) title = "Installing update";
    ui_text(F_H1, ix, py + 64, title, C_TEXT);

    char sub[260];
    unsigned int apply_age = (app.upd_apply_sent && app.upd_apply_at)
                                 ? (unsigned int)(SDL_GetTicks() - app.upd_apply_at) : 0;
    if (app.upd_apply_sent && apply_age > 15000u)
        snprintf(sub, sizeof sub, "Update files are installed  ·  if Action Man didn't restart, close it and open it again");
    else if (app.upd_apply_sent)
        snprintf(sub, sizeof sub, "%s is installing  ·  Action Man will restart in a moment", vtag);
    else if (ready)
        snprintf(sub, sizeof sub, "%s is downloaded  ·  waiting for active downloads to finish, then installing", vtag);
    else if (!strcmp(state, "extracting"))
        snprintf(sub, sizeof sub, "Unpacking %s  ·  the app will restart automatically", vtag);
    else if (!strcmp(state, "downloading"))
        snprintf(sub, sizeof sub, "Fetching %s from GitHub  ·  the app will restart automatically", vtag);
    else if (!strcmp(state, "error"))
        snprintf(sub, sizeof sub, "%s could not be installed", vtag);
    else
        snprintf(sub, sizeof sub, "Starting the %s download…", vtag);
    ui_text_clip(F_SM, ix, py + 134, iw, sub, C_TEXT3);
    ui_rect(ix, py + 176, iw, 1, C_LINE2);

    const int bx = ix, bw = iw, by = py + 300;
    if (!strcmp(state, "error")) {
        ui_text_wrap(F_SM, bx, by, bw, 4,
                     app.upd_action_err[0] ? app.upd_action_err
                                           : (app.upd_msg[0] ? app.upd_msg : "The update could not be completed."),
                     C_AMBER);
    } else {
        double frac = 0.0;
        uint32_t col = C_WHITE;
        int pct = -1;
        if (app.upd_apply_sent || ready) {
            frac = 1.0;
            col = C_GREEN;
            pct = 100;
        } else if (!strcmp(state, "downloading")) {
            if (app.upd_total > 0) frac = app.upd_got / app.upd_total;
            if (frac < 0) frac = 0;
            if (frac > 1) frac = 1;
            pct = (int)(frac * 100.0 + 0.5);
        } else if (!strcmp(state, "extracting")) {
            frac = 0.2 + 0.6 * (0.5 + 0.5 * sin(now_sec() * 2.4));
            col = C_AMBER;
        }
        draw_progress_pill(bx, by, bw, 16, frac, col);
        char line[160];
        if (!strcmp(state, "downloading") && app.upd_total > 0) {
            char a[32], b[32];
            fmt_bytes(app.upd_got, a, sizeof a);
            fmt_bytes(app.upd_total, b, sizeof b);
            snprintf(line, sizeof line, "%s / %s  ·  %d%%", a, b, pct);
        } else if (app.upd_apply_sent) {
            snprintf(line, sizeof line, "%s", apply_age > 15000u ? "Close and reopen Action Man to finish"
                                                                  : "Launching the updater…");
        } else if (ready) {
            snprintf(line, sizeof line, "Ready to install — waiting for downloads to finish");
        } else if (!strcmp(state, "extracting")) {
            snprintf(line, sizeof line, "Unpacking the update package…");
        } else if (!strcmp(state, "downloading")) {
            snprintf(line, sizeof line, "%d%%", pct < 0 ? 0 : pct);
        } else {
            snprintf(line, sizeof line, "Starting download…");
        }
        ui_text(F_SM, bx, by + 36, line, C_TEXT2);
    }

    hint_t hints[2];
    int nh = 0;
    if (!strcmp(state, "error")) hints[nh++] = (hint_t){BTN_CROSS, BTN_NONE, "Back"};
    if (!app.upd_apply_sent && !ready) hints[nh++] = (hint_t){BTN_CIRCLE, BTN_NONE, "Hide"};
    draw_hints(hints, nh);
}

/* ------------------------------------------------------------------ downloads screen */

static uint32_t dl_state_color(const char* st) {
    if (!strcmp(st, "downloading")) return C_WHITE;
    if (!strcmp(st, "extracting")) return C_AMBER;
    if (!strcmp(st, "paused")) return C_AMBER;
    if (!strcmp(st, "done")) return C_GREEN;
    if (!strcmp(st, "failed")) return C_RED2;
    if (!strcmp(st, "cancelled")) return C_MUTED;
    if (!strcmp(st, "browser")) return C_BLUE;
    return C_TEXT2;
}

static const char* dl_state_label(const char* st) {
    if (!strcmp(st, "browser")) return "Resolving link";
    if (!strcmp(st, "downloading")) return "Downloading";
    if (!strcmp(st, "extracting")) return "Unpacking";
    if (!strcmp(st, "paused")) return "Paused";
    if (!strcmp(st, "done")) return "In Eglantine";
    if (!strcmp(st, "failed")) return "Failed";
    if (!strcmp(st, "cancelled")) return "Cancelled";
    return "Queued";
}

static int dl_is_active(const char* st) {
    return strcmp(st, "done") && strcmp(st, "failed") && strcmp(st, "cancelled");
}

static void draw_downloads(void) {
    draw_background();
    draw_topbar();
    ui_round_rect(82, 144, 4, 30, 2, C_RED);
    ui_text(F_H1, 100, 126, "Downloads", C_TEXT);
    char sub[200];
    if (app.ndl_active > 0)
        snprintf(sub, sizeof sub, "%d active  ·  %d in this session  ·  resolved and downloaded straight on the console", app.ndl_active, app.ndl);
    else
        snprintf(sub, sizeof sub, "%d in this session  ·  downloads are resolved and saved straight into EglantinePS5", app.ndl);
    ui_text(F_SM, 102, 188, sub, C_TEXT3);
    if (app.ndl > 0) {
        int nact = 0, npause = 0, ndone = 0, nfail = 0;
        for (int i = 0; i < app.ndl; i++) {
            const char* st = app.dl[i].state;
            if (!strcmp(st, "done")) ndone++;
            else if (!strcmp(st, "failed")) nfail++;
            else if (!strcmp(st, "cancelled")) continue;
            else if (!strcmp(st, "paused")) npause++;
            else nact++;
        }
        char sm[160];
        snprintf(sm, sizeof sm, "%d active  ·  %d paused  ·  %d done  ·  %d failed", nact, npause, ndone, nfail);
        ui_text_right(F_SM, 1820, 136, sm, C_TEXT3);
    }

    if (app.ndl == 0) {
        const int x = 100, y = 260, w = 1720, h = 660;
        ui_round_rect_grad(x, y, w, h, 24, 0xFF1A1A1Eu, 0xFF101012u);
        ui_round_rect_outline(x, y, w, h, 24, 1, C_LINE);
        ui_text_center(F_TITLE, 960, 540, "No downloads yet", C_TEXT2);
        ui_text_center(F_SM, 960, 590, "Open a game in the Store, pick a download link and press Cross.", C_TEXT3);
    } else {
        const int x = 100, w = 1720, row_h = 96, gap = 10, y0 = 252;
        const int max_rows = 7;
        int sel = 0;
        for (int i = 0; i < app.ndl; i++) {
            if (app.dl[i].id == app.dl_sel_id) { sel = i; break; }
        }
        if (sel >= app.ndl) sel = app.ndl - 1;
        if (sel < 0) sel = 0;
        if (app.dl_sel_id != app.dl[sel].id) app.dl_sel_id = app.dl[sel].id;
        int first = 0;
        if (sel >= max_rows) first = sel - max_rows + 1;
        int n = max_rows;
        if (first + n > app.ndl) n = app.ndl - first;
        for (int r = 0; r < n; r++) {
            int i = first + r;
            dl_item_t* d = &app.dl[i];
            int is_sel = (i == sel);
            int y = y0 + r * (row_h + gap);
            uint32_t accent = dl_state_color(d->state);
            if (is_sel) draw_focus_glow(x, y, w, row_h, 18);
            ui_round_rect_grad(x, y, w, row_h, 18, is_sel ? 0xFF23232Au : 0xFF1B1B20u, 0xFF111113u);
            ui_round_rect_outline(x, y, w, row_h, 18, is_sel ? 2 : 1, is_sel ? 0xFFFFFFFFu : C_LINE);
            ui_round_rect(x + 18, y + 18, 5, row_h - 36, 3, accent);

            const char* klabel = "GAME";
            uint32_t kcol = C_RED;
            if (!strcmp(d->kind, "update")) { klabel = "UPDATE"; kcol = C_AMBER; }
            else if (!strcmp(d->kind, "dlc")) { klabel = "DLC"; kcol = C_PURPLE; }
            int tx = x + 40, ty = y + 16;
            int kw = ui_text_w(F_TINY, klabel) + 20;
            ui_round_rect(tx, ty + 4, kw, 26, 8, (kcol & 0x00FFFFFFu) | 0x2B000000u);
            ui_round_rect_outline(tx, ty + 4, kw, 26, 8, 1, (kcol & 0x00FFFFFFu) | 0x99000000u);
            ui_text(F_TINY, tx + (kw - ui_text_w(F_TINY, klabel)) / 2, ty + 4 + (26 - ui_text_h(F_TINY)) / 2 - 1, klabel, kcol);

            char title[200];
            if (d->title[0]) snprintf(title, sizeof title, "%s", d->title);
            else if (d->saved[0]) snprintf(title, sizeof title, "%s", d->saved);
            else snprintf(title, sizeof title, "Download #%d", d->id);

            double frac = d->total > 0 ? d->got / d->total : 0;
            if (frac < 0) frac = 0;
            if (frac > 1) frac = 1;
            int pct = (int)(frac * 100.0 + 0.5);
            char right[96];
            if (!strcmp(d->state, "downloading") || !strcmp(d->state, "extracting") || !strcmp(d->state, "paused"))
                snprintf(right, sizeof right, "%d%%", pct);
            else if (!strcmp(d->state, "done")) snprintf(right, sizeof right, "Ready");
            else snprintf(right, sizeof right, "%s", dl_state_label(d->state));
            int rw = ui_text_w(F_MED, right);
            ui_text_right(F_MED, x + w - 32, ty + 2, right, accent);

            int avail = (x + w - 32 - rw - 30) - (tx + kw + 16);
            if (avail < 60) avail = 60;
            ui_text_clip(F_TITLE, tx + kw + 16, ty, avail, title, C_TEXT);

            int bx = x + 40, bw = w - 80, by = y + 60;
            if (!strcmp(d->state, "downloading") || !strcmp(d->state, "extracting")) {
                uint32_t pc = !strcmp(d->state, "extracting") ? C_AMBER : C_WHITE;
                draw_progress_pill(bx, by, bw, 8, frac, pc);
            } else if (!strcmp(d->state, "paused")) {
                ui_round_rect(bx, by, bw, 8, 4, 0x24FFFFFFu);
                int fw = (int)((double)bw * frac + 0.5);
                if (fw > 0) ui_round_rect(bx, by, fw, 8, 4, C_AMBER);
            } else if (!strcmp(d->state, "done")) {
                draw_progress_pill(bx, by, bw, 8, 1.0, C_GREEN);
            } else {
                ui_round_rect(bx, by, bw, 8, 4, 0x1AFFFFFFu);
                if (strcmp(d->state, "failed") && strcmp(d->state, "cancelled")) {
                    double t = fmod(now_sec() * 0.35 + (double)i * 0.13, 1.0);
                    int sw = 160;
                    int sx = bx + (int)((double)(bw - sw) * t);
                    ui_round_rect(sx, by, sw, 8, 4, 0x55FFFFFFu);
                }
            }

            char line[440];
            line[0] = 0;
            if (!strcmp(d->state, "downloading")) {
                char a[32], b[32], eta[32] = "";
                fmt_bytes(d->got, a, sizeof a);
                fmt_bytes(d->total, b, sizeof b);
                fmt_eta(d->total - d->got, d->speed, eta, sizeof eta);
                if (d->total > 0 && d->speed > 0) {
                    char sp[32];
                    fmt_bytes(d->speed, sp, sizeof sp);
                    snprintf(line, sizeof line, "%s  ·  %s / %s  ·  %s/s%s%s%s%s", d->saved[0] ? d->saved : "Downloading", a, b, sp,
                             eta[0] ? "  ·  " : "", eta,
                             d->host[0] ? "  ·  " : "", d->host);
                } else {
                    snprintf(line, sizeof line, "%s  ·  %s / %s%s%s", d->saved[0] ? d->saved : "Downloading", a, b,
                             d->host[0] ? "  ·  " : "", d->host);
                }
            } else if (!strcmp(d->state, "extracting")) {
                char a[32], b[32], eta[32] = "";
                fmt_bytes(d->got, a, sizeof a);
                fmt_bytes(d->total, b, sizeof b);
                fmt_eta(d->total - d->got, d->speed, eta, sizeof eta);
                snprintf(line, sizeof line, "Unpacking %s  ·  %s / %s%s%s", d->saved[0] ? d->saved : "archive", a, b,
                         eta[0] ? "  ·  " : "", eta);
            } else if (!strcmp(d->state, "paused")) {
                char a[32], b[32];
                fmt_bytes(d->got, a, sizeof a);
                fmt_bytes(d->total, b, sizeof b);
                snprintf(line, sizeof line, "Paused  ·  %s / %s%s%s  ·  Cross to resume  ·  Triangle to cancel",
                         a, b, d->host[0] ? "  ·  " : "", d->host);
            } else if (!strcmp(d->state, "done")) {
                snprintf(line, sizeof line, "%s%s%s", d->saved[0] ? d->saved : "Saved", d->saved[0] ? "  ·  " : "",
                         d->message);
            } else if (!strcmp(d->state, "failed")) {
                snprintf(line, sizeof line, "%s", d->error[0] ? d->error : (d->message[0] ? d->message : "Download failed"));
            } else if (!strcmp(d->state, "cancelled")) {
                snprintf(line, sizeof line, "Cancelled");
            } else {
                snprintf(line, sizeof line, "%s", d->message[0] ? d->message : dl_state_label(d->state));
            }
            if (d->drive[0] && dl_is_active(d->state)) {
                size_t len = strlen(line);
                snprintf(line + len, sizeof line - len, "  ·  to %s", d->drive);
            }
            uint32_t lcol = !strcmp(d->state, "failed") ? C_RED2 : C_TEXT3;
            if (line[0]) ui_text_clip(F_SMALL, bx, y + 72, bw, line, lcol);
        }
        if (app.ndl > n || first > 0) {
            char more[96];
            snprintf(more, sizeof more, "%d more  ·  D-pad to scroll the list", app.ndl - n);
            ui_text(F_SMALL, x + 8, y0 + n * (row_h + gap) + 2, more, C_TEXT3);
        }
    }

    hint_t hints[6];
    int nh = 0;
    hints[nh++] = (hint_t){BTN_CIRCLE, BTN_NONE, "Back"};
    if (app.ndl > 0) {
        int sel = 0;
        for (int i = 0; i < app.ndl; i++)
            if (app.dl[i].id == app.dl_sel_id) { sel = i; break; }
        const char* st = app.dl[sel].state;
        if (!strcmp(st, "downloading") || !strcmp(st, "browser"))
            hints[nh++] = (hint_t){BTN_CROSS, BTN_NONE, "Pause"};
        else if (!strcmp(st, "paused"))
            hints[nh++] = (hint_t){BTN_CROSS, BTN_NONE, "Resume"};
        if (strcmp(st, "done") && strcmp(st, "failed") && strcmp(st, "cancelled"))
            hints[nh++] = (hint_t){BTN_TRIANGLE, BTN_NONE, "Cancel"};
        if (app.ndl > 1) hints[nh++] = (hint_t){BTN_DPAD, BTN_NONE, "Select"};
        if (app.ndl > app.ndl_active) hints[nh++] = (hint_t){BTN_R1, BTN_NONE, "Clear finished"};
    }
    hints[nh++] = (hint_t){BTN_OPTIONS, BTN_NONE, "Library"};
    draw_hints(hints, nh);
}

/* ------------------------------------------------------------------ library / dialog / input logic */

static void start_job_for_selected_option(void) {
    if (g_job) return;
    if (app.job_state[0] && !job_terminal(app.job_state) && !app.autotest_mode) return;
    if (app.autotest_mode) return;
    if (app.opt_sel < 0 || app.opt_sel >= app.d.nopts) return;
    app.job_id = 0;
    app.job_poll_fails = 0;
    app.job_state[0] = 0;
    app.job_err[0] = 0;
    app.job_msg[0] = 0;
    app.job_saved[0] = 0;
    app.job_browser[0] = 0;
    app.dialog_active = 0;
    app.dialog_running = 0;
    app.dialog_close_requested = 0;
    app.dialog_close_attempts = 0;
    app.job_dialog_attempted = 0;
    app.dialog_cancel_sent = 0;
    app.dialog_failed = 0;
    send_start_download();
}

static void handle_catalog_input(void) {
    if (!app.online) {
        if (g_hits[PB_A] && !g_status_job) request_status();
        if (g_hits[PB_START]) { open_library(); }
        if (g_hits[PB_X]) { app.screen = SCR_DOWNLOADS; app.dl_last_poll = 0; }
        return;
    }
    if (g_hits[PB_L3]) { search_open_overlay(); return; }
    int n = app.n;
    if (n > 0) {
        if (g_hits[PB_RIGHT]) { if (app.sel < n - 1) app.sel++; }
        if (g_hits[PB_LEFT]) { if (app.sel > 0) app.sel--; }
        if (g_hits[PB_DOWN]) {
            int ns = app.sel + COLS;
            if (ns < n) app.sel = ns;
            else if (app.sel < n - 1) app.sel = n - 1;
        }
        if (g_hits[PB_UP]) {
            int ns = app.sel - COLS;
            if (ns >= 0) app.sel = ns;
        }
        if (g_hits[PB_R2]) { int ns = app.sel + COLS * VIS_ROWS; if (ns < n) app.sel = ns; else if (n > 0) app.sel = n - 1; }
        if (g_hits[PB_L2]) { int ns = app.sel - COLS * VIS_ROWS; if (ns >= 0) app.sel = ns; }
        int nr = app.sel / COLS;
        if (nr < app.top_row) app.top_row = nr;
        if (nr >= app.top_row + VIS_ROWS) app.top_row = nr - VIS_ROWS + 1;
        if (app.top_row < 0) app.top_row = 0;
        int max_top = n > 0 ? (n - 1) / COLS - VIS_ROWS + 1 : 0;
        if (max_top < 0) max_top = 0;
        if (app.top_row > max_top) app.top_row = max_top;

        if (g_hits[PB_A]) {
            cat_item_t* it = &app.items[app.sel];
            app.screen = SCR_DETAIL;
            memset(&app.d, 0, sizeof app.d);
            app.d.id = it->id;
            app.d.media = it->media;
            snprintf(app.d.title, sizeof app.d.title, "%s", it->title);
            snprintf(app.d.date, sizeof app.d.date, "%s", it->date);
            snprintf(app.d.formats, sizeof app.d.formats, "%s", it->fmt);
            app.d.installed = it->ready;
            app.detail_id = it->id;
            app.opt_sel = 0;
            app.autotest_mode = 0;
            app.start_dl_queued = 0;
            app.job_poll_fails = 0;
            app.job_id = 0;
            app.job_state[0] = 0;
            app.job_err[0] = 0;
            app.job_msg[0] = 0;
            app.job_saved[0] = 0;
            app.dialog_active = 0;
            app.dialog_running = 0;
            app.dialog_close_requested = 0;
            app.dialog_close_attempts = 0;
            app.job_dialog_attempted = 0;
    app.dialog_cancel_sent = 0;
            app.dialog_failed = 0;
            request_detail(it->id);
            if (!cover_find(it->media)) request_cover(it->media);
        }
        if (app.n > 0 && app.n < app.total && app.n < MAX_ITEMS && !app.cat_done &&
            app.sel >= app.n - PREFETCH_ITEMS && !app.cat_pending && !g_job && app.gen_loaded == app.gen) {
            request_catalog(app.n, 1);
        }
    }
    if (g_hits[PB_R1] || g_hits[PB_L1]) {
        if (app.ncats > 0) {
            app.cat_sel = (app.cat_sel + (g_hits[PB_R1] ? 1 : app.ncats - 1)) % app.ncats;
            app.reload_keep_id = 0;
            trigger_catalog_reload();
        }
    }
    if (g_hits[PB_Y]) {
        app.sort_idx = (app.sort_idx + 1) % 3;
        app.reload_keep_id = 0;
        trigger_catalog_reload();
    }
    if (g_hits[PB_START]) {
        open_library();
    }
    if (g_hits[PB_X]) {
        app.screen = SCR_DOWNLOADS;
        app.dl_last_poll = 0;
    }
}

static void handle_search_input(void) {
    int r = app.search_kr, c = app.search_kc;
    if (g_hits[PB_LEFT]) { if (c > 0) c--; }
    if (g_hits[PB_RIGHT]) { int maxc = r < 4 ? 10 : 3; if (c < maxc - 1) c++; }
    if (g_hits[PB_DOWN]) {
        if (r < 3) r++;
        else if (r == 3) { r = 4; c = (c <= 4) ? 0 : (c <= 7) ? 1 : 2; }
    }
    if (g_hits[PB_UP]) {
        if (r == 4) { r = 3; c = (c == 0) ? 2 : (c == 1) ? 6 : 9; }
        else if (r > 0) r--;
    }
    int maxc = r < 4 ? 10 : 3;
    if (c >= maxc) c = maxc - 1;
    if (c < 0) c = 0;
    app.search_kr = r;
    app.search_kc = c;

    if (g_hits[PB_B]) { search_close(); return; }
    if (g_hits[PB_X]) { search_backspace(); return; }
    if (g_hits[PB_Y]) { search_append(" "); return; }
    if (g_hits[PB_A]) {
        if (r < 4) {
            const char* k = KB_ROWS[r][c];
            if (!strcmp(k, "DEL")) search_backspace();
            else search_append(k);
        } else {
            const char* k = KB_BOTTOM[c];
            if (!strcmp(k, "SPACE")) search_append(" ");
            else if (!strcmp(k, "CLEAR")) app.search_edit[0] = 0;
            else if (!strcmp(k, "SEARCH")) search_apply();
        }
    }
}

static int dl_selected_index(void) {
    for (int i = 0; i < app.ndl; i++)
        if (app.dl[i].id == app.dl_sel_id) return i;
    if (app.ndl > 0) {
        app.dl_sel_id = app.dl[0].id;
        return 0;
    }
    return -1;
}

static void handle_downloads_input(void) {
    if (g_hits[PB_B]) { app.screen = SCR_CATALOG; return; }
    if (g_hits[PB_START]) { open_library(); return; }
    if (app.ndl <= 0) return;
    if (g_hits[PB_R1] && app.ndl > app.ndl_active) { request_job_ctl(J_CLEAR, 1); return; }
    int sel = dl_selected_index();
    if (sel < 0) return;
    if (g_hits[PB_UP] && sel > 0) { sel--; app.dl_sel_id = app.dl[sel].id; }
    if (g_hits[PB_DOWN] && sel < app.ndl - 1) { sel++; app.dl_sel_id = app.dl[sel].id; }
    if (sel < 0 || sel >= app.ndl) return;
    dl_item_t* d = &app.dl[sel];
    if (g_hits[PB_A]) {
        if (!strcmp(d->state, "downloading") || !strcmp(d->state, "browser"))
            request_pause_job(d->id);
        else if (!strcmp(d->state, "paused"))
            request_resume_job(d->id);
    }
    /* Triangle cancels the selected job; Square stays the global Downloads
       shortcut. (Double-tapping Square from the catalogue used to land here
       as a second Square press and cancel the download by accident.) */
    if (g_hits[PB_Y]) {
        if (strcmp(d->state, "done") && strcmp(d->state, "failed") && strcmp(d->state, "cancelled"))
            request_job_ctl(J_CANCEL, d->id);
    }
}

static void handle_detail_input(void) {
    if (app.dialog_active) return; /* the browser overlay owns the controller */
    if (g_hits[PB_X]) { app.screen = SCR_DOWNLOADS; app.dl_last_poll = 0; return; }
    if (g_hits[PB_B]) {
        /* Circle always cancels an active job, even if a background request is
           currently in flight (the control call is queued until the slot frees). */
        if (job_active_now()) {
            request_cancel_job();
            return;
        }
        app.start_dl_queued = 0;
        app.screen = SCR_CATALOG;
        app.detail_need = 0;
        return;
    }
    if (g_hits[PB_START]) { open_library(); return; }
    if (g_hits[PB_DOWN] || g_hits[PB_UP]) app.start_dl_queued = 0;
    if (app.d.nopts > 0 && !job_active_now()) {
        if (g_hits[PB_DOWN]) { if (app.opt_sel < app.d.nopts - 1) app.opt_sel++; }
        if (g_hits[PB_UP]) { if (app.opt_sel > 0) app.opt_sel--; }
    }
    if (g_hits[PB_A]) {
        if (app.autotest_mode) return;
        if (job_active_now()) {
            if (!strcmp(app.job_state, "paused")) request_resume_job(app.job_id);
            return;
        }
        if (app.job_state[0] && !job_terminal(app.job_state)) return;
        if (app.d.nopts == 0) {
            /* Retry bypasses the service's detail cache: otherwise a cached
               0-option answer (transient source failure at first open) is
               served forever and the screen never recovers. */
            if (!app.detail_pending) {
                request_detail_ex(app.detail_id, 1);
            } else {
                app.detail_need = app.detail_id;
                app.detail_need_refresh = 1;
            }
            return;
        }
        if (app.opt_sel < 0 || app.opt_sel >= app.d.nopts) return;
        if (app.start_dl_queued || app.job_post_pending) return;
        const char* kind = app.d.opts[app.opt_sel].kind;
        if (strcmp(kind, "update") && strcmp(kind, "dlc")) {
            open_drives(1); /* the download starts when a drive is chosen */
            return;
        }
        open_drives(3); /* starts by itself unless there is already one */
    }
}

static void handle_drives_input(void) {
    if (g_hits[PB_B]) { app.drv_open = 0; return; }
    if (app.drv_loading) return;
    if (app.ndrives == 0) {
        if (g_hits[PB_A]) request_drives(NULL);
        return;
    }
    if (g_hits[PB_DOWN] && app.drv_sel < app.ndrives - 1) app.drv_sel++;
    if (g_hits[PB_UP] && app.drv_sel > 0) app.drv_sel--;
    const int can = app.have_n > 0 && app.have_replace && app.drv_open != 2;
    if (!g_hits[PB_A] && !(can && g_hits[PB_X])) return;
    /* the second tap of a double press must not choose a drive */
    if (SDL_GetTicks() - app.drv_shown_ms < 500) return;
    const char* key = app.drives[app.drv_sel].key;
    if (app.drv_open == 2) {
        request_drives(key);
        return;
    }
    snprintf(app.dl_drive, sizeof app.dl_drive, "%s", key);
    app.dl_replace = can && g_hits[PB_A];
    app.drv_open = 0;
    app.start_dl_queued = 1;
    logmsg("download requested (wp=%d opt=%d %s -> %s) - queued", app.detail_id, app.opt_sel,
           app.d.opts[app.opt_sel].kind, key);
}

static void open_detail_by_id(int wp_id, const char* fallback_title) {
    app.screen = SCR_DETAIL;
    memset(&app.d, 0, sizeof app.d);
    app.d.id = wp_id;
    snprintf(app.d.title, sizeof app.d.title, "%s", (fallback_title && *fallback_title) ? fallback_title : "Loading…");
    app.detail_id = wp_id;
    app.opt_sel = 0;
    app.autotest_mode = 0;
    app.start_dl_queued = 0;
    app.job_poll_fails = 0;
    app.job_id = 0;
    app.job_state[0] = 0;
    app.job_err[0] = 0;
    app.job_msg[0] = 0;
    app.job_saved[0] = 0;
    app.dialog_active = 0;
    app.dialog_running = 0;
    app.dialog_close_requested = 0;
    app.dialog_close_attempts = 0;
    app.job_dialog_attempted = 0;
    app.dialog_cancel_sent = 0;
    app.dialog_failed = 0;
    request_detail(wp_id);
}

static void handle_library_input(void) {
    /* Keys & Firmware up-to-date confirmation modal */
    if (app.kf_confirm) {
        if (g_hits[PB_UP]) app.kf_confirm_sel = 0;
        if (g_hits[PB_DOWN]) app.kf_confirm_sel = 1;
        if (g_hits[PB_B] || g_hits[PB_START]) { app.kf_confirm = 0; return; }
        if (g_hits[PB_A]) {
            int mode = app.kf_confirm;
            int sel = app.kf_confirm_sel;
            app.kf_confirm = 0;
            if (sel == 1 && app.online) {
                if (mode == 1) request_fetch_keys();
                else request_fetch_fw();
            }
        }
        return;
    }
    /* delete confirmation overlay owns the controller while it is open */
    if (app.lib_confirm == 2) return; /* waiting for the service reply */
    if (app.lib_confirm == 1) {
        if (g_hits[PB_A]) { request_library_delete(); return; }
        if (g_hits[PB_B] || g_hits[PB_START]) { app.lib_confirm = 0; return; }
        return;
    }
    if (g_hits[PB_Y] && app.online) { open_drives(2); return; }
    if (g_hits[PB_X]) { app.screen = SCR_DOWNLOADS; app.dl_last_poll = 0; return; }
    if (g_hits[PB_B] || g_hits[PB_START]) { app.screen = SCR_CATALOG; return; }
    if (g_hits[PB_L1] || g_hits[PB_R1] || g_hits[PB_LEFT] || g_hits[PB_RIGHT]) {
        int step = (g_hits[PB_R1] || g_hits[PB_RIGHT]) ? 1 : 2;
        app.lib_sec = (app.lib_sec + step) % 3;
        app.kf_check_pending = (app.lib_sec == 2) ? 1 : 0;
        if (app.lib_sec == 2) app.lib_last_poll = 0;
        return;
    }
    int sec = app.lib_sec;
    if (sec < 0) sec = 0;
    if (sec > 2) sec = 2;
    if (sec == 2) {
        if (g_hits[PB_UP]) app.lib_sel[2] = 0;
        if (g_hits[PB_DOWN]) app.lib_sel[2] = 1;
        if (g_hits[PB_L3] && app.online) {
            request_kf_check(1);
            snprintf(app.lib_note, sizeof app.lib_note, "Checking for updates...");
            app.lib_note_err = 0;
            app.lib_note_ms = SDL_GetTicks();
            return;
        }
        if (g_hits[PB_A] && app.online) {
            if (app.lib_sel[2] == 0) {
                if (!strcmp(app.keys_state, "downloading") || !strcmp(app.keys_state, "extracting")) return;
                if (app.keys_cfg && app.keys_prod && app.keys_title && !app.keys_upd) {
                    app.kf_confirm = 1;
                    app.kf_confirm_sel = 0;
                } else {
                    request_fetch_keys();
                }
            } else {
                if (!strcmp(app.fw_state, "downloading") || !strcmp(app.fw_state, "extracting")) return;
                if (app.fw_cfg && app.fw_installed && !app.fw_upd) {
                    app.kf_confirm = 2;
                    app.kf_confirm_sel = 0;
                } else {
                    request_fetch_fw();
                }
            }
        }
        return;
    }
    int n = sec ? g_egl_upd_n : g_egl_roms_n;
    if (n <= 0) return;
    int sel = app.lib_sel[sec];
    if (sel < 0) sel = 0;
    if (sel >= n) sel = n - 1;
    if (g_hits[PB_UP] && sel > 0) sel--;
    if (g_hits[PB_DOWN] && sel < n - 1) sel++;
    if (g_hits[PB_L2]) sel -= LIB_VIS_ROWS;
    if (g_hits[PB_R2]) sel += LIB_VIS_ROWS;
    if (sel < 0) sel = 0;
    if (sel > n - 1) sel = n - 1;
    app.lib_sel[sec] = sel;
    if (g_hits[PB_L3] && app.online) {
        egl_entry_t* e = sec ? &g_egl_upd[sel] : &g_egl_roms[sel];
        if (e->wp_id > 0) {
            open_detail_by_id(e->wp_id, e->title[0] ? e->title : e->name);
            return;
        }
        char q[64];
        snprintf(q, sizeof q, "%s", e->title[0] ? e->title : e->name);
        char* br = strchr(q, '[');
        if (br && br > q) *br = 0;
        char* dot = strrchr(q, '.');
        if (dot && (!strcasecmp(dot, ".nsp") || !strcasecmp(dot, ".xci") || !strcasecmp(dot, ".nsz") || !strcasecmp(dot, ".nup")))
            *dot = 0;
        size_t ql = strlen(q);
        while (ql > 0 && (q[ql - 1] == ' ' || q[ql - 1] == '_' || q[ql - 1] == '-')) q[--ql] = 0;
        if (q[0]) {
            snprintf(app.search, sizeof app.search, "%s", q);
            app.cat_sel = 0;
            app.reload_keep_id = 0;
            app.screen = SCR_CATALOG;
            trigger_catalog_reload();
            return;
        }
    }
    if (g_hits[PB_A]) {
        egl_entry_t* e = sec ? &g_egl_upd[sel] : &g_egl_roms[sel];
        snprintf(app.lib_del_dir, sizeof app.lib_del_dir, "%s", e->dir[0] ? e->dir : sec ? "updates" : "roms");
        snprintf(app.lib_del_drive, sizeof app.lib_del_drive, "%s", e->drive);
        snprintf(app.lib_del_name, sizeof app.lib_del_name, "%s", e->name);
        egl_label(e, app.lib_del_label, sizeof app.lib_del_label);
        app.lib_confirm = 1;
    }
}

/* Self-update prompt: Cross confirms the install, Circle (or Start) skips it
   for this version, D-pad Up/Down scrolls the release notes. */
static void handle_update_prompt_input(void) {
    if (app.upd_prompt_mode == 1) {
        if (!strcmp(app.upd_state, "error")) {
            /* the install attempt failed before the app could react in J_STATUS */
            if (g_hits[PB_A]) {
                app.upd_consent = 0;
                app.upd_install_sent = 0;
                app.upd_install_seen_active = 0;
                app.upd_prompt_mode = 0;
                snprintf(app.upd_action_err, sizeof app.upd_action_err, "%s",
                         app.upd_msg[0] ? app.upd_msg : "Update failed");
            } else if (g_hits[PB_B] || g_hits[PB_START]) {
                app.upd_prompt_open = 0;
                app.upd_consent = 0;
                app.upd_install_sent = 0;
                app.upd_install_seen_active = 0;
                app.upd_prompt_mode = 0;
            }
            return;
        }
        if (g_hits[PB_B] || g_hits[PB_START]) {
            app.upd_prompt_open = 0;
            logmsg("update: install overlay hidden (install continues)");
        }
        return;
    }
    int maxs = app.upd_nlines - UPD_VIS_LINES;
    if (maxs < 0) maxs = 0;
    if (g_hits[PB_DOWN] && app.upd_notes_scroll < maxs) app.upd_notes_scroll++;
    if (g_hits[PB_UP] && app.upd_notes_scroll > 0) app.upd_notes_scroll--;
    if (g_hits[PB_R2]) {
        app.upd_notes_scroll += UPD_VIS_LINES;
        if (app.upd_notes_scroll > maxs) app.upd_notes_scroll = maxs;
    }
    if (g_hits[PB_L2]) {
        app.upd_notes_scroll -= UPD_VIS_LINES;
        if (app.upd_notes_scroll < 0) app.upd_notes_scroll = 0;
    }
    if (g_hits[PB_B] || g_hits[PB_START]) {
        snprintf(app.upd_dismissed_version, sizeof app.upd_dismissed_version, "%s",
                 app.upd_prompt_version[0] ? app.upd_prompt_version : app.upd_version);
        app.upd_prompt_open = 0;
        logmsg("update: prompt dismissed for %s", app.upd_dismissed_version);
        return;
    }
    if (g_hits[PB_A]) {
        if (!app.online) {
            logmsg("update: install ignored, service offline");
            return;
        }
        app.upd_action_err[0] = 0;
        app.upd_install_seen_active = 0;
        if (!strcmp(app.upd_state, "ready")) {
            app.upd_consent = 1;
            app.upd_prompt_mode = 1;
            logmsg("update: user confirmed install of staged %s", app.upd_prompt_version);
        } else {
            app.upd_consent = 1;
            app.upd_install_sent = 0;
            app.upd_prompt_mode = 1;
            logmsg("update: user confirmed download+install of %s", app.upd_prompt_version);
        }
    }
}

/* ------------------------------------------------------------------ dialog + polling orchestration */

static void update_download_flow(void) {
    unsigned int now = SDL_GetTicks();
    int in_browser = app.job_state[0] && !strcmp(app.job_state, "browser");

    if (app.job_id > 0 && !job_terminal(app.job_state) && !g_jobpoll_job) {
        if (now - app.job_last_poll > 450) {
            app.job_last_poll = now;
            request_job_poll();
        }
    }

    /* open the provider page in the in-app browser dialog */
    if (in_browser && !app.dialog_active && !app.job_dialog_attempted && !g_job) {
        if (app.job_browser[0]) {
            app.job_dialog_attempted = 1;
            if (browser_dialog_init() != 0) {
                app.dialog_failed = 1;
                logmsg("dialog init failed");
            } else if (browser_dialog_open(app.job_browser) != 0) {
                app.dialog_failed = 1;
                logmsg("dialog open failed for %.100s err=0x%x", app.job_browser, (unsigned)browser_dialog_error());
            } else {
                app.dialog_active = 1;
                app.dialog_running = 0;
                app.dialog_close_requested = 0;
                app.dialog_close_attempts = 0;
                app.dialog_opened_ms = now;
                request_opened(app.job_id);
                logmsg("dialog opened for job %d: %.100s", app.job_id, app.job_browser);
            }
        }
    }

    if (app.dialog_active) {
        int st = browser_dialog_status();
        if (st == 2) app.dialog_running = 1;
        int finished = (st <= 0 || st == 3 || (st == 1 && (app.dialog_running || now - app.dialog_opened_ms > 5000)));
        if (finished) {
            app.dialog_active = 0;
            app.dialog_running = 0;
            app.dialog_close_requested = 0;
            app.dialog_close_attempts = 0;
            int code = browser_dialog_error();
            logmsg("dialog closed (status %d err=0x%x)", st, (unsigned)code);
            if (in_browser && app.job_id > 0 && !g_job && !app.dialog_cancel_sent) {
                app.dialog_cancel_sent = 1;
                request_cancel_job();
            }
        } else if (!in_browser) {
            /* the link was captured (or the job ended): close the dialog and
               wait for the common dialog to report FINISHED before releasing input */
            if (app.job_id > 0 && app.dialog_close_attempts < 3 &&
                (!app.dialog_close_requested || (int)(now - app.dialog_close_next_ms) >= 0)) {
                int rc = browser_dialog_close();
                app.dialog_close_requested = 1;
                app.dialog_close_attempts++;
                app.dialog_close_next_ms = now + 2000;
                logmsg("dialog close request %d rc=0x%x", app.dialog_close_attempts, (unsigned)rc);
            } else if (app.dialog_close_attempts >= 3 && (int)(now - app.dialog_close_next_ms) >= 0) {
                logmsg("dialog close timed out; releasing input");
                app.dialog_active = 0;
                app.dialog_close_requested = 0;
                app.dialog_close_attempts = 0;
            }
        }
    }

    /* if the browser closed before the job finished (or failed to open), cancel
       the waiting job once — not on every frame while the stale poll catches up */
    if (in_browser && !app.dialog_active && app.job_dialog_attempted && app.job_id > 0 && !g_job &&
        !app.dialog_cancel_sent) {
        app.dialog_cancel_sent = 1;
        request_cancel_job();
    }
}

static void update_cover_prefetch(void) {
    if (!app.online || g_cover_job || app.cover_pending_media || job_active_now() || app.upd_apply_sent) return;
    if (app.screen == SCR_DETAIL) {
        if (app.d.media > 0 && !cover_find(app.d.media) && !cover_is_bad(app.d.media)) {
            request_cover(app.d.media);
            return;
        }
    }
    if (app.screen != SCR_CATALOG || app.n == 0) return;
    /* selected tile first */
    if (app.sel >= 0 && app.sel < app.n) {
        cat_item_t* sel = &app.items[app.sel];
        if (sel->media > 0 && !cover_find(sel->media) && !cover_is_bad(sel->media)) {
            request_cover(sel->media);
            return;
        }
    }
    for (int r = 0; r < VIS_ROWS; r++) {
        for (int c = 0; c < COLS; c++) {
            int idx = (app.top_row + r) * COLS + c;
            if (idx >= app.n) break;
            cat_item_t* it = &app.items[idx];
            if (it->media > 0 && !cover_find(it->media) && !cover_is_bad(it->media)) {
                request_cover(it->media);
                return;
            }
        }
    }
}

/* ------------------------------------------------------------------ main */

int main(void) {
    mkdir_p_simple(EGL_ROOT);
    mkdir_p_simple(EGL_ROMS);
    mkdir_p_simple(EGL_UPD);
    mkdir_p_simple("/data/switchstore");
    mkdir_p_simple(LOG_FALLBACK_DIR);
    {
        char old[256];
        snprintf(old, sizeof old, "%s.old", LOG_FILE);
        rename(LOG_FILE, old);
        snprintf(old, sizeof old, "%s.old", LOG_FALLBACK_FILE);
        rename(LOG_FALLBACK_FILE, old);
    }
    logmsg("Action Man %s booting", APP_VERSION);
    memset(&app, 0, sizeof app);
    app.gen = 1;
    app.sort_idx = 0;
    load_conf();
    if (app.autotest_url[0]) logmsg("autotest url: %s", app.autotest_url);

    if (ui_init() != 0) { logmsg("ui_init failed"); return 1; }
    g_brand_tex = ui_img_load(brand_am_png, brand_am_png_len, &g_brand_w, &g_brand_h);
    logmsg("brand mark: %s (%dx%d)", g_brand_tex ? "loaded" : "missing", g_brand_w, g_brand_h);
    if (audio_init() != 0) logmsg("audio: disabled (%s)", SDL_GetError());
    else logmsg("audio: chill soundtrack playing");
    pad_open();
    logmsg("entering main loop");

    unsigned int last_status_ms = 0;
    unsigned int frames = 0;
    unsigned int start_ms = SDL_GetTicks();
    last_status_ms = start_ms - 30000;
    int fade_screen = -1;
    double fade_t0 = 0.0;

    while (g_running) {
        Uint32 now = SDL_GetTicks();
        for (int b = 0; b < PB_COUNT; b++) g_hits[b] = 0;
        pump_events();
        input_update(now);

        if (g_job && g_job->done) {
            job_t* done_job = g_job;
            g_job = NULL;
            __sync_synchronize();
            consume_job(done_job);
            free(done_job);
        }
        if (g_status_job && g_status_job->done) {
            job_t* done_job = g_status_job;
            g_status_job = NULL;
            __sync_synchronize();
            consume_job(done_job);
            free(done_job);
        }
        if (g_cover_job && g_cover_job->done) {
            job_t* done_job = g_cover_job;
            g_cover_job = NULL;
            __sync_synchronize();
            consume_job(done_job);
            free(done_job);
        }
        if (g_jobs_job && g_jobs_job->done) {
            job_t* done_job = g_jobs_job;
            g_jobs_job = NULL;
            __sync_synchronize();
            consume_job(done_job);
            free(done_job);
        }
        if (g_lib_job && g_lib_job->done) {
            job_t* done_job = g_lib_job;
            g_lib_job = NULL;
            __sync_synchronize();
            consume_job(done_job);
            free(done_job);
        }
        if (g_drives_job && g_drives_job->done) {
            job_t* done_job = g_drives_job;
            g_drives_job = NULL;
            __sync_synchronize();
            consume_job(done_job);
            free(done_job);
        }
        if (g_jobpoll_job && g_jobpoll_job->done) {
            job_t* done_job = g_jobpoll_job;
            g_jobpoll_job = NULL;
            __sync_synchronize();
            consume_job(done_job);
            free(done_job);
        }
        if (g_diag_job && g_diag_job->done) {
            job_t* done_job = g_diag_job;
            g_diag_job = NULL;
            __sync_synchronize();
            consume_job(done_job);
            free(done_job);
        }

        /* ---- queued pause/resume/cancel actions ---- */
        while (!g_job && app.ctl_q_head != app.ctl_q_tail) {
            int k = app.ctl_q_kind[app.ctl_q_head];
            int id = app.ctl_q_id[app.ctl_q_head];
            app.ctl_q_head = (app.ctl_q_head + 1) % 8;
            dispatch_job_ctl(k, id);
        }

        /* ---- queued Cross-on-download press: run it before any poll can grab
           the request slot, so a button press is never lost ---- */
        if (app.start_dl_queued && !g_job && !app.dialog_active) {
            app.start_dl_queued = 0;
            if (app.screen == SCR_DETAIL && !job_active_now() && app.d.nopts > 0 &&
                app.opt_sel >= 0 && app.opt_sel < app.d.nopts) {
                start_job_for_selected_option();
            } else if (app.screen == SCR_DETAIL && app.d.nopts > 0) {
                logmsg("queued download ignored: job %d active (%s)", app.job_id, app.job_state);
            }
        }

        /* ---- a service version mismatch was stopped: bring the new payload up ---- */
        if (app.svc_restart_pending && !g_job && (unsigned int)(now - app.svc_restart_at) >= 500) {
            app.svc_restart_pending = 0;
            app.last_svc_try = 0;
            last_status_ms = now - 30000; /* status poll immediately */
            request_start_service();
        }

        /* ---- check GitHub as soon as the service is online (on app open), and
           keep retrying while a check is failing so a flaky boot-time network
           / a busy service check can never leave the app silent about a new
           release ---- */
        if (app.online && !g_job && !app.svc_restart_pending && !app.upd_apply_sent) {
            int due = 0;
            if (!app.upd_check_sent) due = 1;
            else if (!strcmp(app.upd_state, "error") && app.upd_retry_at &&
                     (int)(now - app.upd_retry_at) >= 0) due = 1;
            else if (!strcmp(app.upd_state, "checking") && app.upd_check_at &&
                     (unsigned int)(now - app.upd_check_at) > 120000u) due = 1;
            if (due && request_update_check()) {
                app.upd_check_sent = 1;
                app.upd_check_at = now;
                if (!strcmp(app.upd_state, "error")) {
                    if (app.upd_check_retries < 5) app.upd_check_retries++;
                    unsigned int delay = upd_retry_delay(app.upd_check_retries);
                    app.upd_retry_at = now + delay;
                    logmsg("update: retrying the update check in %us", delay / 1000u);
                } else {
                    app.upd_retry_at = 0;
                }
            }
        }

        /* ---- service heartbeat + auto start ---- */
        if (!g_status_job) {
            int upd_polling = app.upd_prompt_mode == 1 || !strcmp(app.upd_state, "checking") ||
                              !strcmp(app.upd_state, "downloading") || !strcmp(app.upd_state, "extracting");
            unsigned int status_interval = upd_polling ? 700u : (app.online ? 4000u : 2200u);
            if (now - last_status_ms > status_interval) {
                last_status_ms = now;
                request_status();
            }
        }
        /* one automatic diagnostic report shortly after the app has data, so
           the owner can see real user logs without anyone pressing anything */
        if (app.online && app.cats_loaded && !g_diag_ready_sent) {
            g_diag_ready_sent = 1;
            request_diag_upload("app-ready");
        }
        /* if the service is down, push the bundled service to elfldr.
           While the updater payload is being applied the service is supposed
           to be down (the updater shuts it down) - starting it again here
           raced the update and wiped the staged release on old builds. */
        if (!g_job && app.online == 0 && app.status_fails >= 1 && !app.force_inproc &&
            !app.inproc_started && !app.inproc_tried && !app.upd_apply_sent &&
            (app.last_svc_try == 0 || now - app.last_svc_try > 6000)) {
            request_start_service();
        }
        /* diagnostics hook: /data/switchstore.conf "inproc=1" runs the bundled
           service in-process instead of using elfldr */
        if (app.force_inproc && !app.inproc_tried && !app.upd_apply_sent) try_start_inproc_service();
        /* the loader took the payload but no service came up: fall back to the
           in-process copy (only when /data is writable from the sandbox) */
        if (!g_job && app.online == 0 && !app.inproc_tried && app.svc_sent_ms &&
            !app.upd_apply_sent && (unsigned int)(now - app.svc_sent_ms) > 10000) {
            try_start_inproc_service();
        }

        /* ---- first data loads ---- */
        if (app.online && !app.cats_loaded && !g_job &&
            (app.cats_last_try == 0 || (unsigned int)(now - app.cats_last_try) > 2000)) {
            app.cats_last_try = now ? now : 1;
            request_categories();
        }
        if (app.detail_need && app.screen == SCR_DETAIL && !app.detail_pending && !g_job) {
            int want = app.detail_need;
            int wrefresh = app.detail_need_refresh;
            app.detail_need = 0;
            app.detail_need_refresh = 0;
            request_detail_ex(want, wrefresh);
        }

        /* ---- catalogue loading ---- */
        if (app.online && app.screen == SCR_CATALOG && app.cats_loaded && !g_job && !app.cat_pending) {
            if (app.gen_loaded != app.gen) {
                request_catalog(0, 0);
            } else if (app.n > 0 && app.n < app.total && app.n < MAX_ITEMS && !app.cat_done &&
                       app.sel >= app.n - PREFETCH_ITEMS) {
                request_catalog(app.n, 1);
            }
        }

        /* ---- autotest (only when /data/switchstore.conf has autotest=) ---- */
        if (app.autotest_url[0] && app.online && !app.autotest_started && !g_job && !app.job_post_pending) {
            app.autotest_started = 1;
            app.autotest_mode = 1;
            memset(&app.d, 0, sizeof app.d);
            app.d.id = 900000;
            snprintf(app.d.title, sizeof app.d.title, "Capture test");
            snprintf(app.d.date, sizeof app.d.date, "2026-01-01");
            snprintf(app.d.formats, sizeof app.d.formats, "NSP");
            app.screen = SCR_DETAIL;
            app.detail_id = 900000;
            app.job_id = 0;
            app.job_state[0] = 0;
            app.job_err[0] = 0;
            app.job_msg[0] = 0;
            app.job_saved[0] = 0;
            app.dialog_active = 0;
            app.dialog_running = 0;
            app.dialog_close_requested = 0;
            app.dialog_close_attempts = 0;
            app.job_dialog_attempted = 0;
    app.dialog_cancel_sent = 0;
            app.dialog_failed = 0;
            send_start_download();
        }

        /* ---- downloads list poll (feeds the Downloads tab + window) ---- */
        if (app.online && !app.dl_pending) {
            unsigned int dl_interval = app.screen == SCR_DOWNLOADS
                                           ? 700u
                                           : ((app.ndl_active > 0 || job_active_now()) ? 1200u : 6000u);
            if (app.dl_last_poll == 0 || now - app.dl_last_poll >= dl_interval) request_jobs();
        }

        /* ---- library listing (authoritative scan done by the service) ---- */
        if (app.online && !app.lib_pending) {
            int due = app.lib_last_poll == 0;
            if (app.screen == SCR_LIBRARY && now - app.lib_last_poll >= 1500) due = 1;
            if (due) request_library();
        }

        /* ---- user accepted the update: ask the service to download + stage it.
           If the state returns to "available" after the request (e.g. the POST
           landed while a periodic check was running) ask again - but at most
           once every 2.5 s, never on every loop iteration. The successful
           response switches the local state to "downloading", which also stops
           the old every-frame "install requested" flood in the app log. ---- */
        if (app.online && app.upd_consent && app.upd_prompt_mode == 1 &&
            !app.upd_install_pending && !g_job &&
            (!app.upd_install_sent || !strcmp(app.upd_state, "available")) &&
            strcmp(app.upd_state, "ready") != 0 &&
            strcmp(app.upd_state, "downloading") != 0 && strcmp(app.upd_state, "extracting") != 0 &&
            (app.upd_install_at == 0 || (unsigned int)(now - app.upd_install_at) >= 2500u)) {
            request_update_install();
        }

        /* ---- auto-update: install a staged release once the user confirmed and downloads are idle ---- */
        if (app.online && !g_job && !app.upd_apply_sent && !app.autotest_mode &&
            app.upd_consent &&
            !strcmp(app.upd_state, "ready") && app.busy_jobs == 0 && !job_active_now() &&
            app.ndl_active == 0 && (app.upd_apply_last == 0 || now - app.upd_apply_last >= 15000)) {
            request_apply_update();
        }

        /* ---- input ---- */
        if (app.upd_prompt_open) {
            handle_update_prompt_input();
        } else if (!app.dialog_active) {
            if (app.drv_open) handle_drives_input();
            else if (app.search_open) handle_search_input();
            else if (app.screen == SCR_CATALOG) handle_catalog_input();
            else if (app.screen == SCR_DETAIL) handle_detail_input();
            else if (app.screen == SCR_DOWNLOADS) handle_downloads_input();
            else handle_library_input();
        }

        update_download_flow();
        update_cover_prefetch();

        /* ---- draw ---- */
        ui_begin();
        if (app.screen != fade_screen) {
            fade_screen = app.screen;
            fade_t0 = now_sec();
        }
        if (app.screen == SCR_CATALOG) draw_catalog();
        else if (app.screen == SCR_DETAIL) draw_detail();
        else if (app.screen == SCR_DOWNLOADS) draw_downloads();
        else draw_library();
        if (app.search_open) draw_search_overlay();
        if (app.upd_prompt_open) draw_update_prompt();
        {
            /* quick fade-in when the screen changes */
            double fdt = now_sec() - fade_t0;
            if (fdt >= 0.0 && fdt < 0.22) {
                int fa = (int)(215.0 * (1.0 - fdt / 0.22));
                if (fa > 0) ui_rect(0, 0, 1920, 1080, ((uint32_t)fa << 24));
            }
        }
        if (!frames) SDL_ClearError();
        ui_end();
        if (++frames == 1) logmsg("first frame presented (sdl error='%s')", SDL_GetError());
        SDL_Delay(16);
    }

    logmsg("shutting down");
    cover_clear_all();
    audio_shutdown();
    ui_shutdown();
    return 0;
}
