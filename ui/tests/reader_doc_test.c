/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The Reader's document (reader_doc.c) through its interface, with an in-memory file and a fake view.
 * Inputs stay outside the repo:
 *   READER_BOOK=<a real converted book (.md)>   READER_SPEC=<folder of CommonMark spec examples, NNN.md>
 *   READER_STORE_DIR=<an empty scratch folder>  READER_DOC2=<optional second document>
 * The fake view lays each segment out from the file's own bytes: every non-blank source line is a row, wrapped every
 * fv_wrap bytes, a heading line twice as tall; so a shown row is a byte range of the file and the tests can check that
 * the pages, read in either direction, show every non-blank byte exactly once and never a row in part.
 * Checks: 1 the segment texts the view is given render, joined, as the whole file (md4c events; not with the small
 *   budgets, whose forced cuts change rendering by design); 2 Next to the end shows every row once, no row cut, no short
 *   page but the last; Next then Previous returns to the same page, across seams too; 3 Previous from the end to the
 *   start (through remembered seams, then searches) shows every row once; 4 a saved page reopens as the same page and
 *   Previous from it continues without a gap; 5 the position file: bounded, damaged lines skipped, an unreadable file
 *   never overwritten, an unchanged page not rewritten, a replaced file starts from the beginning; 6 nothing is read
 *   while a page is just shown, and Next cancels a pending search; 7 the last-read book and each book's progress, read
 *   without opening it (unread, started, finished), a saved page kept when the page height changes, and a save during a
 *   chunk load keeping the page that was on screen; 8 hostile files: a long spaceless line of multi-byte characters
 *   (every cut on a character boundary), NUL bytes (none reaches the renderer), thousands of tiny lines (no chunk over
 *   the line cap, searched chunks included); 9 a saved page reopened under another layout (narrower, wider or taller
 *   rows, or a position saved by reader-5 with no layout key) starts at the top of the block that held its first line.
 * Built twice: with the shipping budgets, and with small ones (READER_SMALL) so seams, forced cuts, ring overflow and
 * searches happen all the time. */
#include "../reader_doc_int.h"
#include "../reader_store.h"
#include "../vendor/lv_markdown/deps/md4c/md4c.h"
#include <assert.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef RD_SEAMS
#define RD_SEAMS 16                 /* as reader_doc.c; for the budget line only */
#endif
#define FV_GAP 2
#define FV_SEG 6
#define FV_ROOM 125

static int fv_wrap = 40, fv_rowh = 10;   /* the fake view's layout: bytes per row, row height */
static int fails;
#define CHECK(name, cond) do{ int ok_ = (cond); printf("%s %s\n", ok_ ? "PASS" : "FAIL", name); if(!ok_) fails++; }while(0)

/* ---- the file ---- */
typedef struct { char *p; size_t n; long reads; } mem_t;
static mem_t M;
static int mem_read(void *ctx, off_t off, char *buf, size_t n){
    mem_t *m = ctx; m->reads++;
    if(off < 0 || (size_t)off + n > m->n) return RDOC_E_READ;
    memcpy(buf, m->p + off, n); return (int)n;
}
static int load(const char *path, mem_t *m){
    FILE *f = fopen(path, "rb"); if(!f) return 0;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    m->p = malloc((size_t)n + 1); assert(m->p);
    m->n = fread(m->p, 1, (size_t)n, f); fclose(f); m->p[m->n] = 0; m->reads = 0;
    return (long)m->n == n;
}

/* ---- the fake view ---- */
typedef struct { off_t a, b; } frow_t;              /* the bytes a row shows */
static struct {
    rdoc_row_t *rr; frow_t *fr; int n, cap;
    int32_t y, seg_top[RDOC_SEGS], seg_bot[RDOC_SEGS]; int nseg;
    int steps; int32_t T, h; int shown;
    struct rec { off_t src; uint32_t len; char *txt; size_t n; } *rec; int nrec, crec;   /* segment texts given */
    int32_t *bt; off_t *bs; int nblk, cblk; int sb[RDOC_SEGS + 1];   /* blocks: top, first source byte; first block of each segment */
    int record;
    int chunk_lines, max_lines, nul_seen, bad_bound;   /* lines given since the last clear, the most in one chunk; a NUL
                                                        * in a text given; a segment not on UTF-8 character boundaries */
} V;
static void fv_row(off_t a, off_t b, int32_t h){
    if(V.n == V.cap){ V.cap = V.cap ? V.cap * 2 : 256; V.rr = realloc(V.rr, sizeof *V.rr * V.cap); V.fr = realloc(V.fr, sizeof *V.fr * V.cap); assert(V.rr && V.fr); }
    V.rr[V.n].top = V.y; V.rr[V.n].bot = V.y + h; V.fr[V.n].a = a; V.fr[V.n].b = b; V.n++;
    V.y += h + FV_GAP;
}
static void fv_blk(int32_t top, off_t start){
    if(V.nblk == V.cblk){ V.cblk = V.cblk ? V.cblk * 2 : 256; V.bt = realloc(V.bt, sizeof *V.bt * V.cblk); V.bs = realloc(V.bs, sizeof *V.bs * V.cblk); assert(V.bt && V.bs); }
    V.bt[V.nblk] = top; V.bs[V.nblk] = start; V.nblk++;
}
static int is_cont(off_t q){ return q < (off_t)M.n && ((unsigned char)M.p[q] & 0xC0) == 0x80; }
static void fv_clear(void *v){ (void)v; V.n = 0; V.y = 0; V.nseg = 0; V.chunk_lines = 0; V.nblk = 0; }
static int fv_append(void *v, const char *md, size_t n, off_t src, uint32_t len){
    (void)v;
    if(memchr(md, 0, n)) V.nul_seen++;
    if(is_cont(src) || is_cont(src + (off_t)len)) V.bad_bound++;
    for(off_t q = src; q < src + (off_t)len; q++) if(M.p[q] == '\n') V.chunk_lines++;
    if(V.chunk_lines + 1 > V.max_lines) V.max_lines = V.chunk_lines + 1;
    if(V.record){
        int k = 0; while(k < V.nrec && V.rec[k].src != src) k++;
        if(k == V.nrec){ if(V.nrec == V.crec){ V.crec = V.crec ? V.crec * 2 : 256; V.rec = realloc(V.rec, sizeof *V.rec * V.crec); assert(V.rec); } V.rec[V.nrec++].txt = NULL; }
        free(V.rec[k].txt); V.rec[k].src = src; V.rec[k].len = len; V.rec[k].txt = malloc(n + 1); assert(V.rec[k].txt); memcpy(V.rec[k].txt, md, n); V.rec[k].n = n;
    }
    if(V.nseg) V.y += FV_SEG - FV_GAP;
    V.seg_top[V.nseg] = V.y;
    V.sb[V.nseg] = V.nblk; int inblk = 0;
    off_t e = src + (off_t)len, p = src;
    while(p < e){
        off_t q = p; while(q < e && M.p[q] != '\n') q++;
        off_t s = p; while(s < q && (M.p[s] == ' ' || M.p[s] == '\t' || M.p[s] == '\r')) s++;
        if(s < q){
            if(!inblk){ fv_blk(V.y, p); inblk = 1; }
            int32_t h = M.p[s] == '#' ? 2 * fv_rowh : fv_rowh;
            for(off_t w = p; w < q; w += fv_wrap) fv_row(w, w + fv_wrap < q ? w + fv_wrap : q, h);
        } else inblk = 0;
        p = q + 1;
    }
    V.seg_bot[V.nseg] = V.y > V.seg_top[V.nseg] ? V.y - FV_GAP : V.y;
    V.nseg++;
    return 0;
}
static int fv_end(void *v){ (void)v; V.y += FV_SEG - FV_GAP; fv_row(-1, -1, fv_rowh); return 0; }
static int fv_finish(void *v, rdoc_layout_t *o){
    (void)v; o->rows = V.rr; o->nrows = V.n; o->height = V.y > 0 ? V.y - FV_GAP : 0;
    V.sb[V.nseg] = V.nblk; o->blk_top = V.bt; o->seg_blk = V.sb;
    o->seg_top = V.seg_top; o->seg_bot = V.seg_bot; o->nseg = V.nseg; return 0;
}
static void fv_show(void *v, int32_t T, int32_t h){ (void)v; V.T = T; V.h = h; V.shown++; }
static void fv_steps(void *v, int on){ (void)v; V.steps = on; }
static void fv_destroy(void *v){ (void)v; }
static rdoc_view_t FV = { FV_ROOM, fv_clear, fv_append, fv_end, fv_finish, fv_show, fv_steps, fv_destroy, 4010 };   /* room: varied; key: see fv_layout */
static void fv_layout(int wrap, int rowh){ fv_wrap = wrap; fv_rowh = rowh; FV.key = wrap * 100 + rowh; }

static int last_ev = -1, last_err;
static void cb(void *ctx, rdoc_ev_t ev, int err){ (void)ctx; last_ev = (int)ev; last_err = err; }
static void pump(rdoc_t *d){ long guard = 0; while(V.steps){ rdoc_step(d); assert(++guard < 100000000); } }

/* ---- pages ---- */
typedef struct { off_t chunk; int32_t T, h; off_t first, last; int nrows; int32_t used, firsth; } page_t;   /* first/last: shown bytes */
static int cut_rows;
static page_t page_now(rdoc_t *d){
    page_t p; memset(&p, 0, sizeof p);
    rdoc_where(d, &p.chunk, &p.T, &p.h);
    p.first = -1; p.last = -1;
    for(int i = 0; i < V.n; i++){
        const rdoc_row_t *r = &V.rr[i];
        if(r->bot <= p.T || r->top >= p.T + p.h) continue;
        if(r->top < p.T || r->bot > p.T + p.h){ cut_rows++; continue; }
        if(!p.nrows) p.firsth = r->bot - r->top;
        if(V.fr[i].a >= 0){ if(p.first < 0) p.first = V.fr[i].a; p.last = V.fr[i].b; }
        p.used = r->bot - p.T; p.nrows++;
    }
    if(p.h > FV.room) cut_rows++;
    return p;
}
static int page_eq(page_t a, page_t b){ return a.chunk == b.chunk && a.T == b.T && a.h == b.h; }
/* the shown byte ranges, in reading order */
typedef struct { off_t a, b; } rng_t;
static rng_t *R; static int nR, cR;
static void take_rows(rdoc_t *d, int forward){
    off_t ch; int32_t T, h; rdoc_where(d, &ch, &T, &h);
    int s = nR;
    for(int i = 0; i < V.n; i++){
        const rdoc_row_t *r = &V.rr[i];
        if(r->top < T || r->bot > T + h || V.fr[i].a < 0) continue;
        if(nR == cR){ cR = cR ? cR * 2 : 4096; R = realloc(R, sizeof *R * cR); assert(R); }
        R[nR].a = V.fr[i].a; R[nR].b = V.fr[i].b; nR++;
    }
    if(!forward){                                            /* pages arrive last first: put this page's rows before the others */
        int k = nR - s; rng_t *tmp = malloc(sizeof *R * (k ? k : 1)); assert(tmp);
        memcpy(tmp, R + s, sizeof *R * k); memmove(R + k, R, sizeof *R * s); memcpy(R, tmp, sizeof *R * k); free(tmp);
    }
}
static int blank(char c){ return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }
/* the ranges, in order, are disjoint and cover every non-blank byte of [from, to) */
static int covers(off_t from, off_t to, const char *what){
    off_t p = from;
    for(int i = 0; i < nR; i++){
        if(R[i].a < p){ printf("  %s: bytes at %lld shown twice\n", what, (long long)R[i].a); return 0; }
        for(off_t q = p; q < R[i].a; q++) if(!blank(M.p[q])){ printf("  %s: byte %lld never shown\n", what, (long long)q); return 0; }
        p = R[i].b;
    }
    for(off_t q = p; q < to; q++) if(!blank(M.p[q])){ printf("  %s: byte %lld never shown (end)\n", what, (long long)q); return 0; }
    return 1;
}

static rdoc_t *open_mem(const char *key, int64_t mt, const char *store, int *err){
    rdoc_src_t s = { mem_read, &M, (off_t)M.n, mt, 0, key };
    rdoc_t *d = rdoc_open_with(&s, &FV, NULL, store, cb, NULL, err);
    if(d) pump(d);
    return d;
}
static off_t base_of(void){ return M.n >= 3 && (unsigned char)M.p[0] == 0xEF && (unsigned char)M.p[1] == 0xBB && (unsigned char)M.p[2] == 0xBF ? 3 : 0; }

/* ---- md4c ---- */
typedef struct { char *p; size_t n, cap; } sb_t;
static void sb_add(sb_t *b, const char *s, size_t n){
    if(b->n + n + 1 > b->cap){ b->cap = (b->n + n + 1) * 2; b->p = realloc(b->p, b->cap); assert(b->p); }
    memcpy(b->p + b->n, s, n); b->n += n; b->p[b->n] = 0;
}
static void sb_fmt(sb_t *b, const char *f, int a, int c){ char t[64]; int k = snprintf(t, sizeof t, f, a, c); sb_add(b, t, (size_t)k); }
static int ev_enter(MD_BLOCKTYPE t, void *d, void *u){
    sb_t *b = u; if(t == MD_BLOCK_DOC) return 0;
    int x = 0, y = 0;
    if(t == MD_BLOCK_H) x = (int)((MD_BLOCK_H_DETAIL *)d)->level;
    if(t == MD_BLOCK_OL){ x = (int)((MD_BLOCK_OL_DETAIL *)d)->start; y = ((MD_BLOCK_OL_DETAIL *)d)->is_tight; }
    if(t == MD_BLOCK_UL) y = ((MD_BLOCK_UL_DETAIL *)d)->is_tight;
    sb_fmt(b, "<B%d:%d", (int)t, x * 2 + y); return 0;
}
static int ev_leave(MD_BLOCKTYPE t, void *d, void *u){ (void)d; sb_t *b = u; if(t != MD_BLOCK_DOC) sb_fmt(b, ">B%d", (int)t, 0); return 0; }
static int sp_enter(MD_SPANTYPE t, void *d, void *u){ (void)d; sb_fmt(u, "<S%d", (int)t, 0); return 0; }
static int sp_leave(MD_SPANTYPE t, void *d, void *u){ (void)d; sb_fmt(u, ">S%d", (int)t, 0); return 0; }
static int ev_text(MD_TEXTTYPE t, const MD_CHAR *s, MD_SIZE n, void *u){ sb_fmt(u, "T%d:", (int)t, 0); sb_add(u, s, n); sb_add(u, "\x01", 1); return 0; }
static void record(const char *text, size_t n, sb_t *b){
    MD_PARSER p = { 0, 0, ev_enter, ev_leave, sp_enter, sp_leave, ev_text, NULL, NULL };   /* flags 0, as lv_markdown.c */
    assert(md_parse(text, (MD_SIZE)n, &p, b) == 0);
}
static int has_refdef(void){
    for(size_t i = 0; i < M.n; i++) if((i == 0 || M.p[i - 1] == '\n') && strstr(M.p + i, "]:") && memchr(M.p + i, '[', 4)) return 1;
    return 0;
}
/* 1 equal, 0 differ, -1 the recorded segments do not tile the file */
static int md_equal(void){
    sb_t whole = {0}, parts = {0};
    off_t p = base_of();
    while(p < (off_t)M.n){
        int k = 0; while(k < V.nrec && V.rec[k].src != p) k++;
        if(k == V.nrec || !V.rec[k].len){ free(parts.p); return -1; }
        record(V.rec[k].txt, V.rec[k].n, &parts);
        p += V.rec[k].len;
    }
    record(M.p + base_of(), M.n - (size_t)base_of(), &whole);
    int eq = whole.n == parts.n && (!whole.n || !memcmp(whole.p, parts.p, whole.n));
    free(whole.p); free(parts.p);
    return eq;
}
static void rec_clear(void){ for(int k = 0; k < V.nrec; k++) free(V.rec[k].txt); V.nrec = 0; }

/* ---- 2 and 3: forward and back ---- */
static int short_pages, seams_fwd;
static int run_doc(const char *label, int md, int verbose, int *md_eq, int *md_allowed, int *npages){
    int err; int before = fails;
    cut_rows = 0; short_pages = 0; seams_fwd = 0; nR = 0; rec_clear(); V.record = 1; (void)md;
    rdoc_t *d = open_mem(label, 1, NULL, &err);
    if(!d){ printf("FAIL %s: open (%d)\n", label, err); fails++; return 0; }
    int pages = 1, r;
    page_t cur = page_now(d); take_rows(d, 1);
    for(;;){
        r = rdoc_turn(d, 1);
        if(r == RDOC_AT_EDGE) break;
        if(r != RDOC_SHOWN && r != RDOC_PENDING){ printf("FAIL %s: Next returned %d\n", label, r); fails++; break; }
        if(r == RDOC_PENDING) seams_fwd++;
        pump(d);
        page_t nx = page_now(d);
        if(cur.chunk == nx.chunk && nx.nrows && nx.T + nx.firsth - cur.T <= FV.room) short_pages++;   /* the next page's first row would have fitted */
        /* Next then Previous comes back to the same page, and Next again to the same next page */
        r = rdoc_turn(d, -1); assert(r == RDOC_SHOWN || r == RDOC_PENDING || r == RDOC_FINDING); pump(d);
        page_t back = page_now(d);
        if(!page_eq(back, cur)){ printf("FAIL %s: Next then Previous at page %d: chunk %lld top %d, wanted chunk %lld top %d\n", label, pages,
                                         (long long)back.chunk, back.T, (long long)cur.chunk, cur.T); fails++; break; }
        r = rdoc_turn(d, 1); assert(r == RDOC_SHOWN || r == RDOC_PENDING); pump(d);
        page_t again = page_now(d);
        if(!page_eq(again, nx)){ printf("FAIL %s: Previous then Next at page %d differs\n", label, pages); fails++; break; }
        take_rows(d, 1);
        cur = nx; pages++;
    }
    if(md){
        int e = md_equal();
        if(e == 1) (*md_eq)++;
        else if(e == 0 && has_refdef()) (*md_allowed)++;                                                /* CommonMark 4.7 */
        else { printf("FAIL %s: segment texts %s\n", label, e < 0 ? "do not tile the file" : "render differently from the whole file"); fails++; }
    }
    if(!covers(base_of(), (off_t)M.n, "forward")){ printf("FAIL %s: forward rows\n", label); fails++; }
    if(cut_rows){ printf("FAIL %s: %d rows cut at a page edge\n", label, cut_rows); fails++; }
    /* back from the last page to the first (the segment records stay those of the forward pass) */
    V.record = 0;
    nR = 0; take_rows(d, 0);
    int back = 1, finds = 0;
    for(;;){
        r = rdoc_turn(d, -1);
        if(r == RDOC_AT_EDGE) break;
        if(r == RDOC_FINDING) finds++;
        else if(r != RDOC_SHOWN && r != RDOC_PENDING){ printf("FAIL %s: Previous returned %d\n", label, r); fails++; break; }
        pump(d);
        if(last_ev == RDOC_EV_ERROR || last_ev == RDOC_EV_FAILED){ printf("FAIL %s: Previous failed (%d)\n", label, last_err); fails++; break; }
        take_rows(d, 0); back++;
    }
    if(!covers(base_of(), (off_t)M.n, "backward")){ printf("FAIL %s: backward rows\n", label); fails++; }
    if(cut_rows){ printf("FAIL %s: %d rows cut at a page edge (backward)\n", label, cut_rows); fails++; }
    if(verbose) printf("  %s: %d pages forward (%d seams, %d short pages before the last), %d back (%d searches)\n",
                       label, pages, seams_fwd, short_pages, back, finds);
    rdoc_close(d);
    if(npages) *npages = pages;
    return fails == before;
}

/* the recorded segments tile [base, size): each starts where the one before ended */
static int tiles(void){
    off_t p = base_of();
    while(p < (off_t)M.n){
        int k = 0; while(k < V.nrec && V.rec[k].src != p) k++;
        if(k == V.nrec || !V.rec[k].len) return 0;
        p += V.rec[k].len;
    }
    return p == (off_t)M.n;
}
static void set_text(const char *t, size_t n){ free(M.p); M.p = malloc(n + 1); assert(M.p); memcpy(M.p, t, n); M.p[n] = 0; M.n = n; M.reads = 0; }

/* ---- 8: hostile files: a long line of multi-byte characters with no spaces; NUL bytes; thousands of tiny lines ---- */
static void hostile_tests(void){
    int eq = 0, allowed = 0;
    /* one line of 2-, 3- and 4-byte characters, no spaces, longer than two chunks */
    static const char *chars[] = { "\xC3\xA9", "\xE4\xB8\xAD", "\xF0\x9F\x98\x80" };
    size_t cap = 3 * RS_CHUNK_BYTES + 77, n = 0; char *t = malloc(cap + 8); assert(t);
    for(int i = 0; n < cap; i++){                                 /* 3-byte characters first: the first chunk's buffer */
        const char *c = n < RS_CHUNK_BYTES + 64 ? chars[1] : chars[(i / 7) % 3];   /* ends inside one (16384 % 3 = 1) */
        size_t k = strlen(c); memcpy(t + n, c, k); n += k;
    }
    t[n++] = '\n'; set_text(t, n); free(t);
    V.bad_bound = 0;
    int ok = run_doc("long multi-byte line", 0, 0, &eq, &allowed, NULL);
    CHECK("a long line of multi-byte characters: pages forward and back, every row once", ok);
    int tl = tiles();
    if(V.bad_bound || !tl) printf("  multi-byte line: %d segments off a character boundary; forward segments %s the file\n", V.bad_bound, tl ? "tile" : "do not tile");
    CHECK("... every chunk and segment starts and ends on a character boundary (both ways), and the forward ones tile the file", V.bad_bound == 0 && tl);
    /* NUL bytes inside paragraphs */
    static const char nul[] = "First line\0 after a NUL\n\nSecond \0\0 paragraph\n\n# Head\0ing\n";
    set_text(nul, sizeof nul - 1);
    V.nul_seen = 0;
    ok = run_doc("NUL bytes", 0, 0, &eq, &allowed, NULL);
    CHECK("NUL bytes: no text handed to the view holds one (each is a space), and every row is shown", ok && V.nul_seen == 0);
    /* many one- and two-byte lines, no blank lines: no clean cut anywhere */
    size_t m = 0, mcap = 6 * RS_CHUNK_BYTES; char *u = malloc(mcap + 4); assert(u);
    for(int i = 0; m < mcap; i++){ if(i % 2){ u[m++] = 'b'; u[m++] = 'b'; } else u[m++] = 'a'; u[m++] = '\n'; }
    set_text(u, m); free(u);
    V.max_lines = 0;
    ok = run_doc("tiny lines", 0, 1, &eq, &allowed, NULL);
    CHECK("thousands of tiny lines: pages forward and back (searches included), every row once, Next/Previous exact", ok);
    CHECK("... no chunk, searched ones included, holds more lines than the cap", V.max_lines > 1 && V.max_lines <= RS_CHUNK_LINES);
    printf("  tiny lines: at most %d lines in a chunk (cap %d)\n", V.max_lines, RS_CHUNK_LINES);
}

/* ---- 4: resume ---- */
static int resume(const char *store, int pages){
    int tested = 0, err;
    unlink(store);
    for(int k = 0; k < pages; k += pages / 9 + 1){
        rdoc_t *d = open_mem("/book.md", 7, store, &err); assert(d);
        for(int i = 0; i < k; i++){ int r = rdoc_turn(d, 1); if(r == RDOC_AT_EDGE) break; pump(d); }
        page_t want = page_now(d);
        assert(rdoc_close(d) == 0);
        d = open_mem("/book.md", 7, store, &err); assert(d && err == RDOC_OK);
        page_t got = page_now(d);
        if(got.first != want.first || got.last != want.last){ printf("  resume after %d pages: shows %lld-%lld, saved %lld-%lld\n", k,
                                                                     (long long)got.first, (long long)got.last, (long long)want.first, (long long)want.last); rdoc_close(d); return 0; }
        int r = rdoc_turn(d, -1);
        if(r != RDOC_AT_EDGE){
            pump(d);
            page_t pv = page_now(d);
            for(off_t q = pv.last; q < got.first; q++) if(!blank(M.p[q])){ printf("  resume after %d pages: Previous leaves byte %lld out\n", k, (long long)q); rdoc_close(d); return 0; }
            if(pv.last > got.first){ printf("  resume after %d pages: Previous repeats bytes\n", k); rdoc_close(d); return 0; }
        }
        rdoc_close(d); tested++;
    }
    printf("  resumed at %d saved pages\n", tested);
    return tested > 0;
}

/* ---- 9: a saved page reopened under another layout starts at the top of its block ---- */
/* the start of the block holding byte b in the resident layout: the last block start at or before b; -1 none */
static off_t fv_block_start(off_t b){
    off_t best = -1;
    for(int j = 0; j < V.nblk; j++) if(V.bs[j] <= b) best = V.bs[j];
    return best;
}
static int relayout(const char *store, int pages, int wrap2, int rowh2, int *moved){
    int tested = 0, err;
    for(int k = 1; k < pages; k += pages / 9 + 1){
        unlink(store); fv_layout(40, 10);
        rdoc_t *d = open_mem("/r.md", 1, store, &err); assert(d);
        for(int i = 0; i < k; i++){ int r = rdoc_turn(d, 1); if(r == RDOC_AT_EDGE) break; pump(d); }
        page_t want = page_now(d);
        off_t bs = want.first >= 0 ? fv_block_start(want.first) : -1;
        assert(rdoc_close(d) == 0);
        fv_layout(wrap2, rowh2);
        d = open_mem("/r.md", 1, store, &err); assert(d && err == RDOC_OK);
        int cut0 = cut_rows;
        page_t got = page_now(d);
        if(want.first >= 0){
            if(got.first != bs || cut_rows > cut0){
                printf("  layout %d x %d after %d pages: shows %lld, the block of the saved first line %lld began at %lld\n", wrap2, rowh2, k,
                       (long long)got.first, (long long)want.first, (long long)bs);
                rdoc_close(d); fv_layout(40, 10); return 0;
            }
            if(got.first != want.first) (*moved)++;
        }
        int r = rdoc_turn(d, -1);
        if(r != RDOC_AT_EDGE){
            pump(d);
            page_t pv = page_now(d);
            for(off_t q = pv.last; q < got.first; q++) if(!blank(M.p[q])){ printf("  layout %d x %d after %d pages: Previous leaves byte %lld out\n", wrap2, rowh2, k, (long long)q); rdoc_close(d); fv_layout(40, 10); return 0; }
            if(pv.last > got.first){ printf("  layout %d x %d after %d pages: Previous repeats bytes\n", wrap2, rowh2, k); rdoc_close(d); fv_layout(40, 10); return 0; }
        }
        rdoc_close(d); tested++;
    }
    fv_layout(40, 10);
    return tested;
}
static void hex_path(char *out, const char *s){ for(; *s; s++){ snprintf(out, 3, "%02X", (unsigned char)*s); out += 2; } *out = 0; }
/* a store with one hand-written line for /blocks.md, then open it under the live layout */
static void reader5_case(const char *store, const char *fields, const char *what){
    char hex[64], name[160]; int err; hex_path(hex, "/blocks.md");
    FILE *f = fopen(store, "w"); assert(f);
    fprintf(f, "#diskos-reader-v1\n%s\t%ld%s", hex, (long)M.n, fields); fclose(f);
    fv_layout(40, 10);
    rdoc_t *d = open_mem("/blocks.md", 1, store, &err);
    snprintf(name, sizeof name, "a reader-5 position (%s) opens at the top of its segment, never past it", what);
    CHECK(name, d && err == RDOC_OK && page_now(d).T == 0 && page_now(d).first == 0);
    if(d) rdoc_close(d);
}
static void block_tests(const char *store){
    char t[1024]; size_t n = 0; const size_t item_len = 90;   /* three rows each at 40 bytes a row: pages of two rows start inside items */
    n += (size_t)snprintf(t + n, sizeof t - n, "Intro line.\n\n");
    const char *items[] = { "one", "two", "three", "four" };
    char three_s[] = "- three"; size_t three = 0;
    for(int i = 0; i < 4; i++){
        if(i == 2) three = n;
        n += (size_t)snprintf(t + n, sizeof t - n, "- %s ", items[i]);
        memset(t + n, 'a' + i, item_len); n += item_len;
        n += (size_t)snprintf(t + n, sizeof t - n, "\n\n");
    }
    n += (size_t)snprintf(t + n, sizeof t - n, "End paragraph.\n");
    assert(!memcmp(t + three, three_s, sizeof three_s - 1));
    set_text(t, n);
    int err; unlink(store);
    FV.room = 2 * fv_rowh + FV_GAP; fv_layout(40, 10);
    rdoc_t *d = open_mem("/blocks.md", 1, store, &err); assert(d);
    int found = 0;
    for(int i = 0; i < 40 && !found; i++){
        page_t p = page_now(d);
        if(p.first > (off_t)three && p.first < (off_t)three + 8 + (off_t)item_len) found = 1;
        else { if(rdoc_turn(d, 1) == RDOC_AT_EDGE) break; pump(d); }
    }
    CHECK("a list in one segment: found a page that starts inside the third list item", found);
    assert(rdoc_close(d) == 0);
    fv_layout(25, 10);
    int cut0 = cut_rows;
    d = open_mem("/blocks.md", 1, store, &err); assert(d && err == RDOC_OK);
    CHECK("a page inside a list item reopens at that item's start after a layout change", page_now(d).first == (off_t)three && cut_rows == cut0);
    rdoc_close(d);
    reader5_case(store, "\t1\t0\t0\t0\t999999\t1\t500\n", "9 fields, no layout key");
    static rstore_t s;
    assert(rstore_load(&s, store) == 0);
    const rstore_ent_t *e = rstore_find(&s, "/blocks.md");
    CHECK("... and is written back with the layout key", e && e->key == FV.key);
    reader5_case(store, "\t1\t0\t0\t0\t999999\t1\n", "8 fields, no layout key");
    FV.room = FV_ROOM; fv_layout(40, 10);
    unlink(store);
}

/* ---- 5: the position file ---- */
static int lines_in(const char *path){ FILE *f = fopen(path, "r"); if(!f) return -1; int n = 0, c; while((c = fgetc(f)) != EOF) if(c == '\n') n++; fclose(f); return n; }
static void store_tests(const char *dir){
    char store[1024]; snprintf(store, sizeof store, "%s/diskos_reader.tsv", dir);
    unlink(store); int err;
    for(int i = 0; i < 52; i++){
        char key[64]; snprintf(key, sizeof key, "/tmp/sdcard/b\xC3\xA4%03d \t name.md", i);   /* UTF-8 and a tab in the name */
        rdoc_t *d = open_mem(key, 1, store, &err); assert(d);
        rdoc_turn(d, 1); pump(d);
        assert(rdoc_close(d) == 0);
    }
    CHECK("position file keeps at most 50 files", lines_in(store) == 1 + RSTORE_MAX);
    rdoc_t *d = open_mem("/tmp/sdcard/b\xC3\xA4" "000 \t name.md", 1, store, &err);
    CHECK("the least recently read file was dropped", d && err == RDOC_OK && page_now(d).T == 0 && page_now(d).chunk == base_of());
    rdoc_close(d);
    struct stat a, b;
    d = open_mem("/x.md", 1, store, &err); rdoc_turn(d, 1); pump(d);
    assert(rdoc_save(d) == 0); stat(store, &a);
    assert(rdoc_save(d) == 0); stat(store, &b);
    CHECK("an unchanged page is not written again", a.st_ino == b.st_ino && a.st_mtime == b.st_mtime);
    rdoc_close(d); stat(store, &b);
    CHECK("closing on an unchanged page does not write", a.st_ino == b.st_ino);
    d = open_mem("/x.md", 2, store, &err);
    CHECK("a replaced file (another time) starts from the beginning", d && err == RDOC_RESTARTED && page_now(d).T == 0 && page_now(d).chunk == base_of());
    rdoc_close(d);
    /* damaged lines are skipped and the good ones kept */
    FILE *f = fopen(store, "w"); assert(f);
    fputs("#diskos-reader-v1\nZZ\t1\t2\t3\t0\t0\t0\t1\n", f);
    for(int i = 0; i < 5000; i++) fputc('A', f);
    fputs("\n2F632E6D64\t10\t2\t3\t4\t5\t6\t7\t8\t9\n", f);                  /* /c.md: ten fields */
    fputs("2F642E6D64\t10\t2\t3\t4\t5\t6\t7\t8\t-1\t0\n", f);       /* /d.md: a negative layout key */
    fputs("2F662E6D64\t10\t2\t3\t4\t5\t6\t7\t8\t1\t2\t3\n", f);   /* /f.md: twelve fields */
    fputs("2F652E6D64\t10\t2\t3\t4\t5\t6\t7\t-1\t11624\t3\n", f); /* /e.md: eleven fields, no progress */
    fputs("2F612E6D64\t10\t2\t3\t4\t5\t6\t7\n2F622E6D64\t10\t2\t3\t4\t5\t6", f); fclose(f);
    d = open_mem("/y.md", 1, store, &err); rdoc_turn(d, 1); pump(d);
    CHECK("damaged position file: opens from the start", d && err == RDOC_OK);
    assert(rdoc_close(d) == 0);
    f = fopen(store, "r"); char buf[8192]; size_t n = fread(buf, 1, sizeof buf - 1, f); buf[n] = 0; fclose(f);
    CHECK("damaged position file: good lines kept (8 and 11 fields), bad dropped (10 and 12 fields, a negative key)", strstr(buf, "2F612E6D64\t10") &&
          strstr(buf, "2F652E6D64\t10\t2\t3\t4\t5\t6\t7\t-1\t11624\t3\n") && !strstr(buf, "ZZ\t") &&
          !strstr(buf, "2F632E6D64") && !strstr(buf, "2F642E6D64") && !strstr(buf, "2F662E6D64") && lines_in(store) == 4);
    /* an unreadable file is never overwritten */
    if(geteuid() != 0){
        chmod(store, 0);
        d = open_mem("/z.md", 1, store, &err); rdoc_turn(d, 1); pump(d);
        int sr = rdoc_save(d), cr = rdoc_close(d);
        chmod(store, 0644);
        f = fopen(store, "r"); n = fread(buf, 1, sizeof buf - 1, f); buf[n] = 0; fclose(f);
        CHECK("an unreadable position file is left alone (save reports it)", sr == RDOC_E_READ && cr == RDOC_E_READ && strstr(buf, "2F612E6D64") && !strstr(buf, "2F7A2E6D64"));
    } else puts("SKIP unreadable position file (running as root)");
    unlink(store);
}

/* ---- 7: where books were left, read without opening them; a page height change keeps the saved page ---- */
static void shelf_tests(const char *store, int pages){
    int err; unlink(store);
    char path[256]; int pm = -2;
    CHECK("no position file: no last-read book", rdoc_last_read_in(store, path, sizeof path, &pm) == 0 && rdoc_progress_in(store, "/a.md") == -1);
    rdoc_t *d = open_mem("/a.md", 1, store, &err);
    for(int i = 0; i < pages / 3; i++){ if(rdoc_turn(d, 1) == RDOC_AT_EDGE) break; pump(d); }
    int pa = rdoc_permille(d);
    assert(rdoc_close(d) == 0);
    d = open_mem("/b.md", 1, store, &err);
    while(rdoc_turn(d, 1) != RDOC_AT_EDGE) pump(d);
    int pb = rdoc_permille(d);
    assert(rdoc_close(d) == 0);
    CHECK("the last page's progress is 1000; a page a third in is between", pb == RDOC_FINISHED && pa > 250 && pa < 450);
    CHECK("last read: the most recently read book, with its progress", rdoc_last_read_in(store, path, sizeof path, &pm) == 1 && !strcmp(path, "/b.md") && pm == RDOC_FINISHED);
    CHECK("progress of a started, a finished and an unread book", rdoc_progress_in(store, "/a.md") == pa && rdoc_progress_in(store, "/b.md") == RDOC_FINISHED &&
          rdoc_progress_in(store, "/never.md") == -1);
    d = open_mem("/a.md", 1, store, &err); assert(rdoc_close(d) == 0);    /* opened again, unchanged: now the last read */
    CHECK("reopening an older book makes it the last read", rdoc_last_read_in(store, path, sizeof path, &pm) == 1 && !strcmp(path, "/a.md") && pm == pa);
    /* the page height changes (the header went away): the saved page's first line is still the first line shown */
    int tested = 0;
    for(int k = 1; k < pages; k += pages / 7 + 1){
        FV.room = FV_ROOM;
        d = open_mem("/g.md", 1, store, &err);
        for(int i = 0; i < k; i++){ if(rdoc_turn(d, 1) == RDOC_AT_EDGE) break; pump(d); }
        page_t want = page_now(d); assert(rdoc_close(d) == 0);
        FV.room = FV_ROOM + 20;
        d = open_mem("/g.md", 1, store, &err);
        page_t got = page_now(d);
        int ok = got.first == want.first && !cut_rows;
        if(!ok) printf("  height change after %d pages: first line %lld, saved %lld\n", k, (long long)got.first, (long long)want.first);
        int r = rdoc_turn(d, -1);                                    /* and Previous from there leaves nothing out */
        if(ok && r != RDOC_AT_EDGE){ pump(d); page_t pv = page_now(d); for(off_t q = pv.last; q < got.first; q++) if(!blank(M.p[q])) ok = 0; if(pv.last > got.first) ok = 0; }
        rdoc_close(d);
        if(!ok){ tested = -1; break; }
        tested++;
    }
    FV.room = FV_ROOM;
    CHECK("resume after the page height changes: same first line, Previous continues", tested > 0);
    /* a save while the next chunk loads (Back, release, screen off, power key) keeps the page that was on screen */
    unlink(store);
    d = open_mem("/l.md", 1, store, &err);
    int found = 0; page_t before; memset(&before, 0, sizeof before);
    for(int i = 0; i < pages && !found; i++){
        before = page_now(d);
        int r = rdoc_turn(d, 1);
        if(r == RDOC_AT_EDGE) break;
        if(r == RDOC_PENDING && V.steps) found = 1; else pump(d);
    }
    int saved_ok = 0;
    if(found){
        assert(rdoc_save(d) == 0);
        rdoc_close(d);
        d = open_mem("/l.md", 1, store, &err);
        page_t got = page_now(d);
        saved_ok = got.first == before.first;
        if(!saved_ok) printf("  save during a load: reopened at %lld, the page on screen started at %lld\n", (long long)got.first, (long long)before.first);
    }
    rdoc_close(d);
    CHECK("a save while the next chunk loads stores the page that was on screen", found && saved_ok);
    unlink(store);
}

/* ---- 6: no background reads; Next cancels a search ---- */
static void idle_tests(const char *store, int pages){
    int err; unlink(store);
    rdoc_t *d = open_mem("/book.md", 3, store, &err); assert(d);
    long r0 = M.reads;
    for(int i = 0; i < 1000; i++) rdoc_step(d);
    CHECK("no reads while a page is just shown", M.reads == r0 && !V.steps);
    int r = rdoc_turn(d, 1); pump(d);
    CHECK("a page turn inside a chunk reads nothing", r != RDOC_SHOWN || M.reads == r0);
    /* deep into the book, saved, reopened: Previous past the chunk start searches; Next cancels it */
    for(int i = 0; i < pages * 2 / 3; i++){ if(rdoc_turn(d, 1) == RDOC_AT_EDGE) break; pump(d); }
    rdoc_close(d);
    d = open_mem("/book.md", 3, store, &err); assert(d);
    page_t start = page_now(d);
    int found = 0;
    for(int i = 0; i < 1000 && !found; i++){
        r = rdoc_turn(d, -1);
        if(r == RDOC_FINDING) found = 1; else if(r == RDOC_AT_EDGE) break; else pump(d);
    }
    if(found){
        page_t at = page_now(d);
        rdoc_step(d);
        long r1 = M.reads;
        r = rdoc_turn(d, 1); pump(d);
        page_t nx = page_now(d);
        CHECK("Next during a search cancels it and goes forward", (r == RDOC_SHOWN || r == RDOC_PENDING) && !V.steps && M.reads >= r1 &&
              (nx.chunk != at.chunk || nx.T != at.T));
        (void)start;
    } else puts("SKIP Next cancels a search (no search needed in this file)");
    rdoc_close(d); unlink(store);
}

int main(void){
    printf("budgets: chunk %d bytes / %d lines, segment %d, checkpoints %d, seams %d, page %d px\n",
           RS_CHUNK_BYTES, RS_CHUNK_LINES, RS_SEGMENT_MAX, RS_CHECKPOINTS, RD_SEAMS, FV_ROOM);
    const char *spec = getenv("READER_SPEC"), *book = getenv("READER_BOOK"), *dir = getenv("READER_STORE_DIR");
    if(!spec || !book || !dir){ puts("FAIL set READER_SPEC, READER_BOOK and READER_STORE_DIR"); return 1; }
#ifdef READER_SMALL
    int md = 0;
#else
    int md = 1;
#endif
    fv_layout(40, 10);
    int eq = 0, allowed = 0, n = 0, clean = 0;
    DIR *dd = opendir(spec); assert(dd);
    struct dirent *de;
    while((de = readdir(dd))){
        if(!strstr(de->d_name, ".md")) continue;
        char path[1024]; snprintf(path, sizeof path, "%s/%s", spec, de->d_name);
        assert(load(path, &M));
        if(run_doc(de->d_name, md, 0, &eq, &allowed, NULL)) clean++;
        n++; free(M.p);
    }
    closedir(dd);
    printf("spec examples: %d run, %d clean; segment texts render as the whole file in %d, differ only through a reference definition in %d\n",
           n, clean, eq, allowed);
    const char *doc2 = getenv("READER_DOC2");
    if(doc2 && *doc2){ assert(load(doc2, &M)); int e0 = eq, a0 = allowed;
        CHECK("doc2: pages forward and back", run_doc("doc2", md, 1, &eq, &allowed, NULL));
        if(md) printf("doc2: segment texts %s\n", eq == e0 + 1 ? "render as the whole file" : allowed == a0 + 1 ? "differ (reference definitions)" : "DIFFER");
        free(M.p); }
    assert(load(book, &M));
    int pages = 0, e0 = eq;
    CHECK("book: every row shown once forward and back, no row cut, Next/Previous exact", run_doc("book", md, 1, &eq, &allowed, &pages));
    if(md) CHECK("book: segment texts render as the whole file", eq == e0 + 1);
    CHECK("book: no short page before the last", short_pages == 0);
    char store[1024]; snprintf(store, sizeof store, "%s/diskos_reader.tsv", dir);
    CHECK("book: a saved page reopens as the same page; Previous from it leaves nothing out", resume(store, pages));
    int moved = 0, t1 = relayout(store, pages, 25, 10, &moved), t2 = relayout(store, pages, 60, 10, &moved), t3 = relayout(store, pages, 40, 14, &moved);
    CHECK("book: after a layout change a saved page reopens at the top of the block that held its first line (narrower, wider, taller rows); Previous from it leaves nothing out", t1 > 0 && t2 > 0 && t3 > 0);
    printf("  layout change: %d reopened pages moved back to their block's top\n", moved);
    CHECK("... some reopened pages moved back to their block's top", moved > 0);
    idle_tests(store, pages);
    shelf_tests(store, pages);
    store_tests(dir);
    block_tests(store);
    hostile_tests();
    free(M.p);
    printf("%s (%d failures)\n", fails ? "FAILED" : "ALL PASSED", fails);
    return fails ? 1 : 0;
}
