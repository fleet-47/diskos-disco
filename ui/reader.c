/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Reader (SCR_READER): pick a Markdown file on the SD card and read it a page at a time.
 *
 * The list browses /tmp/sdcard like Files (folderbrowser.c), showing folders and .md files and hiding names that
 * start with a dot. A file is read through reader_scan.c: one page (at most RS_CHUNK_BYTES of the file) is in memory
 * at a time, split into segments that each get their own lv_markdown widget, rendered a few per timer tick so the
 * main loop (and the queue hand-off, the screensaver, the player's state) keeps running. Every read is one SD lease
 * with the file opened and closed inside it; a file whose size or modification time changed is not read again.
 * Where each file was left is kept in /usr/data (reader_store.c) and the file reopens there. */
#include "screens.h"
#include "theme.h"
#include "theme_kit.h"
#include "curvelist.h"
#include "vlist.h"
#include "sdio.h"
#include "crashlog.h"
#include "reader_scan.h"
#include "reader_store.h"
#include "lv_markdown.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#define RD_ROOT        "/tmp/sdcard"
#define RD_MAXPATH     1024
#define RD_NAMELEN     256
#define RD_MAX_ENTRIES 4000                    /* as FB_MAX_ENTRIES (folderbrowser.c) */
#define RD_ROW_W       268
#define RD_ROW_H       TH_ROW_H
#define RD_TICK_MS     16                      /* the fill timer, as folderbrowser.c */
#define RD_RENDER_TICK_BYTES 4096              /* segment bytes rendered per tick; needs measuring on the Disc */

/* ---- the file list (folderbrowser.c's scan and rows, folders and .md files only) ---------------------------------- */
typedef struct { char name[RD_NAMELEN]; int is_dir; } rd_entry_t;
static char        g_dir[RD_MAXPATH];
static rd_entry_t *g_ent;
static int         g_nent, g_ent_cap;
static lv_obj_t   *g_root, *g_title, *g_list, *g_doc, *g_pct;
static lv_timer_t *g_fill;                     /* list rows (folderbrowser.c fill timer) */
static lv_timer_t *g_tick;                     /* page segments, then the Previous search */
static int         g_fill_i;
static curvelist_t g_cl;
static vlist_t     g_vl;

static int has_ext(const char *name, const char *ext){
    size_t nl = strlen(name), el = strlen(ext);
    return nl > el && !strcasecmp(name + nl - el, ext);
}
static int ent_cmp(const void *a, const void *b){
    const rd_entry_t *x = a, *y = b;
    if(x->is_dir != y->is_dir) return y->is_dir - x->is_dir;
    return strcasecmp(x->name, y->name);
}
static void scan_leased(void){
    g_nent = 0;
    DIR *d = opendir(g_dir);
    if(!d) return;
    struct dirent *e;
    for(int pass = 0; pass < 2; pass++){                         /* folders first, so the cap never hides one */
        for(errno = 0; (e = readdir(d)); errno = 0){
            const char *nm = e->d_name;
            if(nm[0] == '.') continue;                           /* . and .. and hidden files */
            if(g_nent >= RD_MAX_ENTRIES) break;
            if(g_nent >= g_ent_cap){
                int nc = g_ent_cap ? g_ent_cap * 2 : 128;
                if(nc > RD_MAX_ENTRIES) nc = RD_MAX_ENTRIES;
                rd_entry_t *ne = realloc(g_ent, (size_t)nc * sizeof *g_ent);
                if(!ne) break;
                g_ent = ne; g_ent_cap = nc;
            }
            int is_dir;
            if(e->d_type == DT_DIR) is_dir = 1;
            else if(e->d_type == DT_REG) is_dir = 0;
            else {
                char path[RD_MAXPATH];
                int pn = snprintf(path, sizeof path, "%s/%s", g_dir, nm);
                if(pn <= 0 || pn >= (int)sizeof path) continue;
                struct stat st;
                if(lstat(path, &st) != 0) continue;
                if(S_ISDIR(st.st_mode)) is_dir = 1;
                else if(S_ISREG(st.st_mode)) is_dir = 0;
                else continue;
            }
            if(is_dir != (pass == 0)) continue;
            if(!is_dir && !has_ext(nm, ".md")) continue;
            snprintf(g_ent[g_nent].name, sizeof g_ent[0].name, "%s", nm);
            g_ent[g_nent].is_dir = is_dir;
            g_nent++;
        }
        if(pass == 0) rewinddir(d);
    }
    closedir(d);
    if(g_nent > 1) qsort(g_ent, (size_t)g_nent, sizeof g_ent[0], ent_cmp);
}
static void fill_stop(void){ if(g_fill){ lv_timer_delete(g_fill); g_fill = NULL; } }
static void list_scan(void){
    fill_stop();
    if(!sd_io_begin()){ g_nent = 0; return; }
    scan_leased();
    sd_io_end();
}
static const char *base_name(const char *p){ const char *s = strrchr(p, '/'); return (s && s[1]) ? s + 1 : p; }
static void empty_label(const char *msg){
    lv_obj_t *l = lv_label_create(g_list);
    lv_label_set_text(l, msg);
    lv_obj_set_style_text_color(l, TC(TEXT_MUTED), 0);
    lv_obj_set_style_text_font(l, TF(UI_16), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
}
static void row_cb(lv_event_t *e);
static void add_row(int i){
    rd_entry_t *en = &g_ent[i];
    lv_obj_t *r = lv_button_create(g_list);
    lv_obj_remove_style_all(r);
    lv_obj_set_size(r, RD_ROW_W, RD_ROW_H);
    lv_obj_add_flag(r, LV_OBJ_FLAG_USER_1);                     /* curves with the circle */
    lv_obj_set_style_radius(r, TH_R_ROW, 0);
    lv_obj_set_style_bg_color(r, TC(SURFACE), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(r, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_clear_flag(r, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_ext_click_area(r, 2);
    ui_on(r, row_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i, "reader.open", UI_CORE);
    lv_obj_t *ic = lv_label_create(r);
    lv_label_set_text(ic, en->is_dir ? LV_SYMBOL_DIRECTORY : LV_SYMBOL_FILE);
    lv_obj_set_pos(ic, 12, 17);
    lv_obj_set_style_text_font(ic, TF(UI_16), 0);
    lv_obj_set_style_text_color(ic, en->is_dir ? ui_current_accent() : TC(TEXT_DISABLED), 0);
    lv_obj_t *nm = lv_label_create(r);
    lv_label_set_text(nm, en->name);
    lv_label_set_long_mode(nm, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_pos(nm, 40, en->is_dir ? 15 : 6);
    lv_obj_set_size(nm, en->is_dir ? RD_ROW_W - 72 : RD_ROW_W - 50, 22);
    lv_obj_set_style_text_font(nm, ui_font_user(18), 0);
    lv_obj_set_style_text_color(nm, TC(TEXT_PRIMARY), 0);
    if(en->is_dir){
        lv_obj_t *ch = lv_label_create(r);
        lv_label_set_text(ch, LV_SYMBOL_RIGHT);
        lv_obj_set_pos(ch, RD_ROW_W - 26, 18);
        lv_obj_set_style_text_font(ch, TF(UI_14), 0);
        lv_obj_set_style_text_color(ch, TC(TEXT_DISABLED), 0);
    } else {
        lv_obj_t *dt = lv_label_create(r);
        lv_label_set_text(dt, "MD");
        lv_obj_set_pos(dt, 40, 30);
        lv_obj_set_style_text_font(dt, TH_F_DETAIL, 0);
        lv_obj_set_style_text_color(dt, TC(TEXT_SECONDARY), 0);
    }
    theme_list_row(r);
}
static void list_fill_cb(lv_timer_t *t){
    (void)t;
    int end = g_fill_i + 40; if(end > g_nent) end = g_nent;
    for(; g_fill_i < end; g_fill_i++) add_row(g_fill_i);
    if(g_fill_i >= g_nent){ fill_stop(); lv_obj_update_layout(g_list); curvelist_update(&g_cl); }
}
static void list_rebuild(void){
    fill_stop();
    theme_title_text(g_title, strcmp(g_dir, RD_ROOT) == 0 ? "Reader" : base_name(g_dir));
    vlist_end(&g_vl);
    lv_obj_clean(g_list);
    if(g_nent == 0){
        int lease = sd_io_begin();
        DIR *probe = lease ? opendir(g_dir) : NULL;
        if(!probe){
            if(lease) sd_io_end();
            empty_label(strcmp(g_dir, RD_ROOT) == 0 ? "No SD card" : "Can't open folder");
            return;
        }
        closedir(probe);
        sd_io_end();
        empty_label("Empty folder");
        return;
    }
    lv_obj_scroll_to_y(g_list, 0, LV_ANIM_OFF);
    if(g_nent >= VLIST_MIN){ vlist_begin(&g_vl, g_list, g_nent, RD_ROW_H, 4, 0, 272, add_row); curvelist_update(&g_cl); return; }
    g_fill_i = 0;
    int first = g_nent < 20 ? g_nent : 20;
    for(; g_fill_i < first; g_fill_i++) add_row(g_fill_i);
    lv_obj_update_layout(g_list); curvelist_update(&g_cl);
    if(g_fill_i < g_nent) g_fill = lv_timer_create(list_fill_cb, RD_TICK_MS, NULL);
}
static void list_scroll_cb(lv_event_t *e){ (void)e; vlist_follow(&g_vl); }
static int list_ascend(void){
    if(strcmp(g_dir, RD_ROOT) == 0) return 0;
    char *slash = strrchr(g_dir, '/');
    if(!slash || slash == g_dir || (size_t)(slash - g_dir) < strlen(RD_ROOT)) snprintf(g_dir, sizeof g_dir, "%s", RD_ROOT);
    else *slash = 0;
    list_scan(); list_rebuild();
    return 1;
}

/* ---- the open document ----------------------------------------------------------------------------------------- */
enum { RD_OK = 0, RD_ERR_SD, RD_ERR_OPEN, RD_ERR_CHANGED, RD_ERR_READ };
static char     g_path[RD_MAXPATH];
static int64_t  g_size, g_mt_s, g_mt_ns;
static int      g_open, g_err;
static rs_doc_t g_rs;
static rs_page_t g_pages[2]; static int g_cur;          /* the shown page and the one being built */
static lv_obj_t *g_col, *g_seg_obj[RS_SEG_CAP];         /* the page column and its segment widgets */
static int      g_nseg_shown, g_land, g_land_dy, g_rendering;   /* g_land: 0 top, 1 bottom, 2 resume at g_land_dy */
static int      g_prev_ready, g_prev_wanted; static rs_pos_t g_prev_pos;
static char     g_txt[RS_SEG_TEXT_CAP];
static rstore_t g_store;
static lv_markdown_style_t g_style;

/* one read: a lease, the file opened, checked unchanged, read and closed inside it */
static int doc_read(void *ctx, off_t off, char *buf, size_t n){
    (void)ctx;
    if(!sd_io_begin()){ g_err = RD_ERR_SD; return -1; }
    int fd = open(g_path, O_RDONLY | O_CLOEXEC);
    if(fd < 0){ sd_io_end(); g_err = RD_ERR_OPEN; return -1; }
    struct stat st;
    if(fstat(fd, &st) != 0 || (int64_t)st.st_size != g_size || (int64_t)st.st_mtim.tv_sec != g_mt_s || (int64_t)st.st_mtim.tv_nsec != g_mt_ns){
        close(fd); sd_io_end(); g_err = RD_ERR_CHANGED; return -1;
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
    if(got != n){ g_err = RD_ERR_READ; return -1; }
    return (int)n;
}
static void doc_close(void);
static void list_show(void);
/* a failed read or build: the page on screen stays (it is in memory) */
static void report(int r){
    if(r == -2 || r == -3){ ui_toast("Not enough memory to show this page"); return; }
    switch(g_err){
    case RD_ERR_SD:      ui_toast("SD card is not ready"); break;
    case RD_ERR_OPEN:    ui_toast("Can't open file"); break;
    case RD_ERR_CHANGED: ui_toast("File changed - open it again"); doc_close(); list_show(); break;
    default:             ui_toast("Couldn't read file"); break;
    }
}
static void style_init(void){
    lv_markdown_style_init(&g_style);
    g_style.body_font = ui_font_user(16);                      /* follows Settings > Display > Font Size */
    g_style.body_color = TC(TEXT_PRIMARY);
    static const int H[6] = { 28, 24, 22, 20, 18, 18 };
    for(int i = 0; i < 6; i++){ g_style.heading_font[i] = ui_font_cjk(H[i]); g_style.heading_color[i] = TC(TEXT_PRIMARY); }
    g_style.bold_font = g_style.italic_font = g_style.bold_italic_font = NULL;   /* letter spacing, underline */
    g_style.code_font = NULL;                                  /* the body font */
    g_style.code_color = TC(TEXT_SECONDARY);
    g_style.code_bg_color = TC(SURFACE_STRONG);
    g_style.code_block_bg_color = TC(SURFACE_STRONG);          /* not SURFACE / SURFACE_RAISED: disco.c glass_walk */
    g_style.blockquote_border_color = TC(BORDER_STRONG);
    g_style.hr_color = TC(BORDER);
}
/* the pill button (appshelf.c pill) */
static void pill_label(lv_obj_t *p, const char *s, int x, int y, int w, const lv_font_t *f, lv_color_t c){
    lv_obj_t *l = lv_label_create(p); lv_label_set_text(l, s);
    lv_obj_set_style_text_font(l, f, 0); lv_obj_set_style_text_color(l, c, 0);
    lv_obj_set_width(l, w); lv_label_set_long_mode(l, LV_LABEL_LONG_SCROLL_CIRCULAR); lv_obj_set_height(l, lv_font_get_line_height(f));
    lv_obj_set_pos(l, x, y); lv_obj_remove_flag(l, LV_OBJ_FLAG_CLICKABLE);
}
static void pill(lv_obj_t *col, const char *s, const char *glyph, lv_event_cb_t cb, const char *action){
    lv_obj_t *blk = lv_obj_create(col); lv_obj_remove_style_all(blk);
    lv_obj_set_size(blk, lv_pct(100), 62); lv_obj_remove_flag(blk, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    const lv_font_t *f = TF(UI_18);
    lv_point_t sz; lv_text_get_size(&sz, s, f, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    int gw = glyph ? 26 : 0, w = sz.x + gw + 40;
    lv_obj_t *b = lv_obj_create(blk); lv_obj_remove_style_all(b);
    lv_obj_set_size(b, w, 42); lv_obj_align(b, LV_ALIGN_TOP_MID, 0, 12);
    lv_obj_set_style_radius(b, 21, 0);
    lv_obj_set_style_bg_color(b, TC(SURFACE), 0); lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(b, TC(SURFACE_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_style_border_width(b, 1, 0); lv_obj_set_style_border_color(b, TC(ACCENT_PRIMARY), 0); lv_obj_set_style_border_opa(b, LV_OPA_40, 0);
    lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLLABLE); lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(b, 8);
    ui_on(b, cb, LV_EVENT_CLICKED, NULL, action, UI_CORE);
    if(glyph) pill_label(b, glyph, 18, (42 - lv_font_get_line_height(TF(UI_16))) / 2, 22, TF(UI_16), TC(ACCENT_PRIMARY));
    pill_label(b, s, 20 + gw, (42 - lv_font_get_line_height(f)) / 2, sz.x + 2, f, TC(ACCENT_PRIMARY));
}
/* the top visible segment: its offset in the file, cut state and how far it is scrolled */
static int top_segment(int64_t *off, uint32_t *state, int32_t *dy){
    const rs_page_t *pg = &g_pages[g_cur];
    if(!g_col || g_nseg_shown <= 0) return 0;
    lv_obj_update_layout(g_doc);
    int32_t sy = lv_obj_get_scroll_y(g_doc), cy = lv_obj_get_y(g_col);
    int i = 0;
    for(int k = 0; k < g_nseg_shown; k++){ if(lv_obj_get_y(g_seg_obj[k]) + cy <= sy) i = k; else break; }
    int32_t d = sy - (lv_obj_get_y(g_seg_obj[i]) + cy);
    *off = (int64_t)(pg->start.off + pg->seg[i].off);
    *state = rs_state_pack(i ? pg->seg[i].st : pg->start.st);
    *dy = d > 0 ? d : 0;
    return 1;
}
static void pct_update(void){
    int64_t off; uint32_t st; int32_t dy;
    if(!g_open || g_size <= 0 || !top_segment(&off, &st, &dy)) return;
    char b[8]; snprintf(b, sizeof b, "%d%%", (int)(off * 100 / g_size));
    if(strcmp(lv_label_get_text(g_pct), b)) lv_label_set_text(g_pct, b);
}
static void doc_scroll_cb(lv_event_t *e){ (void)e; if(!g_rendering) pct_update(); }
/* write where this file was left (on leaving the document or the screen, at power-off, when the screen goes off) */
void reader_save_position(void){
    rstore_ent_t e; memset(&e, 0, sizeof e);
    if(!g_open || !top_segment(&e.off, &e.state, &e.dy)) return;
    snprintf(e.path, sizeof e.path, "%s", g_path);
    e.size = g_size; e.mtime_s = g_mt_s; e.mtime_ns = g_mt_ns;
    rstore_load(&g_store, READER_STORE_FILE);
    rstore_put(&g_store, &e);
    if(rstore_save(&g_store, READER_STORE_FILE) != 0) ui_toast("Couldn't save reading position");
}

static void prev_cb(lv_event_t *e);
static void next_cb(lv_event_t *e);
static void page_teardown(rs_page_t *pg){
    if(g_col){ lv_obj_delete(g_col); g_col = NULL; }        /* a column of at most RS_SEG_CAP segment widgets */
    g_nseg_shown = 0; g_rendering = 0;
    rs_page_free(pg);
}
static void render_done(void){
    rs_page_t *pg = &g_pages[g_cur];
    if(pg->eof){
        lv_obj_t *blk = lv_obj_create(g_col); lv_obj_remove_style_all(blk);
        lv_obj_set_size(blk, lv_pct(100), 62); lv_obj_remove_flag(blk, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_t *l = lv_label_create(blk); lv_label_set_text(l, "End of file");
        lv_obj_set_style_text_font(l, TF(UI_16), 0); lv_obj_set_style_text_color(l, TC(TEXT_SECONDARY), 0);
        lv_obj_align(l, LV_ALIGN_CENTER, 0, 0);
    } else pill(g_col, "Next", LV_SYMBOL_RIGHT, next_cb, "reader.next");
    rs_page_drop_buf(pg);
    g_rendering = 0;
    lv_obj_update_layout(g_doc);
    if(g_land == 1) lv_obj_scroll_to_y(g_doc, lv_obj_get_scroll_y(g_doc) + lv_obj_get_scroll_bottom(g_doc), LV_ANIM_OFF);
    else if(g_land == 2 && g_nseg_shown > 0) lv_obj_scroll_to_y(g_doc, lv_obj_get_y(g_col) + lv_obj_get_y(g_seg_obj[0]) + g_land_dy, LV_ANIM_OFF);
    else lv_obj_scroll_to_y(g_doc, 0, LV_ANIM_OFF);
    pct_update();
}
/* render segments until the tick's byte budget is used (at least one); 1 when the page is complete, -1 on failure */
static int render_some(void){
    rs_page_t *pg = &g_pages[g_cur];
    uint32_t done = 0;
    while(g_nseg_shown < pg->nseg && (done == 0 || done < RD_RENDER_TICK_BYTES)){
        int i = g_nseg_shown;
        int n = rs_segment_text(pg, i, g_txt, sizeof g_txt);
        if(n < 0) return -1;
        lv_obj_t *md = lv_markdown_create(g_col);
        if(!md) return -1;
        lv_markdown_set_style(md, &g_style);
        lv_markdown_set_text(md, g_txt);
        if(n > 0 && !lv_markdown_get_text(md)) return -1;      /* its copy of the text could not be allocated */
        g_seg_obj[i] = md; g_nseg_shown++;
        uint32_t b = i + 1 < pg->nseg ? pg->seg[i + 1].off : pg->n;
        done += b - pg->seg[i].off + 1;
    }
    if(g_nseg_shown < pg->nseg) return 0;
    render_done();
    return 1;
}
static void tick_cb(lv_timer_t *t);
static void tick_stop(void){ if(g_tick){ lv_timer_delete(g_tick); g_tick = NULL; } }
static void timer_need(void){ if(!g_tick) g_tick = lv_timer_create(tick_cb, RD_TICK_MS, NULL); }
static void prev_search(void){
    g_prev_ready = 0;
    rs_page_t *pg = &g_pages[g_cur];
    if(g_rs.nhist || pg->start.off <= g_rs.base) return;
    if(rs_prev_start(&g_rs, pg->start) == 0) timer_need();
}
static void page_render_start(void){
    rs_page_t *pg = &g_pages[g_cur];
    g_col = lv_obj_create(g_doc); lv_obj_remove_style_all(g_col);
    lv_obj_set_width(g_col, lv_pct(100)); lv_obj_set_height(g_col, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(g_col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(g_col, g_style.paragraph_spacing, 0);   /* lv_markdown spaces blocks only within a widget */
    lv_obj_remove_flag(g_col, LV_OBJ_FLAG_CLICKABLE);
    if(pg->start.off > g_rs.base) pill(g_col, "Previous", LV_SYMBOL_LEFT, prev_cb, "reader.prev");
    g_nseg_shown = 0; g_rendering = 1;
    lv_label_set_text(g_pct, "");
    int r = render_some();                                     /* the first part at once */
    if(r < 0){ g_rendering = 0; report(-2); return; }
    if(r == 0) timer_need();
    prev_search();
}
/* show the page from start (forward), or exactly [start, end) when end is given; land: 0 top, 1 bottom, 2 resume */
static int page_show(rs_pos_t start, const rs_pos_t *end, int land, int dy){
    int nx = !g_cur;
    rs_prev_cancel(&g_rs); g_prev_ready = 0; g_prev_wanted = 0;
    g_err = RD_OK;
    int r = end ? rs_page_range(&g_rs, start, *end, &g_pages[nx]) : rs_page_at(&g_rs, start, &g_pages[nx]);
    if(r){ report(r); return r; }
    page_teardown(&g_pages[g_cur]);                            /* the old page goes before the new one is built */
    g_cur = nx; g_land = land; g_land_dy = dy;
    page_render_start();
    return 0;
}
static void prev_go(void){
    rs_pos_t p;
    rs_page_t *pg = &g_pages[g_cur];
    if(rs_hist_pop(&g_rs, &p)){ if(page_show(p, NULL, 1, 0)) rs_hist_push(&g_rs, p); return; }
    if(g_prev_ready){ rs_pos_t end = pg->start; page_show(g_prev_pos, &end, 1, 0); return; }
    g_prev_wanted = 1;
    if(!g_rs.job.active){ if(rs_prev_start(&g_rs, pg->start) != 0){ g_prev_wanted = 0; report(-2); return; } timer_need(); }
    ui_toast("Finding the previous page");
}
static void prev_cb(lv_event_t *e){ (void)e; if(!g_rendering) prev_go(); }
static void next_cb(lv_event_t *e){
    (void)e;
    if(g_rendering) return;
    rs_page_t *pg = &g_pages[g_cur];
    rs_pos_t here = pg->start, next = pg->end;
    rs_hist_push(&g_rs, here);
    if(page_show(next, NULL, 0, 0)){ rs_pos_t x; rs_hist_pop(&g_rs, &x); }
}
static void tick_cb(lv_timer_t *t){
    (void)t;
    if(!g_open){ tick_stop(); return; }
    if(g_rendering){
        int r = render_some();
        if(r < 0){ report(-2); g_rendering = 0; }
        return;
    }
    if(g_rs.job.active){
        rs_pos_t res; g_err = RD_OK;
        int r = rs_prev_step(&g_rs, RS_SCAN_SLICE, &res);
        if(r == 0) return;
        if(r < 0){ int w = g_prev_wanted; g_prev_wanted = 0; tick_stop(); if(w || g_err == RD_ERR_CHANGED) report(-1); return; }
        g_prev_ready = 1; g_prev_pos = res;
        if(g_prev_wanted){ g_prev_wanted = 0; rs_pos_t end = g_pages[g_cur].start; tick_stop(); page_show(g_prev_pos, &end, 1, 0); return; }
    }
    if(!g_rendering && !g_rs.job.active) tick_stop();
}
static void doc_close(void){
    if(!g_open) return;
    tick_stop();
    rs_prev_cancel(&g_rs);
    page_teardown(&g_pages[g_cur]);
    rs_page_free(&g_pages[!g_cur]);
    rs_doc_free(&g_rs);
    g_open = 0;
}
static void list_show(void){
    lv_obj_add_flag(g_doc, LV_OBJ_FLAG_HIDDEN); lv_obj_add_flag(g_pct, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(g_list, LV_OBJ_FLAG_HIDDEN);
    theme_title_text(g_title, strcmp(g_dir, RD_ROOT) == 0 ? "Reader" : base_name(g_dir));
}
static void doc_open(const char *name){
    char path[RD_MAXPATH];
    int n = snprintf(path, sizeof path, "%s/%s", g_dir, name);
    if(n <= 0 || n >= (int)sizeof path){ ui_toast("Path too long"); return; }
    if(!sd_io_begin()){ ui_toast("SD card is not ready"); return; }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    struct stat st; int ok = fd >= 0 && fstat(fd, &st) == 0;
    if(fd >= 0) close(fd);
    sd_io_end();
    if(!ok){ ui_toast("Can't open file"); return; }
    crashlog_where("reader open");
    snprintf(g_path, sizeof g_path, "%s", path);
    g_size = (int64_t)st.st_size; g_mt_s = (int64_t)st.st_mtim.tv_sec; g_mt_ns = (int64_t)st.st_mtim.tv_nsec;
    g_err = RD_OK;
    if(rs_doc_init(&g_rs, (off_t)g_size, doc_read, NULL) != 0){ report(-1); return; }
    g_open = 1;
    rs_pos_t start = rs_doc_start(&g_rs); int land = 0, dy = 0;
    rstore_load(&g_store, READER_STORE_FILE);
    const rstore_ent_t *e = rstore_find(&g_store, g_path);
    if(e){
        if(rstore_match(e, g_size, g_mt_s, g_mt_ns) && e->off >= g_rs.base && e->off <= g_size){
            start.off = (off_t)e->off; start.st = rs_state_unpack(e->state); land = 2; dy = e->dy;
        } else ui_toast("File changed - starting from the beginning");
    }
    lv_obj_add_flag(g_list, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(g_doc, LV_OBJ_FLAG_HIDDEN); lv_obj_remove_flag(g_pct, LV_OBJ_FLAG_HIDDEN);
    theme_title_text(g_title, name);
    if(page_show(start, NULL, land, dy)){ doc_close(); list_show(); }
}
static void row_cb(lv_event_t *e){
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if(i < 0 || i >= g_nent) return;
    if(g_ent[i].is_dir){
        char next[RD_MAXPATH];
        int n = snprintf(next, sizeof next, "%s/%s", g_dir, g_ent[i].name);
        if(n <= 0 || n >= (int)sizeof next){ ui_toast("Path too long"); return; }
        snprintf(g_dir, sizeof g_dir, "%s", next);
        list_scan(); list_rebuild();
        return;
    }
    char name[RD_NAMELEN]; snprintf(name, sizeof name, "%s", g_ent[i].name);
    doc_open(name);
}

/* ---- the screen ---------------------------------------------------------------------------------------------------- */
/* Back: a document closes to its folder (where it was left is saved), a folder goes up, the top leaves the screen */
int reader_back_consumed(void){
    if(g_open){ reader_save_position(); doc_close(); list_show(); return 1; }
    return list_ascend();
}
/* the screen is fully hidden (screenmgr.c): save where the file was left and free its page. The list stays, as
 * Files keeps its list: Back can return to this screen without it being opened again. */
void reader_release(void){
    if(g_open){ reader_save_position(); doc_close(); list_show(); }
}
static void back_cb(lv_event_t *e){ (void)e; screen_back(); }
void reader_create(lv_obj_t *root){
    g_root = root;
    lv_obj_set_style_bg_color(root, TC(CANVAS), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    g_title = ui_header_cb(root, "Reader", back_cb);
    g_list = lv_obj_create(root);                              /* folderbrowser.c's list */
    lv_obj_remove_style_all(g_list);
    lv_obj_set_pos(g_list, (360 - RD_ROW_W) / 2, 72);
    lv_obj_set_size(g_list, RD_ROW_W, 272);
    lv_obj_set_style_pad_bottom(g_list, 44, 0);
    lv_obj_set_style_bg_opa(g_list, LV_OPA_TRANSP, 0);
    lv_obj_set_flex_flow(g_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(g_list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(g_list, 4, 0);
    lv_obj_set_scroll_dir(g_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(g_list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(g_list, LV_OBJ_FLAG_SCROLL_MOMENTUM);
    lv_obj_add_event_cb(g_list, list_scroll_cb, LV_EVENT_SCROLL, NULL);
    curvelist_attach(&g_cl, g_list, root, RD_ROW_W);
    g_pct = lv_label_create(root);                             /* the progress under the header (appshelf.c subtitle) */
    lv_label_set_text(g_pct, "");
    lv_obj_set_style_text_font(g_pct, TF(UI_14), 0); lv_obj_set_style_text_color(g_pct, TC(ACCENT_PRIMARY), 0);
    lv_obj_set_style_text_align(g_pct, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(g_pct, 200); lv_obj_set_pos(g_pct, 80, th_braun2() ? 66 : 52);   /* as appshelf.c: under the lower Braun 2.0 header */
    lv_obj_add_flag(g_pct, LV_OBJ_FLAG_HIDDEN);
    g_doc = lv_obj_create(root);                               /* lyrics.c's scroll box */
    lv_obj_remove_style_all(g_doc);
    lv_obj_set_pos(g_doc, 40, 76); lv_obj_set_size(g_doc, 280, 250);
    lv_obj_set_style_pad_bottom(g_doc, 44, 0);
    lv_obj_set_style_bg_opa(g_doc, LV_OPA_TRANSP, 0);
    lv_obj_set_scroll_dir(g_doc, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(g_doc, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(g_doc, LV_OBJ_FLAG_SCROLL_MOMENTUM);
    lv_obj_add_event_cb(g_doc, doc_scroll_cb, LV_EVENT_SCROLL, NULL);
    kit_bare(g_doc);                                           /* the theme kit leaves the page alone */
    lv_obj_add_flag(g_doc, LV_OBJ_FLAG_HIDDEN);
    style_init();
    snprintf(g_dir, sizeof g_dir, "%s", RD_ROOT);
}
void reader_open(void){
    if(g_open){ doc_close(); }
    snprintf(g_dir, sizeof g_dir, "%s", RD_ROOT);
    list_show();
    list_scan(); list_rebuild();
    screen_show(SCR_READER);
}
void reader_landing(void){
    applanding_show("Reader", "Books on your SD card.",
                    "Opens Markdown (.md) files. Your music keeps playing.", "Open", APP_BUILTIN_READER);
}
/* host renders: open a file of the current folder by name / press Next */
void reader_test_open(const char *name){ doc_open(name); }
void reader_test_next(void){ next_cb(NULL); }
