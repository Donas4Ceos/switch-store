// Reads the title id and the name of a game from its .nsp, .nsz or .xci file.
// Only the small parts that hold them are decrypted, with the user's prod.keys.
// Format checked against EglantinePS5 (GPL-3.0): core/file_sys/fssystem/
// fssystem_nca_header.h, partition_filesystem.h and control_metadata.cpp.
#pragma once
#include <ctype.h>
#include <fcntl.h>
#include <openssl/evp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <zlib.h>

typedef struct {
    unsigned char header[32], area[3][32][16], title[32][16];
    int has_header;
    uint32_t has_area[3], has_title;
} nca_keys_t;

/* A part of a file, plain or AES-CTR; offsets are relative to base. */
typedef struct {
    int fd, encrypted;
    long long base, ctr; /* ctr: where base is inside its NCA */
    unsigned char key[16], iv[8];
} nca_part_t;

typedef struct {
    char name[64];
    long long off, size;
} nca_file_t;

static uint32_t nca_u32(const unsigned char* p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static long long nca_u64(const unsigned char* p) { return (long long)(nca_u32(p) | (uint64_t)nca_u32(p + 4) << 32); }

static int nca_hex(const char* s, unsigned char* out, int n) {
    for (int i = 0; i < n; i++) {
        unsigned v;
        if (!isxdigit((unsigned char)s[i * 2]) || !isxdigit((unsigned char)s[i * 2 + 1]) || sscanf(s + i * 2, "%2x", &v) != 1)
            return -1;
        out[i] = (unsigned char)v;
    }
    return 0;
}

static void nca_load_keys(const char* path, nca_keys_t* k) {
    static const char* const AREA[] = {"key_area_key_application_", "key_area_key_ocean_", "key_area_key_system_"};
    memset(k, 0, sizeof *k);
    FILE* f = fopen(path, "r");
    char line[700];
    while (f && fgets(line, sizeof line, f)) {
        char* eq = strchr(line, '=');
        if (!eq) continue;
        const char* val = eq + 1 + strspn(eq + 1, " \t");
        while (eq > line && (eq[-1] == ' ' || eq[-1] == '\t')) eq--;
        *eq = 0;
        if (!strcmp(line, "header_key")) k->has_header = nca_hex(val, k->header, 32) == 0;
        size_t n = strlen(line);
        unsigned rev;
        if (n < 3 || sscanf(line + n - 2, "%2x", &rev) != 1 || rev >= 32) continue;
        if (n == 11 && !strncmp(line, "titlekek_", 9) && nca_hex(val, k->title[rev], 16) == 0) k->has_title |= 1u << rev;
        for (int i = 0; i < 3; i++)
            if (n == strlen(AREA[i]) + 2 && !strncmp(line, AREA[i], n - 2) && nca_hex(val, k->area[i][rev], 16) == 0)
                k->has_area[i] |= 1u << rev;
    }
    if (f) fclose(f);
}

static int nca_aes(const EVP_CIPHER* type, const unsigned char* key, const unsigned char* iv, const unsigned char* in,
                   unsigned char* out, int len) {
    EVP_CIPHER_CTX* c = EVP_CIPHER_CTX_new();
    int n = 0;
    int ok = c && EVP_DecryptInit_ex(c, type, NULL, key, iv) == 1 && EVP_CIPHER_CTX_set_padding(c, 0) == 1 &&
             EVP_DecryptUpdate(c, out, &n, in, len) == 1 && n == len;
    EVP_CIPHER_CTX_free(c);
    return ok ? 0 : -1;
}

static int nca_read(const nca_part_t* p, long long off, void* out, int len) {
    if (off < 0 || off > 1LL << 40 || len < 0) return -1;
    if (!p->encrypted) return pread(p->fd, out, (size_t)len, p->base + off) == len ? 0 : -1;
    int skip = (int)(off & 15), full = len + skip;
    unsigned char iv[16];
    uint64_t block = (uint64_t)(p->ctr + off) >> 4;
    memcpy(iv, p->iv, 8);
    for (int i = 0; i < 8; i++) iv[15 - i] = (unsigned char)(block >> (8 * i));
    unsigned char* b = malloc((size_t)full + 1);
    int ok = b && pread(p->fd, b, (size_t)full, p->base + off - skip) == full &&
             nca_aes(EVP_aes_128_ctr(), p->key, iv, b, b, full) == 0;
    if (ok) memcpy(out, b + skip, (size_t)len);
    free(b);
    return ok ? 0 : -1;
}

/* Files of a PFS0 (.nsp, .cnmt.nca) or HFS0 (.xci) at `at`; *out is malloc'ed. */
static int nca_list(const nca_part_t* p, long long at, nca_file_t** out) {
    unsigned char h[16];
    *out = NULL;
    if (nca_read(p, at, h, 16) != 0) return 0;
    int hfs = !memcmp(h, "HFS0", 4);
    uint32_t n = nca_u32(h + 4), names = nca_u32(h + 8);
    int entry = hfs ? 0x40 : 0x18;
    if ((!hfs && memcmp(h, "PFS0", 4)) || !n || n > 4096 || names > 1u << 20) return 0;
    int len = (int)n * entry + (int)names;
    unsigned char* b = malloc((size_t)len + 1);
    nca_file_t* f = calloc(n, sizeof *f);
    if (!b || !f || nca_read(p, at + 16, b, len) != 0) {
        free(b);
        free(f);
        return 0;
    }
    b[len] = 0;
    for (uint32_t i = 0; i < n; i++) {
        const unsigned char* e = b + i * (uint32_t)entry;
        uint32_t name = nca_u32(e + 16);
        f[i].off = at + 16 + len + nca_u64(e);
        f[i].size = nca_u64(e + 8);
        if (name < names) snprintf(f[i].name, sizeof f[i].name, "%s", (const char*)b + n * (uint32_t)entry + name);
    }
    free(b);
    *out = f;
    return (int)n;
}

static int nca_ends(const char* s, const char* suffix) {
    size_t n = strlen(s), m = strlen(suffix);
    return n >= m && !strcasecmp(s + n - m, suffix);
}

static int nca_header(int fd, long long off, const nca_keys_t* k, unsigned char h[0xC00]) {
    unsigned char raw[0xC00];
    if (!k->has_header || pread(fd, raw, sizeof raw, off) != (ssize_t)sizeof raw) return -1;
    for (int s = 0; s < 6; s++) {
        unsigned char iv[16] = {0};
        iv[15] = (unsigned char)s;
        if (nca_aes(EVP_aes_128_xts(), k->header, iv, raw + s * 0x200, h + s * 0x200, 0x200) != 0) return -1;
    }
    return memcmp(h + 0x200, "NCA3", 4) ? -1 : 0;
}

/* First section of an NCA, positioned where its file system starts. */
static int nca_section(int fd, long long off, const unsigned char* h, const nca_keys_t* k, const nca_file_t* files, int n,
                       nca_part_t* p) {
    static const unsigned char NONE[16];
    const unsigned char* fs = h + 0x400;
    int gen = h[0x206] > h[0x220] ? h[0x206] : h[0x220], rev = gen ? gen - 1 : 0, area = h[0x207];
    long long start = (long long)nca_u32(h + 0x240) * 0x200, data;
    uint32_t layers;
    if (fs[3] == 3 || fs[3] == 6) { /* RomFS: integrity levels */
        layers = nca_u32(fs + 0x14);
        if (layers < 2 || layers > 7) return -1;
        data = nca_u64(fs + 0x18 + (layers - 2) * 0x18);
    } else if (fs[3] == 2 || fs[3] == 5) { /* PFS0: hash table, then data */
        layers = nca_u32(fs + 0x2C);
        if (layers < 1 || layers > 5) return -1;
        data = nca_u64(fs + 0x30 + (layers - 1) * 0x10);
    } else return -1;
    if (data < 0 || data > 1LL << 40) return -1;
    memset(p, 0, sizeof *p);
    p->fd = fd;
    p->base = off + start + data;
    p->ctr = start + data;
    if (fs[4] == 1) return p->base & 15 ? -1 : 0;
    if ((fs[4] != 3 && fs[4] != 5) || rev >= 32 || (p->ctr & 15)) return -1;
    p->encrypted = 1;
    for (int i = 0; i < 8; i++) p->iv[i] = fs[0x147 - i];
    if (!memcmp(h + 0x230, NONE, 16))
        return area < 3 && (k->has_area[area] >> rev & 1)
                   ? nca_aes(EVP_aes_128_ecb(), k->area[area][rev], NULL, h + 0x320, p->key, 16)
                   : -1;
    char want[40];
    for (int i = 0; i < 16; i++) snprintf(want + i * 2, 3, "%02x", h[0x230 + i]);
    strcpy(want + 32, ".tik");
    for (int i = 0; i < n; i++) {
        unsigned char sig[4], key[16];
        if (strcasecmp(files[i].name, want) || !(k->has_title >> rev & 1)) continue;
        if (pread(fd, sig, 4, files[i].off) != 4 || (nca_u32(sig) != 0x10004 && nca_u32(sig) != 0x10001)) return -1;
        if (pread(fd, key, 16, files[i].off + 0x180) != 16) return -1;
        return nca_aes(EVP_aes_128_ecb(), k->title[rev], NULL, key, p->key, 16);
    }
    return -1;
}

/* Copies a name if it is UTF-8 text; line breaks become spaces. */
static int nca_text(const unsigned char* in, size_t max, char* out, size_t cap) {
    size_t n = 0;
    for (size_t i = 0; i < max && in[i];) {
        int len = in[i] < 0x80 ? 1 : in[i] >= 0xC2 && in[i] < 0xE0 ? 2 : (in[i] & 0xF0) == 0xE0 ? 3 : in[i] >= 0xF0 && in[i] < 0xF5 ? 4 : 0;
        if (!len || i + (size_t)len > max || in[i] == 0x7F) return 0;
        for (int k = 1; k < len; k++)
            if ((in[i + (size_t)k] & 0xC0) != 0x80) return 0;
        if (n + (size_t)len >= cap) break;
        if (in[i] < 0x20) out[n++] = ' ';
        else
            for (int k = 0; k < len; k++) out[n++] = (char)in[i + (size_t)k];
        i += (size_t)len;
    }
    while (n && out[n - 1] == ' ') n--;
    out[n] = 0;
    return n > 0;
}

/* Name in the control.nacp of a control NCA; the first language comes first. */
static int nca_control_title(const nca_part_t* p, char* out, size_t cap) {
    unsigned char h[0x50];
    if (nca_read(p, 0, h, sizeof h) != 0) return 0;
    long long meta = nca_u64(h + 0x38), size = nca_u64(h + 0x40), data = nca_u64(h + 0x48), at = -1;
    if (size < 0x20 || size > 1 << 20 || data < 0) return 0;
    unsigned char* b = malloc((size_t)size);
    if (b && nca_read(p, meta, b, (int)size) == 0)
        for (long long i = 0; at < 0 && i + 0x20 <= size;) {
            uint32_t len = nca_u32(b + i + 0x1C);
            if (len > size - i - 0x20) break;
            if (len == 12 && !strncasecmp((const char*)b + i + 0x20, "control.nacp", 12) && nca_u64(b + i + 0x10) >= 0x4000)
                at = nca_u64(b + i + 8);
            i += 0x20 + ((len + 3) & ~3u);
        }
    free(b);
    unsigned char* nacp = malloc(0x4000);
    const int big = 0x300 * 32;
    unsigned char* names = NULL;
    int ok = 0, count = 16;
    if (nacp && at >= 0 && nca_read(p, data + at, nacp, 0x4000) == 0) {
        const unsigned char* list = nacp;
        if (nacp[0x3215] == 1) { /* newer games: the names are raw deflate */
            z_stream z;
            memset(&z, 0, sizeof z);
            names = calloc(1, (size_t)big);
            z.next_in = nacp + 2;
            z.avail_in = (uInt)(nacp[0] | nacp[1] << 8);
            z.next_out = names;
            z.avail_out = (uInt)big;
            count = 0;
            if (names && z.avail_in <= 0x2FFE && inflateInit2(&z, -MAX_WBITS) == Z_OK) {
                if (inflate(&z, Z_FINISH) == Z_STREAM_END) count = (int)(z.total_out / 0x300);
                inflateEnd(&z);
            }
            list = names;
        }
        for (int i = 0; i < count && !ok; i++) ok = nca_text(list + i * 0x300, 0x200, out, cap);
    }
    free(names);
    free(nacp);
    return ok;
}

/* The 16-digit id a name has at p ("0100...", any case), 0 when it is not one. */
static unsigned long long nca_name_id(const char* p) {
    char hex[17];
    snprintf(hex, sizeof hex, "%s", p);
    return strspn(hex, "0123456789abcdefABCDEF") == 16 && !strncmp(hex, "01", 2) ? strtoull(hex, NULL, 16) : 0;
}

/* Fills *id and title with what the file says ("" / 0 when it cannot be read).
   Without keys only the id of a package with a ticket can be known. When a file
   holds a game with its update or DLC, the game wins. */
static void nca_identify(const char* path, const char* keys_path, unsigned long long* id, char* title, size_t cap) {
    *id = 0;
    title[0] = 0;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return;
    nca_part_t file = {.fd = fd};
    unsigned char m[0x138];
    nca_file_t* files = NULL;
    int n = 0;
    if (nca_read(&file, 0, m, 4) == 0 && !memcmp(m, "PFS0", 4)) n = nca_list(&file, 0, &files);
    for (int key_area = 0; key_area < 2 && !files; key_area++) { /* some .xci start with 0x1000 bytes of keys */
        file.base = key_area * 0x1000;
        if (nca_read(&file, 0, m, sizeof m) != 0 || memcmp(m + 0x100, "HEAD", 4)) continue;
        nca_file_t* parts = NULL;
        int count = nca_list(&file, nca_u64(m + 0x130), &parts);
        for (int i = 0; i < count && !files; i++)
            if (!strcmp(parts[i].name, "secure")) n = nca_list(&file, parts[i].off, &files);
        free(parts);
        for (int i = 0; i < n; i++) files[i].off += file.base;
    }
    nca_keys_t* keys = files ? malloc(sizeof *keys) : NULL;
    if (keys) nca_load_keys(keys_path, keys);
    unsigned long long ticket = 0;
    int headers = 0;
    for (int i = 0; keys && i < n; i++) {
        unsigned char h[0xC00];
        nca_part_t p;
        if (strlen(files[i].name) == 36 && nca_ends(files[i].name, ".tik")) {
            unsigned long long t = nca_name_id(files[i].name);
            if (t && (!ticket || !(t & 0xFFF))) ticket = t;
        }
        /* a DLC collection can hold hundreds of NCAs: the first ones are enough */
        if (!nca_ends(files[i].name, ".nca") || headers >= 64) continue;
        int meta = nca_ends(files[i].name, ".cnmt.nca");
        if (meta ? *id && !(*id & 0xFFF) : title[0] != 0) continue;
        headers++;
        if (nca_header(fd, files[i].off, keys, h) != 0 || h[0x205] != (meta ? 1 : 2)) continue;
        if (nca_section(fd, files[i].off, h, keys, files, n, &p) != 0) continue;
        if (!meta) {
            if (!nca_control_title(&p, title, cap)) title[0] = 0;
            continue;
        }
        nca_file_t* inner = NULL;
        int count = nca_list(&p, 0, &inner);
        for (int k = 0; k < count; k++) { /* Application_0100....cnmt, Patch_..., AddOnContent_... */
            const char* us = strchr(inner[k].name, '_');
            unsigned long long t = us ? nca_name_id(us + 1) : 0;
            if (t && (!*id || !(t & 0xFFF))) *id = t;
        }
        free(inner);
    }
    if (!*id) *id = ticket;
    free(keys);
    free(files);
    close(fd);
}
