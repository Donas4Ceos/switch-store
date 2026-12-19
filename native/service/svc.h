// Action Man console service (switchd) - shared declarations.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#ifndef SVC_PORT
#define SVC_PORT 34279
#endif
#ifndef DATA_ROOT
#define DATA_ROOT "/data/switchstore"
#endif
#ifndef CATALOG_FILE
#define CATALOG_FILE DATA_ROOT "/catalog.tsv"
#endif
#ifndef COVERS_DIR
#define COVERS_DIR DATA_ROOT "/covers"
#endif
#ifndef POSTS_DIR
#define POSTS_DIR DATA_ROOT "/posts"
#endif
#ifndef DL_DIR
#define DL_DIR DATA_ROOT "/downloads"
#endif
#ifndef LIB_FILE
#define LIB_FILE DATA_ROOT "/library.tsv"
#endif
/* which unpacked Eglantine files belong to which library entry (wp id), so a
   delete in the Library tab can clear the "on disk" marks when they are gone */
#ifndef LIB_FILES
#define LIB_FILES DATA_ROOT "/library-files.tsv"
#endif
#ifndef UPDATE_DIR
#define UPDATE_DIR DATA_ROOT "/update"
#endif
#ifndef LOG_FILE
#define LOG_FILE DATA_ROOT "/service.log"
#endif
#ifndef EGL_ROOT
#define EGL_ROOT "/data/eglantineps5"
#endif
#ifndef EGL_ROMS
#define EGL_ROMS "/data/eglantineps5/roms"
#endif
#ifndef EGL_UPD
#define EGL_UPD "/data/eglantineps5/updates"
#endif
#ifndef EGL_KEYS
#define EGL_KEYS EGL_ROOT "/keys"
#endif
#ifndef EGL_USER_KEYS
#define EGL_USER_KEYS EGL_ROOT "/user/keys"
#endif
#ifndef EGL_FW
#define EGL_FW EGL_ROOT "/firmware"
#endif

void slog(const char* fmt, ...);
void mkdir_p(const char* path);
void safe_filename(const char* in, char* out, size_t cap);
void url_encode(const char* in, char* out, size_t cap);
void url_decode(const char* in, char* out, size_t cap);
int ends_ci(const char* s, const char* suf);
int contains_ci(const char* hay, const char* needle);
void json_escape(const char* in, char* out, size_t cap);
long long now_ms(void);

/* Cookies from the PS5 browser (NKCookie.jar.db) */
void cookies_apply_host(void* curl_handle, const char* host);
void cookies_apply_browser(void* curl_handle, const char* url);

/* Classify an archive entry path (folders + filename) or a ROM filename:
   1 = update/DLC, 0 = game/base, -1 = no signal (caller decides by job kind). */
int rom_path_classify(const char* path);
/* 1 when a downloaded file belongs in updates/: its name decides, then the
   kind of the download option. */
int rom_goes_to_updates(const char* path, const char* kind);

/* Archive extraction (libarchive): returns 0 on success. */
typedef struct {
    const char* archive_path;
    const char* dest_dir;      /* games folder */
    const char* update_dir;    /* updates/DLC folder; NULL -> dest_dir */
    const char* kind;          /* download option: "game", "update" or "dlc" */
    volatile int* cancel;
    volatile long long* done_bytes;
    volatile long long* total_bytes;
    int wrote_games, wrote_updates; /* out: files saved in each folder */
    char err[256];
} extract_req_t;
int extract_archive(extract_req_t* req);

/* App self-update zip: extracts only PPSA99422/ paths into stage_dir. */
int extract_update_zip(const char* zip_path, const char* stage_dir, char* err, size_t errcap);

/* nsz.c: rebuild a compressed .nsz into a plain .nsp (0 on success). */
int nsz_to_nsp(const char* in_path, const char* out_path, volatile int* cancel, volatile long long* done,
               char* err, size_t errcap);

/* Extract firmware .nca files from an archive into dest_dir (flattening both
   <id>.nca and <id>.nca/00 layouts). Returns extracted NCA count or -1. */
int extract_firmware_archive(const char* archive_path, const char* dest_dir,
                             volatile int* extracted_out, char* err, size_t errcap);

/* Search an archive recursively for prod.keys and title.keys (case-insensitive
   basename, skipping __MACOSX/ and dotfiles) and extract them to prod_out /
   title_out (when non-NULL). Sets *got_prod / *got_title to 1 when found.
   Returns 0 if at least one requested key was extracted, -1 otherwise. */
int extract_keys_archive(const char* archive_path, const char* prod_out, const char* title_out,
                         int* got_prod, int* got_title, char* err, size_t errcap);
