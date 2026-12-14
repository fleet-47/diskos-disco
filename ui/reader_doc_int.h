/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Inside the reader document: its two internal seams, for its adapters (reader_view.c) and its tests only.
 *   source: reads the file (adapters: the SD reader in reader_view.c, an in-memory reader in the tests)
 *   view:   lays chunk segments out and shows a window of them (adapters: LVGL in reader_view.c, a fake in the tests)
 * The paging logic in reader_doc.c works on the rows the view reports, so it has no LVGL in it. */
#ifndef READER_DOC_INT_H
#define READER_DOC_INT_H
#include "reader_doc.h"
#include "reader_scan.h"
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define RDOC_SEGS RS_SEG_CAP              /* segments in a chunk, at most */

typedef struct { int32_t top, bot; } rdoc_row_t;   /* one row a page break may fall before: a text line, a rule */
typedef struct {
    const rdoc_row_t *rows; int nrows;    /* every row of the laid-out chunk, top to bottom (view-owned) */
    int32_t height;                       /* the laid-out height */
    const int32_t *seg_top, *seg_bot;     /* each appended segment's box (view-owned) */
    int nseg;
    const int32_t *blk_top;               /* every block's top, top to bottom (view-owned). A block is one child of a segment's
                                           * widget: a paragraph, heading, list item, block quote, code block or rule */
    const int *seg_blk;                   /* nseg + 1 entries: segment i's blocks are blk_top[seg_blk[i]] up to blk_top[seg_blk[i + 1] - 1] */
} rdoc_layout_t;

typedef struct {
    int32_t room;                                           /* the page height */
    void (*clear)(void *v);                                 /* drop every row */
    /* lay out one segment below the others; src, src_len: its place in the file. 0 or RDOC_E_NOMEM */
    int  (*append)(void *v, const char *md, size_t n, off_t src, uint32_t src_len);
    int  (*append_end)(void *v);                            /* the end-of-book row, after the last segment */
    int  (*finish)(void *v, rdoc_layout_t *out);            /* lay out and report the rows: 0 or RDOC_E_* */
    void (*show)(void *v, int32_t top, int32_t h);          /* the window shows [top, top + h) of the rows */
    void (*steps)(void *v, int on);                         /* call rdoc_step about every 16 ms while on */
    void (*destroy)(void *v);                               /* rdoc_close: free the view */
    int32_t key;   /* the layout: two views with the same key lay every segment out to the same rows. Saved with each
                    * position; a position saved under another key reopens at the top of its block. Never 0 (0 marks a
                    * position saved before keys existed). */
} rdoc_view_t;

/* read: n bytes at off, or a negative RDOC_E_* */
typedef struct { int (*read)(void *ctx, off_t off, char *buf, size_t n); void *ctx; off_t size;
                 int64_t mtime_s, mtime_ns; const char *key; } rdoc_src_t;

/* rdoc_open with given adapters and position file (store_file NULL: positions are neither read nor written) */
rdoc_t *rdoc_open_with(const rdoc_src_t *src, const rdoc_view_t *view, void *vctx, const char *store_file,
                       rdoc_cb cb, void *ctx, int *err);
int  rdoc_step(rdoc_t *d);   /* one slice of pending work (a render budget, or one scan slice); 1 while more remains */
/* rdoc_last_read and rdoc_progress on a given position file (no check that the file still exists) */
int  rdoc_last_read_in(const char *store_file, char *path, size_t cap, int *permille);
int  rdoc_progress_in(const char *store_file, const char *path);
/* tests: the resident chunk's start, the shown page's top and height; 1 while a turn is pending */
int  rdoc_where(const rdoc_t *d, off_t *chunk, int32_t *top, int32_t *h);
#endif
