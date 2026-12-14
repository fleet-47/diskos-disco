/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Internal to the reader document (reader_doc.c; reader_view.c takes READER_STORE_FILE). Reader: where each file was left (no LVGL). One line per file in READER_STORE_FILE, as reader-5
 * writes it, each followed by an anchor line (reader_store.c) with its layout key and block, at most RSTORE_MAX files (the
 * least recently read is dropped), written whole through a temporary file, fsync and rename (as queue.c). */
#ifndef READER_STORE_H
#define READER_STORE_H
#include <stdint.h>
#include <sys/types.h>

#ifndef READER_STORE_FILE
#define READER_STORE_FILE "/usr/data/diskos_reader.tsv"
#endif
#define RSTORE_MAX 50
#define RSTORE_PATH 1024
typedef struct {
    char path[RSTORE_PATH];
    int64_t size, mtime_s, mtime_ns;   /* identify the file: a different size or time means it was replaced */
    int64_t off;                       /* the start of the segment holding the page top (a valid chunk start) */
    uint32_t state;                    /* its cut state (rs_state_pack) */
    int32_t dy;                        /* the page top, in pixels below that segment's top */
    int32_t permille;                  /* reading progress at that page, 0-1000 (1000: the last page); -1 not recorded */
    int32_t key;                       /* the layout key the page was laid out with (rdoc_view_t.key); 0: saved by reader-5, or no matching anchor line */
    int32_t blk;                       /* the block of that segment holding the page top (0: the first) */
    uint32_t seq;                      /* larger = read more recently */
} rstore_ent_t;
typedef struct { rstore_ent_t e[RSTORE_MAX]; int n; } rstore_t;

/* 0 (a missing file gives an empty store), or -1: the file exists but could not be read whole; then s is empty
 * and must not be saved, or the other files' positions would be lost */
int  rstore_load(rstore_t *s, const char *file);
const rstore_ent_t *rstore_find(const rstore_t *s, const char *path);
void rstore_put(rstore_t *s, const rstore_ent_t *e);   /* replace or add (dropping the oldest when full); newest seq */
int  rstore_save(const rstore_t *s, const char *file); /* 0, or -1 (not saved, or saved without a durable rename) */
/* the saved position still belongs to this file: same size and modification time */
int  rstore_match(const rstore_ent_t *e, int64_t size, int64_t mtime_s, int64_t mtime_ns);
#endif
