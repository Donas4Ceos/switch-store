// Archive extraction on the console using libarchive (zip / rar / rar5 / 7z),
// with a 16 MB async ring-buffered writer and a RAR5 Store fast-path.
// Async writer and RAR5 Store fast-path ported from OdobGames/switch-store
// (GPL-3.0, commit f492a8f).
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
#include <pthread.h>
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

/* ------------------------------------------------------------------ 16 MB async writer ring */

#define EXT_SLOT_SIZE (4 * 1024 * 1024)
#define EXT_SLOTS 4

typedef struct {
    int fd;
    volatile int* cancel;
    volatile long long* done_bytes;
    unsigned char* slots[EXT_SLOTS];
    size_t lens[EXT_SLOTS];
    int head;
    int tail;
    int count;
    int eof;
    int abort_flag;
    int err_no;
    int started;
    pthread_t th;
    pthread_mutex_t mu;
    pthread_cond_t not_full;
    pthread_cond_t not_empty;
} ext_writer_t;

static void* writer_thread_fn(void* arg) {
    ext_writer_t* w = (ext_writer_t*)arg;
    for (;;) {
        pthread_mutex_lock(&w->mu);
        while (w->count == 0 && !w->eof && !w->abort_flag) {
            pthread_cond_wait(&w->not_empty, &w->mu);
        }
        if (w->abort_flag || (w->count == 0 && w->eof)) {
            pthread_mutex_unlock(&w->mu);
            break;
        }
        int idx = w->head;
        unsigned char* buf = w->slots[idx];
        size_t len = w->lens[idx];
        pthread_mutex_unlock(&w->mu);

        size_t off = 0;
        int werr = 0;
        while (off < len) {
            if (w->abort_flag || (w->cancel && *w->cancel)) { werr = ECANCELED; break; }
            ssize_t n = write(w->fd, buf + off, len - off);
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                werr = errno ? errno : EIO;
                break;
            }
            off += (size_t)n;
        }

        pthread_mutex_lock(&w->mu);
        if (werr && !w->err_no) {
            w->err_no = werr;
            w->abort_flag = 1;
        } else if (!werr && w->done_bytes) {
            *w->done_bytes += (long long)len;
        }
        w->head = (w->head + 1) % EXT_SLOTS;
        w->count--;
        pthread_cond_broadcast(&w->not_full);
        pthread_mutex_unlock(&w->mu);
        if (werr) break;
    }
    return NULL;
}

static int ext_writer_init(ext_writer_t* w, int fd, volatile int* cancel, volatile long long* done_bytes) {
    memset(w, 0, sizeof *w);
    w->fd = fd;
    w->cancel = cancel;
    w->done_bytes = done_bytes;
    for (int i = 0; i < EXT_SLOTS; i++) {
        w->slots[i] = malloc(EXT_SLOT_SIZE);
        if (!w->slots[i]) {
            for (int k = 0; k < i; k++) free(w->slots[k]);
            return -1;
        }
    }
    pthread_mutex_init(&w->mu, NULL);
    pthread_cond_init(&w->not_full, NULL);
    pthread_cond_init(&w->not_empty, NULL);
    if (pthread_create(&w->th, NULL, writer_thread_fn, w) != 0) {
        for (int i = 0; i < EXT_SLOTS; i++) free(w->slots[i]);
        pthread_cond_destroy(&w->not_empty);
        pthread_cond_destroy(&w->not_full);
        pthread_mutex_destroy(&w->mu);
        return -1;
    }
    w->started = 1;
    return 0;
}

static unsigned char* ext_writer_acquire(ext_writer_t* w) {
    pthread_mutex_lock(&w->mu);
    while (w->count == EXT_SLOTS && !w->abort_flag && !w->err_no) {
        if (w->cancel && *w->cancel) {
            w->err_no = ECANCELED;
            w->abort_flag = 1;
            break;
        }
        pthread_cond_wait(&w->not_full, &w->mu);
    }
    unsigned char* p = (!w->abort_flag && !w->err_no) ? w->slots[w->tail] : NULL;
    pthread_mutex_unlock(&w->mu);
    return p;
}

static void ext_writer_commit(ext_writer_t* w, size_t len) {
    pthread_mutex_lock(&w->mu);
    w->lens[w->tail] = len;
    w->tail = (w->tail + 1) % EXT_SLOTS;
    w->count++;
    pthread_cond_signal(&w->not_empty);
    pthread_mutex_unlock(&w->mu);
}

static int ext_writer_finish(ext_writer_t* w, int abort_now) {
    if (!w->started) return w->err_no;
    pthread_mutex_lock(&w->mu);
    if (abort_now) w->abort_flag = 1;
    w->eof = 1;
    pthread_cond_broadcast(&w->not_empty);
    pthread_cond_broadcast(&w->not_full);
    pthread_mutex_unlock(&w->mu);
    pthread_join(w->th, NULL);
    int err = w->err_no;
    for (int i = 0; i < EXT_SLOTS; i++) free(w->slots[i]);
    pthread_cond_destroy(&w->not_empty);
    pthread_cond_destroy(&w->not_full);
    pthread_mutex_destroy(&w->mu);
    w->started = 0;
    return err;
}

/* ------------------------------------------------------------------ RAR5 Store fast-path */

static int rd_vint(const unsigned char* buf, size_t len, size_t* pos, uint64_t* out) {
    uint64_t v = 0;
    int shift = 0;
    while (*pos < len && shift < 64) {
        unsigned char b = buf[(*pos)++];
        v |= (uint64_t)(b & 0x7Fu) << shift;
        if ((b & 0x80u) == 0) {
            *out = v;
            return 0;
        }
        shift += 7;
    }
    return -1;
}

/* Extract uncompressed (method=0 Store) wanted files directly from RAR5 without
 * libarchive overhead. Returns:
 *   0 = extracted completely and deleted archive
 *   1 = fallback to libarchive (not RAR5, compressed, encrypted, split, etc.)
 *  -1 = fatal I/O error or cancelled (req->err filled) */
static int try_fast_rar5_store(extract_req_t* req) {
    typedef struct {
        off_t data_off;
        uint64_t size;
        int is_upd;
        char base[300];
    } rar5_item_t;

    int in = open(req->archive_path, O_RDONLY);
    if (in < 0) return 1;
    struct stat ast;
    if (fstat(in, &ast) != 0 || ast.st_size < 16) {
        close(in);
        return 1;
    }
    uint64_t file_sz = (uint64_t)ast.st_size;

    unsigned char sig[8];
    static const unsigned char RAR5_SIG[8] = {0x52, 0x61, 0x72, 0x21, 0x1A, 0x07, 0x01, 0x00};
    if (pread(in, sig, 8, 0) != 8 || memcmp(sig, RAR5_SIG, 8) != 0) {
        close(in);
        return 1;
    }

    rar5_item_t* items = calloc(64, sizeof(rar5_item_t));
    if (!items) { close(in); return 1; }
    int nitems = 0;
    int fallback = 0;

    uint64_t off = 8;
    unsigned char hbuf[4096];
    while (off + 8 <= file_sz) {
        size_t want = sizeof hbuf;
        if (file_sz - off < want) want = (size_t)(file_sz - off);
        ssize_t r = pread(in, hbuf, want, (off_t)off);
        if (r < 8) { fallback = 1; break; }
        size_t pos = 4; /* skip head CRC32 */
        uint64_t hsz = 0;
        if (rd_vint(hbuf, (size_t)r, &pos, &hsz) != 0 || hsz < 2 || hsz > 65536) { fallback = 1; break; }
        size_t hdr_start = pos;
        if (hdr_start + hsz > (size_t)r) { fallback = 1; break; }
        size_t hdr_end = hdr_start + (size_t)hsz;

        uint64_t htype = 0, hflags = 0, extra_sz = 0, data_sz = 0;
        if (rd_vint(hbuf, hdr_end, &pos, &htype) != 0 ||
            rd_vint(hbuf, hdr_end, &pos, &hflags) != 0) {
            fallback = 1;
            break;
        }
        if ((hflags & 0x01u) && rd_vint(hbuf, hdr_end, &pos, &extra_sz) != 0) { fallback = 1; break; }
        if ((hflags & 0x02u) && rd_vint(hbuf, hdr_end, &pos, &data_sz) != 0) { fallback = 1; break; }

        if (htype == 4) { /* encrypted archive header */
            fallback = 1;
            break;
        }

        uint64_t data_off = off + (uint64_t)hdr_end;
        if (data_off + data_sz > file_sz) { fallback = 1; break; }

        if (htype == 2) {
            uint64_t fflags = 0, unp_sz = 0, attr = 0, comp_info = 0, host_os = 0, name_len = 0;
            if (rd_vint(hbuf, hdr_end, &pos, &fflags) != 0 ||
                rd_vint(hbuf, hdr_end, &pos, &unp_sz) != 0 ||
                rd_vint(hbuf, hdr_end, &pos, &attr) != 0) {
                fallback = 1;
                break;
            }
            if (fflags & 0x02u) { if (pos + 4 > hdr_end) { fallback = 1; break; } pos += 4; }
            if (fflags & 0x04u) { if (pos + 4 > hdr_end) { fallback = 1; break; } pos += 4; }
            if (rd_vint(hbuf, hdr_end, &pos, &comp_info) != 0 ||
                rd_vint(hbuf, hdr_end, &pos, &host_os) != 0 ||
                rd_vint(hbuf, hdr_end, &pos, &name_len) != 0) {
                fallback = 1;
                break;
            }
            if (name_len == 0 || name_len >= 1024 || pos + name_len > hdr_end) { fallback = 1; break; }
            char rawname[1024];
            memcpy(rawname, hbuf + pos, (size_t)name_len);
            rawname[name_len] = 0;

            if ((fflags & 0x01u) == 0) { /* regular file */
                char base[300];
                safe_filename(rawname, base, sizeof base);
                if (wanted_file(base)) {
                    uint64_t method = (comp_info >> 7) & 7u;
                    int has_enc_extra = 0;
                    if (extra_sz > 0 && extra_sz <= hdr_end) {
                        size_t epos = hdr_end - (size_t)extra_sz;
                        while (epos < hdr_end) {
                            uint64_t rsz = 0, rtype = 0;
                            if (rd_vint(hbuf, hdr_end, &epos, &rsz) != 0) { has_enc_extra = 1; break; }
                            size_t rec_start = epos;
                            if (rsz == 0 || rec_start + rsz > hdr_end) { has_enc_extra = 1; break; }
                            if (rd_vint(hbuf, rec_start + (size_t)rsz, &epos, &rtype) != 0) { has_enc_extra = 1; break; }
                            if (rtype == 0x01u) { has_enc_extra = 1; break; }
                            epos = rec_start + (size_t)rsz;
                        }
                    }
                    if (method != 0 || (hflags & 0x18u) != 0 || (fflags & 0x08u) != 0 ||
                        has_enc_extra || data_sz != unp_sz || data_sz == 0 || nitems >= 64) {
                        fallback = 1;
                        break;
                    }
                    items[nitems].data_off = (off_t)data_off;
                    items[nitems].size = data_sz;
                    items[nitems].is_upd = rom_goes_to_updates(rawname, req->kind);
                    snprintf(items[nitems].base, sizeof items[nitems].base, "%s", base);
                    nitems++;
                }
            }
        }
        off = data_off + data_sz;
        if (htype == 5) break;
    }

    if (fallback || nitems == 0) {
        free(items);
        close(in);
        return 1;
    }

    slog("extract: fast RAR5 Store path (%d file(s))", nitems);
    for (int i = 0; i < nitems; i++) {
        const char* tdir = (items[i].is_upd && req->update_dir && req->update_dir[0]) ? req->update_dir : req->dest_dir;
        mkdir_p(tdir);
        char dest[600], part[640];
        snprintf(dest, sizeof dest, "%s/%s", tdir, items[i].base);
        snprintf(part, sizeof part, "%s.part", dest);
        int fd = open(part, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd < 0) {
            snprintf(req->err, sizeof req->err, "cannot write %s: %d", part, errno);
            free(items);
            close(in);
            return -1;
        }
        if (items[i].size > 0) (void)ftruncate(fd, (off_t)items[i].size);

        ext_writer_t w;
        if (ext_writer_init(&w, fd, req->cancel, req->done_bytes) != 0) {
            close(fd);
            unlink(part);
            snprintf(req->err, sizeof req->err, "out of memory");
            free(items);
            close(in);
            return -1;
        }

        uint64_t rem = items[i].size;
        off_t cur = items[i].data_off;
        int canceled = 0, rerr = 0;
        while (rem > 0) {
            if (req->cancel && *req->cancel) { canceled = 1; break; }
            unsigned char* slot = ext_writer_acquire(&w);
            if (!slot) { rerr = w.err_no ? w.err_no : EIO; break; }
            size_t want = rem > EXT_SLOT_SIZE ? EXT_SLOT_SIZE : (size_t)rem;
            size_t got = 0;
            while (got < want) {
                if (req->cancel && *req->cancel) { canceled = 1; break; }
                ssize_t n = pread(in, slot + got, want - got, cur + (off_t)got);
                if (n <= 0) {
                    if (n < 0 && errno == EINTR) continue;
                    rerr = errno ? errno : EIO;
                    break;
                }
                got += (size_t)n;
            }
            if (got > 0 && !canceled && !rerr) ext_writer_commit(&w, got);
            if (canceled || rerr) break;
            cur += (off_t)got;
            rem -= got;
        }
        int werr = ext_writer_finish(&w, canceled || rerr);
        if (canceled || werr == ECANCELED) {
            close(fd);
            unlink(part);
            snprintf(req->err, sizeof req->err, "cancelled");
            free(items);
            close(in);
            return -1;
        }
        if (rerr || werr) {
            close(fd);
            unlink(part);
            snprintf(req->err, sizeof req->err, "fast copy failed (%d)", rerr ? rerr : werr);
            free(items);
            close(in);
            return -1;
        }
        fsync(fd);
        close(fd);
        if (rename(part, dest) != 0) {
            unlink(part);
            snprintf(req->err, sizeof req->err, "rename failed (%d)", errno);
            free(items);
            close(in);
            return -1;
        }
        if (items[i].is_upd) req->wrote_updates++;
        else req->wrote_games++;
        slog("extract: fast wrote %s (%llu bytes)", dest, (unsigned long long)items[i].size);
    }

    free(items);
    close(in);
    unlink(req->archive_path);
    return 0;
}

static struct archive* open_archive(const char* path, const char* pw) {
    struct archive* a = archive_read_new();
    if (!a) return NULL;
    archive_read_support_filter_all(a);
    archive_read_support_format_all(a);
    if (pw && *pw) archive_read_add_passphrase(a, pw);
    if (archive_read_open_filename(a, path, 4 * 1024 * 1024) != ARCHIVE_OK) {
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
    while ((rc = archive_read_next_header(a, &entry)) == ARCHIVE_OK) {
        if (req->cancel && *req->cancel) {
            snprintf(req->err, sizeof req->err, "cancelled");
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
            return -1;
        }
        ext_writer_t w;
        if (ext_writer_init(&w, fd, req->cancel, req->done_bytes) != 0) {
            close(fd);
            unlink(part);
            snprintf(req->err, sizeof req->err, "out of memory");
            return -1;
        }
        long long written = 0;
        ssize_t n = 0;
        int werr = 0, rfail = 0, cancel_hit = 0;
        for (;;) {
            if (req->cancel && *req->cancel) { cancel_hit = 1; break; }
            unsigned char* slot = ext_writer_acquire(&w);
            if (!slot) { werr = w.err_no ? w.err_no : EIO; break; }
            n = archive_read_data(a, slot, EXT_SLOT_SIZE);
            if (n > 0) {
                ext_writer_commit(&w, (size_t)n);
                written += n;
            } else {
                if (n < 0) rfail = 1;
                break;
            }
        }
        int fwerr = ext_writer_finish(&w, cancel_hit || rfail || werr);
        if (!werr && fwerr) werr = fwerr;
        if (cancel_hit || werr == ECANCELED) {
            close(fd);
            unlink(part);
            snprintf(req->err, sizeof req->err, "cancelled");
            *canceled = 1;
            return -1;
        }
        if (rfail) {
            close(fd);
            unlink(part);
            snprintf(req->err, sizeof req->err, "extract error: %s",
                     archive_error_string(a) ? archive_error_string(a) : "bad data");
            return -1;
        }
        if (werr) {
            close(fd);
            unlink(part);
            snprintf(req->err, sizeof req->err, "disk write failed (%d)", werr);
            return -1;
        }
        fsync(fd);
        close(fd);
        if (rename(part, dest) != 0) {
            unlink(part);
            snprintf(req->err, sizeof req->err, "rename failed (%d)", errno);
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
    int fast_rc = try_fast_rar5_store(req);
    if (fast_rc == 0) return 0;
    if (fast_rc < 0) return -1;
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

/* Firmware zip extraction ported from OdobGames/switch-store (GPL-3.0, commit f492a8f). */
static int fw_nca_target_name(const char* pathname, char* out, size_t cap) {
    if (!pathname || !pathname[0]) return 0;
    size_t len = strlen(pathname);
    if (ends_ci(pathname, ".nca")) {
        safe_filename(pathname, out, cap);
        return ends_ci(out, ".nca");
    }
    /* Directory-style firmware dumps: <32hex>.nca/00 or <32hex>.cnmt.nca/00 */
    if (len > 7 && ends_ci(pathname, ".nca/00")) {
        char parent[512];
        size_t plen = len - 3;
        if (plen >= sizeof parent) plen = sizeof parent - 1;
        memcpy(parent, pathname, plen);
        parent[plen] = 0;
        safe_filename(parent, out, cap);
        return ends_ci(out, ".nca");
    }
    return 0;
}

int extract_firmware_archive(const char* archive_path, const char* dest_dir,
                             volatile int* extracted_out, char* err, size_t errcap) {
    if (err && errcap) err[0] = 0;
    if (extracted_out) *extracted_out = 0;
    mkdir_p(dest_dir);

    struct archive* a = archive_read_new();
    if (!a) {
        if (err && errcap) snprintf(err, errcap, "out of memory");
        return -1;
    }
    archive_read_support_filter_all(a);
    archive_read_support_format_all(a);
    if (archive_read_open_filename(a, archive_path, 2 * 1024 * 1024) != ARCHIVE_OK) {
        if (err && errcap)
            snprintf(err, errcap, "cannot open firmware zip: %s",
                     archive_error_string(a) ? archive_error_string(a) : "bad archive");
        archive_read_free(a);
        return -1;
    }

    unsigned char* buf = malloc(256 * 1024);
    if (!buf) {
        archive_read_free(a);
        if (err && errcap) snprintf(err, errcap, "out of memory");
        return -1;
    }

    struct archive_entry* entry = NULL;
    int rc;
    int count = 0;
    while ((rc = archive_read_next_header(a, &entry)) == ARCHIVE_OK) {
        if (archive_entry_filetype(entry) != AE_IFREG) continue;
        const char* pathname = archive_entry_pathname(entry);
        char name[300];
        if (!fw_nca_target_name(pathname, name, sizeof name)) {
            archive_read_data_skip(a);
            continue;
        }
        char dest[600], part[640];
        snprintf(dest, sizeof dest, "%s/%s", dest_dir, name);
        snprintf(part, sizeof part, "%s.part", dest);
        int fd = open(part, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd < 0) {
            if (err && errcap) snprintf(err, errcap, "cannot write %s (%d)", name, errno);
            free(buf);
            archive_read_close(a);
            archive_read_free(a);
            return -1;
        }
        ssize_t n;
        while ((n = archive_read_data(a, buf, 256 * 1024)) > 0) {
            ssize_t off = 0;
            while (off < n) {
                ssize_t w = write(fd, buf + off, (size_t)(n - off));
                if (w <= 0) {
                    if (errno == EINTR) continue;
                    close(fd);
                    unlink(part);
                    free(buf);
                    if (err && errcap) snprintf(err, errcap, "disk write failed (%d)", errno);
                    archive_read_close(a);
                    archive_read_free(a);
                    return -1;
                }
                off += w;
            }
        }
        if (n < 0) {
            close(fd);
            unlink(part);
            free(buf);
            if (err && errcap)
                snprintf(err, errcap, "firmware extract error: %s",
                         archive_error_string(a) ? archive_error_string(a) : "bad data");
            archive_read_close(a);
            archive_read_free(a);
            return -1;
        }
        close(fd);
        if (rename(part, dest) != 0) {
            unlink(part);
            free(buf);
            if (err && errcap) snprintf(err, errcap, "rename failed (%d)", errno);
            archive_read_close(a);
            archive_read_free(a);
            return -1;
        }
        count++;
        if (extracted_out) *extracted_out = count;
    }

    free(buf);
    if (rc != ARCHIVE_EOF && count == 0) {
        if (err && errcap)
            snprintf(err, errcap, "firmware archive error: %s",
                     archive_error_string(a) ? archive_error_string(a) : "corrupt");
        archive_read_close(a);
        archive_read_free(a);
        return -1;
    }
    archive_read_close(a);
    archive_read_free(a);
    return count;
}

/* Recursively search an archive for prod.keys and title.keys (case-insensitive
   basename, ignoring __MACOSX/ metadata and dotfiles) and write them atomically
   to prod_out / title_out. Caps each extracted key file at 4 MiB. */
int extract_keys_archive(const char* archive_path, const char* prod_out, const char* title_out,
                         int* got_prod, int* got_title, char* err, size_t errcap) {
    if (err && errcap) err[0] = 0;
    if (got_prod) *got_prod = 0;
    if (got_title) *got_title = 0;
    int want_prod = (prod_out && prod_out[0]);
    int want_title = (title_out && title_out[0]);
    if (!archive_path || !archive_path[0] || (!want_prod && !want_title)) {
        if (err && errcap) snprintf(err, errcap, "nothing to extract");
        return -1;
    }

    struct archive* a = archive_read_new();
    if (!a) {
        if (err && errcap) snprintf(err, errcap, "out of memory");
        return -1;
    }
    archive_read_support_filter_all(a);
    archive_read_support_format_all(a);
    if (archive_read_open_filename(a, archive_path, 256 * 1024) != ARCHIVE_OK) {
        if (err && errcap)
            snprintf(err, errcap, "cannot open keys archive: %s",
                     archive_error_string(a) ? archive_error_string(a) : "bad archive");
        archive_read_free(a);
        return -1;
    }

    unsigned char* buf = malloc(64 * 1024);
    if (!buf) {
        archive_read_free(a);
        if (err && errcap) snprintf(err, errcap, "out of memory");
        return -1;
    }

    const size_t MAX_KEY_BYTES = 4 * 1024 * 1024;
    int found_p = 0, found_t = 0;
    struct archive_entry* entry = NULL;
    int rc;
    while ((rc = archive_read_next_header(a, &entry)) == ARCHIVE_OK) {
        if (archive_entry_filetype(entry) != AE_IFREG) continue;
        const char* pathname = archive_entry_pathname(entry);
        if (!pathname || !pathname[0]) {
            archive_read_data_skip(a);
            continue;
        }
        if (strstr(pathname, "__MACOSX/") || strstr(pathname, "__MACOSX\\")) {
            archive_read_data_skip(a);
            continue;
        }
        const char* base = pathname;
        const char* s1 = strrchr(pathname, '/');
        const char* s2 = strrchr(pathname, '\\');
        const char* sep = (s1 && s2) ? (s1 > s2 ? s1 : s2) : (s1 ? s1 : s2);
        if (sep) base = sep + 1;
        if (!base[0] || base[0] == '.') {
            archive_read_data_skip(a);
            continue;
        }

        const char* target = NULL;
        int* flag = NULL;
        if (want_prod && !found_p && !strcasecmp(base, "prod.keys")) {
            target = prod_out;
            flag = &found_p;
        } else if (want_title && !found_t && !strcasecmp(base, "title.keys")) {
            target = title_out;
            flag = &found_t;
        } else {
            archive_read_data_skip(a);
            continue;
        }

        char part[640];
        snprintf(part, sizeof part, "%s.part", target);
        int fd = open(part, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd < 0) {
            if (err && errcap) snprintf(err, errcap, "cannot write %s (%d)", base, errno);
            free(buf);
            archive_read_close(a);
            archive_read_free(a);
            return -1;
        }
        size_t total = 0;
        int bad = 0;
        ssize_t n;
        while ((n = archive_read_data(a, buf, 64 * 1024)) > 0) {
            if (total + (size_t)n > MAX_KEY_BYTES) {
                bad = 1;
                break;
            }
            ssize_t off = 0;
            while (off < n) {
                ssize_t w = write(fd, buf + off, (size_t)(n - off));
                if (w <= 0) {
                    if (errno == EINTR) continue;
                    bad = 1;
                    break;
                }
                off += w;
            }
            if (bad) break;
            total += (size_t)n;
        }
        if (n < 0) bad = 1;
        if (close(fd) != 0) bad = 1;
        if (bad || total < 32 || rename(part, target) != 0) {
            unlink(part);
            if (bad && n < 0) {
                if (err && errcap)
                    snprintf(err, errcap, "keys archive read error: %s",
                             archive_error_string(a) ? archive_error_string(a) : "bad data");
                free(buf);
                archive_read_close(a);
                archive_read_free(a);
                return -1;
            }
            continue;
        }
        *flag = 1;
        if ((!want_prod || found_p) && (!want_title || found_t)) break;
    }

    free(buf);
    archive_read_close(a);
    archive_read_free(a);
    if (got_prod) *got_prod = found_p;
    if (got_title) *got_title = found_t;
    if (!found_p && !found_t) {
        if (err && errcap && !err[0])
            snprintf(err, errcap, "archive did not contain prod.keys or title.keys");
        return -1;
    }
    return 0;
}
