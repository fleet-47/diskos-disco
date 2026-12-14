/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The Reader's document: see reader_doc.h (interface) and reader_doc_int.h (its seams). No LVGL in here.
 *
 * One chunk of the file is laid out at a time (reader_scan.c cuts it, the view lays its segments out). A page is a
 * window over the laid-out rows: it starts at a row top and holds every row that fits whole in the page height, so no
 * line is ever cut at the top or bottom. The resident chunk's known page tops are kept in tops[], so turning back and
 * forth inside a chunk retraces the same pages.
 *
 * Seams. When the page after the current one would be a short page at the end of the chunk, the next chunk is loaded
 * from the start of the segment that holds that page's top, and shown from the same place in that segment. A segment
 * is the same text in both chunks (the same cuts are found from its start), so with the same width and fonts it is laid
 * out the same and the place carries over exactly. The exception is the last segment of a chunk that was cut by force
 * in plain text (no clean cut and not inside a fenced code or HTML block): it may read differently once the text after
 * it is there (an emphasis or a setext heading closing after the cut), so pages stop before it and the next chunk
 * starts at it (eff_end). A seam load asks for a chunk that ends after the current one (min_end), which is what moves
 * the reader forward; when the budget has no such cut (RS_E_NOROOM) the short page is shown instead.
 *
 * Previous from a chunk's entry page goes back through the seams remembered in ring[] to the page that was shown before
 * it. Without a remembered seam (after a resume, or past the ring) the rows above the entry are shown first, then the
 * chunk that ends where this one starts is searched for from the nearest checkpoint, a slice per step (only now: no
 * background scan), and shown from its bottom.
 *
 * Positions. A saved page is the segment holding its top, the top's pixel offset in that segment, the block of that segment it is in and the layout key. Reopened under the same key it is the same row; under another key (another font size) or from a position saved by reader-5 (no key) it is the top of that block (reader-5: of the segment), so no text is skipped. */
#include "reader_doc_int.h"
#include "reader_store.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifndef RD_TOPS
#define RD_TOPS 128                 /* page tops known in the resident chunk */
#endif
#ifndef RD_SEAMS
#define RD_SEAMS 16                 /* seams remembered for Previous */
#endif
#ifndef RD_RENDER_BYTES
#define RD_RENDER_BYTES 4096        /* segment bytes laid out per step; needs measuring on the Disc */
#endif
#define RD_NOROOM 100               /* seam(): the next chunk has no cut after the current one within the budget */

enum { LAND_TOP, LAND_ENTRY, LAND_AT, LAND_BOTTOM, LAND_SAVED };
enum { ST_IDLE, ST_LOAD, ST_FIND };
typedef struct { int valid; int64_t off; uint32_t st; int32_t dy, blk; int pm; } rpos_t;   /* a page, as the store keeps it */
typedef struct {
    rs_pos_t start, end; int32_t entry, top; int full;   /* the chunk and page to go back to */
    off_t to_off; int32_t to_entry;                       /* the chunk and entry it led to */
} seam_t;

struct rdoc {
    rs_doc_t rs;
    rdoc_src_t src; char key[RSTORE_PATH]; char store[RSTORE_PATH]; int has_store;
    const rdoc_view_t *v; void *vc; rdoc_cb cb; void *cbctx;
    rs_page_t pg, nx;                       /* the resident chunk; the one being loaded */
    rdoc_layout_t lay; int laid;
    int32_t entry, eff_end; int full, unstable;
    int32_t tops[RD_TOPS]; int ntops, cur; int32_t shown_h;
    int state, seg_i, land, land_full, seam_pending; int32_t land_y, land_entry;
    int land_blk, land_exact;
    seam_t ring[RD_SEAMS]; int nring;
    int saved; int64_t s_off; uint32_t s_st; int32_t s_dy, s_blk, s_key;
    rpos_t pend;                            /* while a chunk loads: the page that was on screen before it */
    int dead;
    rstore_t sb;
    char txt[RS_SEG_TEXT_CAP];
};

static int map(const rdoc_t *d, int r){
    if(r == RS_E_READ) return d->rs.rerr < 0 ? d->rs.rerr : RDOC_E_READ;
    if(r == RS_E_NOMEM) return RDOC_E_NOMEM;
    return RDOC_E_READ;
}
static void emit(rdoc_t *d, rdoc_ev_t ev, int err){ if(d->cb) d->cb(d->cbctx, ev, err); }

/* ---- rows ------------------------------------------------------------------------------------------------------- */
static int seg_of(const rdoc_t *d, int32_t y){
    int i = 0;
    for(int k = 0; k < d->lay.nseg; k++){ if(d->lay.seg_top[k] <= y) i = k; else break; }
    return i;
}
/* the block of segment i holding y: its number within the segment (0 when the segment has no blocks) */
static int blk_of(const rdoc_t *d, int i, int32_t y){
    int a = d->lay.seg_blk[i], b = d->lay.seg_blk[i + 1], k = 0;
    for(int j = a; j < b; j++){ if(d->lay.blk_top[j] <= y) k = j - a; else break; }
    return k;
}
/* the end of the page from T: the top of the first row that does not fit whole, or eff_end when all rows up to it fit */
static int32_t fit_down(const rdoc_t *d, int32_t T){
    int32_t lim = T + d->v->room;
    for(int i = 0; i < d->lay.nrows; i++){
        const rdoc_row_t *r = &d->lay.rows[i];
        if(r->top < T) continue;
        if(r->top >= d->eff_end) return d->eff_end;
        if(r->bot > lim){
            if(r->top > T) return r->top;
            return i + 1 < d->lay.nrows && d->lay.rows[i + 1].top < d->eff_end ? d->lay.rows[i + 1].top : d->eff_end;   /* a row taller than a page */
        }
    }
    return d->eff_end;
}
/* the top of the page before T, not above floor: the highest row top that leaves every row up to T whole; -1: none */
static int32_t fit_up(const rdoc_t *d, int32_t T, int32_t floor){
    int32_t lo = T - d->v->room; if(lo < floor) lo = floor;
    int32_t last = -1;
    for(int i = 0; i < d->lay.nrows; i++){
        const rdoc_row_t *r = &d->lay.rows[i];
        if(r->top >= T) break;
        if(r->top < floor) continue;
        if(r->top >= lo) return r->top;
        last = r->top;                                       /* a row taller than a page above T */
    }
    return last;
}
/* the last row top at or above y, not above floor */
static int32_t snap(const rdoc_t *d, int32_t y, int32_t floor){
    int32_t best = floor;
    for(int i = 0; i < d->lay.nrows && d->lay.rows[i].top <= y; i++) if(d->lay.rows[i].top >= floor) best = d->lay.rows[i].top;
    return best;
}

static void show_page(rdoc_t *d){
    int32_t T = d->tops[d->cur], B = fit_down(d, T);
    if(d->cur + 1 < d->ntops && d->tops[d->cur + 1] < B) B = d->tops[d->cur + 1];   /* reached going back: up to the next page */
    int32_t h = B - T;
    if(h > d->v->room || h <= 0) h = d->v->room;
    d->v->show(d->vc, T, h);
    d->shown_h = h;
    emit(d, RDOC_EV_SHOWN, 0);
}
static void push_top(rdoc_t *d, int32_t t){
    if(d->ntops == RD_TOPS){ memmove(d->tops, d->tops + 1, sizeof d->tops[0] * (RD_TOPS - 1)); d->ntops--; }
    d->tops[d->ntops++] = t; d->cur = d->ntops - 1;
}
static void prepend_top(rdoc_t *d, int32_t t){
    if(d->ntops == RD_TOPS) d->ntops--;
    memmove(d->tops + 1, d->tops, sizeof d->tops[0] * (size_t)d->ntops);
    d->tops[0] = t; d->ntops++; d->cur = 0;
}

/* the shown page as the store keeps it: 0 when no page is laid out */
static int shown_pos(const rdoc_t *d, rpos_t *p){
    if(!d->laid || !d->ntops) return 0;
    int32_t T = d->tops[d->cur];
    int i = seg_of(d, T);
    p->off = (int64_t)(d->pg.start.off + d->pg.seg[i].off);
    p->st = rs_state_pack(d->pg.seg[i].st);
    p->dy = T - d->lay.seg_top[i];
    p->blk = blk_of(d, i, T);
    p->pm = rdoc_permille(d);
    p->valid = 1;
    return 1;
}

/* ---- loading a chunk ------------------------------------------------------------------------------------------------ */
static void begin_load(rdoc_t *d, int land, int32_t y, int32_t entry, int full){
    if(d->laid) shown_pos(d, &d->pend);                      /* a save before the new chunk is laid out keeps this page */
    d->v->clear(d->vc);
    d->laid = 0; d->ntops = 0; d->cur = 0;
    rs_page_free(&d->pg);
    d->pg = d->nx;
    memset(&d->nx, 0, sizeof d->nx);
    d->state = ST_LOAD; d->seg_i = 0;
    d->land = land; d->land_y = y; d->land_entry = entry; d->land_full = full;
    d->v->steps(d->vc, 1);
}
static void fail(rdoc_t *d, int err){
    d->state = ST_IDLE; d->dead = 1;
    d->v->steps(d->vc, 0);
    emit(d, RDOC_EV_FAILED, err);
}
static void land(rdoc_t *d){
    const rdoc_layout_t *L = &d->lay;
    int forced = !d->pg.eof && d->pg.end.st.flags && !d->pg.end.st.fch && !d->pg.end.st.html;
    int32_t stable = forced && L->nseg > 0 ? L->seg_top[L->nseg - 1] : L->height;
    int32_t T = 0, s0 = L->nseg > 0 ? L->seg_top[0] : 0;
    switch(d->land){
    case LAND_ENTRY: T = snap(d, s0 + d->land_y, s0); d->entry = T; break;
    case LAND_SAVED:
        if(d->land_exact) T = snap(d, s0 + d->land_y, s0);   /* the layout it was saved in: the same row */
        else {                                               /* another layout: the top of the block the page began in */
            int a = L->nseg > 0 ? L->seg_blk[0] : 0, b = L->nseg > 0 ? L->seg_blk[1] : 0;
            T = d->land_blk >= 0 && a + d->land_blk < b ? L->blk_top[a + d->land_blk] : s0;
        }
        d->entry = T; break;
    case LAND_AT:    T = d->land_y; d->entry = d->land_entry; break;
    default:         T = 0; d->entry = 0; break;
    }
    d->full = d->land == LAND_BOTTOM ? 1 : d->land == LAND_AT ? d->land_full : stable <= d->entry;
    d->eff_end = d->full ? L->height : stable;
    d->unstable = forced && !d->full ? L->nseg - 1 : L->nseg;
    if(d->land == LAND_BOTTOM){ T = fit_up(d, L->height, 0); if(T < 0) T = 0; }
    if(d->seam_pending){ d->ring[d->nring - 1].to_entry = d->entry; d->seam_pending = 0; }
    d->tops[0] = T; d->ntops = 1; d->cur = 0;
    d->laid = 1; d->pend.valid = 0;
    show_page(d);
}
static int step_load(rdoc_t *d){
    rs_page_t *pg = &d->pg;
    uint32_t done = 0;
    while(d->seg_i < pg->nseg && (done == 0 || done < RD_RENDER_BYTES)){
        int i = d->seg_i;
        int n = rs_segment_text(pg, i, d->txt, sizeof d->txt);
        if(n < 0){ fail(d, RDOC_E_READ); return 0; }
        for(int k = 0; k < n; k++) if(!d->txt[k]) d->txt[k] = ' ';   /* a NUL would end the renderer's copy of the text */
        uint32_t a = pg->seg[i].off, b = i + 1 < pg->nseg ? pg->seg[i + 1].off : pg->n;
        int r = d->v->append(d->vc, d->txt, (size_t)n, pg->start.off + (off_t)a, b - a);
        if(r){ fail(d, r); return 0; }
        done += b - a + 1; d->seg_i++;
    }
    if(d->seg_i < pg->nseg) return 1;
    int r = pg->eof ? d->v->append_end(d->vc) : 0;
    if(!r) r = d->v->finish(d->vc, &d->lay);
    if(r){ fail(d, r); return 0; }
    rs_page_drop_buf(pg);
    d->state = ST_IDLE;
    d->v->steps(d->vc, 0);
    land(d);
    return 0;
}
static int step_find(rdoc_t *d){
    rs_pos_t res;
    int r = rs_prev_step(&d->rs, RS_SCAN_SLICE, &res);
    if(r == 0) return 1;
    d->state = ST_IDLE;
    if(r < 0){
        int e = map(d, r);
        d->v->steps(d->vc, 0);
        if(e == RDOC_E_CHANGED){ d->dead = 1; emit(d, RDOC_EV_FAILED, e); } else emit(d, RDOC_EV_ERROR, e);
        return 0;
    }
    r = rs_page_range(&d->rs, res, d->pg.start, &d->nx);
    if(r){ d->v->steps(d->vc, 0); emit(d, RDOC_EV_ERROR, map(d, r)); return 0; }
    d->nring = 0;                                            /* nothing remembered reaches back from here */
    begin_load(d, LAND_BOTTOM, 0, 0, 1);
    return 1;
}
int rdoc_step(rdoc_t *d){
    if(!d) return 0;
    if(d->state == ST_LOAD) return step_load(d);
    if(d->state == ST_FIND) return step_find(d);
    d->v->steps(d->vc, 0);
    return 0;
}

/* ---- turning pages ---------------------------------------------------------------------------------------------- */
static rs_pos_t seg_pos(const rdoc_t *d, int i){ rs_pos_t p; p.off = d->pg.start.off + d->pg.seg[i].off; p.st = d->pg.seg[i].st; return p; }
/* load the chunk from pos (cut after min_end) and land there; remembers the current page for Previous */
static int seam(rdoc_t *d, rs_pos_t pos, off_t min_end, int land_how, int32_t y){
    int r = rs_page_at(&d->rs, pos, min_end, &d->nx);
    if(r == RS_E_NOROOM) return RD_NOROOM;
    if(r) return map(d, r);
    if(d->nring == RD_SEAMS){ memmove(d->ring, d->ring + 1, sizeof d->ring[0] * (RD_SEAMS - 1)); d->nring--; }
    seam_t *s = &d->ring[d->nring++];
    s->start = d->pg.start; s->end = d->pg.end; s->entry = d->entry; s->top = d->tops[d->cur]; s->full = d->full;
    s->to_off = pos.off; s->to_entry = 0;
    d->seam_pending = 1;
    begin_load(d, land_how, y, 0, 0);
    return RDOC_PENDING;
}
static int next(rdoc_t *d){
    if(d->state == ST_FIND){ rs_prev_cancel(&d->rs); d->state = ST_IDLE; d->v->steps(d->vc, 0); }
    if(d->cur + 1 < d->ntops){ d->cur++; show_page(d); return RDOC_SHOWN; }
    int32_t T = d->tops[d->cur], B = fit_down(d, T);
    if(B >= d->eff_end){
        if(d->eff_end == d->lay.height){
            if(d->pg.eof) return RDOC_AT_EDGE;
            return seam(d, d->pg.end, d->pg.end.off, LAND_TOP, 0);
        }
        int r = seam(d, seg_pos(d, d->unstable), d->pg.end.off, LAND_ENTRY, 0);   /* pages stop before the unstable segment */
        if(r != RD_NOROOM) return r;
        d->full = 1; d->eff_end = d->lay.height; d->unstable = d->lay.nseg;       /* no room: page on through it here */
        B = fit_down(d, T);
        if(B >= d->eff_end){ r = seam(d, d->pg.end, d->pg.end.off, LAND_TOP, 0); return r == RD_NOROOM ? RDOC_E_READ : r; }
    }
    int32_t T2 = B, B2 = fit_down(d, T2);
    if(B2 < d->eff_end || (d->pg.eof && d->eff_end == d->lay.height)){ push_top(d, T2); show_page(d); return RDOC_SHOWN; }
    int i = seg_of(d, T2);                                   /* the page from T2 would be short: start the next chunk there */
    if(i < d->unstable || T2 == d->lay.seg_top[i]){
        int r = seam(d, seg_pos(d, i), d->pg.end.off, LAND_ENTRY, T2 - d->lay.seg_top[i]);
        if(r != RD_NOROOM) return r;
    }
    push_top(d, T2); show_page(d);                           /* no exact seam possible: the short page */
    return RDOC_SHOWN;
}
static int prev(rdoc_t *d){
    if(d->state == ST_FIND) return RDOC_BUSY;
    if(d->cur > 0){ d->cur--; show_page(d); return RDOC_SHOWN; }
    int32_t T = d->tops[0];
    seam_t *s = d->nring ? &d->ring[d->nring - 1] : NULL;
    int match = s && s->to_off == d->pg.start.off && s->to_entry == d->entry;
    int32_t floor = match ? d->entry : 0;
    if(T > floor){
        int32_t t = fit_up(d, T, floor);
        if(t >= 0 && t < T){ prepend_top(d, t); show_page(d); return RDOC_SHOWN; }
    }
    if(match){
        seam_t z = *s;
        int r = rs_page_range(&d->rs, z.start, z.end, &d->nx);
        if(r) return map(d, r);
        d->nring--;
        begin_load(d, LAND_AT, z.top, z.entry, z.full);
        return RDOC_PENDING;
    }
    if(d->pg.start.off <= d->rs.base) return RDOC_AT_EDGE;
    int r = rs_prev_start(&d->rs, d->pg.start);
    if(r == 1) return RDOC_AT_EDGE;
    if(r) return map(d, r);
    d->state = ST_FIND;
    d->v->steps(d->vc, 1);
    return RDOC_FINDING;
}
int rdoc_turn(rdoc_t *d, int dir){
    if(!d || d->dead) return RDOC_E_READ;
    if(d->state == ST_LOAD || !d->laid) return RDOC_BUSY;
    int r = dir > 0 ? next(d) : prev(d);
    if(r == RDOC_E_CHANGED) d->dead = 1;                     /* the file was replaced: nothing more is read or saved */
    return r;
}

/* ---- position ----------------------------------------------------------------------------------------------------- */
int rdoc_permille(const rdoc_t *d){
    if(!d || !d->laid || !d->ntops || d->rs.size <= 0) return -1;
    int32_t T = d->tops[d->cur];
    if(d->pg.eof && d->eff_end == d->lay.height && fit_down(d, T) >= d->lay.height) return RDOC_FINISHED;
    int i = seg_of(d, T);
    uint32_t a = d->pg.seg[i].off, b = i + 1 < d->pg.nseg ? d->pg.seg[i + 1].off : d->pg.n;
    int32_t h = d->lay.seg_bot[i] - d->lay.seg_top[i], y = T - d->lay.seg_top[i];
    int64_t off = (int64_t)d->pg.start.off + a + (h > 0 && y > 0 ? (int64_t)(b - a) * (y < h ? y : h) / h : 0);
    int p = (int)(off * 1000 / d->rs.size);
    return p > RDOC_FINISHED - 1 ? RDOC_FINISHED - 1 : p < 0 ? 0 : p;   /* 1000 only on the last page */
}

/* the position file as last read, read again when a save or anything else changed it (its inode, size or time) */
static rstore_t g_cache; static char g_cache_file[RSTORE_PATH]; static int g_cache_ok; static struct stat g_cache_st;
static const rstore_t *cache_load(const char *store){
    struct stat st;
    if(stat(store, &st) != 0){ g_cache_ok = 0; g_cache.n = 0; return errno == ENOENT ? &g_cache : NULL; }   /* none yet: empty */
    if(!g_cache_ok || strcmp(g_cache_file, store) || st.st_ino != g_cache_st.st_ino || st.st_size != g_cache_st.st_size ||
       st.st_mtime != g_cache_st.st_mtime){
        snprintf(g_cache_file, sizeof g_cache_file, "%s", store);
        g_cache_ok = rstore_load(&g_cache, store) == 0;
        g_cache_st = st;
    }
    return g_cache_ok ? &g_cache : NULL;
}
static int ent_permille(const rstore_ent_t *e){
    if(e->permille >= 0) return e->permille;
    if(e->size <= 0) return 0;
    int64_t p = e->off * 1000 / e->size;                             /* an entry saved without its progress */
    return p > RDOC_FINISHED - 1 ? RDOC_FINISHED - 1 : (int)p;
}
int rdoc_progress_in(const char *store, const char *path){
    const rstore_t *s = cache_load(store);
    const rstore_ent_t *e = s ? rstore_find(s, path) : NULL;
    return e ? ent_permille(e) : -1;
}
int rdoc_last_read_in(const char *store, char *path, size_t cap, int *permille){
    const rstore_t *s = cache_load(store);
    if(!s || !s->n) return 0;
    const rstore_ent_t *best = &s->e[0];
    for(int i = 1; i < s->n; i++) if(s->e[i].seq > best->seq) best = &s->e[i];
    if(snprintf(path, cap, "%s", best->path) >= (int)cap) return 0;
    if(permille) *permille = ent_permille(best);
    return 1;
}
int rdoc_save(rdoc_t *d){
    if(!d || !d->has_store || d->dead) return 0;
    rpos_t p;
    if(!shown_pos(d, &p)){ if(!d->pend.valid) return 0; p = d->pend; }   /* loading: the page shown before the load */
    int64_t off = p.off; uint32_t st = p.st; int32_t dy = p.dy, blk = p.blk, key = d->v->key;
    if(d->saved && off == d->s_off && st == d->s_st && dy == d->s_dy && blk == d->s_blk && key == d->s_key){   /* unchanged: written only to become the last read */
        char last[RSTORE_PATH];
        if(rdoc_last_read_in(d->store, last, sizeof last, NULL) && !strcmp(last, d->key)) return 0;
    }
    if(rstore_load(&d->sb, d->store) != 0) return RDOC_E_READ;   /* unreadable: never overwrite the other files' positions */
    rstore_ent_t e; memset(&e, 0, sizeof e);
    snprintf(e.path, sizeof e.path, "%s", d->key);
    e.size = d->src.size; e.mtime_s = d->src.mtime_s; e.mtime_ns = d->src.mtime_ns;
    e.off = off; e.state = st; e.dy = dy; e.permille = p.pm; e.key = key; e.blk = blk;
    rstore_put(&d->sb, &e);
    g_cache_ok = 0;                                          /* the cached copy is out of date from here */
    if(rstore_save(&d->sb, d->store) != 0) return RDOC_E_READ;
    d->saved = 1; d->s_off = off; d->s_st = st; d->s_dy = dy; d->s_blk = blk; d->s_key = key;
    return 0;
}

/* ---- open / close -------------------------------------------------------------------------------------------------- */
rdoc_t *rdoc_open_with(const rdoc_src_t *src, const rdoc_view_t *view, void *vctx, const char *store_file,
                       rdoc_cb cb, void *ctx, int *err){
    rdoc_t *d = calloc(1, sizeof *d);
    if(!d){ *err = RDOC_E_NOMEM; return NULL; }
    d->src = *src; d->v = view; d->vc = vctx; d->cb = cb; d->cbctx = ctx;
    snprintf(d->key, sizeof d->key, "%s", src->key ? src->key : "");
    d->src.key = d->key;
    d->has_store = store_file && src->key && src->key[0];
    if(d->has_store) snprintf(d->store, sizeof d->store, "%s", store_file);
    int r = rs_doc_init(&d->rs, src->size, src->read, src->ctx);
    if(r){ *err = map(d, r); free(d); return NULL; }
    rs_pos_t start = rs_doc_start(&d->rs); int32_t dy = 0, blk = 0; int exact = 1, res = RDOC_OK;
    if(d->has_store && rstore_load(&d->sb, d->store) == 0){
        const rstore_ent_t *e = rstore_find(&d->sb, d->key);
        if(e){
            if(rstore_match(e, src->size, src->mtime_s, src->mtime_ns) && e->off >= d->rs.base && e->off <= src->size && e->dy >= 0){
                start.off = (off_t)e->off; start.st = rs_state_unpack(e->state); dy = e->dy;
                d->saved = 1; d->s_off = e->off; d->s_st = e->state; d->s_dy = e->dy;
                blk = e->blk; exact = e->key == view->key; d->s_blk = e->blk; d->s_key = e->key;
            } else res = RDOC_RESTARTED;
        }
    }
    r = rs_page_at(&d->rs, start, start.off, &d->nx);
    if(r && r != RS_E_READ && start.off != d->rs.base){              /* a saved place this file cannot be cut at */
        start = rs_doc_start(&d->rs); dy = 0; blk = 0; exact = 1; d->saved = 0;
        r = rs_page_at(&d->rs, start, start.off, &d->nx);
    }
    if(r){ *err = map(d, r); rs_doc_free(&d->rs); free(d); return NULL; }
    d->land_blk = blk; d->land_exact = exact;
    begin_load(d, LAND_SAVED, dy, 0, 0);
    *err = res;
    return d;
}
int rdoc_close(rdoc_t *d){
    if(!d) return 0;
    int r = d->dead ? 0 : rdoc_save(d);
    rs_prev_cancel(&d->rs);
    d->v->steps(d->vc, 0);
    d->v->clear(d->vc);
    d->v->destroy(d->vc);
    rs_page_free(&d->pg); rs_page_free(&d->nx);
    rs_doc_free(&d->rs);
    free(d);
    return r;
}
int rdoc_where(const rdoc_t *d, off_t *chunk, int32_t *top, int32_t *h){
    if(chunk) *chunk = d->pg.start.off;
    if(top) *top = d->ntops ? d->tops[d->cur] : -1;
    if(h) *h = d->shown_h;
    return d->state != ST_IDLE;
}
