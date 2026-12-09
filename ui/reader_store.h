/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Reader: where each file was left (no LVGL). One line per file in READER_STORE_FILE, at most RSTORE_MAX files (the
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
    int64_t off;                       /* the top visible segment's start (a valid page start) */
    uint32_t state;                    /* its cut state (rs_state_pack) */
    int32_t dy;                        /* pixels scrolled into that segment */
    uint32_t seq;                      /* larger = read more recently */
} rstore_ent_t;
typedef struct { rstore_ent_t e[RSTORE_MAX]; int n; } rstore_t;

int  rstore_load(rstore_t *s, const char *file);    /* 0; a missing or unreadable file gives an empty store */
const rstore_ent_t *rstore_find(const rstore_t *s, const char *path);
void rstore_put(rstore_t *s, const rstore_ent_t *e);   /* replace or add (dropping the oldest when full); newest seq */
int  rstore_save(const rstore_t *s, const char *file); /* 0, or -1 (not saved, or saved without a durable rename) */
/* the saved position still belongs to this file: same size and modification time */
int  rstore_match(const rstore_ent_t *e, int64_t size, int64_t mtime_s, int64_t mtime_ns);
#endif
