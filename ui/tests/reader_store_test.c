/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Reader positions (reader_store.c), group 4: round trip, the 50-file bound, damaged files, a leftover temporary
 * file, and the replaced-file check. READER_STORE_DIR: an empty scratch folder. */
#include "../reader_store.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int fails;
#define CHECK(name, cond) do{ int ok_ = (cond); printf("%s %s\n", ok_ ? "PASS" : "FAIL", name); if(!ok_) fails++; }while(0)
static rstore_t a, b;

static rstore_ent_t ent(int i){
    rstore_ent_t e; memset(&e, 0, sizeof e);
    snprintf(e.path, sizeof e.path, "/tmp/sdcard/Books/b\xC3\xA4%03d \t name.md", i);   /* UTF-8 and a tab in the name */
    e.size = 1000000000000LL + i; e.mtime_s = 1765000000LL + i; e.mtime_ns = 123456789; e.off = 5000000000LL + i;
    e.state = 0x1234u + (uint32_t)i; e.dy = 17 + i;
    return e;
}
int main(void){
    const char *dir = getenv("READER_STORE_DIR");
    if(!dir){ puts("FAIL set READER_STORE_DIR"); return 1; }
    char file[1024]; snprintf(file, sizeof file, "%s/diskos_reader.tsv", dir);
    unlink(file);
    CHECK("missing file loads as empty", rstore_load(&a, file) == 0 && a.n == 0);
    for(int i = 0; i < 60; i++){ rstore_ent_t e = ent(i); rstore_put(&a, &e); }
    CHECK("bounded to 50 files, the least recently read dropped", a.n == RSTORE_MAX && !rstore_find(&a, ent(9).path) && rstore_find(&a, ent(10).path));
    rstore_ent_t again = ent(10); again.dy = 999; rstore_put(&a, &again);
    CHECK("a file read again is replaced, not added", a.n == RSTORE_MAX && rstore_find(&a, ent(10).path)->dy == 999);
    CHECK("save", rstore_save(&a, file) == 0);
    CHECK("load", rstore_load(&b, file) == 0 && b.n == a.n);
    int same = 1;
    for(int i = 0; i < a.n; i++){ const rstore_ent_t *x = rstore_find(&b, a.e[i].path); if(!x || x->size != a.e[i].size || x->mtime_s != a.e[i].mtime_s || x->mtime_ns != a.e[i].mtime_ns || x->off != a.e[i].off ||
                                                           x->state != a.e[i].state || x->dy != a.e[i].dy || x->seq != a.e[i].seq) same = 0; }
    CHECK("round trip keeps every field (64-bit sizes and offsets)", same);
    { rstore_ent_t e = ent(70); rstore_put(&b, &e); }
    int dropped = 1; for(int i = 0; i < b.n; i++) if(!strcmp(b.e[i].path, ent(11).path)) dropped = 0;
    CHECK("after reloading, the oldest is still the one dropped", dropped && rstore_find(&b, ent(10).path));
    const rstore_ent_t *x = rstore_find(&a, ent(20).path);
    CHECK("same size and time match", rstore_match(x, x->size, x->mtime_s, x->mtime_ns));
    CHECK("another size rejects the position", !rstore_match(x, x->size + 1, x->mtime_s, x->mtime_ns));
    CHECK("another time rejects the position", !rstore_match(x, x->size, x->mtime_s, x->mtime_ns + 1) && !rstore_match(x, x->size, x->mtime_s - 1, x->mtime_ns));
    /* a damaged file: bad lines are skipped, good ones kept */
    FILE *f = fopen(file, "w"); assert(f);
    fputs("#diskos-reader-v1\n", f);
    fputs("ZZ\t1\t2\t3\t0\t0\t0\t1\n", f);                         /* bad hex */
    fputs("41\t10\t2\t3\t11\t0\t0\t1\n", f);                        /* offset past the end */
    fputs("41\t10\t2\t3\t4\t0\t0\n", f);                             /* missing field */
    for(int i = 0; i < 5000; i++) fputc('A', f); fputc('\n', f);     /* over-long */
    fputs("2F612E6D64\t10\t2\t3\t4\t5\t6\t7\n", f);                  /* /a.md: good */
    fputs("2F622E6D64\t10\t2\t3\t4\t5\t6", f);                       /* truncated last line */
    fclose(f);
    CHECK("damaged lines are skipped, good lines kept", rstore_load(&b, file) == 0 && b.n == 1 && rstore_find(&b, "/a.md") && rstore_find(&b, "/a.md")->dy == 6);
    /* a leftover temporary file from an interrupted save does not change what is loaded */
    char tmp[1100]; snprintf(tmp, sizeof tmp, "%s.Ab12Cd", file);
    f = fopen(tmp, "w"); assert(f); fputs("#diskos-reader-v1\n2F782E6D64\t1", f); fclose(f);
    CHECK("a leftover temporary file is ignored", rstore_load(&b, file) == 0 && b.n == 1 && !rstore_find(&b, "/x.md"));
    unlink(tmp); unlink(file);
    printf("%s (%d failures)\n", fails ? "FAILED" : "ALL PASSED", fails);
    return fails ? 1 : 0;
}
