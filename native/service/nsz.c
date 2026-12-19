// Ported from OdobGames/switch-store (GPL-3.0, commit f492a8f).
// NSZ -> NSP converter (console side). An .nsz is a PFS0 whose .nca files were
// replaced by .ncz (zstd-compressed, CTR-decrypted). Eglantine only loads plain
// .nsp/.xci/.nup, so every .nsz that Switch Store downloads is rebuilt into a
// normal NSP here: .ncz sections are decompressed (zstd, solid or NCZBLOCK) and
// re-encrypted with the AES-CTR key/counter stored inside the NCZ itself, so no
// prod.keys are needed for the conversion.
#include "svc.h"
#include <openssl/evp.h>
#include <zstd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <errno.h>

#define NCA_HDR 0x4000
#define IOBUF (1u << 20)

typedef struct {
    uint64_t off, size, ctype;
    uint8_t key[16], ctr[16];
} sect_t;

typedef struct {
    FILE* out;
    sect_t* sec;
    int nsec;
    int cur;      /* section index the cipher is set up for, -1 none */
    uint64_t abs; /* absolute offset inside the NCA */
    EVP_CIPHER_CTX* ctx;
    uint8_t* tmp;
    volatile int* cancel;
    volatile long long* done;
} emit_t;

static uint64_t rd64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = (v << 8) | p[i];
    return v;
}
static uint32_t rd32(const uint8_t* p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void wr64(uint8_t* p, uint64_t v) { for (int i = 0; i < 8; i++) { p[i] = (uint8_t)v; v >>= 8; } }
static void wr32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; i++) { p[i] = (uint8_t)v; v >>= 8; } }

static int fseek64(FILE* f, uint64_t off) { return fseeko(f, (off_t)off, SEEK_SET); }

static int emit(emit_t* e, const uint8_t* data, size_t len) {
    while (len > 0) {
        if (e->cancel && *e->cancel) return -1;
        int idx = -1;
        for (int i = 0; i < e->nsec; i++) {
            if (e->abs >= e->sec[i].off && e->abs < e->sec[i].off + e->sec[i].size) { idx = i; break; }
            if (e->abs < e->sec[i].off) break;
        }
        size_t chunk = len;
        int enc = 0;
        if (idx >= 0) {
            uint64_t left = e->sec[idx].off + e->sec[idx].size - e->abs;
            if (chunk > left) chunk = (size_t)left;
            enc = (e->sec[idx].ctype == 3 || e->sec[idx].ctype == 4);
        } else {
            /* gap before the next section: raw bytes */
            for (int i = 0; i < e->nsec; i++) {
                if (e->sec[i].off > e->abs) {
                    uint64_t gap = e->sec[i].off - e->abs;
                    if (chunk > gap) chunk = (size_t)gap;
                    break;
                }
            }
        }
        const uint8_t* src = data;
        if (enc) {
            if (e->cur != idx || !e->ctx) {
                uint8_t iv[16];
                memcpy(iv, e->sec[idx].ctr, 8);
                uint64_t blk = e->abs >> 4;
                for (int i = 7; i >= 0; i--) { iv[8 + i] = (uint8_t)blk; blk >>= 8; }
                if (e->ctx) EVP_CIPHER_CTX_free(e->ctx);
                e->ctx = EVP_CIPHER_CTX_new();
                if (!e->ctx || EVP_EncryptInit_ex(e->ctx, EVP_aes_128_ctr(), NULL, e->sec[idx].key, iv) != 1) return -1;
                e->cur = idx;
            }
            int outl = 0;
            if (EVP_EncryptUpdate(e->ctx, e->tmp, &outl, data, (int)chunk) != 1 || (size_t)outl != chunk) return -1;
            src = e->tmp;
        }
        if (fwrite(src, 1, chunk, e->out) != chunk) return -1;
        e->abs += chunk;
        data += chunk;
        len -= chunk;
        if (e->done) *e->done += (long long)chunk;
    }
    return 0;
}

/* Reads the NCZ section table at entry start. Returns decompressed NCA size or 0. */
static uint64_t ncz_info(FILE* in, uint64_t base, uint64_t esize, sect_t** secs, int* nsec, uint64_t* body_off) {
    uint8_t h[16];
    if (esize < NCA_HDR + 16) return 0;
    if (fseek64(in, base + NCA_HDR) != 0 || fread(h, 1, 16, in) != 16) return 0;
    if (memcmp(h, "NCZSECTN", 8) != 0) return 0;
    uint64_t n = rd64(h + 8);
    if (n == 0 || n > 64) return 0;
    sect_t* s = calloc((size_t)n, sizeof *s);
    if (!s) return 0;
    uint64_t end = 0;
    for (uint64_t i = 0; i < n; i++) {
        uint8_t b[0x40];
        if (fread(b, 1, sizeof b, in) != sizeof b) { free(s); return 0; }
        s[i].off = rd64(b);
        s[i].size = rd64(b + 8);
        s[i].ctype = rd64(b + 16);
        memcpy(s[i].key, b + 32, 16);
        memcpy(s[i].ctr, b + 48, 16);
        if (s[i].off + s[i].size > end) end = s[i].off + s[i].size;
    }
    *secs = s;
    *nsec = (int)n;
    *body_off = NCA_HDR + 16 + n * 0x40;
    return end < NCA_HDR ? NCA_HDR : end;
}

static int convert_ncz(FILE* in, uint64_t base, uint64_t esize, emit_t* e, char* err, size_t errcap) {
    sect_t* secs = NULL;
    int nsec = 0;
    uint64_t body = 0;
    uint64_t total = ncz_info(in, base, esize, &secs, &nsec, &body);
    if (!total) { snprintf(err, errcap, "bad NCZ section table"); return -1; }
    e->sec = secs;
    e->nsec = nsec;
    e->cur = -1;
    e->abs = 0;
    if (e->ctx) { EVP_CIPHER_CTX_free(e->ctx); e->ctx = NULL; }

    int rc = -1;
    uint8_t* ib = malloc(IOBUF);
    uint8_t* ob = malloc(ZSTD_DStreamOutSize() > IOBUF ? ZSTD_DStreamOutSize() : IOBUF);
    ZSTD_DCtx* dctx = ZSTD_createDCtx();
    if (!ib || !ob || !dctx) { snprintf(err, errcap, "out of memory"); goto out; }

    /* raw NCA header */
    if (fseek64(in, base) != 0 || fread(ib, 1, NCA_HDR, in) != NCA_HDR) { snprintf(err, errcap, "short NCZ header"); goto out; }
    if (fwrite(ib, 1, NCA_HDR, e->out) != NCA_HDR) { snprintf(err, errcap, "disk write failed"); goto out; }
    e->abs = NCA_HDR;
    if (e->done) *e->done += NCA_HDR;

    uint64_t pos = base + body, endpos = base + esize;
    uint8_t bh[0x18];
    int blockmode = 0;
    if (fseek64(in, pos) == 0 && fread(bh, 1, 8, in) == 8 && !memcmp(bh, "NCZBLOCK", 8)) blockmode = 1;

    if (blockmode) {
        uint8_t hd[16];
        if (fread(hd, 1, 16, in) != 16) { snprintf(err, errcap, "bad NCZBLOCK"); goto out; }
        uint32_t bexp = hd[3];
        uint32_t nblk = rd32(hd + 4);
        uint64_t dsize = rd64(hd + 8);
        if (bexp < 14 || bexp > 26 || nblk == 0 || nblk > (1u << 24)) { snprintf(err, errcap, "bad NCZBLOCK header"); goto out; }
        uint32_t* cs = malloc(sizeof(uint32_t) * nblk);
        if (!cs) { snprintf(err, errcap, "out of memory"); goto out; }
        for (uint32_t i = 0; i < nblk; i++) {
            uint8_t w[4];
            if (fread(w, 1, 4, in) != 4) { free(cs); snprintf(err, errcap, "bad NCZBLOCK list"); goto out; }
            cs[i] = rd32(w);
        }
        uint64_t bsz = 1ull << bexp;
        uint8_t* cbuf = malloc(bsz + 64);
        uint8_t* dbuf = malloc(bsz);
        if (!cbuf || !dbuf) { free(cs); free(cbuf); free(dbuf); snprintf(err, errcap, "out of memory"); goto out; }
        uint64_t remaining = dsize;
        int bad = 0;
        for (uint32_t i = 0; i < nblk && !bad; i++) {
            uint64_t want = remaining < bsz ? remaining : bsz;
            if (cs[i] > bsz + 64 || fread(cbuf, 1, cs[i], in) != cs[i]) { bad = 1; snprintf(err, errcap, "short NCZ block"); break; }
            const uint8_t* outp;
            size_t outn;
            if (cs[i] >= want) { outp = cbuf; outn = (size_t)want; }
            else {
                size_t r = ZSTD_decompressDCtx(dctx, dbuf, (size_t)want, cbuf, cs[i]);
                if (ZSTD_isError(r) || r != want) { bad = 1; snprintf(err, errcap, "zstd: %s", ZSTD_isError(r) ? ZSTD_getErrorName(r) : "size mismatch"); break; }
                outp = dbuf; outn = r;
            }
            if (emit(e, outp, outn) != 0) { bad = 1; snprintf(err, errcap, (e->cancel && *e->cancel) ? "cancelled" : "disk write failed"); break; }
            remaining -= want;
        }
        free(cs); free(cbuf); free(dbuf);
        if (bad) goto out;
    } else {
        if (fseek64(in, pos) != 0) { snprintf(err, errcap, "seek failed"); goto out; }
        uint64_t left = endpos - pos;
        ZSTD_inBuffer zin = {ib, 0, 0};
        size_t obsz = ZSTD_DStreamOutSize() > IOBUF ? ZSTD_DStreamOutSize() : IOBUF;
        int finished = 0;
        while (!finished) {
            if (zin.pos == zin.size) {
                size_t n = left < IOBUF ? (size_t)left : IOBUF;
                if (n == 0) break;
                if (fread(ib, 1, n, in) != n) { snprintf(err, errcap, "short NCZ stream"); goto out; }
                left -= n;
                zin.size = n;
                zin.pos = 0;
            }
            while (zin.pos < zin.size) {
                ZSTD_outBuffer zout = {ob, obsz, 0};
                size_t r = ZSTD_decompressStream(dctx, &zout, &zin);
                if (ZSTD_isError(r)) { snprintf(err, errcap, "zstd: %s", ZSTD_getErrorName(r)); goto out; }
                if (zout.pos && emit(e, ob, zout.pos) != 0) {
                    snprintf(err, errcap, (e->cancel && *e->cancel) ? "cancelled" : "disk write failed");
                    goto out;
                }
                if (r == 0 && left == 0 && zin.pos == zin.size) { finished = 1; break; }
            }
        }
    }
    if (e->abs != total) {
        snprintf(err, errcap, "NCZ size mismatch (%llu/%llu)", (unsigned long long)e->abs, (unsigned long long)total);
        goto out;
    }
    rc = 0;
out:
    free(ib);
    free(ob);
    if (dctx) ZSTD_freeDCtx(dctx);
    if (e->ctx) { EVP_CIPHER_CTX_free(e->ctx); e->ctx = NULL; }
    free(secs);
    e->sec = NULL;
    e->nsec = 0;
    return rc;
}

int nsz_to_nsp(const char* in_path, const char* out_path, volatile int* cancel, volatile long long* done,
               char* err, size_t errcap) {
    int rc = -1;
    FILE* in = fopen(in_path, "rb");
    FILE* out = NULL;
    uint8_t* hdr = NULL;
    uint8_t* nh = NULL;
    uint64_t* newsz = NULL;
    uint8_t* iobuf = NULL;
    emit_t em;
    memset(&em, 0, sizeof em);
    if (!in) { snprintf(err, errcap, "cannot open %s", in_path); return -1; }
    uint8_t h[16];
    if (fread(h, 1, 16, in) != 16 || memcmp(h, "PFS0", 4) != 0) { snprintf(err, errcap, "not a PFS0/NSZ file"); goto out; }
    uint32_t n = rd32(h + 4), strsz = rd32(h + 8);
    if (n == 0 || n > 4096 || strsz > (1u << 20)) { snprintf(err, errcap, "bad PFS0 header"); goto out; }
    size_t hsz = 16 + (size_t)n * 0x18 + strsz;
    hdr = malloc(hsz);
    nh = malloc(hsz);
    newsz = calloc(n, sizeof(uint64_t));
    iobuf = malloc(IOBUF);
    em.tmp = malloc(IOBUF > ZSTD_DStreamOutSize() ? IOBUF : ZSTD_DStreamOutSize());
    if (!hdr || !nh || !newsz || !iobuf || !em.tmp) { snprintf(err, errcap, "out of memory"); goto out; }
    memcpy(hdr, h, 16);
    if (fread(hdr + 16, 1, hsz - 16, in) != hsz - 16) { snprintf(err, errcap, "short PFS0 header"); goto out; }
    memcpy(nh, hdr, hsz);
    const char* strtab = (const char*)hdr + 16 + (size_t)n * 0x18;

    uint64_t newoff = 0;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t* ent = hdr + 16 + (size_t)i * 0x18;
        uint64_t off = rd64(ent), size = rd64(ent + 8);
        uint32_t no = rd32(ent + 16);
        if (no >= strsz) { snprintf(err, errcap, "bad PFS0 name"); goto out; }
        const char* name = strtab + no;
        uint64_t sz = size;
        if (ends_ci(name, ".ncz")) {
            sect_t* s = NULL;
            int ns = 0;
            uint64_t bo = 0;
            sz = ncz_info(in, hsz + off, size, &s, &ns, &bo);
            free(s);
            if (!sz) { snprintf(err, errcap, "bad NCZ entry %s", name); goto out; }
            char* nm = (char*)nh + 16 + (size_t)n * 0x18 + no;
            size_t nl = strlen(nm);
            if (nl >= 4) memcpy(nm + nl - 4, ".nca", 4);
        }
        newsz[i] = sz;
        uint8_t* ne = nh + 16 + (size_t)i * 0x18;
        wr64(ne, newoff);
        wr64(ne + 8, sz);
        wr32(ne + 16, no);
        newoff += sz;
    }

    out = fopen(out_path, "wb");
    if (!out) { snprintf(err, errcap, "cannot write %s (%d)", out_path, errno); goto out; }
    setvbuf(out, NULL, _IOFBF, 4u << 20);
    if (fwrite(nh, 1, hsz, out) != hsz) { snprintf(err, errcap, "disk write failed"); goto out; }
    em.out = out;
    em.cancel = cancel;
    em.done = done;

    for (uint32_t i = 0; i < n; i++) {
        if (cancel && *cancel) { snprintf(err, errcap, "cancelled"); goto out; }
        const uint8_t* ent = hdr + 16 + (size_t)i * 0x18;
        uint64_t off = rd64(ent), size = rd64(ent + 8);
        const char* name = strtab + rd32(ent + 16);
        if (ends_ci(name, ".ncz")) {
            if (convert_ncz(in, hsz + off, size, &em, err, errcap) != 0) goto out;
        } else {
            if (fseek64(in, hsz + off) != 0) { snprintf(err, errcap, "seek failed"); goto out; }
            uint64_t left = size;
            while (left) {
                size_t c = left < IOBUF ? (size_t)left : IOBUF;
                if (fread(iobuf, 1, c, in) != c) { snprintf(err, errcap, "short read"); goto out; }
                if (fwrite(iobuf, 1, c, out) != c) { snprintf(err, errcap, "disk write failed"); goto out; }
                if (done) *done += (long long)c;
                left -= c;
            }
        }
    }
    if (fflush(out) != 0) { snprintf(err, errcap, "disk write failed"); goto out; }
    fsync(fileno(out));
    rc = 0;
out:
    if (out) fclose(out);
    if (rc != 0 && out_path) unlink(out_path);
    if (in) fclose(in);
    free(hdr); free(nh); free(newsz); free(iobuf); free(em.tmp);
    return rc;
}
