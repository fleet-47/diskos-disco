/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Reader (SCR_READER): pick a Markdown file on the SD card and read it a screen page at a time.
 *
 * The list browses /tmp/sdcard like Files (folderbrowser.c), showing folders and .md files and hiding names that
 * start with a dot. An open file is the reader document (reader_doc.h): this screen gives it the page area, turns its
 * pages from two tap zones (right half Next, left half Previous) and shows its progress. While a file is open the
 * list's rows are dropped, so nothing animates behind the page, and built again when it closes. */
#include "screens.h"
#include "theme.h"
#include "theme_kit.h"
#include "curvelist.h"
#include "vlist.h"
#include "sdio.h"
#include "crashlog.h"
#include "reader_doc.h"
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
/* The page area, inside the round screen: y 78-302 under the header; its farthest corners are about 173 px from the
 * centre, inside the 180 px circle with a margin (to be judged in the UX review). */
#define RD_PAGE_X      58
#define RD_PAGE_Y      78
#define RD_PAGE_W      244
#define RD_PAGE_H      224
#define RD_ZONE_Y      72                      /* the tap zones: from under the header to the bottom, each half wide */

/* ---- the file list (folderbrowser.c's scan and rows, folders and .md files only) ---------------------------------- */
typedef struct { char name[RD_NAMELEN]; int is_dir; } rd_entry_t;
static char        g_dir[RD_MAXPATH];
static rd_entry_t *g_ent;
static int         g_nent, g_ent_cap;
static lv_obj_t   *g_root, *g_title, *g_list, *g_doc, *g_pct, *g_zone[2];
static lv_timer_t *g_fill;                     /* list rows (folderbrowser.c fill timer) */
static int         g_fill_i, g_trunc;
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
                if(!ne){ g_trunc = 1; break; }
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
    g_trunc = 0;
    scan_leased();
    sd_io_end();
    if(g_trunc) ui_toast("Not enough memory to list every file");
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
static int32_t g_list_sy;                       /* the list's scroll position while a file is open */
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
    int first = g_nent < 20 || g_list_sy > 0 ? g_nent : 20;   /* returning to a scrolled list: every row at once */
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
static char    g_path[RD_MAXPATH];
static rdoc_t *g_rd;

static void doc_close(int save);
static void list_show(void);
static void report(int err){
    switch(err){
    case RDOC_E_SD:      ui_toast("SD card is not ready"); break;
    case RDOC_E_OPEN:    ui_toast("Can't open file"); break;
    case RDOC_E_CHANGED: ui_toast("File changed - open it again"); break;
    case RDOC_E_NOMEM:   ui_toast("Not enough memory to show this page"); break;
    default:             ui_toast("Couldn't read file"); break;
    }
}
static void pct_update(void){
    int p = g_rd ? rdoc_percent(g_rd) : -1;
    char b[8]; if(p >= 0) snprintf(b, sizeof b, "%d%%", p); else b[0] = 0;
    if(strcmp(lv_label_get_text(g_pct), b)) lv_label_set_text(g_pct, b);
}
static void doc_event(void *ctx, rdoc_ev_t ev, int err){
    (void)ctx;
    if(ev == RDOC_EV_SHOWN){ pct_update(); return; }
    report(err);
    if(ev == RDOC_EV_FAILED){ doc_close(0); list_show(); }
}
static void turn(int dir){
    if(!g_rd) return;
    int r = rdoc_turn(g_rd, dir);
    if(r == RDOC_FINDING) ui_toast("Finding the previous page");
    else if(r < 0){ report(r); if(r == RDOC_E_CHANGED){ doc_close(0); list_show(); } }
}
/* a tap zone: a press that moved is a swipe (Back, Home, Quick Settings), not a page turn */
static void zone_cb(lv_event_t *e){
    if(ui_press_travel() >= ui_get_swipe_thresh()) return;
    turn((int)(intptr_t)lv_event_get_user_data(e));
}
/* write where this file was left (on leaving the document or the screen, at power-off, when the screen goes off) */
void reader_save_position(void){
    if(g_rd && rdoc_save(g_rd) != 0) ui_toast("Couldn't save reading position");
}
/* close the open file; save: say so when where it was left could not be written */
static void doc_close(int save){
    if(!g_rd) return;
    int r = rdoc_close(g_rd);                                  /* a failed or replaced document is not saved */
    g_rd = NULL;
    if(r && save) ui_toast("Couldn't save reading position");
}
static void list_show(void){
    lv_obj_add_flag(g_doc, LV_OBJ_FLAG_HIDDEN); lv_obj_add_flag(g_pct, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(g_zone[0], LV_OBJ_FLAG_HIDDEN); lv_obj_add_flag(g_zone[1], LV_OBJ_FLAG_HIDDEN);
    if(lv_obj_has_flag(g_list, LV_OBJ_FLAG_HIDDEN)){            /* back from a file: its rows again, where they were */
        lv_obj_remove_flag(g_list, LV_OBJ_FLAG_HIDDEN);
        list_rebuild();
        if(g_list_sy > 0){ lv_obj_update_layout(g_list); lv_obj_scroll_to_y(g_list, g_list_sy, LV_ANIM_OFF); vlist_follow(&g_vl); curvelist_update(&g_cl); }
        g_list_sy = 0;
    }
    theme_title_text(g_title, strcmp(g_dir, RD_ROOT) == 0 ? "Reader" : base_name(g_dir));
}
/* the list's rows go while a file is open (a long name's scrolling label would keep animating behind the page) */
static void list_drop(void){
    g_list_sy = lv_obj_get_scroll_y(g_list);
    fill_stop();
    vlist_end(&g_vl);
    lv_obj_clean(g_list);
    lv_obj_add_flag(g_list, LV_OBJ_FLAG_HIDDEN);
}
static void doc_open(const char *name){
    char path[RD_MAXPATH];
    int n = snprintf(path, sizeof path, "%s/%s", g_dir, name);
    if(n <= 0 || n >= (int)sizeof path){ ui_toast("Path too long"); return; }
    crashlog_where("reader open");
    snprintf(g_path, sizeof g_path, "%s", path);
    int err;
    g_rd = rdoc_open(g_path, g_doc, doc_event, NULL, &err);
    if(!g_rd){ report(err); return; }
    if(err == RDOC_RESTARTED) ui_toast("File changed - starting from the beginning");
    list_drop();
    lv_label_set_text(g_pct, "");
    lv_obj_remove_flag(g_doc, LV_OBJ_FLAG_HIDDEN); lv_obj_remove_flag(g_pct, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(g_zone[0], LV_OBJ_FLAG_HIDDEN); lv_obj_remove_flag(g_zone[1], LV_OBJ_FLAG_HIDDEN);
    theme_title_text(g_title, name);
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
    if(g_rd){ doc_close(1); list_show(); return 1; }
    return list_ascend();
}
/* the screen is fully hidden (screenmgr.c): save where the file was left and free it. The list stays, as Files keeps
 * its list: Back can return to this screen without it being opened again. */
void reader_release(void){
    if(g_rd){ doc_close(1); list_show(); }
}
static void back_cb(lv_event_t *e){ (void)e; screen_back(); }
static lv_obj_t *zone(lv_obj_t *root, int x, int dir, const char *action){
    lv_obj_t *z = lv_obj_create(root);
    lv_obj_remove_style_all(z);
    lv_obj_set_pos(z, x, RD_ZONE_Y); lv_obj_set_size(z, 180, 360 - RD_ZONE_Y);
    lv_obj_remove_flag(z, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(z, LV_OBJ_FLAG_CLICKABLE);
    ui_on(z, zone_cb, LV_EVENT_CLICKED, (void *)(intptr_t)dir, action, UI_CORE);
    kit_bare(z);
    lv_obj_add_flag(z, LV_OBJ_FLAG_HIDDEN);
    return z;
}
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
    g_doc = lv_obj_create(root);                               /* the page area; the document fills it */
    lv_obj_remove_style_all(g_doc);
    lv_obj_set_pos(g_doc, RD_PAGE_X, RD_PAGE_Y); lv_obj_set_size(g_doc, RD_PAGE_W, RD_PAGE_H);
    lv_obj_remove_flag(g_doc, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    kit_bare(g_doc);                                           /* the theme kit leaves the page alone */
    lv_obj_add_flag(g_doc, LV_OBJ_FLAG_HIDDEN);
    g_zone[0] = zone(root, 0, -1, "reader.prev");              /* not mirrored: left half Previous, right half Next */
    g_zone[1] = zone(root, 180, 1, "reader.next");
    snprintf(g_dir, sizeof g_dir, "%s", RD_ROOT);
}
void reader_open(void){
    if(g_rd){ doc_close(1); list_show(); }
    snprintf(g_dir, sizeof g_dir, "%s", RD_ROOT);
    list_show();
    list_scan(); list_rebuild();
    screen_show(SCR_READER);
}
void reader_landing(void){
    applanding_show("Reader", "Books on your SD card.",
                    "Opens Markdown (.md) files. Your music keeps playing.", "Open", APP_BUILTIN_READER);
}
/* host renders: open a file of the current folder by name; turn a page (the tap zones' action); a turn still pending */
void reader_test_open(const char *name){ doc_open(name); }
int  reader_test_turn(int dir){ return g_rd ? rdoc_turn(g_rd, dir) : RDOC_E_READ; }
int  reader_test_open_doc(void){ return g_rd != NULL; }
