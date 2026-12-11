/*
 * ttf.c - see ttf.h
 */
#include "ttf.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_TABLES 128
#define TAG(a, b, c, d) \
    (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))

/* ------------------------------------------------------------------ */
/* big-endian helpers                                                  */
/* ------------------------------------------------------------------ */
static uint16_t be16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

static void seterr(char *err, size_t n, const char *msg)
{
    if (err && n) { strncpy(err, msg, n - 1); err[n - 1] = 0; }
}

void ttf_free(void *p) { free(p); }

/* ------------------------------------------------------------------ */
/* parsing                                                             */
/* ------------------------------------------------------------------ */
typedef struct {
    uint32_t tag, checksum, offset, length;
} DirEntry;

typedef struct {
    const uint8_t *buf;
    size_t len;
    uint32_t version;
    int ntables;
    DirEntry t[MAX_TABLES];
} Sfnt;

static int sfnt_parse(const uint8_t *buf, size_t len, Sfnt *s, char *err, size_t en)
{
    memset(s, 0, sizeof *s);
    s->buf = buf; s->len = len;
    if (len < 12) { seterr(err, en, "File too small to be a font."); return 0; }
    s->version = be32(buf);
    if (s->version == TAG('t', 't', 'c', 'f')) { seterr(err, en, "Font collections (.ttc) are not supported."); return 0; }
    if (s->version != 0x00010000 && s->version != TAG('t', 'r', 'u', 'e') &&
        s->version != TAG('O', 'T', 'T', 'O')) {
        seterr(err, en, "Not a TrueType font file."); return 0;
    }
    int n = be16(buf + 4);
    if (n < 1 || n > MAX_TABLES) { seterr(err, en, "Unreasonable table count."); return 0; }
    if (12 + (size_t)n * 16 > len) { seterr(err, en, "Truncated table directory."); return 0; }
    s->ntables = n;
    for (int i = 0; i < n; i++) {
        const uint8_t *e = buf + 12 + (size_t)i * 16;
        DirEntry *d = &s->t[i];
        d->tag = be32(e); d->checksum = be32(e + 4); d->offset = be32(e + 8); d->length = be32(e + 12);
        if ((uint64_t)d->offset + d->length > len) { seterr(err, en, "Table extends past end of file."); return 0; }
    }
    return 1;
}

static const DirEntry *sfnt_find(const Sfnt *s, uint32_t tag)
{
    for (int i = 0; i < s->ntables; i++)
        if (s->t[i].tag == tag) return &s->t[i];
    return NULL;
}

/* ------------------------------------------------------------------ */
/* name table strings                                                  */
/* ------------------------------------------------------------------ */
static size_t utf16be_to_utf8(const uint8_t *p, size_t nbytes, char *out, size_t cap)
{
    size_t o = 0;
    for (size_t i = 0; i + 1 < nbytes; i += 2) {
        uint32_t c = be16(p + i);
        if (c >= 0xD800 && c < 0xDC00 && i + 3 < nbytes) {
            uint32_t d = be16(p + i + 2);
            if (d >= 0xDC00 && d < 0xE000) { c = 0x10000 + ((c - 0xD800) << 10) + (d - 0xDC00); i += 2; }
        }
        char tmp[4]; int k;
        if (c < 0x80) { tmp[0] = (char)c; k = 1; }
        else if (c < 0x800) { tmp[0] = (char)(0xC0 | (c >> 6)); tmp[1] = (char)(0x80 | (c & 0x3F)); k = 2; }
        else if (c < 0x10000) { tmp[0] = (char)(0xE0 | (c >> 12)); tmp[1] = (char)(0x80 | ((c >> 6) & 0x3F)); tmp[2] = (char)(0x80 | (c & 0x3F)); k = 3; }
        else { tmp[0] = (char)(0xF0 | (c >> 18)); tmp[1] = (char)(0x80 | ((c >> 12) & 0x3F)); tmp[2] = (char)(0x80 | ((c >> 6) & 0x3F)); tmp[3] = (char)(0x80 | (c & 0x3F)); k = 4; }
        if (o + (size_t)k >= cap) break;
        memcpy(out + o, tmp, (size_t)k); o += (size_t)k;
    }
    out[o] = 0;
    return o;
}

/* Best string for nameID: prefers Windows/English, then any Windows,
 * then Unicode platform, then Macintosh (ASCII subset). */
static int name_get(const Sfnt *s, int nameID, char *out, size_t cap)
{
    out[0] = 0;
    const DirEntry *nt = sfnt_find(s, TAG('n', 'a', 'm', 'e'));
    if (!nt || nt->length < 6) return 0;
    const uint8_t *t = s->buf + nt->offset;
    unsigned count = be16(t + 2), stroff = be16(t + 4);
    if (6 + (size_t)count * 12 > nt->length) return 0;

    int best = -1, bestScore = -1;
    for (unsigned i = 0; i < count; i++) {
        const uint8_t *r = t + 6 + i * 12;
        if (be16(r + 6) != nameID) continue;
        unsigned plat = be16(r), enc = be16(r + 2), lang = be16(r + 4), l = be16(r + 8), o = be16(r + 10);
        if ((size_t)stroff + o + l > nt->length) continue;
        int score = -1;
        if (plat == 3 && (enc == 1 || enc == 10)) score = (lang == 0x409) ? 100 : 80;
        else if (plat == 0) score = 60;
        else if (plat == 1 && enc == 0) score = (lang == 0) ? 40 : 30;
        if (score > bestScore) { bestScore = score; best = (int)i; }
    }
    if (best < 0) return 0;
    const uint8_t *r = t + 6 + (unsigned)best * 12;
    unsigned plat = be16(r), l = be16(r + 8), o = be16(r + 10);
    const uint8_t *str = t + stroff + o;
    if (plat == 1) {
        size_t k = 0;
        for (unsigned i = 0; i < l && k + 1 < cap; i++) out[k++] = (str[i] < 0x80) ? (char)str[i] : '?';
        out[k] = 0;
    } else {
        utf16be_to_utf8(str, l, out, cap);
    }
    return out[0] != 0;
}

/* ------------------------------------------------------------------ */
/* inspect                                                             */
/* ------------------------------------------------------------------ */
int ttf_inspect(const uint8_t *buf, size_t len, TtfInfo *info, char *err, size_t en)
{
    memset(info, 0, sizeof *info);
    info->weight = 400; info->upem = 2048;
    if (len >= 4 && be32(buf) == TAG('t', 't', 'c', 'f')) info->is_collection = 1;

    Sfnt s;
    if (!sfnt_parse(buf, len, &s, err, en)) return 0;

    info->is_cff = (s.version == TAG('O', 'T', 'T', 'O')) ||
                   sfnt_find(&s, TAG('C', 'F', 'F', ' ')) || sfnt_find(&s, TAG('C', 'F', 'F', '2'));
    info->is_variable = sfnt_find(&s, TAG('f', 'v', 'a', 'r')) != NULL;

    const DirEntry *head = sfnt_find(&s, TAG('h', 'e', 'a', 'd'));
    const DirEntry *os2  = sfnt_find(&s, TAG('O', 'S', '/', '2'));
    const DirEntry *post = sfnt_find(&s, TAG('p', 'o', 's', 't'));
    const DirEntry *maxp = sfnt_find(&s, TAG('m', 'a', 'x', 'p'));

    if (head && head->length >= 54) {
        const uint8_t *h = buf + head->offset;
        info->upem = be16(h + 18);
        if (be16(h + 44) & 0x2) info->italic = 1;
    }
    if (os2 && os2->length >= 6) info->weight = be16(buf + os2->offset + 4);
    if (os2 && os2->length >= 36 && buf[os2->offset + 35] == 9) info->monospace = 1;
    if (post && post->length >= 16) {
        const uint8_t *p = buf + post->offset;
        if (be32(p + 4) != 0) info->italic = 1;
        if (be32(p + 12) != 0) info->monospace = 1;
    }
    if (maxp && maxp->length >= 6) info->num_glyphs = be16(buf + maxp->offset + 4);

    if (!name_get(&s, 16, info->family, sizeof info->family))
        name_get(&s, 1, info->family, sizeof info->family);
    if (!name_get(&s, 1, info->family_gdi, sizeof info->family_gdi))
        strncpy(info->family_gdi, info->family, sizeof info->family_gdi - 1);
    name_get(&s, 4, info->full, sizeof info->full);
    if (!name_get(&s, 8, info->manufacturer, sizeof info->manufacturer))
        name_get(&s, 0, info->manufacturer, sizeof info->manufacturer);

    static const uint32_t need[] = {
        TAG('h', 'e', 'a', 'd'), TAG('h', 'h', 'e', 'a'), TAG('m', 'a', 'x', 'p'), TAG('h', 'm', 't', 'x'),
        TAG('c', 'm', 'a', 'p'), TAG('n', 'a', 'm', 'e'), TAG('O', 'S', '/', '2'), TAG('p', 'o', 's', 't')
    };
    for (size_t i = 0; i < sizeof need / sizeof need[0]; i++)
        if (!sfnt_find(&s, need[i])) { seterr(err, en, "Font is missing a required table."); return 0; }
    if (!info->is_cff && (!sfnt_find(&s, TAG('g', 'l', 'y', 'f')) || !sfnt_find(&s, TAG('l', 'o', 'c', 'a')))) {
        seterr(err, en, "Font has no TrueType outlines (glyf/loca)."); return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* build                                                               */
/* ------------------------------------------------------------------ */
typedef struct {
    uint32_t tag;
    uint8_t *data;
    uint32_t len;
    int owned;
} OutTable;

static uint32_t sum32(const uint8_t *p, size_t n)
{
    uint32_t sum = 0;
    size_t i = 0;
    for (; i + 3 < n; i += 4) sum += be32(p + i);
    if (i < n) {
        uint8_t last[4] = { 0, 0, 0, 0 };
        memcpy(last, p + i, n - i);
        sum += be32(last);
    }
    return sum;
}

static int cmp_tbl(const void *a, const void *b)
{
    uint32_t x = ((const OutTable *)a)->tag, y = ((const OutTable *)b)->tag;
    return x < y ? -1 : x > y;
}

static size_t os2_size_for_version(unsigned v)
{
    if (v == 0) return 78;
    if (v == 1) return 86;
    if (v <= 4) return 96;
    return 100;
}

typedef struct {
    int      upem;
    uint16_t macStyle;
    int32_t  italicAngle;
    /* OS/2 */
    unsigned os2ver;
    uint16_t weight, width, fsSel;
    uint8_t  panose[10];
    int16_t  typoAsc, typoDesc, typoGap;
    uint16_t winAsc, winDesc;
    uint32_t cp1, cp2;
    uint16_t optLo, optHi;
    /* hhea */
    int16_t  hAsc, hDesc, hGap;
    /* name table (raw) */
    const uint8_t *name; uint32_t nameLen;
} Identity;

static int read_identity(const Sfnt *d, Identity *id, char *err, size_t en)
{
    memset(id, 0, sizeof *id);
    const DirEntry *head = sfnt_find(d, TAG('h', 'e', 'a', 'd'));
    const DirEntry *os2  = sfnt_find(d, TAG('O', 'S', '/', '2'));
    const DirEntry *post = sfnt_find(d, TAG('p', 'o', 's', 't'));
    const DirEntry *hhea = sfnt_find(d, TAG('h', 'h', 'e', 'a'));
    const DirEntry *name = sfnt_find(d, TAG('n', 'a', 'm', 'e'));
    if (!head || head->length < 54 || !os2 || os2->length < 78 || !post || post->length < 16 ||
        !hhea || hhea->length < 36 || !name || name->length < 6) {
        seterr(err, en, "Donor system font is missing required tables."); return 0;
    }
    const uint8_t *h = d->buf + head->offset, *o = d->buf + os2->offset, *p = d->buf + post->offset,
                  *a = d->buf + hhea->offset;
    id->upem = be16(h + 18);
    if (id->upem < 16) { seterr(err, en, "Donor font has an invalid unitsPerEm."); return 0; }
    id->macStyle = be16(h + 44);
    id->italicAngle = (int32_t)be32(p + 4);
    id->os2ver = be16(o);
    id->weight = be16(o + 4); id->width = be16(o + 6); id->fsSel = be16(o + 62);
    memcpy(id->panose, o + 32, 10);
    id->typoAsc = (int16_t)be16(o + 68); id->typoDesc = (int16_t)be16(o + 70); id->typoGap = (int16_t)be16(o + 72);
    id->winAsc = be16(o + 74); id->winDesc = be16(o + 76);
    if (os2->length >= 86) { id->cp1 = be32(o + 78); id->cp2 = be32(o + 82); }
    if (os2->length >= 100) { id->optLo = be16(o + 96); id->optHi = be16(o + 98); }
    id->hAsc = (int16_t)be16(a + 4); id->hDesc = (int16_t)be16(a + 6); id->hGap = (int16_t)be16(a + 8);
    id->name = d->buf + name->offset; id->nameLen = name->length;
    return 1;
}

static int scale_to(int v, int target_upem, int donor_upem)
{
    if (target_upem == donor_upem) return v;
    return (int)lround((double)v * (double)target_upem / (double)donor_upem);
}

static int clamp16(int v) { return v < -32768 ? -32768 : v > 32767 ? 32767 : v; }
static int clampu16(int v) { return v < 0 ? 0 : v > 65535 ? 65535 : v; }

int ttf_build_identity(const uint8_t *src, size_t srclen, const uint8_t *donor, size_t donorlen,
                       uint8_t **out, size_t *outlen, char *err, size_t en)
{
    Sfnt s, d;
    Identity id;
    OutTable tb[MAX_TABLES + 4];
    int nt = 0, ok = 0;
    uint8_t *result = NULL;

    *out = NULL; *outlen = 0;
    memset(tb, 0, sizeof tb);

    if (!sfnt_parse(src, srclen, &s, err, en)) return 0;
    if (!sfnt_parse(donor, donorlen, &d, err, en)) return 0;
    if (s.version == TAG('O', 'T', 'T', 'O') || sfnt_find(&s, TAG('C', 'F', 'F', ' ')) || sfnt_find(&s, TAG('C', 'F', 'F', '2'))) {
        seterr(err, en, "OpenType/CFF (.otf) fonts are not supported. Use a TrueType (.ttf) font."); return 0;
    }
    if (sfnt_find(&s, TAG('f', 'v', 'a', 'r'))) {
        seterr(err, en, "Variable fonts are not supported. Use a static .ttf font."); return 0;
    }
    const DirEntry *shead = sfnt_find(&s, TAG('h', 'e', 'a', 'd'));
    const DirEntry *shhea = sfnt_find(&s, TAG('h', 'h', 'e', 'a'));
    const DirEntry *sos2  = sfnt_find(&s, TAG('O', 'S', '/', '2'));
    const DirEntry *spost = sfnt_find(&s, TAG('p', 'o', 's', 't'));
    static const uint32_t req[] = {
        TAG('h', 'e', 'a', 'd'), TAG('h', 'h', 'e', 'a'), TAG('m', 'a', 'x', 'p'), TAG('h', 'm', 't', 'x'),
        TAG('c', 'm', 'a', 'p'), TAG('O', 'S', '/', '2'), TAG('p', 'o', 's', 't'), TAG('g', 'l', 'y', 'f'), TAG('l', 'o', 'c', 'a')
    };
    for (size_t i = 0; i < sizeof req / sizeof req[0]; i++)
        if (!sfnt_find(&s, req[i])) { seterr(err, en, "Source font is missing a required table (head/hhea/maxp/hmtx/cmap/OS/2/post/glyf/loca)."); return 0; }
    if (shead->length < 54 || shhea->length < 36 || spost->length < 16 || sos2->length < 68) {
        seterr(err, en, "Source font has malformed head/hhea/OS/2/post tables."); return 0;
    }
    if (!read_identity(&d, &id, err, en)) return 0;

    const int supem = be16(src + shead->offset + 18);
    if (supem < 16) { seterr(err, en, "Source font has an invalid unitsPerEm."); return 0; }

    /* ---- copy tables, dropping name / DSIG / STAT --------------------- */
    for (int i = 0; i < s.ntables; i++) {
        uint32_t tag = s.t[i].tag;
        if (tag == TAG('n', 'a', 'm', 'e') || tag == TAG('D', 'S', 'I', 'G') || tag == TAG('S', 'T', 'A', 'T')) continue;
        int dup = 0;
        for (int k = 0; k < nt; k++) if (tb[k].tag == tag) dup = 1;
        if (dup) continue;
        tb[nt].tag = tag;
        tb[nt].len = s.t[i].length;
        tb[nt].data = (uint8_t *)malloc(s.t[i].length ? s.t[i].length : 1);
        tb[nt].owned = 1;
        if (!tb[nt].data) { seterr(err, en, "Out of memory."); goto done; }
        memcpy(tb[nt].data, src + s.t[i].offset, s.t[i].length);
        nt++;
    }

    /* ---- new name table: verbatim copy of donor's ---------------------- */
    {
        OutTable *t = &tb[nt++];
        t->tag = TAG('n', 'a', 'm', 'e'); t->len = id.nameLen; t->owned = 1;
        t->data = (uint8_t *)malloc(id.nameLen);
        if (!t->data) { seterr(err, en, "Out of memory."); goto done; }
        memcpy(t->data, id.name, id.nameLen);
    }

    /* ---- patch head / post / hhea ------------------------------------- */
    for (int i = 0; i < nt; i++) {
        uint8_t *b = tb[i].data;
        if (tb[i].tag == TAG('h', 'e', 'a', 'd')) {
            put32(b + 8, 0);               /* checkSumAdjustment, set later */
            put16(b + 44, id.macStyle);
        } else if (tb[i].tag == TAG('p', 'o', 's', 't')) {
            put32(b + 4, (uint32_t)id.italicAngle);
        } else if (tb[i].tag == TAG('h', 'h', 'e', 'a')) {
            put16(b + 4, (uint16_t)clamp16(scale_to(id.hAsc, supem, id.upem)));
            put16(b + 6, (uint16_t)clamp16(scale_to(id.hDesc, supem, id.upem)));
            put16(b + 8, (uint16_t)clamp16(scale_to(id.hGap, supem, id.upem)));
        }
    }

    /* ---- rebuild OS/2 at donor's version ------------------------------- */
    {
        unsigned svers = be16(src + sos2->offset);
        size_t tgt = os2_size_for_version(id.os2ver);
        size_t have = sos2->length;
        uint8_t *n = (uint8_t *)calloc(1, tgt > 100 ? tgt : 100);
        if (!n) { seterr(err, en, "Out of memory."); goto done; }
        memcpy(n, src + sos2->offset, have < tgt ? have : tgt);
        /* fields the source's version didn't have */
        size_t srcsz = os2_size_for_version(svers);
        if (have < srcsz) srcsz = have;
        if (id.os2ver >= 1 && srcsz < 86) {        /* code page ranges */
            put32(n + 78, id.cp1); put32(n + 82, id.cp2);
        }
        if (id.os2ver >= 2 && srcsz < 96) {        /* x/cap height etc. */
            put16(n + 86, (uint16_t)(supem / 2));
            put16(n + 88, (uint16_t)(supem * 7 / 10));
            put16(n + 90, 0); put16(n + 92, 32); put16(n + 94, 1);
        }
        if (id.os2ver >= 5 && srcsz < 100) {       /* optical size range */
            put16(n + 96, id.optLo); put16(n + 98, id.optHi);
        }
        put16(n, id.os2ver);
        put16(n + 4, id.weight);
        put16(n + 6, id.width);
        put16(n + 62, id.fsSel);
        memcpy(n + 32, id.panose, 10);
        put16(n + 68, (uint16_t)clamp16(scale_to(id.typoAsc, supem, id.upem)));
        put16(n + 70, (uint16_t)clamp16(scale_to(id.typoDesc, supem, id.upem)));
        put16(n + 72, (uint16_t)clamp16(scale_to(id.typoGap, supem, id.upem)));
        put16(n + 74, (uint16_t)clampu16(scale_to(id.winAsc, supem, id.upem)));
        put16(n + 76, (uint16_t)clampu16(scale_to(id.winDesc, supem, id.upem)));
        for (int i = 0; i < nt; i++)
            if (tb[i].tag == TAG('O', 'S', '/', '2')) { free(tb[i].data); tb[i].data = n; tb[i].len = (uint32_t)tgt; }
    }

    /* ---- assemble ------------------------------------------------------ */
    qsort(tb, (size_t)nt, sizeof tb[0], cmp_tbl);
    {
        size_t dirsz = 12 + (size_t)nt * 16, total = dirsz;
        for (int i = 0; i < nt; i++) total += ((size_t)tb[i].len + 3) & ~(size_t)3;
        result = (uint8_t *)calloc(1, total);
        if (!result) { seterr(err, en, "Out of memory."); goto done; }

        int es = 0; while ((2 << es) <= nt) es++;       /* floor(log2 nt) */
        unsigned sr = 16u << es;
        put32(result, s.version);
        put16(result + 4, (uint32_t)nt);
        put16(result + 6, sr);
        put16(result + 8, (uint32_t)es);
        put16(result + 10, (uint32_t)nt * 16 - sr);

        size_t off = dirsz; size_t headOff = 0;
        for (int i = 0; i < nt; i++) {
            uint8_t *e = result + 12 + (size_t)i * 16;
            put32(e, tb[i].tag);
            put32(e + 4, sum32(tb[i].data, tb[i].len));
            put32(e + 8, (uint32_t)off);
            put32(e + 12, tb[i].len);
            memcpy(result + off, tb[i].data, tb[i].len);
            if (tb[i].tag == TAG('h', 'e', 'a', 'd')) headOff = off;
            off += ((size_t)tb[i].len + 3) & ~(size_t)3;
        }
        uint32_t whole = sum32(result, total);
        put32(result + headOff + 8, 0xB1B0AFBAu - whole);
        *out = result; *outlen = total; result = NULL; ok = 1;
    }

done:
    free(result);
    for (int i = 0; i < nt; i++) if (tb[i].owned) free(tb[i].data);
    return ok;
}

/* ------------------------------------------------------------------ */
/* verify                                                              */
/* ------------------------------------------------------------------ */
int ttf_verify_identity(const uint8_t *built, size_t blen, const uint8_t *donor, size_t dlen,
                        char *err, size_t en)
{
    Sfnt b, d; Identity id;
    if (!sfnt_parse(built, blen, &b, err, en)) return 0;
    if (!sfnt_parse(donor, dlen, &d, err, en)) return 0;
    if (!read_identity(&d, &id, err, en)) return 0;

    /* directory sanity + per-table checksums */
    uint32_t prevTag = 0;
    for (int i = 0; i < b.ntables; i++) {
        if (i && b.t[i].tag <= prevTag) { seterr(err, en, "Built font: table directory not sorted."); return 0; }
        prevTag = b.t[i].tag;
        if (b.t[i].offset & 3) { seterr(err, en, "Built font: unaligned table."); return 0; }
        uint32_t cs;
        if (b.t[i].tag == TAG('h', 'e', 'a', 'd')) {
            uint8_t *tmp = (uint8_t *)malloc(b.t[i].length);
            if (!tmp) { seterr(err, en, "Out of memory."); return 0; }
            memcpy(tmp, built + b.t[i].offset, b.t[i].length);
            put32(tmp + 8, 0);
            cs = sum32(tmp, b.t[i].length);
            free(tmp);
        } else {
            cs = sum32(built + b.t[i].offset, b.t[i].length);
        }
        if (cs != b.t[i].checksum) { seterr(err, en, "Built font: table checksum mismatch."); return 0; }
    }
    if (sum32(built, blen) != 0xB1B0AFBAu) { seterr(err, en, "Built font: whole-file checksum mismatch."); return 0; }

    const DirEntry *name = sfnt_find(&b, TAG('n', 'a', 'm', 'e'));
    const DirEntry *head = sfnt_find(&b, TAG('h', 'e', 'a', 'd'));
    const DirEntry *os2  = sfnt_find(&b, TAG('O', 'S', '/', '2'));
    const DirEntry *post = sfnt_find(&b, TAG('p', 'o', 's', 't'));
    if (!name || !head || !os2 || !post || head->length < 54 || os2->length < 78 || post->length < 16) {
        seterr(err, en, "Built font: missing core tables."); return 0;
    }
    if (name->length != id.nameLen || memcmp(built + name->offset, id.name, id.nameLen) != 0) {
        seterr(err, en, "Built font: name table does not match system font."); return 0;
    }
    const uint8_t *o = built + os2->offset;
    if (be16(head->length ? built + head->offset + 44 : built) != id.macStyle ||
        be16(o) != id.os2ver || be16(o + 4) != id.weight || be16(o + 6) != id.width || be16(o + 62) != id.fsSel ||
        (int32_t)be32(built + post->offset + 4) != id.italicAngle) {
        seterr(err, en, "Built font: identity fields do not match system font."); return 0;
    }
    return 1;
}
