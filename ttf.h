/*
 * ttf.h - minimal, dependency-free TrueType (sfnt) identity rewriter.
 *
 * Takes a user's static .ttf and re-labels it with the identity (name table,
 * OS/2 class/width/selection/panose, head.macStyle, post.italicAngle and
 * vertical metrics scaled to the font's em) of a donor system font such as
 * segoeui.ttf, so Windows treats it as that system font.
 *
 * Portable C99. No Windows headers: can be unit-tested anywhere.
 */
#ifndef TTF_H
#define TTF_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    int  is_collection;      /* 'ttcf' */
    int  is_cff;             /* OpenType/CFF outlines (unsupported) */
    int  is_variable;        /* has fvar */
    int  weight;             /* OS/2 usWeightClass (400 if absent) */
    int  italic;             /* head.macStyle italic bit or post.italicAngle != 0 */
    int  monospace;          /* post.isFixedPitch or panose proportion == 9 */
    int  upem;               /* head.unitsPerEm */
    int  num_glyphs;         /* maxp.numGlyphs */
    char family[160];        /* typographic family (nameID 16, else 1), UTF-8 */
    char family_gdi[160];    /* GDI family (nameID 1, else same as family), UTF-8 */
    char full[160];          /* full name (nameID 4) */
    char manufacturer[160];  /* nameID 8, else nameID 0 */
} TtfInfo;

/* Returns 1 if the buffer is a readable sfnt with the tables needed to be
 * used as a system font; 0 otherwise (err explains why). info is always
 * filled as far as possible. */
int ttf_inspect(const uint8_t *buf, size_t len, TtfInfo *info,
                char *err, size_t errlen);

/* Builds a new font: `src` outlines with `donor` identity.
 * On success returns 1 and *out is a malloc'd buffer (free with ttf_free). */
int ttf_build_identity(const uint8_t *src, size_t srclen,
                       const uint8_t *donor, size_t donorlen,
                       uint8_t **out, size_t *outlen,
                       char *err, size_t errlen);

/* Re-parses `built` and checks structure, checksums and that its identity
 * equals `donor`'s. Returns 1 if good. */
int ttf_verify_identity(const uint8_t *built, size_t blen,
                        const uint8_t *donor, size_t dlen,
                        char *err, size_t errlen);

void ttf_free(void *p);

#endif /* TTF_H */
