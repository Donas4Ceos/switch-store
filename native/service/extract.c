// Archive extraction on the console using libarchive (zip / rar / rar5 / 7z).
#include "svc.h"
#include <archive.h>
#include <archive_entry.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <locale.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/stat.h>

static const char* PASSWORDS[] = {
    "", "DLPSGAME.COM", "[DLPSGAME.COM]", "SuperPSX", "www.DLPSGAME.COM",
    "downloadgameps3.com", "hako", "pippo", "romslab", "switch", NULL
};

static int wanted_file(const char* name) {
    return ends_ci(name, ".nsp") || ends_ci(name, ".xci") || ends_ci(name, ".nsz") || ends_ci(name, ".nup");
}

/* ---- archive folder routing -------------------------------------------------
   Archives from the phone/site dumps often keep a wrapper folder with two
   subfolders: a base-game folder (the .nsp/.nup) and an update folder (the
   update .nsp). We classify every entry by its folder chain and filename so
   the base lands in Eglantine's roms folder and the update in updates/. */

static int hex_digit(int c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}
static int hex_val(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return c - 'A' + 10;
}

/* Case-insensitive whole-word match: letters on either side reject the match
   ("Dispatch" is not "patch"); a trailing plural 's' is allowed. */
static int word_ci(const char* s, const char* w) {
    size_t wl = strlen(w);
    if (!s || !wl) return 0;
    for (const char* p = s; *p; p++) {
        if (strncasecmp(p, w, wl) != 0) continue;
        unsigned char prev = p > s ? (unsigned char)p[-1] : 0;
        unsigned char next = (unsigned char)p[wl];
        int left_ok = !prev || !isalpha(prev);
        int right_ok = !next || !isalpha(next);
        if (!right_ok && (next == 's' || next == 'S')) {
            unsigned char n2 = (unsigned char)p[wl + 1];
            right_ok = !n2 || !isalpha(n2);
        }
        if (left_ok && right_ok) return 1;
    }
    return 0;
}

static int has_update_marker(const char* s) {
    if (!s || !*s) return 0;
    if (contains_ci(s, "update")) return 1;
    if (word_ci(s, "upd") || word_ci(s, "patch") || word_ci(s, "patches") || word_ci(s, "dlc") ||
        word_ci(s, "addon") || word_ci(s, "add-on"))
        return 1;
    return 0;
}

static int has_base_marker(const char* s) {
    if (!s || !*s) return 0;
    if (word_ci(s, "base")) return 1;
    if (contains_ci(s, "base_game") || contains_ci(s, "base-game")) return 1;
    return 0;
}

/* Version tags like [v0], [v131072], [v1.0.1] and a trailing "v131072.nsp". */
static void parse_version_tags(const char* s, int* seen, int* nonzero) {
    *seen = 0;
    *nonzero = 0;
    if (!s) return;
    for (const char* p = s; *p; p++) {
        if ((*p != 'v' && *p != 'V') || !isdigit((unsigned char)p[1])) continue;
        if (p > s && isalpha((unsigned char)p[-1])) continue;
        const char* q = p + 1;
        int digits = 0, nz = 0;
        while (isdigit((unsigned char)*q) || (*q == '.' && isdigit((unsigned char)q[1]))) {
            if (*q != '.') {
                digits++;
                if (*q != '0') nz = 1;
            }
            q++;
        }
        if (!digits) continue;
        /* Accept a bracketed tag ("[v1.0.1]") or one ending at an extension
           boundary ("... v131072.nsp"); reject title words like "V8 Supercars". */
        const char* r = q;
        while (*r == ' ') r++;
        int bracketed = q > s && (*q == ']' || *q == ')');
        int at_ext = (*r == '.' && (ends_ci(r, ".nsp") || ends_ci(r, ".xci") || ends_ci(r, ".nsz") ||
                                    ends_ci(r, ".nup") || ends_ci(r, ".rar") || ends_ci(r, ".zip") ||
                                    ends_ci(r, ".7z") || ends_ci(r, ".part")));
        int bare_end = (*q == 0 || *q == ']' || *q == ')');
        if (!bracketed && !at_ext && !bare_end) continue;
        /* bracketed is actually just closed by ']' which bare_end also covers */
        *seen = 1;
        if (nz) *nonzero = 1;
    }
}

/* Last 12 bits of a 16-hex-digit Switch title id: 0x000 base, 0x800 update,
   anything else DLC. Returns 1 for base, 2 for update or DLC. */
static int parse_tid_kind(const char* s) {
    if (!s) return 0;
    int state = 0;
    for (const char* p = s; *p; p++) {
        if (!hex_digit((unsigned char)*p)) continue;
        const char* q = p;
        int n = 0;
        while (hex_digit((unsigned char)*q)) {
            n++;
            if (n > 16) break;
            q++;
        }
        int before_ok = (p == s) || !hex_digit((unsigned char)p[-1]);
        int after_ok = !hex_digit((unsigned char)*q);
        if (n == 16 && before_ok && after_ok) {
            int v = (hex_val((unsigned char)p[13]) << 8) | (hex_val((unsigned char)p[14]) << 4) |
                    hex_val((unsigned char)p[15]);
            if (v == 0x800 || (v && p[0] == '0' && p[1] == '1')) return 2;
            if (v == 0x000) state = 1;
        }
        p = q - 1;
    }
    return state;
}

int rom_path_classify(const char* path) {
    if (!path || !*path) return -1;
    char buf[1024];
    snprintf(buf, sizeof buf, "%s", path);
    for (char* p = buf; *p; p++)
        if (*p == '\\') *p = '/';
    size_t bl = strlen(buf);
    while (bl > 0 && buf[bl - 1] == '/') buf[--bl] = 0;
    char* slash = strrchr(buf, '/');
    const char* fname = slash ? slash + 1 : buf;
    char dirpart[1024];
    if (slash) {
        *slash = 0;
        snprintf(dirpart, sizeof dirpart, "%s", buf);
    } else {
        dirpart[0] = 0;
        fname = buf;
    }

    /* 1. Folder chain, closest folder first. A folder that clearly says
       Update/Patches/DLC (and not Base) wins; a Base folder says game. */
    if (dirpart[0]) {
        char* end = dirpart + strlen(dirpart);
        while (end > dirpart) {
            while (end > dirpart && end[-1] == '/') *--end = 0;
            if (end == dirpart) break;
            char* start = end;
            while (start > dirpart && start[-1] != '/') start--;
            char seg[300];
            size_t sl = (size_t)(end - start);
            if (sl >= sizeof seg) sl = sizeof seg - 1;
            memcpy(seg, start, sl);
            seg[sl] = 0;
            int up = has_update_marker(seg);
            int bs = has_base_marker(seg);
            if (up && !bs) return 1;
            if (bs && !up) return 0;
            if (start == dirpart) break;
            end = start;
        }
    }

    /* 2. Explicit markers in the filename. */
    int fup = has_update_marker(fname);
    int fbs = has_base_marker(fname);
    if (fbs && !fup) return 0;
    if (fup && !fbs) return 1;

    /* 3. .nup is a combined package that belongs to games (unless folder/name
       already said otherwise above). */
    if (ends_ci(fname, ".nup")) return 0;

    /* 4. Version tag and title id. Any non-zero version is an update. [v0] alone
       is a base dump, but DLC is v0 too, so the title id decides first. */
    int ver_seen = 0, ver_nonzero = 0;
    parse_version_tags(fname, &ver_seen, &ver_nonzero);
    int tid = parse_tid_kind(fname);
    if (ver_nonzero || tid == 2) return 1;
    if (tid == 1) return 0;
    return ver_seen ? -2 : -1; /* -2: [v0] is the only hint */
}

int rom_goes_to_updates(const char* path, const char* kind) {
    int cls = rom_path_classify(path);
    if (cls >= 0) return cls;
    int dlc = !strcmp(kind, "dlc");
    return cls == -2 ? dlc : dlc || !strcmp(kind, "update");
}

static struct archive* open_archive(const char* path, const char* pw) {
    struct archive* a = archive_read_new();
    if (!a) return NULL;
    archive_read_support_filter_all(a);
    archive_read_support_format_all(a);
    if (pw && *pw) archive_read_add_passphrase(a, pw);
    if (archive_read_open_filename(a, path, 256 * 1024) != ARCHIVE_OK) {
        archive_read_free(a);
        return NULL;
    }
    return a;
}

#define EXTRACT_SKIP_LOG_MAX 5

static int looks_like_dump(const char* pathname) {
    if (!pathname) return 0;
    return contains_ci(pathname, "romfs/") || contains_ci(pathname, "romfs\\") ||
           contains_ci(pathname, "exefs/") || contains_ci(pathname, "exefs\\") ||
           ends_ci(pathname, ".nro") || ends_ci(pathname, ".npdm");
}

static int run_extract(struct archive* a, extract_req_t* req, int* extracted, int* canceled, int* dump_like) {
    struct archive_entry* entry = NULL;
    int rc;
    int last_err_rc = ARCHIVE_OK;
    int skipped = 0, skip_logged = 0;
    *extracted = 0;
    *canceled = 0;
    *dump_like = 0;
    unsigned char* buf = malloc(256 * 1024);
    if (!buf) {
        snprintf(req->err, sizeof req->err, "out of memory");
        return -1;
    }
    while ((rc = archive_read_next_header(a, &entry)) == ARCHIVE_OK) {
        if (req->cancel && *req->cancel) {
            snprintf(req->err, sizeof req->err, "cancelled");
            free(buf);
            *canceled = 1;
            return -1;
        }
        const char* pathname = archive_entry_pathname(entry);
        if (!pathname) continue;
        if (archive_entry_filetype(entry) != AE_IFREG) continue;
        char base[300];
        safe_filename(pathname, base, sizeof base);
        if (!wanted_file(base)) {
            /* Emulator ROM dumps carry thousands of romfs/exefs files. Count
               them and log only the first few, so one unpack cannot flood
               service.log with 1,000+ "skipping" lines. */
            if (!*dump_like && looks_like_dump(pathname)) *dump_like = 1;
            skipped++;
            if (skip_logged < EXTRACT_SKIP_LOG_MAX) {
                slog("extract: skipping %s", pathname);
                skip_logged++;
            }
            archive_read_data_skip(a);
            continue;
        }
        /* Route by the archive's own folder structure/filename: a base-game
           folder (or unmarked game) -> dest_dir, an Update/DLC folder or
           update-named file -> update_dir. Ambiguous entries follow the job
           kind. */
        int is_upd = rom_goes_to_updates(pathname, req->kind);
        const char* tdir = req->dest_dir;
        if (is_upd && req->update_dir && req->update_dir[0]) tdir = req->update_dir;
        mkdir_p(tdir);
        char dest[600], part[640];
        snprintf(dest, sizeof dest, "%s/%s", tdir, base);
        snprintf(part, sizeof part, "%s.part", dest);
        int fd = open(part, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd < 0) {
            snprintf(req->err, sizeof req->err, "cannot write %s: %d", part, errno);
            free(buf);
            return -1;
        }
        long long written = 0;
        ssize_t n;
        int wfail = 0;
        while ((n = archive_read_data(a, buf, 256 * 1024)) > 0) {
            if (req->cancel && *req->cancel) {
                close(fd);
                unlink(part);
                snprintf(req->err, sizeof req->err, "cancelled");
                free(buf);
                *canceled = 1;
                return -1;
            }
            ssize_t off = 0;
            while (off < n) {
                ssize_t w = write(fd, buf + off, (size_t)(n - off));
                if (w <= 0) {
                    if (errno == EINTR) continue;
                    close(fd);
                    unlink(part);
                    snprintf(req->err, sizeof req->err, "disk write failed (%d)", errno);
                    free(buf);
                    return -1;
                }
                off += w;
            }
            written += n;
            if (req->done_bytes) *req->done_bytes += n;
            (void)wfail;
        }
        if (n < 0) {
            close(fd);
            unlink(part);
            snprintf(req->err, sizeof req->err, "extract error: %s",
                     archive_error_string(a) ? archive_error_string(a) : "bad data");
            free(buf);
            return -1;
        }
        fsync(fd);
        close(fd);
        if (rename(part, dest) != 0) {
            unlink(part);
            snprintf(req->err, sizeof req->err, "rename failed (%d)", errno);
            free(buf);
            return -1;
        }
        (*extracted)++;
        slog("extract: wrote %s (%lld bytes)", dest, written);
        if (is_upd) req->wrote_updates++;
        else req->wrote_games++;
    }
    last_err_rc = rc;
    if (skipped > skip_logged)
        slog("extract: skipped %d more non-package file(s) (%d total%s)", skipped - skip_logged, skipped,
             *dump_like ? ", looks like an emulator ROM dump" : "");
    free(buf);
    if (rc == ARCHIVE_EOF) return 0;
    if (archive_errno(a) == 0 && *extracted > 0) return 0;
    snprintf(req->err, sizeof req->err, "archive error: %s",
             archive_error_string(a) ? archive_error_string(a) : "corrupt archive");
    slog("extract: failed rc=%d errno=%d (%s)", last_err_rc, archive_errno(a), req->err);
    return -1;
}

/* Self-update package (SwitchStore-PPSA99422-vX.zip): extract every regular
   file under PPSA99422/ into stage_dir, preserving the folder layout
   (sce_module/, sce_sys/). Paths are validated: no absolute paths, no
   backslashes, no '..' components. The zip stays untouched. */
int extract_update_zip(const char* zip_path, const char* stage_dir, char* err, size_t errcap) {
    if (err && errcap) err[0] = 0;
    struct archive* a = archive_read_new();
    if (!a) { snprintf(err, errcap, "out of memory"); return -1; }
    archive_read_support_filter_all(a);
    archive_read_support_format_zip(a);
    if (archive_read_open_filename(a, zip_path, 256 * 1024) != ARCHIVE_OK) {
        const char* ae = archive_error_string(a);
        snprintf(err, errcap, "cannot open update zip: %s", ae ? ae : "bad archive");
        archive_read_free(a);
        return -1;
    }
    unsigned char* buf = malloc(131072);
    if (!buf) {
        snprintf(err, errcap, "out of memory");
        archive_read_close(a);
        archive_read_free(a);
        return -1;
    }
    int files = 0, ret = 0, rc = ARCHIVE_OK;
    struct archive_entry* entry = NULL;
    while ((rc = archive_read_next_header(a, &entry)) == ARCHIVE_OK) {
        const char* pathname = archive_entry_pathname(entry);
        if (!pathname) continue;
        while (pathname[0] == '.' && pathname[1] == '/') pathname += 2;
        if (archive_entry_filetype(entry) != AE_IFREG) continue;
        if (strncmp(pathname, "PPSA99422/", 10) != 0) continue;
        int bad = pathname[0] == '/' || strchr(pathname, '\\') != NULL || strchr(pathname, ':') != NULL;
        const char* p = pathname;
        while (!bad && *p) {
            const char* seg = p;
            while (*p && *p != '/') p++;
            size_t sl = (size_t)(p - seg);
            if (sl == 0 || (sl == 2 && seg[0] == '.' && seg[1] == '.')) bad = 1;
            if (*p == '/') p++;
        }
        if (bad || strlen(pathname) > 240) {
            snprintf(err, errcap, "unsafe path in update zip");
            ret = -1;
            break;
        }
        char dest[700];
        snprintf(dest, sizeof dest, "%s/%s", stage_dir, pathname);
        char dir[700];
        snprintf(dir, sizeof dir, "%s", dest);
        char* slash = strrchr(dir, '/');
        if (slash) { *slash = 0; mkdir_p(dir); }
        char part[740];
        snprintf(part, sizeof part, "%s.part", dest);
        int fd = open(part, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd < 0) {
            snprintf(err, errcap, "cannot write %s (%d)", part, errno);
            ret = -1;
            break;
        }
        ssize_t n;
        int wfail = 0;
        while ((n = archive_read_data(a, buf, 131072)) > 0) {
            ssize_t off = 0;
            while (off < n) {
                ssize_t w = write(fd, buf + off, (size_t)(n - off));
                if (w <= 0) {
                    if (errno == EINTR) continue;
                    wfail = 1;
                    break;
                }
                off += w;
            }
            if (wfail) break;
        }
        if (n >= 0 && !wfail) fsync(fd);
        close(fd);
        if (n < 0 || wfail) {
            unlink(part);
            snprintf(err, errcap, "extract failed for %s", pathname);
            ret = -1;
            break;
        }
        unlink(dest);
        if (rename(part, dest) != 0) {
            unlink(part);
            snprintf(err, errcap, "rename failed for %s (%d)", dest, errno);
            ret = -1;
            break;
        }
        files++;
    }
    if (ret == 0) {
        if (rc != ARCHIVE_EOF && rc != ARCHIVE_OK) {
            const char* ae = archive_error_string(a);
            snprintf(err, errcap, "archive error: %s", ae ? ae : "corrupt update zip");
            ret = -1;
        } else if (files == 0) {
            snprintf(err, errcap, "update zip has no PPSA99422 files");
            ret = -1;
        }
    }
    free(buf);
    archive_read_close(a);
    archive_read_free(a);
    return ret;
}

static void ensure_utf8_locale(void) {
    static int done = 0;
    if (done) return;
    done = 1;
    const char* cur = setlocale(LC_CTYPE, NULL);
    if (!cur || !strcmp(cur, "C") || !strcmp(cur, "POSIX")) {
        if (!setlocale(LC_CTYPE, "C.UTF-8") && !setlocale(LC_CTYPE, "en_US.UTF-8"))
            setlocale(LC_CTYPE, "");
    }
}

int extract_archive(extract_req_t* req) {
    req->err[0] = 0;
    ensure_utf8_locale();
    mkdir_p(req->dest_dir);
    if (req->update_dir && req->update_dir[0]) mkdir_p(req->update_dir);
    char last_err[256] = "archive could not be opened";
    for (int i = 0; PASSWORDS[i]; i++) {
        struct archive* a = open_archive(req->archive_path, PASSWORDS[i]);
        if (!a) continue;
        int extracted = 0, canceled = 0, dump_like = 0;
        req->err[0] = 0;
        int r = run_extract(a, req, &extracted, &canceled, &dump_like);
        int aerr = archive_errno(a);
        archive_read_close(a);
        archive_read_free(a);
        if (r == 0) {
            slog("extract: done with password '%s' (%d files)", PASSWORDS[i][0] ? PASSWORDS[i] : "(none)", extracted);
            if (extracted == 0) {
                snprintf(req->err, sizeof req->err, "%s",
                         dump_like ? "archive is an emulator ROM dump (romfs/exefs), not an installable .nsp/.xci/.nsz/.nup"
                                   : "archive did not contain .nsp/.xci/.nsz/.nup files");
                return -1;
            }
            unlink(req->archive_path);
            return 0;
        }
        if (canceled) return -1;
        if (extracted > 0) return -1; /* real extraction error, not a password problem */
        if (aerr == EINVAL || aerr == EPERM || aerr == EACCES) {
            /* wrong password / encrypted entry: try the next known password */
            snprintf(last_err, sizeof last_err, "%s", req->err[0] ? req->err : "encrypted archive");
            continue;
        }
        snprintf(last_err, sizeof last_err, "%s", req->err[0] ? req->err : "archive error");
        /* try next password only when the archive looks encrypted */
        if (!strcasestr(req->err, "pass") && !strcasestr(req->err, "encrypt") && !strcasestr(req->err, "decrypt"))
            break;
    }
    snprintf(req->err, sizeof req->err, "%s", last_err);
    return -1;
}
