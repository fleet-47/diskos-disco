/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Reader positions: see reader_store.h. The path is written as hex, as queue.c writes its paths. */
#include "reader_store.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define RSTORE_HEADER "#diskos-reader-v1\n"

static int unhex(char *out, size_t cap, const char *s, size_t n){   /* as queue_unhex (queue.c) */
    if(n % 2 || n / 2 >= cap) return 0;
    for(size_t i = 0; i < n; i += 2){
        unsigned v = 0;
        for(int j = 0; j < 2; j++){
            char c = s[i + j]; v <<= 4;
            if(c >= '0' && c <= '9') v |= (unsigned)(c - '0');
            else if(c >= 'A' && c <= 'F') v |= (unsigned)(c - 'A' + 10);
            else if(c >= 'a' && c <= 'f') v |= (unsigned)(c - 'a' + 10);
            else return 0;
        }
        out[i / 2] = (char)v;
        if(!v) return 0;
    }
    out[n / 2] = 0;
    return 1;
}
static int num(const char *s, int64_t *v){
    if(!*s) return 0;
    char *end; errno = 0;
    long long x = strtoll(s, &end, 10);
    if(errno || *end) return 0;
    *v = x; return 1;
}
/* one line: hexpath size mtime_s mtime_ns off state dy seq [permille], tab separated (permille: added later, optional).
 * Exactly the lines reader-5 (0ac641cd) accepts, so either build reads every entry the other writes. */
static int parse(char *line, rstore_ent_t *e){
    char *f[9]; int k = 0; char *p = line;
    while(k < 9){ f[k++] = p; char *t = strchr(p, '\t'); if(!t) break; *t = 0; p = t + 1; }
    if((k != 8 && k != 9) || p != f[k - 1]) return 0;              /* p moved on: a tab followed the last field kept */
    int64_t st, dy, seq, pm = -1;
    if(!unhex(e->path, sizeof e->path, f[0], strlen(f[0])) || !num(f[1], &e->size) || !num(f[2], &e->mtime_s) ||
       !num(f[3], &e->mtime_ns) || !num(f[4], &e->off) || !num(f[5], &st) || !num(f[6], &dy) || !num(f[7], &seq)) return 0;
    if(k == 9 && (!num(f[8], &pm) || pm < 0 || pm > 1000)) return 0;
    if(e->size < 0 || e->off < 0 || e->off > e->size || st < 0 || st > 0xFFFFFFFFLL || dy < 0 || dy > 0x7FFFFFFFLL ||
       seq < 0 || seq > 0xFFFFFFFFLL) return 0;
    e->state = (uint32_t)st; e->dy = (int32_t)dy; e->seq = (uint32_t)seq; e->permille = (int32_t)pm;
    e->key = 0; e->blk = 0;
    return 1;
}
/* the anchor line after an entry: "#" key tab blk tab, then that entry's line again. reader-5 skips it (a line it cannot
 * parse) and drops it when it saves. It gives e its layout key and block only when it repeats line exactly; otherwise e
 * keeps key 0, as an entry reader-5 wrote. */
static void anchor(char *x, const char *line, rstore_ent_t *e){
    char *t1 = strchr(x, '\t'); if(!t1) return; *t1 = 0;
    char *t2 = strchr(t1 + 1, '\t'); if(!t2) return; *t2 = 0;
    int64_t key, blk;
    if(!num(x, &key) || !num(t1 + 1, &blk) || key < 0 || key > 0x7FFFFFFFLL || blk < 0 || blk > 0x7FFFFFFFLL || strcmp(t2 + 1, line)) return;
    e->key = (int32_t)key; e->blk = (int32_t)blk;
}
int rstore_load(rstore_t *s, const char *file){
    s->n = 0;
    FILE *f = fopen(file, "r");
    if(!f) return errno == ENOENT ? 0 : -1;
    char line[RSTORE_PATH * 2 + 128], prev[sizeof line];
    int first = 1, at = -1;                                            /* at: the entry kept from the line just before, or -1 */
    while(fgets(line, sizeof line, f)){
        size_t n = strlen(line);
        if(!n || line[n - 1] != '\n'){                                 /* over-long or truncated: skip the rest of it */
            int c; if(n == sizeof line - 1) while((c = fgetc(f)) != EOF && c != '\n'){}
            first = 0; at = -1; continue;
        }
        line[n - 1] = 0;
        if(first){ first = 0; if(!strcmp(line, "#diskos-reader-v1")) continue; }
        if(line[0] == '#'){ if(at >= 0) anchor(line + 1, prev, &s->e[at]); at = -1; continue; }
        rstore_ent_t e; at = -1;
        memcpy(prev, line, n);                                         /* parse() cuts line up; the anchor line repeats it */
        if(s->n < RSTORE_MAX && parse(line, &e) && !rstore_find(s, e.path)){ at = s->n; s->e[s->n++] = e; }
    }
    int bad = ferror(f);
    fclose(f);
    if(bad){ s->n = 0; return -1; }
    return 0;
}
const rstore_ent_t *rstore_find(const rstore_t *s, const char *path){
    for(int i = 0; i < s->n; i++) if(!strcmp(s->e[i].path, path)) return &s->e[i];
    return NULL;
}
void rstore_put(rstore_t *s, const rstore_ent_t *e){
    uint32_t top = 0; int at = -1, old = 0;
    for(int i = 0; i < s->n; i++){
        if(s->e[i].seq > top) top = s->e[i].seq;
        if(!strcmp(s->e[i].path, e->path)) at = i;
        if(s->e[i].seq < s->e[old].seq) old = i;
    }
    if(at < 0){ if(s->n < RSTORE_MAX) at = s->n++; else at = old; }
    s->e[at] = *e;
    s->e[at].seq = top + 1;
}
/* an entry's line as reader-5 writes it: 8 fields, or 9 with the progress */
static int put_line(FILE *f, const rstore_ent_t *e){
    for(const char *p = e->path; *p; p++) if(fprintf(f, "%02X", (unsigned char)*p) < 0) return 0;
    if(fprintf(f, "\t%lld\t%lld\t%lld\t%lld\t%lu\t%ld\t%lu", (long long)e->size, (long long)e->mtime_s,
               (long long)e->mtime_ns, (long long)e->off, (unsigned long)e->state, (long)e->dy, (unsigned long)e->seq) < 0) return 0;
    return (e->permille >= 0 && e->permille <= 1000 ? fprintf(f, "\t%ld\n", (long)e->permille) : fputs("\n", f)) >= 0;
}
int rstore_save(const rstore_t *s, const char *file){
    char tmp[RSTORE_PATH + 16];
    if(snprintf(tmp, sizeof tmp, "%s.XXXXXX", file) >= (int)sizeof tmp) return -1;
    int fd = mkstemp(tmp);
    if(fd < 0) return -1;
    FILE *f = fdopen(fd, "w");
    if(!f){ close(fd); unlink(tmp); return -1; }
    int ok = fputs(RSTORE_HEADER, f) >= 0;
    for(int i = 0; i < s->n && ok; i++){                             /* each entry's line, then its anchor line */
        const rstore_ent_t *e = &s->e[i];
        ok = put_line(f, e) && fprintf(f, "#%ld\t%ld\t", (long)e->key, (long)e->blk) >= 0 && put_line(f, e);
    }
    if(ferror(f) || fflush(f) != 0) ok = 0;
    if(ok && fsync(fd) != 0) ok = 0;
    if(fclose(f) != 0) ok = 0;
    if(!ok || rename(tmp, file) != 0){ unlink(tmp); return -1; }
    char dir[RSTORE_PATH]; snprintf(dir, sizeof dir, "%s", file);   /* persist the rename (queue.c) */
    char *slash = strrchr(dir, '/');
    if(slash){ if(slash == dir) slash[1] = 0; else *slash = 0; } else snprintf(dir, sizeof dir, ".");
    int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int durable = dfd >= 0 && fsync(dfd) == 0;
    if(dfd >= 0 && close(dfd) != 0) durable = 0;
    return durable ? 0 : -1;
}
int rstore_match(const rstore_ent_t *e, int64_t size, int64_t mtime_s, int64_t mtime_ns){
    return e && e->size == size && e->mtime_s == mtime_s && e->mtime_ns == mtime_ns;
}
