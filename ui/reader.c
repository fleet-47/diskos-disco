/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Reader (SCR_READER): pick a Markdown file on the SD card and read it a screen page at a time.
 *
 * The list browses /tmp/sdcard like Files (folderbrowser.c), showing folders and .md files and hiding names that
 * start with a dot; a book's row shows how far it was read. An open file is the reader document (reader_doc.h): this
 * screen gives it the page area, turns its pages from two tap zones (the left 35% Previous, the rest Next) and shows its
 * progress under the text. While a page is shown the header is hidden (Back is the edge swipe) and the list's rows are
 * dropped, so nothing animates behind the page; they are built again when it closes. The Reader opens straight into the
 * book read last, and stays in the folder it was in.
 *
 * The first two rows of every folder set the Reader's text size and page colour (a tap cycles each; the next file opened
 * uses them). An open file sits on a solid black or white page that covers the whole screen. */
#include "screens.h"
#include "theme.h"
#include "theme_kit.h"
#include "curvelist.h"
#include "vlist.h"
#include "sdio.h"
#include "crashlog.h"
#include "reader_doc.h"
#include "onboarding.h"
#include "reader_look.h"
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
/* The page area, with no header while reading: x 58-302, y 58-302; its corners are 172.5 px from the centre, inside
 * the 180 px circle. The progress sits centred in the band under it, where the circle is about 210 px wide. */
#define RD_PAGE_X      58
#define RD_PAGE_Y      58
#define RD_PAGE_W      244
#define RD_PAGE_H      244
#define RD_PCT_X       120
#define RD_PCT_Y       306
#define RD_PCT_W       120
#define RD_CLOCK_Y     34                      /* the time, in the band above the text: the progress band mirrored */
#define RD_ZONE_SPLIT  126                     /* the tap zones, full height: x < 126 (35%) Previous, the rest Next */
#define RD_LAND_TAG_W  260                     /* the landing page's tagline width (roulette.c applanding) */
#define RD_LAND_ABOUT  "Opens Markdown (.md) files.\nYour music keeps playing."   /* as the Apps screen's entry (appshelf.c) */

/* ---- the file list (folderbrowser.c's scan and rows, folders and .md files only) ---------------------------------- */
typedef struct { char name[RD_NAMELEN]; int is_dir; } rd_entry_t;
static char        g_dir[RD_MAXPATH];
static rd_entry_t *g_ent;
static int         g_nent, g_ent_cap;
static lv_obj_t   *g_root, *g_title, *g_list, *g_doc, *g_pct, *g_zone[2];
static lv_obj_t   *g_clock;                    /* the time, shown while a file is open */
static lv_obj_t   *g_page;                     /* the page: opaque, the whole screen, while a file is open */
#define RD_HDR_MAX     16
static lv_obj_t   *g_hdr[RD_HDR_MAX];          /* the header's objects, taken when it is built (themes may reorder */
static int         g_nhdr;                     /* the root's children later: Braun's grille and panel go first) */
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
/* a book's name as shown: the file name without ".md" */
static void book_name(char *out, size_t cap, const char *file){
    snprintf(out, cap, "%s", file);
    size_t n = strlen(out);
    if(n > 3 && !strcasecmp(out + n - 3, ".md")) out[n - 3] = 0;
}
static void empty_label(const char *msg){
    lv_obj_t *l = lv_label_create(g_list);
    lv_label_set_text(l, msg);
    lv_obj_set_style_text_color(l, TC(TEXT_MUTED), 0);
    lv_obj_set_style_text_font(l, TF(UI_16), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
}
static void row_cb(lv_event_t *e);
#define RD_NSET 2                               /* the Reader's own settings: the first rows of every folder */
static void set_detail(char *out, size_t cap, int which){
    if(which == 0) snprintf(out, cap, "%d px", rlook_px()); else snprintf(out, cap, "%s", rlook_white() ? "White" : "Black");
}
static void set_cb(lv_event_t *e){                             /* a tap: the next value, saved; the next file opens with it */
    int which = (int)(intptr_t)lv_event_get_user_data(e);
    if(which == 0) rlook_next_px(); else rlook_toggle_page();
    char b[16]; set_detail(b, sizeof b, which);
    lv_label_set_text(lv_obj_get_child(lv_event_get_current_target_obj(e), 2), b);
}
static void add_set_row(int which){
    lv_obj_t *r = lv_button_create(g_list);
    lv_obj_remove_style_all(r);
    lv_obj_set_size(r, RD_ROW_W, RD_ROW_H);
    lv_obj_add_flag(r, LV_OBJ_FLAG_USER_1);
    lv_obj_set_style_radius(r, TH_R_ROW, 0);
    lv_obj_set_style_bg_color(r, TC(SURFACE), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(r, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_clear_flag(r, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_ext_click_area(r, 2);
    ui_on(r, set_cb, LV_EVENT_CLICKED, (void *)(intptr_t)which, which ? "reader.page" : "reader.size", UI_CORE);
    lv_obj_t *ic = lv_label_create(r);                         /* child 0 */
    lv_label_set_text(ic, LV_SYMBOL_SETTINGS); lv_obj_set_pos(ic, 12, 17);
    lv_obj_set_style_text_font(ic, TF(UI_16), 0); lv_obj_set_style_text_color(ic, TC(TEXT_DISABLED), 0);
    lv_obj_t *nm = lv_label_create(r);                         /* child 1 */
    lv_label_set_text(nm, which ? "Page" : "Text size"); lv_obj_set_pos(nm, 40, 6);
    lv_obj_set_style_text_font(nm, ui_font_user(18), 0); lv_obj_set_style_text_color(nm, TC(TEXT_PRIMARY), 0);
    lv_obj_t *dt = lv_label_create(r);                         /* child 2: the value */
    char b[16]; set_detail(b, sizeof b, which); lv_label_set_text(dt, b); lv_obj_set_pos(dt, 40, 30);
    lv_obj_set_style_text_font(dt, TH_F_DETAIL, 0); lv_obj_set_style_text_color(dt, TC(TEXT_SECONDARY), 0);
    theme_list_row(r);
}
static void add_row(int i){
    if(i < RD_NSET){ add_set_row(i); return; } i -= RD_NSET;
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
    char shown[RD_NAMELEN], detail[16] = "";
    if(en->is_dir) snprintf(shown, sizeof shown, "%s", en->name);
    else {
        book_name(shown, sizeof shown, en->name);
        char path[RD_MAXPATH];
        int pm = snprintf(path, sizeof path, "%s/%s", g_dir, en->name) < (int)sizeof path ? rdoc_progress(path) : -1;
        if(pm >= RDOC_FINISHED) snprintf(detail, sizeof detail, "Finished");
        else if(pm >= 0) snprintf(detail, sizeof detail, "%d%%", pm / 10);    /* started; nothing when unread */
    }
    lv_obj_t *nm = lv_label_create(r);
    lv_label_set_text(nm, shown);
    lv_label_set_long_mode(nm, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_pos(nm, 40, en->is_dir || !detail[0] ? 15 : 6);
    lv_obj_set_size(nm, en->is_dir ? RD_ROW_W - 72 : RD_ROW_W - 50, 22);
    lv_obj_set_style_text_font(nm, ui_font_user(18), 0);
    lv_obj_set_style_text_color(nm, TC(TEXT_PRIMARY), 0);
    if(en->is_dir){
        lv_obj_t *ch = lv_label_create(r);
        lv_label_set_text(ch, LV_SYMBOL_RIGHT);
        lv_obj_set_pos(ch, RD_ROW_W - 26, 18);
        lv_obj_set_style_text_font(ch, TF(UI_14), 0);
        lv_obj_set_style_text_color(ch, TC(TEXT_DISABLED), 0);
    } else if(detail[0]){
        lv_obj_t *dt = lv_label_create(r);
        lv_label_set_text(dt, detail);
        lv_obj_set_pos(dt, 40, 30);
        lv_obj_set_style_text_font(dt, TH_F_DETAIL, 0);
        lv_obj_set_style_text_color(dt, TC(TEXT_SECONDARY), 0);
    }
    theme_list_row(r);
}
static void list_fill_cb(lv_timer_t *t){
    (void)t;
    int total = g_nent + RD_NSET;
    int end = g_fill_i + 40; if(end > total) end = total;
    for(; g_fill_i < end; g_fill_i++) add_row(g_fill_i);
    if(g_fill_i >= total){ fill_stop(); lv_obj_update_layout(g_list); curvelist_update(&g_cl); }
}
static int32_t g_list_sy;                       /* the list's scroll position while a file is open */
static char    g_rows_dir[RD_MAXPATH];          /* the folder whose rows the list holds */
static char    g_list_sy_dir[RD_MAXPATH];       /* the folder g_list_sy belongs to */
static void list_rebuild(void){
    fill_stop();
    snprintf(g_rows_dir, sizeof g_rows_dir, "%s", g_dir);
    theme_title_text(g_title, strcmp(g_dir, RD_ROOT) == 0 ? "Reader" : base_name(g_dir));
    vlist_end(&g_vl);
    lv_obj_clean(g_list);
    if(g_nent == 0){
        const char *msg = "No books here";
        int lease = sd_io_begin();
        DIR *probe = lease ? opendir(g_dir) : NULL;
        if(probe) closedir(probe); else msg = strcmp(g_dir, RD_ROOT) == 0 ? "No SD card" : "Can't open folder";
        if(lease) sd_io_end();
        for(int k = 0; k < RD_NSET; k++) add_row(k);
        empty_label(msg);
        lv_obj_update_layout(g_list); curvelist_update(&g_cl);
        return;
    }
    int total = g_nent + RD_NSET;
    lv_obj_scroll_to_y(g_list, 0, LV_ANIM_OFF);
    if(total >= VLIST_MIN){ vlist_begin(&g_vl, g_list, total, RD_ROW_H, 4, 0, 272, add_row); curvelist_update(&g_cl); return; }
    g_fill_i = 0;
    int first = total < 20 || g_list_sy > 0 ? total : 20;   /* returning to a scrolled list: every row at once */
    for(; g_fill_i < first; g_fill_i++) add_row(g_fill_i);
    lv_obj_update_layout(g_list); curvelist_update(&g_cl);
    if(g_fill_i < total) g_fill = lv_timer_create(list_fill_cb, RD_TICK_MS, NULL);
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
/* the wall clock, as main.c's clock_tick formats it for every screen (12- or 24-hour by the device setting) */
void reader_set_clock(const char *t){
    if(g_clock && strcmp(lv_label_get_text(g_clock), t)) lv_label_set_text(g_clock, t);
}
static int g_hint;                              /* offer the tap-zone hint when the open book's first page is shown */
static void pct_update(void){
    int p = g_rd ? rdoc_permille(g_rd) : -1;
    char b[12]; if(p >= 0) snprintf(b, sizeof b, "%d.%d%%", p / 10, p % 10); else b[0] = 0;
    if(strcmp(lv_label_get_text(g_pct), b)) lv_label_set_text(g_pct, b);
}
static void doc_event(void *ctx, rdoc_ev_t ev, int err){
    (void)ctx;
    if(ev == RDOC_EV_SHOWN){
        pct_update();
        if(g_hint){ g_hint = 0; onboarding_context(HINT_READER); }   /* first-use hint engine (onboarding.c) */
        return;
    }
    report(err);
    if(ev == RDOC_EV_FAILED){ doc_close(0); list_show(); }
}
static int turn(int dir){
    if(!g_rd) return RDOC_E_READ;
    int r = rdoc_turn(g_rd, dir);
    if(r == RDOC_FINDING) ui_toast("Finding the previous page");
    else if(r == RDOC_AT_EDGE && dir > 0) ui_toast("End of book");
    else if(r < 0){ report(r); if(r == RDOC_E_CHANGED){ doc_close(0); list_show(); } }
    return r;
}
/* a tap zone: a press that moved is a swipe (Back, Home, Quick Settings), not a page turn */
static void zone_cb(lv_event_t *e){
    if(ui_press_travel() >= ui_get_swipe_thresh()) return;
    onboarding_discovered(HINT_READER);
    (void)turn((int)(intptr_t)lv_event_get_user_data(e));
}
static void header_show(int on){
    for(int i = 0; i < g_nhdr; i++){
        if(on) lv_obj_remove_flag(g_hdr[i], LV_OBJ_FLAG_HIDDEN); else lv_obj_add_flag(g_hdr[i], LV_OBJ_FLAG_HIDDEN);
    }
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
    lv_obj_add_flag(g_page, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(g_doc, LV_OBJ_FLAG_HIDDEN); lv_obj_add_flag(g_pct, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(g_clock, LV_OBJ_FLAG_HIDDEN);
    header_show(1);
    lv_obj_add_flag(g_zone[0], LV_OBJ_FLAG_HIDDEN); lv_obj_add_flag(g_zone[1], LV_OBJ_FLAG_HIDDEN);
    if(lv_obj_has_flag(g_list, LV_OBJ_FLAG_HIDDEN)){            /* back from a file: its rows again, where they were */
        lv_obj_remove_flag(g_list, LV_OBJ_FLAG_HIDDEN);
        if(strcmp(g_list_sy_dir, g_dir)) g_list_sy = 0;        /* the offset was another folder's: from the top */
        list_rebuild();
        if(g_list_sy > 0){ lv_obj_update_layout(g_list); lv_obj_scroll_to_y(g_list, g_list_sy, LV_ANIM_OFF); vlist_follow(&g_vl); curvelist_update(&g_cl); }
        g_list_sy = 0;
    }
    theme_title_text(g_title, strcmp(g_dir, RD_ROOT) == 0 ? "Reader" : base_name(g_dir));
}
/* the list's rows go while a file is open (a long name's scrolling label would keep animating behind the page) */
static void list_drop(void){
    g_list_sy = lv_obj_get_scroll_y(g_list);
    snprintf(g_list_sy_dir, sizeof g_list_sy_dir, "%s", g_rows_dir);
    fill_stop();
    vlist_end(&g_vl);
    lv_obj_clean(g_list);
    lv_obj_add_flag(g_list, LV_OBJ_FLAG_HIDDEN);
}
static int doc_open(const char *name){
    char path[RD_MAXPATH];
    int n = snprintf(path, sizeof path, "%s/%s", g_dir, name);
    if(n <= 0 || n >= (int)sizeof path){ ui_toast("Path too long"); return 0; }
    crashlog_where("reader open");
    snprintf(g_path, sizeof g_path, "%s", path);
    int err;
    g_hint = 1;
    g_rd = rdoc_open(g_path, g_doc, doc_event, NULL, &err);
    if(!g_rd){ g_hint = 0; report(err); return 0; }
    if(err == RDOC_RESTARTED) ui_toast("File changed - starting from the beginning");
    list_drop();
    header_show(0);
    lv_label_set_text(g_pct, "");
    lv_obj_set_style_bg_color(g_page, rlook_paper(), 0); lv_obj_set_style_text_color(g_pct, rlook_ink(RLOOK_SOFT), 0);
    lv_obj_remove_flag(g_page, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(g_doc, LV_OBJ_FLAG_HIDDEN); lv_obj_remove_flag(g_pct, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_style_text_color(g_clock, rlook_ink(RLOOK_SOFT), 0);
    ui_clock_refresh();                                        /* the time now, not the last 10 s tick's */
    lv_obj_remove_flag(g_clock, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(g_zone[0], LV_OBJ_FLAG_HIDDEN); lv_obj_remove_flag(g_zone[1], LV_OBJ_FLAG_HIDDEN);
    char shown[RD_NAMELEN]; book_name(shown, sizeof shown, name);
    theme_title_text(g_title, shown);
    return 1;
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
static int g_reopen;                            /* the screen was released with a book open: reopen it on return */
int reader_back_consumed(void){
    g_reopen = 0;
    if(g_rd){ doc_close(1); list_show(); return 1; }
    return list_ascend();
}
/* the screen is fully hidden (screenmgr.c): save where the file was left and free it; coming back reopens it there */
void reader_release(void){
    if(g_rd){ doc_close(1); list_show(); g_reopen = 1; }
}
/* the screen is being shown (screenmgr.c): a book that was open when it was released opens again at its saved page */
void reader_entered(void){
    if(!g_reopen || g_rd) return;
    g_reopen = 0;
    doc_open(base_name(g_path));
}
static void back_cb(lv_event_t *e){ (void)e; screen_back(); }
static lv_obj_t *zone(lv_obj_t *root, int x, int w, int dir, const char *action){
    lv_obj_t *z = lv_obj_create(root);
    lv_obj_remove_style_all(z);
    lv_obj_set_pos(z, x, 0); lv_obj_set_size(z, w, 360);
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
    uint32_t h0 = lv_obj_get_child_count(root);
    g_title = ui_header_cb(root, "Reader", back_cb);
    for(uint32_t i = h0; i < lv_obj_get_child_count(root) && g_nhdr < RD_HDR_MAX; i++) g_hdr[g_nhdr++] = lv_obj_get_child(root, (int32_t)i);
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
    g_page = lv_obj_create(root);                              /* the page: covers the theme's backdrop while a file is open */
    lv_obj_remove_style_all(g_page);
    lv_obj_set_pos(g_page, 0, 0); lv_obj_set_size(g_page, 360, 360);
    lv_obj_remove_flag(g_page, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_opa(g_page, LV_OPA_COVER, 0);
    kit_bare(g_page);
    lv_obj_add_flag(g_page, LV_OBJ_FLAG_HIDDEN);
    g_pct = lv_label_create(root);                             /* the progress, in the band under the text */
    lv_label_set_text(g_pct, "");
    lv_obj_set_style_text_font(g_pct, TF(UI_14), 0); lv_obj_set_style_text_color(g_pct, TC(TEXT_SECONDARY), 0);
    lv_obj_set_style_text_align(g_pct, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(g_pct, RD_PCT_W); lv_obj_set_pos(g_pct, RD_PCT_X, RD_PCT_Y);
    lv_obj_add_flag(g_pct, LV_OBJ_FLAG_HIDDEN);
    g_clock = lv_label_create(root);                           /* the time, in the band above the text */
    lv_label_set_text(g_clock, "");
    lv_obj_set_style_text_font(g_clock, TF(UI_14), 0); lv_obj_set_style_text_color(g_clock, TC(TEXT_SECONDARY), 0);
    lv_obj_set_style_text_align(g_clock, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(g_clock, RD_PCT_W); lv_obj_set_pos(g_clock, RD_PCT_X, RD_CLOCK_Y);
    lv_obj_add_flag(g_clock, LV_OBJ_FLAG_HIDDEN);
    g_doc = lv_obj_create(root);                               /* the page area; the document fills it */
    lv_obj_remove_style_all(g_doc);
    lv_obj_set_pos(g_doc, RD_PAGE_X, RD_PAGE_Y); lv_obj_set_size(g_doc, RD_PAGE_W, RD_PAGE_H);
    lv_obj_remove_flag(g_doc, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    kit_bare(g_doc);                                           /* the theme kit leaves the page alone */
    lv_obj_add_flag(g_doc, LV_OBJ_FLAG_HIDDEN);
    g_zone[0] = zone(root, 0, RD_ZONE_SPLIT, -1, "reader.prev");                 /* not mirrored */
    g_zone[1] = zone(root, RD_ZONE_SPLIT, 360 - RD_ZONE_SPLIT, 1, "reader.next");
    snprintf(g_dir, sizeof g_dir, "%s", RD_ROOT);
}
/* the book read last, when it is under the SD card root and still there: its path */
static int last_book(char *path, size_t cap, int *permille){
    if(!rdoc_last_read(path, cap, permille)) return 0;
    size_t n = strlen(RD_ROOT);
    return !strncmp(path, RD_ROOT, n) && path[n] == '/' && strrchr(path, '/')[1];
}
/* the landing page's Open: straight into the book read last, at its saved page, with Back to its folder; else the
 * folder the Reader was in */
void reader_open(void){
    if(g_rd){ doc_close(1); list_show(); }
    g_reopen = 0;
    char path[RD_MAXPATH]; int pm;
    if(last_book(path, sizeof path, &pm)){
        char *slash = strrchr(path, '/'); *slash = 0;
        snprintf(g_dir, sizeof g_dir, "%s", path);
        list_show(); list_scan();
        screen_show(SCR_READER);
        if(!doc_open(slash + 1)) list_rebuild();
        return;
    }
    list_show();
    list_scan(); list_rebuild();
    screen_show(SCR_READER);
}
void reader_landing(void){
    char path[RD_MAXPATH], tag[RD_MAXPATH + 32]; int pm;
    if(!last_book(path, sizeof path, &pm)){
        applanding_show("Reader", "Books on your SD card.", RD_LAND_ABOUT, "Open", APP_BUILTIN_READER);
        return;
    }
    char name[RD_NAMELEN]; book_name(name, sizeof name, base_name(path));
    const lv_font_t *f = TF(UI_16);                            /* the tagline's font (roulette.c applanding) */
    for(;;){                                                   /* shortened, a character at a time, to fit one line */
        snprintf(tag, sizeof tag, "Continue: %s%s \xC2\xB7 %d%%", name, strlen(name) < strlen(base_name(path)) - 3 ? "..." : "", pm / 10);
        lv_point_t sz; lv_text_get_size(&sz, tag, f, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        size_t n = strlen(name);
        if(sz.x <= RD_LAND_TAG_W || n <= 1) break;
        do n--; while(n > 0 && ((unsigned char)name[n] & 0xC0) == 0x80);   /* whole UTF-8 characters */
        name[n] = 0;
        while(n > 0 && name[n - 1] == ' ') name[--n] = 0;
    }
    applanding_show("Reader", tag, RD_LAND_ABOUT, "Open", APP_BUILTIN_READER);
}
/* host renders: open a file of the current folder by name; turn a page as the tap zones do; whether a file is open */
void reader_test_open(const char *name){ doc_open(name); }
int  reader_test_turn(int dir){ return turn(dir); }
int  reader_test_open_doc(void){ return g_rd != NULL; }
lv_obj_t *reader_test_progress_label(void){ return g_pct; }
lv_obj_t *reader_test_page(void){ return g_page; }
lv_obj_t *reader_test_clock_label(void){ return g_clock; }
