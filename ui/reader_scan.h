/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Reader paging (no LVGL): a streaming scanner finds where a Markdown file may be cut into pages ("chunks") and
 * pages into separately rendered segments, so a book of any size is read a bounded page at a time.
 *
 * A clean cut is the start of a line with no indentation that is not a list item marker, directly after a blank
 * line, outside a fenced code block and outside an HTML block of types 1-5 (CommonMark 0.31.2 sections 4.5, 4.6,
 * 4.8, 4.9, 5.1-5.3). Nothing but a link reference definition (section 4.7) reaches across a clean cut. When a page
 * or segment has no clean cut inside its budget it is cut before a list marker line, else at a line start, else
 * inside a line (after a space, else on a UTF-8 character boundary); a cut inside a fenced code block closes the
 * fence before the cut and opens it again after it.
 *
 * Memory is fixed: the page buffer (RS_CHUNK_BYTES), the scan slice (RS_SCAN_SLICE) and the arrays below. Offsets
 * are off_t (64-bit on musl and on the host). */
#ifndef READER_SCAN_H
#define READER_SCAN_H
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifndef RS_CHUNK_BYTES
#define RS_CHUNK_BYTES 16384        /* page text (source bytes); needs measuring on the Disc */
#endif
#ifndef RS_CHUNK_LINES
#define RS_CHUNK_LINES 512          /* lines per page: bounds children per parent and teardown */
#endif
#ifndef RS_SEGMENT_MAX
#define RS_SEGMENT_MAX 8192         /* the largest single lv_markdown call */
#endif
#ifndef RS_CHECKPOINTS
#define RS_CHECKPOINTS 64           /* known clean cut offsets kept for Previous */
#endif
#ifndef RS_HISTORY
#define RS_HISTORY 16               /* page starts remembered for Previous after Next */
#endif
#ifndef RS_SCAN_SLICE
#define RS_SCAN_SLICE 32768         /* bytes scanned per step of the Previous search */
#endif
#define RS_FENCE_MAX 255            /* a longer opening fence is kept as 255 characters */
/* segments in a page: one per clean cut (at most one per line), plus the forced splits of over-long segments */
#define RS_SEG_CAP (RS_CHUNK_LINES + 2 * (RS_CHUNK_BYTES / RS_SEGMENT_MAX) + 6)
/* a segment's text: its bytes, a repeated opening fence and a closing fence */
#define RS_SEG_TEXT_CAP (RS_SEGMENT_MAX + 2 * (RS_FENCE_MAX + 8) + 1)

#define RS_STRIP 1                  /* the cut was forced: drop the first line's leading spaces (outside code) */
#define RS_CONT  2                  /* the cut is inside a line: the first line continues the one before */
typedef struct {
    uint8_t fch;                    /* 0, '`' or '~': inside a fenced code block */
    uint8_t flen, find;             /* its fence length and indentation */
    uint8_t html;                   /* 1-5: inside an HTML block of that type */
    uint8_t flags;                  /* RS_STRIP, RS_CONT (cut positions only) */
} rs_state_t;
typedef struct { off_t off; rs_state_t st; } rs_pos_t;

enum { RS_C_LINE = 0, RS_C_LIST = 1, RS_C_CLEAN = 2 };
typedef void (*rs_line_cb)(void *ctx, off_t off, int cls, rs_state_t st);

typedef struct {
    rs_state_t st;                  /* block state for the next line */
    off_t pos;                      /* offset of the next byte */
    off_t line_off;                 /* start of the current line */
    rs_state_t line_st;             /* block state at its start */
    int prev_blank, blank, cont, cr, started, decided;
    int in_indent, indent, tab;
    uint8_t dbuf[12]; int dn;       /* the line's first bytes, for its cut class */
    uint8_t pre[16]; int npre;      /* first bytes after the indentation, for HTML start conditions */
    int run_state, run_ch, run_len, ws_after, bt_after;
    int htype, hdone, hend;
    char tail[12]; int ntail;
} rs_scan_t;

void rs_scan_init(rs_scan_t *s, off_t off, rs_state_t st, int cont);
void rs_feed(rs_scan_t *s, const char *d, size_t n, rs_line_cb cb, void *ctx);
void rs_finish(rs_scan_t *s, rs_line_cb cb, void *ctx);          /* end of file */
int  rs_pending(const rs_scan_t *s, off_t *off, rs_state_t *st);  /* a line start not yet classified */

typedef int (*rs_read_fn)(void *ctx, off_t off, char *buf, size_t n);   /* n bytes, or -1 */

typedef struct { uint32_t off; rs_state_t st; } rs_seg_t;
typedef struct {
    rs_pos_t start, end;            /* the page is [start.off, end.off) */
    int eof;                        /* it ends at the end of the file */
    char *buf; uint32_t n;          /* its bytes (malloc), until rs_page_drop_buf */
    int nseg; rs_seg_t seg[RS_SEG_CAP];
} rs_page_t;

typedef struct { off_t off; int cls; rs_state_t st; } rs_entry_t;
typedef struct {
    off_t size, base;               /* base: 0, or 3 after a UTF-8 byte order mark */
    rs_read_fn read; void *rctx;
    off_t cp[RS_CHECKPOINTS]; int ncp; off_t stride;
    rs_pos_t hist[RS_HISTORY]; int nhist, hhead;
    rs_entry_t ent[RS_CHUNK_LINES]; int nent, overflow; off_t pfrom;   /* a page scan's line starts after pfrom */
    struct {
        int active;
        rs_pos_t target; off_t from, win;   /* scan [from, target.off); the page may start at win or later */
        rs_scan_t sc;
        rs_entry_t ring[RS_CHUNK_LINES]; int rhead, rn;
        off_t first_space, first_lead; rs_state_t win_st; int win_seen;
        char *buf;
    } job;
} rs_doc_t;

int  rs_doc_init(rs_doc_t *d, off_t size, rs_read_fn read, void *ctx);   /* 0, or -1 (read failed) */
void rs_doc_free(rs_doc_t *d);
rs_pos_t rs_doc_start(const rs_doc_t *d);
/* the page from start, cut as late as the budget allows: 0, -1 read failed, -2 out of memory, -3 internal */
int  rs_page_at(rs_doc_t *d, rs_pos_t start, rs_page_t *pg);
int  rs_page_range(rs_doc_t *d, rs_pos_t start, rs_pos_t end, rs_page_t *pg);   /* exactly [start, end) */
void rs_page_drop_buf(rs_page_t *pg);
void rs_page_free(rs_page_t *pg);
int  rs_segment_text(const rs_page_t *pg, int i, char *out, size_t cap);   /* length, or -1 */
void rs_hist_push(rs_doc_t *d, rs_pos_t p);
int  rs_hist_pop(rs_doc_t *d, rs_pos_t *p);
void rs_hist_clear(rs_doc_t *d);
/* the page that ends at target, found by scanning from the nearest checkpoint in steps */
int  rs_prev_start(rs_doc_t *d, rs_pos_t target);                    /* 0 started, 1 no page before, -2 no memory */
int  rs_prev_step(rs_doc_t *d, size_t maxbytes, rs_pos_t *result);   /* 0 more, 1 done, -1 read failed */
void rs_prev_cancel(rs_doc_t *d);
uint32_t rs_state_pack(rs_state_t st);
rs_state_t rs_state_unpack(uint32_t v);
#endif
