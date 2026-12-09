/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Reader paging (reader_scan.c) against md4c, the parser lv_markdown uses. Inputs (never copied into the repo):
 *   READER_BOOK=<a real converted book (.md)>   READER_SPEC=<folder of CommonMark spec examples, NNN.md>
 * Groups: 1 the cuts do not depend on how the file is fed; 2 rendering a file page by page and segment by segment
 * gives md4c's events for the whole file; 3 Next to the end and Previous back (with and without the history);
 * 5 a page opened at a saved segment start equals the pages from the file start. (Group 4: reader_store_test.c.)
 * Built twice: with the shipping budgets, and with small ones (READER_SMALL) so forced cuts, segment splits and the
 * checkpoint thinning all happen. */
#include "../reader_scan.h"
#include "../vendor/lv_markdown/deps/md4c/md4c.h"
#include <assert.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { char *p; size_t n; } mem_t;
static int mem_read(void *ctx, off_t off, char *buf, size_t n){
    mem_t *m = ctx;
    if(off < 0 || (size_t)off + n > m->n) return -1;
    memcpy(buf, m->p + off, n); return (int)n;
}
static int load(const char *path, mem_t *m){
    FILE *f = fopen(path, "rb"); if(!f) return 0;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    m->p = malloc((size_t)n + 1); assert(m->p);
    m->n = fread(m->p, 1, (size_t)n, f); fclose(f); m->p[m->n] = 0;
    return (long)m->n == n;
}

/* ---- md4c event record ---- */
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
    sb_fmt(b, "<B%d:%d", (int)t, x * 2 + y);
    return 0;
}
static int ev_leave(MD_BLOCKTYPE t, void *d, void *u){ (void)d; sb_t *b = u; if(t != MD_BLOCK_DOC) sb_fmt(b, ">B%d", (int)t, 0); return 0; }
static int sp_enter(MD_SPANTYPE t, void *d, void *u){ (void)d; sb_fmt(u, "<S%d", (int)t, 0); return 0; }
static int sp_leave(MD_SPANTYPE t, void *d, void *u){ (void)d; sb_fmt(u, ">S%d", (int)t, 0); return 0; }
static int ev_text(MD_TEXTTYPE t, const MD_CHAR *s, MD_SIZE n, void *u){ sb_fmt(u, "T%d:", (int)t, 0); sb_add(u, s, n); sb_add(u, "\x01", 1); return 0; }
static void record(const char *text, size_t n, sb_t *b){
    MD_PARSER p = { 0, 0, ev_enter, ev_leave, sp_enter, sp_leave, ev_text, NULL, NULL };   /* flags 0, as lv_markdown.c */
    assert(md_parse(text, (MD_SIZE)n, &p, b) == 0);
}
static char seg_text[RS_SEG_TEXT_CAP];
static int fence_ok, fence_bad;

/* ---- group 1 ---- */
typedef struct { off_t off; int cls; uint32_t st; } ev_t;
typedef struct { ev_t *e; size_t n, cap; } evs_t;
static void ev_cb(void *ctx, off_t off, int cls, rs_state_t st){
    evs_t *v = ctx;
    if(v->n == v->cap){ v->cap = v->cap ? v->cap * 2 : 1024; v->e = realloc(v->e, v->cap * sizeof *v->e); assert(v->e); }
    v->e[v->n].off = off; v->e[v->n].cls = cls; v->e[v->n].st = rs_state_pack(st); v->n++;
}
static void scan_pieces(const mem_t *m, size_t piece, evs_t *v){
    rs_scan_t s; rs_state_t z; memset(&z, 0, sizeof z); rs_scan_init(&s, 0, z, 0);
    for(size_t i = 0; i < m->n; i += piece) rs_feed(&s, m->p + i, m->n - i < piece ? m->n - i : piece, ev_cb, v);
    rs_finish(&s, ev_cb, v);
}
static int group1(const mem_t *m){
    evs_t a = {0}, b = {0}, c = {0};
    scan_pieces(m, 1, &a); scan_pieces(m, 7, &b); scan_pieces(m, 4096, &c);
    int ok = a.n == b.n && a.n == c.n && !memcmp(a.e, b.e, a.n * sizeof *a.e) && !memcmp(a.e, c.e, a.n * sizeof *a.e);
    free(a.e); free(b.e); free(c.e);
    return ok;
}

/* ---- page chain from the start ---- */
typedef struct { rs_pos_t start, end; int nseg; int eof; } pinfo_t;
static int check_page(const rs_page_t *pg){
    if(pg->n > RS_CHUNK_BYTES || pg->nseg < 1 || pg->nseg > RS_SEG_CAP) return 0;
    int lines = 1;
    for(uint32_t i = 0; i + 1 < pg->n; i++) if(pg->buf[i] == '\n') lines++;
    if(lines > RS_CHUNK_LINES) return 0;
    for(int i = 0; i < pg->nseg; i++){
        uint32_t b = i + 1 < pg->nseg ? pg->seg[i + 1].off : pg->n;
        if(b < pg->seg[i].off || b - pg->seg[i].off > RS_SEGMENT_MAX) return 0;
    }
    return pg->end.off == pg->start.off + (off_t)pg->n;
}
/* every page from the start; appends each segment's md4c events to out */
static int chain(rs_doc_t *d, pinfo_t **pages, int *np, sb_t *out){
    rs_pos_t p = rs_doc_start(d); int n = 0, cap = 0; *pages = NULL;
    for(;;){
        rs_page_t *pg = malloc(sizeof *pg); assert(pg);
        if(rs_page_at(d, p, pg) != 0){ free(pg); return 0; }
        if(!check_page(pg)){ printf("  bad page at %lld\n", (long long)p.off); rs_page_free(pg); free(pg); return 0; }
        for(int i = 0; i < pg->nseg; i++){
            int k = rs_segment_text(pg, i, seg_text, sizeof seg_text); assert(k >= 0);
            if(out) record(seg_text, (size_t)k, out);
            if(pg->seg[i].st.fch){                                     /* a cut inside a fence: the piece is still code */
                sb_t one = {0}; record(seg_text, (size_t)k, &one); char want[16]; snprintf(want, sizeof want, "<B%d:", (int)MD_BLOCK_CODE);
                if(!one.p || strncmp(one.p, want, strlen(want))){ printf("  fence piece is not code at %lld\n", (long long)(pg->start.off + pg->seg[i].off)); fence_bad++; }
                else fence_ok++;
                free(one.p);
            }
        }
        if(n == cap){ cap = cap ? cap * 2 : 64; *pages = realloc(*pages, (size_t)cap * sizeof **pages); assert(*pages); }
        (*pages)[n].start = pg->start; (*pages)[n].end = pg->end; (*pages)[n].nseg = pg->nseg; (*pages)[n].eof = pg->eof; n++;
        int eof = pg->eof; p = pg->end; rs_page_free(pg); free(pg);
        if(eof) break;
    }
    *np = n; return 1;
}
static int has_refdef(const mem_t *m){
    for(size_t i = 0; i < m->n; i++) if((i == 0 || m->p[i - 1] == '\n') && strstr(m->p + i, "]:") && memchr(m->p + i, '[', 4)) return 1;
    return 0;
}

/* ---- group 3 ---- */
static int prev_job(rs_doc_t *d, rs_pos_t target, rs_pos_t *res){
    int r = rs_prev_start(d, target); if(r) return r;
    int steps = 0;
    for(;;){ r = rs_prev_step(d, RS_SCAN_SLICE, res); if(r) break; steps++; assert(steps < 1000000); }
    return r == 1 ? 0 : -1;
}
static int group3(rs_doc_t *d, const pinfo_t *pages, int np){
    /* Previous through the history: each popped start gives back the page that ended where we stood */
    for(int i = 0; i < np; i++) if(i) rs_hist_push(d, pages[i - 1].start);
    for(int i = np - 1; i > 0; i--){
        rs_pos_t p; if(!rs_hist_pop(d, &p)) { if(np - i <= RS_HISTORY) return 0; break; }
        rs_page_t pg; if(rs_page_at(d, p, &pg)) return 0;
        int ok = pg.end.off == pages[i].start.off; rs_page_free(&pg);
        if(!ok) return 0;
    }
    rs_hist_clear(d);
    /* Previous without history, from the last page to the start of the file */
    rs_pos_t cur = pages[np - 1].start; int back = 0;
    while(cur.off > d->base){
        rs_pos_t p; if(prev_job(d, cur, &p)) return 0;
        rs_page_t pg; if(rs_page_range(d, p, cur, &pg)) return 0;
        int ok = check_page(&pg) && p.off < cur.off; rs_page_free(&pg);
        if(!ok || d->ncp > RS_CHECKPOINTS) return 0;
        cur = p; back++;
    }
    printf("  Previous without history: %d pages back to the start, %d checkpoints, stride %lld\n", back, d->ncp, (long long)d->stride);
    return cur.off == d->base;
}

/* ---- group 5 ---- */
static int group5(rs_doc_t *d, const mem_t *m, const pinfo_t *pages, int np){
    int tested = 0;
    for(int k = 0; k < np; k += np / 7 + 1){
        rs_page_t pg; if(rs_page_at(d, pages[k].start, &pg)) return 0;
        if(pg.nseg < 2){ rs_page_free(&pg); continue; }
        int j = pg.nseg / 2; rs_pos_t a; a.off = pg.start.off + pg.seg[j].off; a.st = pg.seg[j].st;
        rs_page_free(&pg);
        /* the page opened at the saved segment start: its md4c events equal the whole file's events over that range */
        rs_page_t rp; if(rs_page_at(d, a, &rp)) return 0;
        sb_t got = {0}, want = {0};
        for(int i = 0; i < rp.nseg; i++){ int n = rs_segment_text(&rp, i, seg_text, sizeof seg_text); assert(n >= 0); record(seg_text, (size_t)n, &got); }
        if(!rp.eof && rp.end.st.flags){ rs_page_free(&rp); free(got.p); continue; }   /* compare only pages that end cleanly */
        if(a.st.flags){ rs_page_free(&rp); free(got.p); continue; }
        record(m->p + a.off, (size_t)(rp.end.off - a.off), &want);
        int ok = got.n == want.n && !memcmp(got.p, want.p, got.n);
        free(got.p); free(want.p);
        /* and Previous from it works with no history */
        rs_hist_clear(d); rs_pos_t p;
        if(!ok || prev_job(d, a, &p) || p.off >= a.off){ rs_page_free(&rp); return 0; }
        rs_page_t pp; if(rs_page_range(d, p, a, &pp)) { rs_page_free(&rp); return 0; }
        ok = check_page(&pp); rs_page_free(&pp); rs_page_free(&rp);
        if(!ok) return 0;
        tested++;
    }
    printf("  resumed at %d saved positions\n", tested);
    return tested > 0;
}

static int fails;
#define CHECK(name, cond) do{ int ok_ = (cond); printf("%s %s\n", ok_ ? "PASS" : "FAIL", name); if(!ok_) fails++; }while(0)

static void run_file(const char *label, const mem_t *m, int groups, int *eq_ok, int *eq_allowed){
    rs_doc_t *d = calloc(1, sizeof *d); assert(d);
    mem_t mm = *m;
    assert(rs_doc_init(d, (off_t)m->n, mem_read, &mm) == 0);
    if((groups & 1) && !group1(m)){ printf("FAIL group 1 %s: cuts depend on the read size\n", label); fails++; }
    pinfo_t *pages; int np; sb_t whole = {0}, parts = {0};
    int c = chain(d, &pages, &np, (groups & 2) ? &parts : NULL);
    if(!c){ printf("FAIL %s: page chain\n", label); fails++; free(d); return; }
    if(groups & 2){
        record(m->p + d->base, m->n - (size_t)d->base, &whole);
        int same = whole.n == parts.n && !memcmp(whole.p, parts.p, whole.n);
        if(same) (*eq_ok)++;
        else if(has_refdef(m)){ (*eq_allowed)++; if(getenv("READER_LIST")) printf("  differs (reference definition): %s\n", label); }   /* 4.7 */
        else { printf("FAIL %s: segment events differ from the whole file\n", label); fails++; }
    }
    if(groups & 4){ char n[128]; snprintf(n, sizeof n, "group 3 %s", label); CHECK(n, group3(d, pages, np)); }
    if(groups & 8){ char n[128]; snprintf(n, sizeof n, "group 5 %s", label); CHECK(n, group5(d, m, pages, np)); }
    if(groups & 16) printf("  %s: %d pages\n", label, np);
    free(whole.p); free(parts.p); free(pages); rs_doc_free(d); free(d);
}

int main(void){
    printf("budgets: page %d bytes / %d lines, segment %d, checkpoints %d\n", RS_CHUNK_BYTES, RS_CHUNK_LINES, RS_SEGMENT_MAX, RS_CHECKPOINTS);
    const char *spec = getenv("READER_SPEC"), *book = getenv("READER_BOOK");
    if(!spec || !book){ puts("FAIL set READER_SPEC and READER_BOOK"); return 1; }
    int eq = 0, allowed = 0, g1 = 0, n = 0;
    DIR *dir = opendir(spec); assert(dir);
    struct dirent *de;
    while((de = readdir(dir))){
        if(!strstr(de->d_name, ".md")) continue;
        char path[1024]; snprintf(path, sizeof path, "%s/%s", spec, de->d_name);
        mem_t m; assert(load(path, &m));
        int before = fails;
#ifdef READER_SMALL
        run_file(de->d_name, &m, 1 | 4, &eq, &allowed);                  /* forced cuts change rendering by design */
#else
        run_file(de->d_name, &m, 1 | 2, &eq, &allowed);
#endif
        if(fails == before) g1++;
        n++; free(m.p);
    }
    closedir(dir);
    printf("cuts inside fenced code: %d pieces rendered as code, %d not\n", fence_ok, fence_bad);
    if(fence_bad) fails++;
    printf("spec examples: %d run, %d clean; segment events equal %d, differing only through a reference definition %d\n", n, g1, eq, allowed);
    const char *doc2 = getenv("READER_DOC2");                          /* a second real document with long fenced blocks */
    if(doc2){
        mem_t m2; assert(load(doc2, &m2));
#ifdef READER_SMALL
        run_file("doc2", &m2, 1 | 4 | 16, &eq, &allowed);
#else
        int b2 = eq, a2 = allowed;
        run_file("doc2", &m2, 1 | 2 | 4 | 8 | 16, &eq, &allowed);
        printf("doc2: segment events %s\n", eq == b2 + 1 ? "equal" : allowed == a2 + 1 ? "differ (it has reference definitions)" : "DIFFER");
#endif
        free(m2.p);
        printf("cuts inside fenced code after doc2: %d pieces rendered as code, %d not\n", fence_ok, fence_bad);
        if(fence_bad) fails++;
    }
    mem_t m; assert(load(book, &m));
#ifdef READER_SMALL
    run_file("book", &m, 1 | 4 | 16, &eq, &allowed);
#else
    int beq = eq;
    run_file("book", &m, 1 | 2 | 4 | 8 | 16, &eq, &allowed);
    CHECK("group 2 book: page/segment events equal the whole file", eq == beq + 1);
#endif
    free(m.p);
    printf("%s (%d failures)\n", fails ? "FAILED" : "ALL PASSED", fails);
    return fails ? 1 : 0;
}
