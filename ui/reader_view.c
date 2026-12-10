/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The Reader document's adapters on the device (reader_doc_int.h): the SD source and the LVGL view; and rdoc_open,
 * which joins them to the document.
 *
 * SD source: every read is one SD lease with the file opened, checked unchanged (size and modification time), read
 * and closed inside it.
 *
 * View: a non-scrollable clip box inside the screen's window holds a column with one lv_markdown widget per segment.
 * A page is shown by moving the column up (lv_obj_set_y) and setting the clip box to the page's height, so nothing
 * scrolls and no scroll event fires. Rows for page breaks: in a spangroup whose spans all use its own font every line
 * has the same pitch, font line height + line space (lvgl lv_span.c: each line is as tall as its tallest span's font
 * plus the line space, the last line space dropped), so line k starts at k * pitch; a spangroup with mixed fonts is
 * measured with lv_spangroup_set_max_lines(k) + lv_spangroup_get_expand_height (the height of its first k lines). A
 * label (code blocks) has the same pitch for every line (lv_label.c). Anything else without children (a rule) is one
 * row. */
#include "screens.h"
#include "theme.h"
#include "theme_kit.h"
#include "sdio.h"
#include "reader_doc_int.h"
#include "reader_store.h"
#include "lv_markdown.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define RV_TICK_MS   16                     /* the step timer, as the list fill timers */
#define RV_ROWS_MAX  65536                  /* rows in a chunk, at most (one per source byte is far more than a chunk) */
#define RV_END_TEXT  "End of book"          /* the last page's final row */
#define RV_LEADING_X2 3                     /* body line pitch = 1.5 x the font size (book leading), in halves */
#define RV_PARA_EXTRA 10                    /* a paragraph break is this much more than a line break */

/* ---- the SD source ------------------------------------------------------------------------------------------------- */
typedef struct { char path[1024]; int64_t size, mt_s, mt_ns; } rv_file_t;
static int sd_read(void *ctx, off_t off, char *buf, size_t n){
    const rv_file_t *f = ctx;
    if(!sd_io_begin()) return RDOC_E_SD;
    int fd = open(f->path, O_RDONLY | O_CLOEXEC);
    if(fd < 0){ sd_io_end(); return RDOC_E_OPEN; }
    struct stat st;
    if(fstat(fd, &st) != 0 || (int64_t)st.st_size != f->size || (int64_t)st.st_mtim.tv_sec != f->mt_s || (int64_t)st.st_mtim.tv_nsec != f->mt_ns){
        close(fd); sd_io_end(); return RDOC_E_CHANGED;
    }
    size_t got = 0;
    while(got < n){
        ssize_t r = pread(fd, buf + got, n - got, off + (off_t)got);
        if(r < 0){ if(errno == EINTR) continue; break; }
        if(r == 0) break;
        got += (size_t)r;
    }
    close(fd);
    sd_io_end();
    return got == n ? (int)n : RDOC_E_READ;
}

/* ---- the LVGL view ----------------------------------------------------------------------------------------------- */
typedef struct {
    rdoc_view_t ops;
    lv_obj_t *clip, *col; int nseg;
    lv_obj_t *seg[RDOC_SEGS];
    int32_t seg_top[RDOC_SEGS], seg_bot[RDOC_SEGS];
    rdoc_row_t *rows; int nrows, cap;
    lv_timer_t *timer; rdoc_t *doc;
    lv_markdown_style_t style;
    rv_file_t file;
} rv_t;
static rv_t *g_rv;                          /* the open view (one document at a time); host checks read it */

/* the body font's size in px: ui_font_user(16) is 14 / 16 / 18 at Settings > Display > Font Size Small / Medium / Large
 * (ui.c ui_font_user) */
static int body_px(void){ int fs = theme_font_size(); return fs == 0 ? 14 : fs == 2 ? 18 : 16; }
static void style_init(lv_markdown_style_t *s){
    lv_markdown_style_init(s);
    s->body_font = ui_font_user(16);                           /* follows Settings > Display > Font Size */
    s->body_color = TC(TEXT_PRIMARY);
    /* book leading: line pitch (font line height + line space) = 1.5 x the font size, never less than the font's own
     * line height. Montserrat 14 / 16 / 18 have line heights 20 / 24 / 21 (lvgl/src/font): line space 1 / 0 / 6. */
    int32_t pitch = (body_px() * RV_LEADING_X2 + 1) / 2, lh = lv_font_get_line_height(s->body_font);
    s->line_spacing = pitch > lh ? pitch - lh : 0;
    s->paragraph_spacing = s->line_spacing + RV_PARA_EXTRA;
    static const int H[6] = { 22, 20, 18, 18, 16, 16 };        /* ui_font_cjk has 16, 18, 20 and 22 */
    for(int i = 0; i < 6; i++){ s->heading_font[i] = ui_font_cjk(H[i]); s->heading_color[i] = TC(TEXT_PRIMARY); }
    s->bold_font = s->italic_font = s->bold_italic_font = NULL;   /* letter spacing, a softer colour: one font per block */
    s->italic_color = TC(TEXT_SECONDARY);
    s->code_font = NULL;                                       /* the body font */
    s->code_color = TC(TEXT_SECONDARY);
    s->code_bg_color = TC(SURFACE_STRONG);
    s->code_block_bg_color = TC(SURFACE_STRONG);               /* not SURFACE / SURFACE_RAISED: disco.c glass_walk */
    s->blockquote_border_color = TC(BORDER_STRONG);
    s->hr_color = TC(BORDER);
}

static int add_row(rv_t *v, int32_t top, int32_t bot){
    if(v->nrows == v->cap){
        if(v->cap >= RV_ROWS_MAX) return RDOC_E_READ;
        int nc = v->cap ? v->cap * 2 : 512;
        rdoc_row_t *r = realloc(v->rows, sizeof *r * (size_t)nc);
        if(!r) return RDOC_E_NOMEM;
        v->rows = r; v->cap = nc;
    }
    v->rows[v->nrows].top = top; v->rows[v->nrows].bot = bot; v->nrows++;
    return 0;
}
/* the bottoms of a spangroup's lines below its content top, measured line by line; the number of lines */
static int sg_measure(lv_obj_t *sg, int32_t *bots, int max){
    int32_t w = lv_obj_get_content_width(sg), full = lv_spangroup_get_expand_height(sg, w), last = -1;
    int n = 0;
    for(int k = 1; n < max; k++){
        lv_spangroup_set_max_lines(sg, k);
        int32_t hk = lv_spangroup_get_expand_height(sg, w);
        if(hk <= last) break;
        bots[n++] = last = hk;
        if(hk >= full) break;
    }
    lv_spangroup_set_max_lines(sg, -1);
    return n;
}
static int one_font(lv_obj_t *sg, const lv_font_t *f){
    uint32_t n = lv_spangroup_get_span_count(sg);
    for(uint32_t i = 0; i < n; i++){
        lv_span_t *sp = lv_spangroup_get_child(sg, (int32_t)i);
        lv_style_value_t val;
        if(sp && lv_style_get_prop(lv_span_get_style(sp), LV_STYLE_TEXT_FONT, &val) == LV_STYLE_RES_FOUND && val.ptr != f) return 0;
    }
    return 1;
}
static int text_rows(rv_t *v, lv_obj_t *o, int32_t base, int span){
    lv_area_t a; lv_obj_get_content_coords(o, &a);
    int32_t h = lv_area_get_height(&a);
    if(h <= 0) return 0;
    const lv_font_t *f = lv_obj_get_style_text_font(o, LV_PART_MAIN);
    int32_t fh = lv_font_get_line_height(f), ls = lv_obj_get_style_text_line_space(o, LV_PART_MAIN), pitch = fh + ls;
    int32_t y0 = a.y1 - base;
    if(pitch > 0 && (!span || one_font(o, f)) && (h + ls) % pitch == 0){
        for(int32_t k = 0; k < (h + ls) / pitch; k++){ int r = add_row(v, y0 + k * pitch, y0 + k * pitch + fh); if(r) return r; }
        return 0;
    }
    if(!span) return add_row(v, y0, y0 + h);                   /* not established as lines: one row */
    int32_t bots[512]; int n = sg_measure(o, bots, 512), r;
    int32_t top = 0;
    for(int k = 0; k < n; k++){ if((r = add_row(v, y0 + top, y0 + bots[k]))) return r; top = bots[k] + ls; }
    if(n == 512 && top < h) return add_row(v, y0 + top, y0 + h);
    return 0;
}
static int walk(rv_t *v, lv_obj_t *o, int32_t base){
    uint32_t n = lv_obj_get_child_count(o);
    for(uint32_t i = 0; i < n; i++){
        lv_obj_t *c = lv_obj_get_child(o, (int32_t)i);
        if(lv_obj_has_flag(c, LV_OBJ_FLAG_HIDDEN)) continue;
        int r = 0;
        if(lv_obj_check_type(c, &lv_spangroup_class)) r = text_rows(v, c, base, 1);
        else if(lv_obj_check_type(c, &lv_label_class)) r = text_rows(v, c, base, 0);
        else if(lv_obj_get_child_count(c) == 0){
            lv_area_t a; lv_obj_get_coords(c, &a);
            if(lv_area_get_height(&a) > 0) r = add_row(v, a.y1 - base, a.y2 + 1 - base);
        } else r = walk(v, c, base);
        if(r) return r;
    }
    return 0;
}
static int row_cmp(const void *a, const void *b){ const rdoc_row_t *x = a, *y = b; return x->top < y->top ? -1 : x->top > y->top; }

static void v_clear(void *p){
    rv_t *v = p;
    lv_obj_clean(v->col);
    v->nseg = 0; v->nrows = 0;
    lv_obj_set_y(v->col, 0);
}
static int v_append(void *p, const char *md, size_t n, off_t src, uint32_t len){
    (void)src; (void)len;
    rv_t *v = p;
    if(v->nseg >= RDOC_SEGS) return RDOC_E_READ;
    lv_obj_t *w = lv_markdown_create(v->col);
    if(!w) return RDOC_E_NOMEM;
    lv_obj_remove_flag(w, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_markdown_set_style(w, &v->style);
    lv_markdown_set_text(w, md);
    if(n > 0 && !lv_markdown_get_text(w)) return RDOC_E_NOMEM;   /* its copy of the text could not be allocated */
    v->seg[v->nseg++] = w;
    return 0;
}
static int v_append_end(void *p){
    rv_t *v = p;
    lv_obj_t *l = lv_label_create(v->col);
    lv_label_set_text(l, RV_END_TEXT);
    lv_obj_set_width(l, lv_pct(100));
    lv_obj_set_style_text_font(l, TF(UI_16), 0);
    lv_obj_set_style_text_color(l, TC(TEXT_SECONDARY), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    return 0;
}
static int v_finish(void *p, rdoc_layout_t *out){
    rv_t *v = p;
    lv_obj_update_layout(v->col);
    lv_area_t c; lv_obj_get_coords(v->col, &c);
    v->nrows = 0;
    for(int i = 0; i < v->nseg; i++){
        lv_area_t a; lv_obj_get_coords(v->seg[i], &a);
        v->seg_top[i] = a.y1 - c.y1; v->seg_bot[i] = a.y2 + 1 - c.y1;
    }
    int r = walk(v, v->col, c.y1);
    if(r) return r;
    for(int i = 1; i < v->nrows; i++) if(v->rows[i].top < v->rows[i - 1].top){ qsort(v->rows, (size_t)v->nrows, sizeof v->rows[0], row_cmp); break; }
    out->rows = v->rows; out->nrows = v->nrows;
    out->height = lv_area_get_height(&c);
    out->seg_top = v->seg_top; out->seg_bot = v->seg_bot; out->nseg = v->nseg;
    return 0;
}
static void v_show(void *p, int32_t top, int32_t h){
    rv_t *v = p;
    lv_obj_set_y(v->col, -top);
    lv_obj_set_height(v->clip, h);
}
static void tick_cb(lv_timer_t *t){ rv_t *v = lv_timer_get_user_data(t); if(v->doc) rdoc_step(v->doc); }
static void v_steps(void *p, int on){
    rv_t *v = p;
    if(on && !v->timer) v->timer = lv_timer_create(tick_cb, RV_TICK_MS, v);
    else if(!on && v->timer){ lv_timer_delete(v->timer); v->timer = NULL; }
}
static void v_destroy(void *p){
    rv_t *v = p;
    if(v->timer) lv_timer_delete(v->timer);
    lv_obj_delete(v->clip);
    free(v->rows);
    if(g_rv == v) g_rv = NULL;
    free(v);
}
static const rdoc_view_t RV_OPS = { 0, v_clear, v_append, v_append_end, v_finish, v_show, v_steps, v_destroy };

/* ---- rdoc_open ------------------------------------------------------------------------------------------------------ */
rdoc_t *rdoc_open(const char *path, struct lv_obj_t *window, rdoc_cb cb, void *ctx, int *err){
    rv_t *v = calloc(1, sizeof *v);
    if(!v){ *err = RDOC_E_NOMEM; return NULL; }
    if(snprintf(v->file.path, sizeof v->file.path, "%s", path) >= (int)sizeof v->file.path){ free(v); *err = RDOC_E_OPEN; return NULL; }
    if(!sd_io_begin()){ free(v); *err = RDOC_E_SD; return NULL; }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    struct stat st; int ok = fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
    if(fd >= 0) close(fd);
    sd_io_end();
    if(!ok){ free(v); *err = RDOC_E_OPEN; return NULL; }
    v->file.size = (int64_t)st.st_size; v->file.mt_s = (int64_t)st.st_mtim.tv_sec; v->file.mt_ns = (int64_t)st.st_mtim.tv_nsec;
    style_init(&v->style);
    lv_obj_remove_flag(window, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_update_layout(window);
    v->ops = RV_OPS;
    v->ops.room = lv_obj_get_content_height(window);
    v->clip = lv_obj_create(window); lv_obj_remove_style_all(v->clip);
    lv_obj_set_size(v->clip, lv_pct(100), 0);
    lv_obj_remove_flag(v->clip, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    v->col = lv_obj_create(v->clip); lv_obj_remove_style_all(v->col);
    lv_obj_set_width(v->col, lv_pct(100)); lv_obj_set_height(v->col, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(v->col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(v->col, v->style.paragraph_spacing, 0);   /* lv_markdown spaces blocks only within a widget */
    lv_obj_remove_flag(v->col, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    rdoc_src_t src = { sd_read, &v->file, (off_t)v->file.size, v->file.mt_s, v->file.mt_ns, v->file.path };
    g_rv = v;
    rdoc_t *d = rdoc_open_with(&src, &v->ops, v, READER_STORE_FILE, cb, ctx, err);
    if(!d){ v_destroy(v); return NULL; }
    v->doc = d;
    return d;
}

/* ---- where books were left ---------------------------------------------------------------------------------------- */
int rdoc_last_read(char *path, size_t cap, int *permille){
    if(!rdoc_last_read_in(READER_STORE_FILE, path, cap, permille)) return 0;
    if(!sd_io_begin()) return 0;                               /* the book must still be there */
    struct stat st; int ok = stat(path, &st) == 0 && S_ISREG(st.st_mode);
    sd_io_end();
    return ok;
}
int rdoc_progress(const char *path){ return rdoc_progress_in(READER_STORE_FILE, path); }

/* host renders (tests/host_render.c review_reader): check the shown page against LVGL itself. Every line of every text block on the page is measured
 * independently of the view's row table (spangroups with lv_spangroup_set_max_lines + get_expand_height, labels with
 * lv_label_get_letter_pos on every character) and must lie wholly inside or wholly outside the page; the page box must
 * lie inside the 360 px circle. *pitch: the body text pitch; *lines: body lines on the page. 0 = good. */
static int chk_bad; static char chk_msg[256];
static void chk_line(int32_t top, int32_t bot, int32_t y1, int32_t y2, const char *what){
    if(bot <= y1 || top >= y2) return;
    if(top < y1 || bot > y2){ if(!chk_bad) snprintf(chk_msg, sizeof chk_msg, "%s line %d-%d cut by page %d-%d", what, top, bot, y1, y2); chk_bad++; }
}
static int chk_body, chk_heads; static const lv_font_t *chk_font;
static void chk_walk(lv_obj_t *o, int32_t y1, int32_t y2){
    uint32_t n = lv_obj_get_child_count(o);
    for(uint32_t i = 0; i < n; i++){
        lv_obj_t *c = lv_obj_get_child(o, (int32_t)i);
        if(lv_obj_has_flag(c, LV_OBJ_FLAG_HIDDEN)) continue;
        lv_area_t a; lv_obj_get_content_coords(c, &a);
        lv_area_t box; lv_obj_get_coords(c, &box);
        if(box.y2 < y1 || box.y1 >= y2) continue;                  /* wholly off the page */
        if(lv_obj_check_type(c, &lv_spangroup_class)){
            static int32_t bots[2048]; int k = sg_measure(c, bots, 2048);
            int32_t ls = lv_obj_get_style_text_line_space(c, LV_PART_MAIN), top = 0;
            int body = lv_obj_get_style_text_font(c, LV_PART_MAIN) == chk_font;
            if(!body && a.y1 >= y1 && a.y1 < y2) chk_heads++;              /* a heading starts on this page */
            for(int j = 0; j < k; j++){
                chk_line(a.y1 + top, a.y1 + bots[j], y1, y2, "span");
                if(body && a.y1 + top >= y1 && a.y1 + bots[j] <= y2) chk_body++;
                top = bots[j] + ls;
            }
        } else if(lv_obj_check_type(c, &lv_label_class)){
            const char *t = lv_label_get_text(c); int32_t fh = lv_font_get_line_height(lv_obj_get_style_text_font(c, LV_PART_MAIN)), last = -1;
            uint32_t len = t ? (uint32_t)strlen(t) : 0;
            for(uint32_t j = 0; j < len; j++){
                lv_point_t p; lv_label_get_letter_pos(c, j, &p);
                if(p.y != last){ chk_line(a.y1 + p.y, a.y1 + p.y + fh, y1, y2, "label"); last = p.y; }
            }
        } else if(lv_obj_get_child_count(c)) chk_walk(c, y1, y2);
    }
}
/* host renders: the resident chunk's start and the page top; 1 while a turn is pending */
int reader_view_where(long long *chunk, int *top){
    if(!g_rv || !g_rv->doc){ *chunk = -1; *top = -1; return 0; }
    off_t c; int32_t t, h; int busy = rdoc_where(g_rv->doc, &c, &t, &h);
    *chunk = (long long)c; *top = (int)t;
    return busy;
}
int reader_view_check(char *msg, size_t cap, int32_t *pitch, int *lines, struct lv_obj_t *extra){
    rv_t *v = g_rv;
    if(!v){ snprintf(msg, cap, "no document"); return 1; }
    lv_obj_update_layout(v->clip);
    lv_area_t k; lv_obj_get_coords(v->clip, &k);
    chk_bad = 0; chk_msg[0] = 0; chk_body = 0; chk_heads = 0; chk_font = v->style.body_font;
    chk_walk(v->col, k.y1, k.y2 + 1);
    int32_t cx[2] = { k.x1, k.x2 + 1 }, cy[2] = { k.y1, k.y2 + 1 }, worst = 0;
    for(int i = 0; i < 2; i++) for(int j = 0; j < 2; j++){
        int32_t dx = cx[i] - 180, dy = cy[j] - 180, d2 = dx * dx + dy * dy;
        if(d2 > worst) worst = d2;
    }
    if(worst >= 180 * 180 && !chk_bad){ snprintf(chk_msg, sizeof chk_msg, "page box corner outside the circle (r^2 %d)", worst); chk_bad++; }
    if(extra && !lv_obj_has_flag(extra, LV_OBJ_FLAG_HIDDEN)){          /* the progress label too */
        lv_obj_update_layout(extra);
        lv_area_t e; lv_obj_get_coords(extra, &e);
        int32_t ex[2] = { e.x1, e.x2 + 1 }, ey[2] = { e.y1, e.y2 + 1 };
        for(int i = 0; i < 2; i++) for(int j = 0; j < 2; j++){
            int32_t dx = ex[i] - 180, dy = ey[j] - 180;
            if(dx * dx + dy * dy >= 180 * 180 && !chk_bad){ snprintf(chk_msg, sizeof chk_msg, "progress label corner outside the circle"); chk_bad++; }
        }
    }
    *pitch = lv_font_get_line_height(chk_font) + v->style.line_spacing;
    *lines = chk_body;
    snprintf(msg, cap, "%s headings=%d (page box %d,%d %dx%d, farthest corner %.1f px from the centre)", chk_bad ? chk_msg : "ok",
             chk_heads, k.x1, k.y1, lv_area_get_width(&k), lv_area_get_height(&k), __builtin_sqrt((double)worst));
    return chk_bad;
}
