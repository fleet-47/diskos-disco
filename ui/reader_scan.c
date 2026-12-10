/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Reader paging: see reader_scan.h. */
#include "reader_scan.h"
#include <stdlib.h>
#include <string.h>

/* ---- the scanner ------------------------------------------------------------------------------------------------ */
static int is_ws(int c){ return c == ' ' || c == '\t'; }
static int lower(int c){ return c >= 'A' && c <= 'Z' ? c + 32 : c; }

static void line_begin(rs_scan_t *s){
    s->line_off = s->pos; s->line_st = s->st; s->line_st.flags = 0;
    s->blank = 1; s->started = 0; s->decided = 0;
    s->in_indent = 1; s->indent = 0; s->tab = 0; s->dn = 0; s->npre = 0;
    s->run_state = 0; s->run_ch = 0; s->run_len = 0; s->ws_after = 1; s->bt_after = 0;
    s->htype = 0; s->hdone = 0; s->hend = 0; s->ntail = 0;
}
void rs_scan_init(rs_scan_t *s, off_t off, rs_state_t st, int cont){
    memset(s, 0, sizeof *s);
    s->st = st; s->st.flags = 0; s->pos = off;
    line_begin(s);
    s->cont = cont ? 1 : 0;
    if(s->cont) s->blank = 0;   /* the rest of a line that had text before the cut */
}
/* a fence or an HTML block can start on this line (it is at the top level as far as the scanner knows) */
static int opener_line(const rs_scan_t *s){ return !s->cont && !s->line_st.fch && !s->line_st.html && s->indent <= 3 && !s->tab; }

/* the cut class of the line start: needs up to 11 bytes (nine digits, the delimiter, the next byte) or the line end */
static void try_decide(rs_scan_t *s, int eol, rs_line_cb cb, void *ctx){
    if(s->decided) return;
    int cls = -1;
    if(s->cont || !s->prev_blank || s->line_st.fch || s->line_st.html) cls = RS_C_LINE;
    else if(s->dn == 0){ if(eol) cls = RS_C_LINE; }                /* a blank line */
    else {
        int c0 = s->dbuf[0];
        if(is_ws(c0)) cls = RS_C_LINE;                             /* indented */
        else if(c0 == '-' || c0 == '+' || c0 == '*'){
            if(s->dn >= 2) cls = is_ws(s->dbuf[1]) ? RS_C_LIST : RS_C_CLEAN;
            else if(eol) cls = RS_C_LIST;
        } else if(c0 >= '0' && c0 <= '9'){
            int i = 0;
            while(i < s->dn && i < 10 && s->dbuf[i] >= '0' && s->dbuf[i] <= '9') i++;
            if(i > 9) cls = RS_C_CLEAN;                            /* ten digits: not a marker */
            else if(i == s->dn){ if(eol) cls = RS_C_CLEAN; }
            else if(s->dbuf[i] != '.' && s->dbuf[i] != ')') cls = RS_C_CLEAN;
            else if(i + 1 < s->dn) cls = is_ws(s->dbuf[i + 1]) ? RS_C_LIST : RS_C_CLEAN;
            else if(eol) cls = RS_C_LIST;
        } else cls = RS_C_CLEAN;
    }
    if(cls < 0) return;
    s->decided = 1;
    if(cb) cb(ctx, s->line_off, cls, s->line_st);
}

static int has_prefix_ci(const uint8_t *p, int n, const char *w){
    int k = (int)strlen(w); if(n < k) return 0;
    for(int i = 0; i < k; i++) if(lower(p[i]) != w[i]) return 0;
    return 1;
}
/* HTML block start conditions 1-5 (CommonMark 4.6); complete: the line ended within pre[] */
static int html_start(const rs_scan_t *s, int complete){
    const uint8_t *p = s->pre; int n = s->npre;
    static const char *const T1[] = { "<pre", "<script", "<style", "<textarea" };
    for(int i = 0; i < 4; i++){
        int k = (int)strlen(T1[i]);
        if(has_prefix_ci(p, n, T1[i])){
            if(n == k) return complete ? 1 : 0;
            if(is_ws(p[k]) || p[k] == '>') return 1;
        }
    }
    if(n >= 4 && !memcmp(p, "<!--", 4)) return 2;
    if(n >= 2 && !memcmp(p, "<?", 2)) return 3;
    if(n >= 9 && !memcmp(p, "<![CDATA[", 9)) return 5;
    if(n >= 3 && p[0] == '<' && p[1] == '!' && ((p[2] >= 'A' && p[2] <= 'Z') || (p[2] >= 'a' && p[2] <= 'z'))) return 4;
    return 0;
}
static int ends_with(const char *t, int n, const char *w){ int k = (int)strlen(w); return n >= k && !memcmp(t + n - k, w, (size_t)k); }
static int end_seen(const char *t, int n, int type){
    switch(type){
    case 1: return ends_with(t, n, "</pre>") || ends_with(t, n, "</script>") || ends_with(t, n, "</style>") || ends_with(t, n, "</textarea>");
    case 2: return ends_with(t, n, "-->");
    case 3: return ends_with(t, n, "?>");
    case 4: return ends_with(t, n, ">");
    case 5: return ends_with(t, n, "]]>");
    }
    return 0;
}
/* decide the line's HTML start type once its first 16 content bytes (or the whole line) are known */
static void html_decide(rs_scan_t *s, int complete){
    if(s->hdone) return;
    s->hdone = 1;
    if(!opener_line(s) || s->in_indent) return;
    s->htype = html_start(s, complete);
    if(!s->htype) return;
    char t[12]; int n = 0;                                          /* the end string within the bytes seen so far */
    for(int i = 0; i < s->npre && !s->hend; i++){
        if(n == 11){ memmove(t, t + 1, 10); n = 10; }
        t[n++] = (char)lower(s->pre[i]);
        if(end_seen(t, n, s->htype)) s->hend = 1;
    }
}
static void content_byte(rs_scan_t *s, int c){
    if(s->npre < 16) s->pre[s->npre++] = (uint8_t)c;
    switch(s->run_state){
    case 0: if(c == '`' || c == '~'){ s->run_ch = c; s->run_len = 1; s->run_state = 1; } else s->run_state = 3; break;
    case 1: if(c == s->run_ch){ if(s->run_len < 1000000) s->run_len++; break; } s->run_state = 2; /* fall through */
    case 2: if(!is_ws(c)) s->ws_after = 0; if(c == '`') s->bt_after = 1; break;
    default: break;
    }
    if(s->npre == 16) html_decide(s, 0);
}
static void eol(rs_scan_t *s, rs_line_cb cb, void *ctx){
    try_decide(s, 1, cb, ctx);
    if(!s->hdone) html_decide(s, 1);
    if(s->line_st.fch){
        if(!s->cont && s->indent <= 3 && !s->tab && (s->run_state == 1 || s->run_state == 2) && s->run_ch == s->line_st.fch &&
           s->run_len >= s->line_st.flen && s->ws_after) s->st.fch = 0, s->st.flen = 0, s->st.find = 0;
    } else if(s->line_st.html){
        if(s->hend) s->st.html = 0;
    } else if(opener_line(s)){
        if((s->run_state == 1 || s->run_state == 2) && s->run_len >= 3 && (s->run_ch == '~' || !s->bt_after)){
            s->st.fch = (uint8_t)s->run_ch; s->st.flen = (uint8_t)(s->run_len > RS_FENCE_MAX ? RS_FENCE_MAX : s->run_len);
            s->st.find = (uint8_t)s->indent;
        } else if(s->htype && !s->hend) s->st.html = (uint8_t)s->htype;
    }
    s->prev_blank = s->blank;
    s->cont = 0;
}
void rs_feed(rs_scan_t *s, const char *d, size_t n, rs_line_cb cb, void *ctx){
    for(size_t i = 0; i < n; i++){
        int c = (unsigned char)d[i];
        if(s->cr){ s->cr = 0; if(c == '\n'){ s->pos++; line_begin(s); continue; } }
        if(c == '\n' || c == '\r'){
            eol(s, cb, ctx);
            s->pos++; line_begin(s);
            if(c == '\r') s->cr = 1;
            continue;
        }
        s->started = 1;
        if(!is_ws(c)) s->blank = 0;
        if(!s->decided && s->dn < (int)sizeof s->dbuf){ s->dbuf[s->dn++] = (uint8_t)c; try_decide(s, 0, cb, ctx); }
        if(s->in_indent){
            if(c == ' ') s->indent++;
            else if(c == '\t'){ s->tab = 1; s->indent = (s->indent / 4 + 1) * 4; }
            else { s->in_indent = 0; content_byte(s, c); }
        } else content_byte(s, c);
        if(s->ntail == 11){ memmove(s->tail, s->tail + 1, 10); s->ntail = 10; }
        s->tail[s->ntail++] = (char)lower(c);
        int type = s->line_st.html ? s->line_st.html : s->htype;
        if(type && !s->hend && end_seen(s->tail, s->ntail, type)) s->hend = 1;
        s->pos++;
    }
}
void rs_finish(rs_scan_t *s, rs_line_cb cb, void *ctx){ if(s->started) eol(s, cb, ctx); }
int rs_pending(const rs_scan_t *s, off_t *off, rs_state_t *st){
    if(s->decided) return 0;
    if(off) *off = s->line_off;
    if(st) *st = s->line_st;
    return 1;
}

/* ---- state packing (the position store) ------------------------------------------------------------------------- */
uint32_t rs_state_pack(rs_state_t st){
    uint32_t f = st.fch == '`' ? 1u : st.fch == '~' ? 2u : 0u;
    return f | (uint32_t)st.flen << 2 | (uint32_t)(st.find & 3) << 10 | (uint32_t)(st.html & 7) << 12 | (uint32_t)(st.flags & 3) << 15;
}
rs_state_t rs_state_unpack(uint32_t v){
    rs_state_t st; memset(&st, 0, sizeof st);
    st.fch = (v & 3) == 1 ? '`' : (v & 3) == 2 ? '~' : 0;
    st.flen = (uint8_t)(v >> 2); st.find = (uint8_t)((v >> 10) & 3); st.html = (uint8_t)((v >> 12) & 7); st.flags = (uint8_t)((v >> 15) & 3);
    if(!st.fch) st.flen = st.find = 0;
    if(st.html > 5) st.html = 0;
    return st;
}

/* ---- checkpoints -------------------------------------------------------------------------------------- */
static void cp_add(rs_doc_t *d, off_t off){
    int i = 0;
    while(i < d->ncp && d->cp[i] < off) i++;
    if(i < d->ncp && d->cp[i] - off < d->stride) return;              /* a neighbour is close enough */
    if(i > 0 && off - d->cp[i - 1] < d->stride) return;
    memmove(&d->cp[i + 1], &d->cp[i], sizeof d->cp[0] * (size_t)(d->ncp - i));
    d->cp[i] = off; d->ncp++;
    if(d->ncp == RS_CHECKPOINTS){                                      /* full: keep every other one, twice as far apart */
        int k = 0;
        for(int j = 0; j < d->ncp; j += 2) d->cp[k++] = d->cp[j];
        d->ncp = k; d->stride *= 2;
    }
}
/* one read; a failure keeps its code in d->rerr */
static int doc_read(rs_doc_t *d, off_t off, char *buf, size_t n){
    int r = d->read(d->rctx, off, buf, n);
    if(r == (int)n) return 0;
    d->rerr = r < 0 ? r : 0;
    return RS_E_READ;
}

int rs_doc_init(rs_doc_t *d, off_t size, rs_read_fn read, void *ctx){
    memset(d, 0, sizeof *d);
    d->size = size; d->read = read; d->rctx = ctx; d->stride = RS_CHUNK_BYTES;
    if(size >= 3){
        char b[3];
        int r = read(ctx, 0, b, 3);
        if(r != 3){ d->rerr = r < 0 ? r : 0; return RS_E_READ; }
        if((unsigned char)b[0] == 0xEF && (unsigned char)b[1] == 0xBB && (unsigned char)b[2] == 0xBF) d->base = 3;
    }
    d->cp[0] = d->base; d->ncp = 1;
    return 0;
}
void rs_doc_free(rs_doc_t *d){ rs_prev_cancel(d); }
rs_pos_t rs_doc_start(const rs_doc_t *d){ rs_pos_t p; memset(&p, 0, sizeof p); p.off = d->base; return p; }

/* ---- pages ---------------------------------------------------------------------------------------------------------- */
static void page_line(void *ctx, off_t off, int cls, rs_state_t st){
    rs_doc_t *d = ctx;
    if(cls == RS_C_CLEAN) cp_add(d, off);
    if(off <= d->pfrom) return;
    if(d->nent >= RS_CHUNK_LINES - 1){ d->overflow = 1; return; }   /* a page holds at most RS_CHUNK_LINES lines */
    d->ent[d->nent].off = off; d->ent[d->nent].cls = cls; d->ent[d->nent].st = st; d->nent++;
}
static rs_state_t forced(rs_state_t st, int cont){ st.flags = (uint8_t)(RS_STRIP | (cont ? RS_CONT : 0)); return st; }
static rs_state_t clean_state(void){ rs_state_t st; memset(&st, 0, sizeof st); return st; }
/* the block state of the line holding rel (the last line start at or before it) */
static rs_state_t line_state_at(const rs_doc_t *d, const rs_page_t *pg, uint32_t rel){
    rs_state_t st = pg->start.st;
    for(int i = 0; i < d->nent; i++){ if((uint32_t)(d->ent[i].off - pg->start.off) > rel) break; st = d->ent[i].st; }
    st.flags = 0;
    return st;
}
/* the length of the UTF-8 sequence a lead byte starts (1 for anything that is not a multi-byte lead) */
static uint32_t utf8_len(unsigned char c){ return c >= 0xF0 && c < 0xF8 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1; }
/* q is between two UTF-8 characters: the byte at q starts one, or q is the end of the buffer and either the end of the
 * file (eof) or the end of a complete character (the last lead byte's sequence ends exactly at q) */
static int char_boundary(const rs_page_t *pg, uint32_t q, int eof){
    if(q < pg->n) return ((unsigned char)pg->buf[q] & 0xC0) != 0x80;
    if(eof) return 1;
    uint32_t l = q;
    while(l > 0 && ((unsigned char)pg->buf[l - 1] & 0xC0) == 0x80 && q - l < 3) l--;
    if(l == 0) return 1;
    l--;                                                             /* the last byte that is not a continuation */
    return l + utf8_len((unsigned char)pg->buf[l]) <= q;
}
/* a cut inside a line in (a, lim]: after its last space, else on its last UTF-8 character start (eof: the buffer ends
 * at the end of the file) */
static uint32_t midline_cut(const rs_page_t *pg, uint32_t a, uint32_t lim, int eof){
    for(uint32_t q = lim; q > a; q--) if(pg->buf[q - 1] == ' ') return q;
    for(uint32_t q = lim; q > a; q--) if(char_boundary(pg, q, eof)) return q;
    return lim;
}
static int seg_push(rs_page_t *pg, uint32_t off, rs_state_t st){
    if(pg->nseg >= RS_SEG_CAP) return -1;
    pg->seg[pg->nseg].off = off; pg->seg[pg->nseg].st = st; pg->nseg++;
    return 0;
}
/* split [a, b) (starting with state st) into pieces of at most RS_SEGMENT_MAX */
static int seg_add(const rs_doc_t *d, rs_page_t *pg, uint32_t a, uint32_t b, rs_state_t st){
    if(seg_push(pg, a, st)) return -1;
    while(b - a > RS_SEGMENT_MAX){
        uint32_t lim = a + RS_SEGMENT_MAX, q = 0; int best = -1;
        for(int i = 0; i < d->nent; i++){
            uint32_t r = (uint32_t)(d->ent[i].off - pg->start.off);
            if(r <= a) continue;
            if(r > lim) break;
            if(best < 0 || d->ent[i].cls >= d->ent[best].cls) best = i;   /* the last of the best class */
        }
        if(best >= 0){ q = (uint32_t)(d->ent[best].off - pg->start.off); st = forced(d->ent[best].st, 0); }
        else { q = midline_cut(pg, a, lim, 1); st = forced(line_state_at(d, pg, q), 1); }   /* lim < b <= n */
        if(q <= a || q >= b) return -1;
        if(seg_push(pg, q, st)) return -1;
        a = q;
    }
    return 0;
}
static int segments(rs_doc_t *d, rs_page_t *pg){
    pg->nseg = 0;
    uint32_t a = 0; rs_state_t st = pg->start.st;
    for(int i = 0; i < d->nent; i++){
        uint32_t r = (uint32_t)(d->ent[i].off - pg->start.off);
        if(r >= pg->n) break;
        if(d->ent[i].cls != RS_C_CLEAN) continue;
        if(seg_add(d, pg, a, r, st)) return -1;
        a = r; st = clean_state();
    }
    if(pg->n > a || pg->nseg == 0) if(seg_add(d, pg, a, pg->n, st)) return -1;
    return 0;
}
/* read [start, start + n) and scan it */
static int page_load(rs_doc_t *d, rs_pos_t start, uint32_t n, rs_page_t *pg){
    memset(pg, 0, offsetof(rs_page_t, seg));
    pg->start = start;
    pg->buf = malloc(n ? n : 1);
    if(!pg->buf) return RS_E_NOMEM;
    if(n && doc_read(d, start.off, pg->buf, n)){ free(pg->buf); pg->buf = NULL; return RS_E_READ; }
    pg->n = n;
    rs_scan_t s; rs_scan_init(&s, start.off, start.st, start.st.flags & RS_CONT);
    d->nent = 0; d->overflow = 0; d->pfrom = start.off;
    rs_feed(&s, pg->buf, n, page_line, d);
    if(start.off + n == d->size) rs_finish(&s, page_line, d);
    else { off_t po; rs_state_t pst;
           if(!s.cr && rs_pending(&s, &po, &pst) && po > start.off && po < start.off + (off_t)n) page_line(d, po, RS_C_LINE, pst); }   /* never between CR and LF */
    return 0;
}
int rs_page_at(rs_doc_t *d, rs_pos_t start, off_t min_end, rs_page_t *pg){
    if(start.off < d->base || start.off > d->size || min_end < start.off) return RS_E_INTERNAL;
    off_t left = d->size - start.off;
    uint32_t n = left > RS_CHUNK_BYTES ? RS_CHUNK_BYTES : (uint32_t)left;
    if(start.off + n != d->size && start.off + (off_t)n <= min_end) return RS_E_NOROOM;
    int r = page_load(d, start, n, pg); if(r) return r;
    if(start.off + n == d->size && !d->overflow){                      /* the rest of the file fits */
        pg->eof = 1; pg->end.off = d->size; pg->end.st = clean_state();
    } else {
        int best = -1;                                                 /* the last line start of the best class after min_end */
        for(int i = 0; i < d->nent; i++)
            if(d->ent[i].off > min_end && (best < 0 || d->ent[i].cls >= d->ent[best].cls)) best = i;
        uint32_t cut; rs_state_t st;
        if(best >= 0){
            cut = (uint32_t)(d->ent[best].off - start.off);
            st = d->ent[best].cls == RS_C_CLEAN ? clean_state() : forced(d->ent[best].st, 0);
        } else if(!d->overflow){                                       /* one line reaches past min_end and the budget */
            cut = midline_cut(pg, (uint32_t)(min_end - start.off), n, start.off + (off_t)n == d->size);
            st = forced(line_state_at(d, pg, cut), 1);
        } else { rs_page_free(pg); return RS_E_NOROOM; }               /* the line cap ends before min_end is passed */
        if(cut == 0 || cut > n || start.off + (off_t)cut <= min_end){ rs_page_free(pg); return RS_E_INTERNAL; }
        pg->n = cut; pg->end.off = start.off + cut; pg->end.st = st;
    }
    if(segments(d, pg)){ rs_page_free(pg); return RS_E_INTERNAL; }
    return 0;
}
int rs_page_range(rs_doc_t *d, rs_pos_t start, rs_pos_t end, rs_page_t *pg){
    if(start.off < d->base || end.off <= start.off || end.off > d->size || end.off - start.off > RS_CHUNK_BYTES) return RS_E_INTERNAL;
    int r = page_load(d, start, (uint32_t)(end.off - start.off), pg); if(r) return r;
    if(d->overflow){ rs_page_free(pg); return RS_E_INTERNAL; }        /* never more lines than a chunk may hold */
    pg->end = end; pg->eof = end.off == d->size;
    if(pg->eof) pg->end.st = clean_state();
    if(segments(d, pg)){ rs_page_free(pg); return RS_E_INTERNAL; }
    return 0;
}
void rs_page_drop_buf(rs_page_t *pg){ free(pg->buf); pg->buf = NULL; }
void rs_page_free(rs_page_t *pg){ rs_page_drop_buf(pg); pg->nseg = 0; pg->n = 0; }

static size_t put_fence(char *out, size_t len, rs_state_t st){
    for(int i = 0; i < st.find; i++) out[len++] = ' ';
    for(int i = 0; i < st.flen; i++) out[len++] = (char)st.fch;
    out[len++] = '\n';
    return len;
}
int rs_segment_text(const rs_page_t *pg, int i, char *out, size_t cap){
    if(!pg->buf || i < 0 || i >= pg->nseg) return -1;
    uint32_t a = pg->seg[i].off, b = i + 1 < pg->nseg ? pg->seg[i + 1].off : pg->n;
    rs_state_t s0 = pg->seg[i].st, s1 = i + 1 < pg->nseg ? pg->seg[i + 1].st : pg->end.st;
    const char *p = pg->buf + a, *e = pg->buf + b;
    if(!s0.fch && (s0.flags & RS_STRIP)) while(p < e && is_ws(*p)) p++;
    size_t need = (size_t)(e - p) + (s0.fch ? (size_t)s0.find + s0.flen + 1 : 0) + (s1.fch ? (size_t)s1.find + s1.flen + 2 : 0) + 1;
    if(need > cap) return -1;
    size_t len = 0;
    if(s0.fch) len = put_fence(out, len, s0);
    memcpy(out + len, p, (size_t)(e - p)); len += (size_t)(e - p);
    if(s1.fch){ if(len && out[len - 1] != '\n') out[len++] = '\n'; len = put_fence(out, len, s1); }
    out[len] = 0;
    return (int)len;
}

/* ---- Previous: the page that ends at target --------------------------------------------------------------------------- */
static void job_line(void *ctx, off_t off, int cls, rs_state_t st){
    rs_doc_t *d = ctx;
    if(cls == RS_C_CLEAN) cp_add(d, off);
    if(off <= d->job.from || off >= d->job.target.off) return;
    int i = (d->job.rhead + d->job.rn) % RS_CHUNK_LINES;
    if(d->job.rn == RS_CHUNK_LINES){ d->job.rhead = (d->job.rhead + 1) % RS_CHUNK_LINES; d->job.rn--; }
    d->job.ring[i].off = off; d->job.ring[i].cls = cls; d->job.ring[i].st = st; d->job.rn++;
}
void rs_prev_cancel(rs_doc_t *d){ free(d->job.buf); d->job.buf = NULL; d->job.active = 0; }
int rs_prev_start(rs_doc_t *d, rs_pos_t target){
    rs_prev_cancel(d);
    if(target.off <= d->base) return 1;
    d->job.target = target;
    d->job.win = target.off - RS_CHUNK_BYTES > d->base ? target.off - RS_CHUNK_BYTES : d->base;
    off_t from = d->cp[0];
    for(int i = 0; i < d->ncp; i++) if(d->cp[i] <= d->job.win) from = d->cp[i];
    d->job.from = from;
    d->job.buf = malloc(RS_SCAN_SLICE);
    if(!d->job.buf) return RS_E_NOMEM;
    rs_scan_init(&d->job.sc, from, clean_state(), 0);
    d->job.rhead = 0; d->job.rn = 0;
    if(from < target.off){                                           /* the checkpoint itself is a clean cut */
        d->job.ring[0].off = from; d->job.ring[0].cls = RS_C_CLEAN; d->job.ring[0].st = clean_state(); d->job.rn = 1;
    }
    d->job.first_space = -1; d->job.first_lead = -1; d->job.win_seen = 0;
    d->job.active = 1;
    return 0;
}
/* the earliest candidate in the window: a clean cut, else a list marker line, else a line start, else inside the line.
 * A chunk from rs_page_at has at most RS_CHUNK_LINES - 2 line starts inside it (page_line records RS_CHUNK_LINES - 1
 * and the cut is one of them), so a candidate is taken only from the line starts that leave no more than that many
 * between it and the target: in a window of many short lines the chunk starts later instead. */
static void job_result(rs_doc_t *d, rs_pos_t *res){
    off_t win = d->job.win, T = d->job.target.off;
    int kmin = d->job.rn - (RS_CHUNK_LINES - 1); if(kmin < 0) kmin = 0;
    for(int cls = RS_C_CLEAN; cls >= RS_C_LINE; cls--)
        for(int k = kmin; k < d->job.rn; k++){
            rs_entry_t *e = &d->job.ring[(d->job.rhead + k) % RS_CHUNK_LINES];
            if(e->off < win || e->off >= T || e->cls < cls) continue;
            res->off = e->off; res->st = e->cls == RS_C_CLEAN ? clean_state() : forced(e->st, 0);
            return;
        }
    off_t q = d->job.first_space >= 0 && d->job.first_space + 1 < T ? d->job.first_space + 1 : d->job.first_lead;
    if(q < win || q >= T) q = win;
    res->off = q; res->st = forced(d->job.win_st, 1);
}
int rs_prev_step(rs_doc_t *d, size_t maxbytes, rs_pos_t *result){
    if(!d->job.active) return RS_E_INTERNAL;
    if(maxbytes > RS_SCAN_SLICE) maxbytes = RS_SCAN_SLICE;
    off_t pos = d->job.sc.pos, T = d->job.target.off;
    if(pos < T){
        size_t n = (size_t)(T - pos < (off_t)maxbytes ? T - pos : (off_t)maxbytes);
        if(doc_read(d, pos, d->job.buf, n)){ rs_prev_cancel(d); return RS_E_READ; }
        for(size_t i = 0; i < n; i++){                                /* inside the window: where a long line could be cut */
            off_t q = pos + (off_t)i;
            if(q < d->job.win) continue;
            unsigned char c = (unsigned char)d->job.buf[i];
            if(d->job.first_space < 0 && c == ' ') d->job.first_space = q;
            if(d->job.first_lead < 0 && (c & 0xC0) != 0x80) d->job.first_lead = q;
        }
        size_t pre = d->job.win > pos ? (size_t)(d->job.win - pos) : 0;
        if(!d->job.win_seen && pre < n){                              /* the line holding the window's first byte */
            rs_feed(&d->job.sc, d->job.buf, pre, job_line, d);
            d->job.win_st = d->job.sc.line_st; d->job.win_seen = 1;
            rs_feed(&d->job.sc, d->job.buf + pre, n - pre, job_line, d);
        } else rs_feed(&d->job.sc, d->job.buf, n, job_line, d);
        if(d->job.sc.pos < T) return 0;
    }
    { off_t po; rs_state_t pst; if(rs_pending(&d->job.sc, &po, &pst)) job_line(d, po, RS_C_LINE, pst); }
    if(!d->job.win_seen){ d->job.win_st = d->job.sc.line_st; d->job.win_seen = 1; }
    d->job.win_st.flags = 0;
    job_result(d, result);
    rs_prev_cancel(d);
    return 1;
}
