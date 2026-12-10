/* SPDX-License-Identifier: GPL-3.0-or-later */
/* A Markdown file read as screen pages (the Reader's document). The screen sees pages only.
 *
 * Behind this interface: the chunks of the file that are laid out, the scanner that finds where the file may be cut,
 * the checkpoints and the search for the chunk before (only when Previous needs it), the seams between chunks, the
 * reading-position store, the SD access (one lease per read, the file closed inside it, a replaced file refused) and
 * the LVGL layout and window. Memory is one chunk of the file (RS_CHUNK_BYTES of source) laid out plus fixed tables,
 * whatever the file's size. Work that takes longer than one step is sliced on an LVGL timer, so the main loop keeps
 * running. One document at a time. */
#ifndef READER_DOC_H
#define READER_DOC_H
#include <stddef.h>
struct lv_obj_t;
typedef struct rdoc rdoc_t;

enum {
    RDOC_OK = 0,
    RDOC_RESTARTED = 1,      /* rdoc_open: a saved position belonged to an older copy of the file; shown from the start */
    RDOC_E_SD = -1,          /* the SD card is not ready */
    RDOC_E_OPEN = -2,        /* the file could not be opened */
    RDOC_E_CHANGED = -3,     /* the file was replaced while open (size or modification time) */
    RDOC_E_READ = -4,        /* a read failed or the document is inconsistent */
    RDOC_E_NOMEM = -5,
};
/* rdoc_turn results (or a negative RDOC_E_*: nothing changed, the page stays) */
enum {
    RDOC_SHOWN = 0,          /* the page turned */
    RDOC_PENDING = 1,        /* the next chunk is being laid out; cb(RDOC_EV_SHOWN) follows */
    RDOC_FINDING = 2,        /* Previous went past what the document remembers: the chunk before is being searched
                              * for (the page stays meanwhile); cb follows */
    RDOC_AT_EDGE = 3,        /* the first or last page: nothing changes */
    RDOC_BUSY = 4,           /* a turn is still pending: ignored */
};
typedef enum {
    RDOC_EV_SHOWN,           /* a page is on screen (after rdoc_open, and after every turn) */
    RDOC_EV_ERROR,           /* a pending turn failed; the page on screen stays (err: RDOC_E_*) */
    RDOC_EV_FAILED,          /* the document can no longer be shown: close it (err: RDOC_E_*) */
} rdoc_ev_t;
typedef void (*rdoc_cb)(void *ctx, rdoc_ev_t ev, int err);

/* Opens path and starts showing the page where it was left (else the first page) in window: a container the screen
 * placed and sized to the page area. The document owns window's children and makes it non-scrollable. NULL on
 * failure (*err = RDOC_E_*); else *err is RDOC_OK or RDOC_RESTARTED and cb(RDOC_EV_SHOWN) follows. */
rdoc_t *rdoc_open(const char *path, struct lv_obj_t *window, rdoc_cb cb, void *ctx, int *err);
/* dir +1 next page, -1 previous page. Next during RDOC_FINDING cancels the search and goes forward. */
int  rdoc_turn(rdoc_t *d, int dir);
#define RDOC_FINISHED 1000             /* rdoc_permille / rdoc_progress at the last page */
int  rdoc_permille(const rdoc_t *d);  /* reading progress at the shown page, 0-1000 (1000: the last page); -1 before the
                                       * first page is shown */
/* writes where the file was left, only if the shown page moved since it was opened or last saved: 0, or RDOC_E_READ
 * (not saved; an unreadable position file is never overwritten) */
int  rdoc_save(rdoc_t *d);
/* rdoc_save (unless the document failed), then frees everything; window is left empty. NULL-safe. Returns the save's
 * result. */
int  rdoc_close(rdoc_t *d);

/* Where books were left, without opening them (the position file is read, at most once until a save changes it):
 * rdoc_last_read: the most recently read book, when it still exists on the SD card: 1 with its path and progress
 *   (0-1000), else 0. The check for the file is one SD lease.
 * rdoc_progress: the saved progress of path (0-1000, RDOC_FINISHED at the last page), or -1 when it was never read. */
int  rdoc_last_read(char *path, size_t cap, int *permille);
int  rdoc_progress(const char *path);
#endif
