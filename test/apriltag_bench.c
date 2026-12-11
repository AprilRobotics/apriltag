/*
 * apriltag_bench: reproducible detection benchmark.
 *
 * By default it renders a fixed set of synthetic scenes (no tag, few tags,
 * many tags, tiny tags, uniform backgrounds, clutter, low contrast, blur,
 * noise from 0 to 40 gray levels, VGA to 4K, all 9 AprilTag families) and times
 * the detector on each of them. It also reports detection quality against the
 * known ground truth.
 *
 * The scenes are generated, not stored. The generator only uses integer
 * arithmetic, IEEE basic operations (+ - * / sqrt) and a fixed PRNG, so the
 * images are bit-identical on every platform. Each scene has a reference
 * hash, checked at every run (and by the "test_bench_scenes" test).
 *
 *   apriltag_bench                  benchmark all scenes
 *   apriltag_bench -s many,4k -v    only matching scenes, with per-stage times
 *   apriltag_bench img.pgm img.jpg  benchmark your own images (tag36h11, or another family with -f)
 *   apriltag_bench --list           list the scenes
 *   apriltag_bench --check          only render the scenes and verify their reference hash
 *   apriltag_bench -s 16h5 --draw   also draw the detections: correct, false positives, missed
 *
 * With -o DIR, the rendered scenes are written as <scene>.pgm (+ <scene>.txt
 * ground truth) to DIR. With --draw, <image>_detections.ppm/.txt are written
 * to DIR (or to a new temporary directory whose path is printed).
 *
 * To compare two versions of the library, save the results of one build and
 * compare the other build with them (detection times, and whether the
 * detections are identical):
 *
 *   apriltag_bench -r 3 --save before.txt       with the first build
 *   apriltag_bench -r 3 --compare before.txt    with the second build
 *
 * --verify checks the detections against reference results (the
 * "test_bench_detections" test uses test/data/apriltag_bench_reference.txt),
 * with the detector settings stored in the file. Corners may move by up to
 * --tolerance pixels (floating point differs slightly between compilers and
 * CPUs); any other difference (missed or new tag, hamming) is an error. To
 * regenerate the reference after an intended change of the detections:
 *
 *   apriltag_bench -i 1 -T 0 --save test/data/apriltag_bench_reference.txt
 */

#if !defined(_WIN32) && !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include <ctype.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "apriltag.h"
#include "tag16h5.h"
#include "tag25h9.h"
#include "tag36h10.h"
#include "tag36h11.h"
#include "tagCircle21h7.h"
#include "tagCircle49h12.h"
#include "tagCustom48h12.h"
#include "tagStandard41h12.h"
#include "tagStandard52h13.h"
#include "common/getopt.h"
#include "common/image_u8.h"
#include "common/image_u8x3.h"
#include "common/pjpeg.h"
#include "common/time_util.h"
#include "common/zarray.h"

/* ------------------------------------------------------------------------- */
/* Scenes                                                                    */
/* ------------------------------------------------------------------------- */

enum { BG_UNIFORM, BG_GRADIENT, BG_CLUTTER, BG_SQUARES };

// All the tag families of the library; each one is used by at least one scene.
static const struct {
    const char *name;
    apriltag_family_t *(*create)(void);
    void (*destroy)(apriltag_family_t *);
} families[] = {
    { "tag16h5",          tag16h5_create,          tag16h5_destroy },
    { "tag25h9",          tag25h9_create,          tag25h9_destroy },
    { "tag36h10",         tag36h10_create,         tag36h10_destroy },
    { "tag36h11",         tag36h11_create,         tag36h11_destroy },
    { "tagCircle21h7",    tagCircle21h7_create,    tagCircle21h7_destroy },
    { "tagCircle49h12",   tagCircle49h12_create,   tagCircle49h12_destroy },
    { "tagCustom48h12",   tagCustom48h12_create,   tagCustom48h12_destroy },
    { "tagStandard41h12", tagStandard41h12_create, tagStandard41h12_destroy },
    { "tagStandard52h13", tagStandard52h13_create, tagStandard52h13_destroy },
};
#define NFAMILIES ((int) (sizeof(families) / sizeof(families[0])))

static int family_index(const char *name)
{
    for (int i = 0; i < NFAMILIES; i++)
        if (!strcmp(families[i].name, name))
            return i;
    return -1;
}

static apriltag_family_t *get_family(apriltag_family_t *tfs[NFAMILIES], int idx)
{
    if (!tfs[idx])
        tfs[idx] = families[idx].create();
    return tfs[idx];
}

typedef struct {
    const char *name;
    const char *family;
    int width, height;
    int background;     // BG_*
    int gray;           // mean background level (0-255)
    int nclutter;       // number of distractor shapes per 640x480 area
    int ntags;          // number of tags to place (if they fit)
    int tag_min, tag_max; // tag size in pixels (black border edge)
    int contrast;       // tag black/white contrast, in % (100 = full range)
    int blur;           // box blur radius in pixels (0 = sharp)
    int noise;          // gaussian sensor noise sigma, in gray levels
    uint32_t seed;
    uint64_t hash;      // FNV-1a 64 of the generated pixels
} scene_t;

static const scene_t scenes[] = {
    // name                     family                 w      h  background  gray  clut  tags  min   max   ctr blur noise seed hash
    { "empty_uniform_vga",       "tag36h11",           640,   480, BG_UNIFORM,   128,    0,    0,    0,    0,  100,  0,   0,   1, 0xadd372443387e325ULL },
    { "empty_noise20_hd",        "tag36h11",          1280,   720, BG_UNIFORM,   100,    0,    0,    0,    0,  100,  0,  20,   2, 0x7b54ea0147f8193bULL },
    { "empty_clutter_fhd",       "tag36h11",          1920,  1080, BG_CLUTTER,   128,   60,    0,    0,    0,  100,  1,   4,   3, 0xad5fb4f0cce45a39ULL },
    { "empty_squares_fhd",       "tag36h11",          1920,  1080, BG_SQUARES,   128,   60,    0,    0,    0,  100,  1,   4,   4, 0x76c887fdba3221d6ULL },
    { "one_big_tag_hd",          "tag36h11",          1280,   720, BG_GRADIENT,  140,    0,    1,  350,  500,  100,  1,   2,   5, 0x2428a0b523faf57bULL },
    { "few_tags_noise0_fhd",     "tag36h11",          1920,  1080, BG_GRADIENT,  128,    0,    6,   60,  250,  100,  1,   0,   6, 0x6b942a59108be56eULL },
    { "few_tags_noise5_fhd",     "tag36h11",          1920,  1080, BG_CLUTTER,   128,   20,    6,   60,  250,  100,  1,   5,   6, 0xeeaf3e64f59e4d67ULL },
    { "few_tags_noise10_fhd",    "tag36h11",          1920,  1080, BG_CLUTTER,   128,   20,    6,   60,  250,  100,  1,  10,   6, 0x97d1690505dd4593ULL },
    { "few_tags_noise20_fhd",    "tag36h11",          1920,  1080, BG_CLUTTER,   128,   20,    6,   60,  250,  100,  1,  20,   6, 0xcd67bef7d523add9ULL },
    { "few_tags_noise40_fhd",    "tag36h11",          1920,  1080, BG_CLUTTER,   128,   20,    6,   60,  250,  100,  1,  40,   6, 0x30475ae7acad71e5ULL },
    { "many_tags_fhd",           "tag36h11",          1920,  1080, BG_CLUTTER,   128,   30,   50,   50,  140,  100,  1,   4,   7, 0x3b2940c618f516a7ULL },
    { "tiny_tags_fhd",           "tag36h11",          1920,  1080, BG_GRADIENT,  128,   10,   80,   16,   36,  100,  0,   3,   8, 0x9c073aa6cc89fe3aULL },
    { "low_contrast_fhd",        "tag36h11",          1920,  1080, BG_CLUTTER,    70,   20,   10,   60,  200,   30,  2,   3,   9, 0xe87d68ba3f6d6948ULL },
    { "blurry_fhd",              "tag36h11",          1920,  1080, BG_GRADIENT,  128,   20,   10,   80,  250,  100,  4,   3,  10, 0x48648dd7fe13bb20ULL },
    { "uniform_tags_fhd",        "tag36h11",          1920,  1080, BG_UNIFORM,   200,    0,   12,   60,  200,  100,  0,   0,  11, 0x292dde541138c289ULL },
    { "many_tags_noise8_4k",     "tag36h11",          3840,  2160, BG_CLUTTER,   128,   30,   80,   60,  300,  100,  1,   8,  12, 0xfa37b01795c9a813ULL },
    { "squares_noise12_4k",      "tag36h11",          3840,  2160, BG_SQUARES,   128,   40,   20,   60,  300,  100,  1,  12,  13, 0xd3c75960bfc9c608ULL },
    // one scene for each of the other tag families
    { "tag16h5_fhd",             "tag16h5",           1920,  1080, BG_CLUTTER,   128,   15,   10,   60,  220,  100,  1,   5,  14, 0x5500733aa931b246ULL },
    { "tag25h9_fhd",             "tag25h9",           1920,  1080, BG_CLUTTER,   128,   15,   10,   60,  220,  100,  1,   5,  15, 0xcf1beab07c6ee9e7ULL },
    { "tag36h10_fhd",            "tag36h10",          1920,  1080, BG_CLUTTER,   128,   15,   10,   60,  220,  100,  1,   5,  16, 0x7bf0b50339bcd061ULL },
    { "tagCircle21h7_fhd",       "tagCircle21h7",     1920,  1080, BG_CLUTTER,   128,   15,   10,   60,  220,  100,  1,   5,  17, 0x4e129539f2f468e3ULL },
    { "tagCircle49h12_fhd",      "tagCircle49h12",    1920,  1080, BG_CLUTTER,   128,   15,   10,   60,  220,  100,  1,   5,  18, 0x5237d2e7fd6dc391ULL },
    { "tagCustom48h12_fhd",      "tagCustom48h12",    1920,  1080, BG_CLUTTER,   128,   15,   10,   60,  220,  100,  1,   5,  19, 0xb22ebae645154bd3ULL },
    { "tagStandard41h12_fhd",    "tagStandard41h12",  1920,  1080, BG_CLUTTER,   128,   15,   10,   60,  220,  100,  1,   5,  20, 0x8b0a2425e82b0105ULL },
    { "tagStandard52h13_fhd",    "tagStandard52h13",  1920,  1080, BG_CLUTTER,   128,   15,   10,   60,  220,  100,  1,   5,  21, 0xe7a5eb179a105f97ULL },
};
#define NSCENES ((int) (sizeof(scenes) / sizeof(scenes[0])))

#define MAX_GT 256

typedef struct {
    int id;
    double p[4][2];     // corners of the tag border (the square the detector finds), pixel coordinates
    double c[2];        // center
} gt_tag_t;

/* ------------------------------------------------------------------------- */
/* Deterministic generator                                                   */
/* ------------------------------------------------------------------------- */
/* Only integer arithmetic and IEEE-754 basic operations are used here, so the
 * output does not depend on the platform's math library. The build disables
 * floating-point contraction (fused multiply-add) for this file. */

typedef struct { uint64_t s; } rng_t;

static uint64_t rng_next(rng_t *r) // splitmix64
{
    uint64_t z = (r->s += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

static double rng_uniform(rng_t *r) // [0, 1), exact multiple of 2^-53
{
    return (double) (rng_next(r) >> 11) * (1.0 / 9007199254740992.0);
}

static double rng_range(rng_t *r, double a, double b)
{
    return a + (b - a) * rng_uniform(r);
}

static int rng_int(rng_t *r, int n) // [0, n)
{
    return (int) (rng_next(r) % (uint64_t) n);
}

static void rng_unit_vector(rng_t *r, double *c, double *s)
{
    for (;;) {
        double x = rng_range(r, -1, 1), y = rng_range(r, -1, 1);
        double n2 = x*x + y*y;
        if (n2 > 0.01 && n2 <= 1) {
            double n = sqrt(n2);
            *c = x / n;
            *s = y / n;
            return;
        }
    }
}

// Homography mapping the unit square (0,0),(1,0),(1,1),(0,1) to q[0..3]
// (Heckbert, "Fundamentals of Texture Mapping and Image Warping").
static void square_to_quad(double q[4][2], double H[9])
{
    double sx = q[0][0] - q[1][0] + q[2][0] - q[3][0];
    double sy = q[0][1] - q[1][1] + q[2][1] - q[3][1];
    double dx1 = q[1][0] - q[2][0], dx2 = q[3][0] - q[2][0];
    double dy1 = q[1][1] - q[2][1], dy2 = q[3][1] - q[2][1];
    double den = dx1*dy2 - dx2*dy1;
    double g = (sx*dy2 - dx2*sy) / den;
    double h = (dx1*sy - sx*dy1) / den;
    H[0] = q[1][0] - q[0][0] + g*q[1][0];
    H[1] = q[3][0] - q[0][0] + h*q[3][0];
    H[2] = q[0][0];
    H[3] = q[1][1] - q[0][1] + g*q[1][1];
    H[4] = q[3][1] - q[0][1] + h*q[3][1];
    H[5] = q[0][1];
    H[6] = g;
    H[7] = h;
    H[8] = 1;
}

static void invert3(const double m[9], double o[9]) // adjugate (scale is irrelevant)
{
    o[0] = m[4]*m[8] - m[5]*m[7];  o[1] = m[2]*m[7] - m[1]*m[8];  o[2] = m[1]*m[5] - m[2]*m[4];
    o[3] = m[5]*m[6] - m[3]*m[8];  o[4] = m[0]*m[8] - m[2]*m[6];  o[5] = m[2]*m[3] - m[0]*m[5];
    o[6] = m[3]*m[7] - m[4]*m[6];  o[7] = m[1]*m[6] - m[0]*m[7];  o[8] = m[0]*m[4] - m[1]*m[3];
}

static void apply_h(const double H[9], double x, double y, double *u, double *v)
{
    double w = H[6]*x + H[7]*y + H[8];
    *u = (H[0]*x + H[1]*y + H[2]) / w;
    *v = (H[3]*x + H[4]*y + H[5]) / w;
}

enum { PAT_SOLID, PAT_CHECKER, PAT_TAG };
#define PIX_TRANSPARENT 128

typedef struct {
    int kind;
    int v0, v1;               // gray levels (solid: v0; checker and tag: dark v0, light v1)
    int ncells;               // checker
    const image_u8_t *tag;    // tag image (0 black, 255 white, PIX_TRANSPARENT), see tag_image()
    double ext;               // the pattern covers [-ext, 1+ext]^2 of the unit square
} pattern_t;

static int pattern_value(const pattern_t *pat, double u, double v)
{
    switch (pat->kind) {
        case PAT_CHECKER:
            return (((int) (u * pat->ncells) + (int) (v * pat->ncells)) & 1) ? pat->v1 : pat->v0;
        case PAT_TAG: {
            int n = pat->tag->width;
            int ix = (int) ((u + pat->ext) / (1 + 2*pat->ext) * n);
            int iy = (int) ((v + pat->ext) / (1 + 2*pat->ext) * n);
            ix = ix < 0 ? 0 : ix >= n ? n - 1 : ix;
            iy = iy < 0 ? 0 : iy >= n ? n - 1 : iy;
            uint8_t c = pat->tag->buf[iy*pat->tag->stride + ix];
            return c == PIX_TRANSPARENT ? -1 : c ? pat->v1 : pat->v0;
        }
        default:
            return pat->v0;
    }
}

// Draw the unit square mapped to quad q, with 4x4 supersampling.
static void draw_quad(image_u8_t *im, double q[4][2], const pattern_t *pat)
{
    double H[9], Hi[9];
    square_to_quad(q, H);
    invert3(H, Hi);

    double e = pat->ext;
    double ext[4][2] = { { -e, -e }, { 1 + e, -e }, { 1 + e, 1 + e }, { -e, 1 + e } };
    double xmin = im->width, xmax = 0, ymin = im->height, ymax = 0;
    for (int i = 0; i < 4; i++) {
        double x, y;
        apply_h(H, ext[i][0], ext[i][1], &x, &y);
        xmin = x < xmin ? x : xmin; xmax = x > xmax ? x : xmax;
        ymin = y < ymin ? y : ymin; ymax = y > ymax ? y : ymax;
    }
    int x0 = xmin < 0 ? 0 : (int) xmin, y0 = ymin < 0 ? 0 : (int) ymin;
    int x1 = xmax >= im->width - 1 ? im->width - 1 : (int) xmax + 1;
    int y1 = ymax >= im->height - 1 ? im->height - 1 : (int) ymax + 1;

    // Pattern value at the pixel corners (-1 outside). A pixel whose 4 corners
    // have the same value is uniform; only the others are supersampled.
    int ncols = x1 - x0 + 2;
    int *corner = malloc(sizeof(int) * (size_t) (2 * ncols));
    for (int y = y0; y <= y1 + 1; y++) {
        int *cur = &corner[(y & 1) * ncols], *prev = &corner[((y + 1) & 1) * ncols];
        for (int i = 0; i < ncols; i++) {
            double u, v;
            apply_h(Hi, x0 + i, y, &u, &v);
            cur[i] = (u < -e || u >= 1 + e || v < -e || v >= 1 + e) ? -1 : pattern_value(pat, u, v);
        }
        if (y == y0)
            continue;
        int py = y - 1; // pixel row between corner rows prev (y-1) and cur (y)
        for (int x = x0; x <= x1; x++) {
            int i = x - x0;
            int c0 = prev[i], c1 = prev[i + 1], c2 = cur[i], c3 = cur[i + 1];
            uint8_t *px = &im->buf[py*im->stride + x];
            if (c0 == c1 && c0 == c2 && c0 == c3) {
                if (c0 >= 0)
                    *px = (uint8_t) c0;
                continue;
            }
            int acc = 0;
            for (int sy = 0; sy < 4; sy++) {
                for (int sx = 0; sx < 4; sx++) {
                    double u, v;
                    apply_h(Hi, x + (sx + 0.5) / 4, py + (sy + 0.5) / 4, &u, &v);
                    int c = (u < -e || u >= 1 + e || v < -e || v >= 1 + e) ? -1 : pattern_value(pat, u, v);
                    acc += c < 0 ? *px : c;
                }
            }
            *px = (uint8_t) ((acc + 8) / 16);
        }
    }
    free(corner);
}

// Random quad: square of side `size` centered at (cx, cy), rotated, with each
// corner moved by up to `persp` * size (perspective-like distortion).
static void random_quad(rng_t *r, double cx, double cy, double size, double persp, double q[4][2])
{
    static const double sq[4][2] = { { -0.5, -0.5 }, { 0.5, -0.5 }, { 0.5, 0.5 }, { -0.5, 0.5 } };
    double c, s;
    rng_unit_vector(r, &c, &s);
    for (int i = 0; i < 4; i++) {
        double x = (sq[i][0] + rng_range(r, -persp, persp)) * size;
        double y = (sq[i][1] + rng_range(r, -persp, persp)) * size;
        q[i][0] = cx + c*x - s*y;
        q[i][1] = cy + s*x + c*y;
    }
}

static int clamp255(int v)
{
    return v < 0 ? 0 : v > 255 ? 255 : v;
}

static void draw_clutter(image_u8_t *im, rng_t *r, const scene_t *sc)
{
    double scale = (double) im->width * im->height / (640.0 * 480.0);
    int n = (int) (sc->nclutter * scale);
    double unit = sqrt(scale); // shape sizes grow with the resolution

    for (int i = 0; i < n; i++) {
        double cx = rng_range(r, 0, im->width), cy = rng_range(r, 0, im->height);
        int v0 = rng_int(r, 256), v1 = rng_int(r, 256);
        int kind = rng_int(r, 4);
        if (sc->background == BG_SQUARES && kind != 3)
            kind = rng_int(r, 2) ? 0 : 2; // mostly quads and checkerboards: many candidate quads
        pattern_t pat = { PAT_SOLID, v0, v1, 0, NULL, 0 };
        double q[4][2];

        switch (kind) {
            case 0: // filled quad
                random_quad(r, cx, cy, rng_range(r, 6, 40) * unit, 0.15, q);
                draw_quad(im, q, &pat);
                break;
            case 1: { // thick line
                double c, s, len = rng_range(r, 10, 120) * unit, th = rng_range(r, 1, 4) * unit;
                rng_unit_vector(r, &c, &s);
                double lq[4][2] = {
                    { cx - s*th/2, cy + c*th/2 }, { cx + c*len - s*th/2, cy + s*len + c*th/2 },
                    { cx + c*len + s*th/2, cy + s*len - c*th/2 }, { cx + s*th/2, cy - c*th/2 } };
                draw_quad(im, lq, &pat);
                break;
            }
            case 2: // checkerboard
                pat.kind = PAT_CHECKER;
                pat.ncells = 2 + rng_int(r, 5);
                random_quad(r, cx, cy, rng_range(r, 12, 60) * unit, 0.1, q);
                draw_quad(im, q, &pat);
                break;
            default: { // disc
                double rad = rng_range(r, 2, 20) * unit;
                int x0 = (int) (cx - rad), x1 = (int) (cx + rad) + 1;
                int y0 = (int) (cy - rad), y1 = (int) (cy + rad) + 1;
                for (int y = y0 < 0 ? 0 : y0; y <= y1 && y < im->height; y++)
                    for (int x = x0 < 0 ? 0 : x0; x <= x1 && x < im->width; x++) {
                        double dx = x + 0.5 - cx, dy = y + 0.5 - cy;
                        if (dx*dx + dy*dy < rad*rad)
                            im->buf[y*im->stride + x] = (uint8_t) v0;
                    }
                break;
            }
        }
    }
}

static void box_blur(image_u8_t *im, int rad)
{
    int w = im->width, h = im->height, n = 2*rad + 1;
    uint8_t *line = malloc((size_t) (w > h ? w : h));
    for (int y = 0; y < h; y++) {
        uint8_t *row = &im->buf[y*im->stride];
        memcpy(line, row, (size_t) w);
        for (int x = 0; x < w; x++) {
            int acc = 0;
            for (int k = -rad; k <= rad; k++) {
                int xx = x + k < 0 ? 0 : x + k >= w ? w - 1 : x + k;
                acc += line[xx];
            }
            row[x] = (uint8_t) ((acc + n/2) / n);
        }
    }
    for (int x = 0; x < w; x++) {
        for (int y = 0; y < h; y++)
            line[y] = im->buf[y*im->stride + x];
        for (int y = 0; y < h; y++) {
            int acc = 0;
            for (int k = -rad; k <= rad; k++) {
                int yy = y + k < 0 ? 0 : y + k >= h ? h - 1 : y + k;
                acc += line[yy];
            }
            im->buf[y*im->stride + x] = (uint8_t) ((acc + n/2) / n);
        }
    }
    free(line);
}

// Render scene sc. Returns the image; the ground truth goes to gt (count in *ngt).
// Image of a tag, one pixel per cell. Cells that are neither data bits nor
// inside the square just outside the border (e.g. the corners of the
// tagCircle families) are PIX_TRANSPARENT: the background shows through.
static image_u8_t *tag_image(apriltag_family_t *tf, uint32_t id)
{
    image_u8_t *im = apriltag_to_image(tf, id);
    int n = (int) tf->total_width, start = (n - (int) tf->width_at_border) / 2;
    uint8_t *data = calloc((size_t) (n * n), 1);
    for (uint32_t i = 0; i < tf->nbits; i++)
        data[((int) tf->bit_y[i] + start) * n + (int) tf->bit_x[i] + start] = 1;
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++)
            if (!data[y*n + x] && (x < start - 1 || x > n - start || y < start - 1 || y > n - start))
                im->buf[y*im->stride + x] = PIX_TRANSPARENT;
    free(data);
    return im;
}

static image_u8_t *render_scene(const scene_t *sc, apriltag_family_t *tf, gt_tag_t *gt, int *ngt)
{
    rng_t r = { 0x5EED0000ULL + sc->seed };
    image_u8_t *im = image_u8_create((unsigned) sc->width, (unsigned) sc->height);
    int w = sc->width, h = sc->height;

    // background
    double gx = 0, gy = 0;
    if (sc->background != BG_UNIFORM) {
        gx = rng_range(&r, -0.4, 0.4);
        gy = rng_range(&r, -0.4, 0.4);
    }
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            im->buf[y*im->stride + x] = (uint8_t) clamp255(sc->gray);
    if (sc->background == BG_CLUTTER || sc->background == BG_SQUARES)
        draw_clutter(im, &r, sc);

    // tags, without overlap
    double placed[MAX_GT][3];
    *ngt = 0;
    for (int attempt = 0; *ngt < sc->ntags && *ngt < MAX_GT && attempt < 50 * sc->ntags; attempt++) {
        double t = rng_uniform(&r);
        double size = sc->tag_min + (sc->tag_max - sc->tag_min) * t * t; // more small tags than big ones
        // keep-out radius; tag36h11 (1 white cell around the 8-cell border) gives size * 0.8
        double ext = (double) ((tf->total_width - tf->width_at_border) / 2) / tf->width_at_border;
        double rad = size * 0.8 * ((1 + 2*ext) / 1.25);
        if (2*rad + 4 >= w || 2*rad + 4 >= h)
            continue;
        double cx = rng_range(&r, rad + 2, w - rad - 2), cy = rng_range(&r, rad + 2, h - rad - 2);
        int ok = 1;
        for (int k = 0; k < *ngt && ok; k++) {
            double dx = cx - placed[k][0], dy = cy - placed[k][1], d = rad + placed[k][2] + 4;
            ok = dx*dx + dy*dy >= d*d;
        }
        if (!ok)
            continue;

        gt_tag_t *g = &gt[*ngt];
        placed[*ngt][0] = cx; placed[*ngt][1] = cy; placed[*ngt][2] = rad;
        g->id = (*ngt * 37 + rng_int(&r, 37)) % (int) tf->ncodes;

        double q[4][2];
        random_quad(&r, cx, cy, size, 0.08, q);
        image_u8_t *tag = tag_image(tf, (uint32_t) g->id);
        int amp = 127 * sc->contrast / 100;
        pattern_t pat = { PAT_TAG, 0, 0, 0, tag, ext };
        pat.v0 = clamp255(sc->gray - amp + rng_int(&r, amp / 4 + 1));
        pat.v1 = clamp255(sc->gray + amp - rng_int(&r, amp / 4 + 1));
        draw_quad(im, q, &pat);
        image_u8_destroy(tag);

        double H[9];
        square_to_quad(q, H);
        memcpy(g->p, q, sizeof(g->p));
        apply_h(H, 0.5, 0.5, &g->c[0], &g->c[1]);
        (*ngt)++;
    }

    // optics: blur, then illumination gradient and sensor noise
    if (sc->blur > 0)
        box_blur(im, sc->blur);

    // Gaussian noise approximated by the sum of 4 uniform 16-bit values
    // (Irwin-Hall): mean 2*65535, variance 4*65535^2/12.
    double k = sc->noise * 1.7320508075688772 / 65535.0;
    double *gain_x = malloc(sizeof(double) * (size_t) w);
    for (int x = 0; x < w; x++)
        gain_x[x] = gx * ((double) x / w - 0.5);
    for (int y = 0; y < h; y++) {
        double gain_y = 1 + gy * ((double) y / h - 0.5);
        for (int x = 0; x < w; x++) {
            double gain = gain_y + gain_x[x];
            double v = im->buf[y*im->stride + x] * gain;
            if (sc->noise > 0) {
                uint64_t z = rng_next(&r);
                int64_t sum = (int64_t) (z & 0xffff) + (int64_t) ((z >> 16) & 0xffff) +
                              (int64_t) ((z >> 32) & 0xffff) + (int64_t) (z >> 48) - 2*65535;
                v += k * (double) sum;
            }
            v = v < 0 ? 0 : v > 255 ? 255 : v;
            im->buf[y*im->stride + x] = (uint8_t) (v + 0.5);
        }
    }
    free(gain_x);
    return im;
}

static uint64_t image_hash(const image_u8_t *im) // FNV-1a 64
{
    uint64_t hsh = 0xcbf29ce484222325ULL;
    for (int y = 0; y < im->height; y++)
        for (int x = 0; x < im->width; x++) {
            hsh ^= im->buf[y*im->stride + x];
            hsh *= 0x100000001b3ULL;
        }
    return hsh;
}

/* ------------------------------------------------------------------------- */
/* Benchmark                                                                 */
/* ------------------------------------------------------------------------- */

#define MAX_STAGES 32

typedef struct {
    int found, fp;
    double err2;        // sum of squared corner errors (px^2)
    int nerr;
} quality_t;

static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *) a, y = *(const double *) b;
    return (x > y) - (x < y);
}

// Match the detections with the ground truth. If det_gt is not NULL, it
// receives the ground-truth index of each detection (-1: false positive).
static quality_t evaluate(zarray_t *dets, const gt_tag_t *gt, int ngt, int *det_gt)
{
    quality_t q = { 0, 0, 0, 0 };
    char *used = calloc((size_t) (ngt > 0 ? ngt : 1), 1);
    for (int i = 0; i < zarray_size(dets); i++) {
        apriltag_detection_t *det;
        zarray_get(dets, i, &det);
        int match = -1;
        double best_d2 = HUGE_VAL;
        for (int g = 0; g < ngt; g++) {
            if (used[g] || gt[g].id != det->id)
                continue;
            double sx = gt[g].p[0][0] - gt[g].p[1][0], sy = gt[g].p[0][1] - gt[g].p[1][1];
            double dx = gt[g].c[0] - det->c[0], dy = gt[g].c[1] - det->c[1];
            double d2 = dx*dx + dy*dy;
            if (d2 < 0.09 * (sx*sx + sy*sy) && d2 < best_d2) {
                best_d2 = d2;
                match = g;
            }
        }
        if (det_gt)
            det_gt[i] = match;
        if (match < 0) {
            q.fp++;
            continue;
        }
        used[match] = 1;
        q.found++;
        // corner ordering conventions differ: take the best alignment
        double best = HUGE_VAL;
        for (int dir = -1; dir <= 1; dir += 2)
            for (int sh = 0; sh < 4; sh++) {
                double e = 0;
                for (int c = 0; c < 4; c++) {
                    const double *p = gt[match].p[((dir * c + sh) % 4 + 4) % 4];
                    double dx = det->p[c][0] - p[0], dy = det->p[c][1] - p[1];
                    e += dx*dx + dy*dy;
                }
                best = e < best ? e : best;
            }
        q.err2 += best;
        q.nerr += 4;
    }
    free(used);
    return q;
}

typedef struct {
    int nstages;
    char stage_name[MAX_STAGES][32];
    double stage_ms[MAX_STAGES];
    int nstage_samples;
} timing_t;

// Detect on im until both min_iters and min_time are reached.
// Returns the detections of the last run (caller destroys them).
static zarray_t *time_detector(apriltag_detector_t *td, image_u8_t *im, int min_iters, double min_time,
                               double *median_ms, double *min_ms, int *iters, timing_t *stages)
{
    int cap = 64, n = 0;
    double *t = malloc(sizeof(double) * (size_t) cap);
    zarray_t *dets = apriltag_detector_detect(td, im); // warm-up
    double elapsed = 0;
    memset(stages, 0, sizeof(*stages));
    while (n < min_iters || elapsed < min_time) {
        apriltag_detections_destroy(dets);
        int64_t t0 = utime_now();
        dets = apriltag_detector_detect(td, im);
        int64_t t1 = utime_now();
        if (n == cap) {
            cap *= 2;
            t = realloc(t, sizeof(double) * (size_t) cap);
        }
        t[n++] = (double) (t1 - t0) / 1000.0;
        elapsed += (double) (t1 - t0) / 1e6;

        // per-stage times from the detector's time profile
        int64_t last = td->tp->utime;
        for (int i = 0; i < zarray_size(td->tp->stamps) && i < MAX_STAGES; i++) {
            struct timeprofile_entry *st;
            zarray_get_volatile(td->tp->stamps, i, &st);
            if (i >= stages->nstages) {
                memcpy(stages->stage_name[i], st->name, sizeof(stages->stage_name[i]));
                stages->nstages = i + 1;
            }
            stages->stage_ms[i] += (double) (st->utime - last) / 1000.0;
            last = st->utime;
        }
        stages->nstage_samples++;
    }
    qsort(t, (size_t) n, sizeof(double), cmp_double);
    *median_ms = n % 2 ? t[n/2] : (t[n/2 - 1] + t[n/2]) / 2;
    *min_ms = t[0];
    *iters = n;
    free(t);
    return dets;
}

static int scene_selected(const char *name, const char *filter)
{
    if (filter[0] == 0)
        return 1;
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", filter);
    for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ","))
        if (strstr(name, tok))
            return 1;
    return 0;
}

static int has_ext_ci(const char *path, const char *ext)
{
    size_t plen = strlen(path), elen = strlen(ext);
    if (plen < elen)
        return 0;
    const char *p = path + plen - elen;
    for (size_t i = 0; i < elen; i++)
        if (tolower((unsigned char) p[i]) != tolower((unsigned char) ext[i]))
            return 0;
    return 1;
}

static image_u8_t *load_image(const char *path)
{
    if (has_ext_ci(path, ".jpg") || has_ext_ci(path, ".jpeg")) {
        int err = 0;
        pjpeg_t *pj = pjpeg_create_from_file(path, 0, &err);
        if (!pj)
            return NULL;
        image_u8_t *im = pjpeg_to_u8_baseline(pj);
        pjpeg_destroy(pj);
        return im;
    }
    return image_u8_create_from_pnm(path);
}

/* ------------------------------------------------------------------------- */
/* Results files (--save) and comparison of two runs (--compare)             */

typedef struct {
    int id, hamming;
    double p[4][2];
} det_t;

typedef struct {
    char name[512];
    char family[32];
    int hash_ok;                // the scene matched its reference hash (always 1 for images)
    double median_ms, min_ms;
    int ngt, found, fp;         // ngt = -1: no ground truth
    int ndets;
    det_t *dets;
} result_t;

typedef struct {
    int nthreads, refine_edges;
    double decimate, blur;
    int n;
    result_t *r;
} results_t;

// Corner coordinates are saved with 6 decimals; round the live values the
// same way so that identical detections compare equal.
static double round6(double x)
{
    char buf[64];
    snprintf(buf, sizeof(buf), "%.6f", x);
    return strtod(buf, NULL);
}

static void results_free(results_t *rs)
{
    for (int i = 0; i < rs->n; i++)
        free(rs->r[i].dets);
    free(rs->r);
    rs->r = NULL;
    rs->n = 0;
}

static int results_save(const results_t *rs, const char *path)
{
    FILE *f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "cannot write %s\n", path);
        return -1;
    }
    fprintf(f, "apriltag_bench-results 1\n");
    fprintf(f, "settings %d %.3f %.3f %d\n", rs->nthreads, rs->decimate, rs->blur, rs->refine_edges);
    for (int i = 0; i < rs->n; i++) {
        const result_t *r = &rs->r[i];
        fprintf(f, "image %s %d %.4f %.4f %d %d %d %d %s\n", r->family, r->hash_ok, r->median_ms,
                r->min_ms, r->ngt, r->found, r->fp, r->ndets, r->name);
        for (int d = 0; d < r->ndets; d++) {
            const det_t *t = &r->dets[d];
            fprintf(f, "det %d %d %.6f %.6f %.6f %.6f %.6f %.6f %.6f %.6f\n", t->id, t->hamming,
                    t->p[0][0], t->p[0][1], t->p[1][0], t->p[1][1], t->p[2][0], t->p[2][1],
                    t->p[3][0], t->p[3][1]);
        }
    }
    fclose(f);
    return 0;
}

static int results_load(results_t *rs, const char *path)
{
    memset(rs, 0, sizeof(*rs));
    FILE *f = fopen(path, "r");
    if (!f) {
        fprintf(stderr, "cannot read %s\n", path);
        return -1;
    }
    char line[1024];
    int expected = 0; // number of "det" lines announced by the last "image" line
    int version = 0, cap = 0, ok = fgets(line, sizeof(line), f) &&
                                   sscanf(line, "apriltag_bench-results %d", &version) == 1 && version == 1;
    if (ok)
        ok = fgets(line, sizeof(line), f) &&
             sscanf(line, "settings %d %lf %lf %d", &rs->nthreads, &rs->decimate, &rs->blur,
                    &rs->refine_edges) == 4;
    while (ok && fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!strncmp(line, "image ", 6)) {
            if (rs->n > 0 && rs->r[rs->n - 1].ndets != expected)
                break;
            if (rs->n == cap) {
                cap = cap ? 2 * cap : 32;
                rs->r = realloc(rs->r, sizeof(result_t) * (size_t) cap);
            }
            result_t *r = &rs->r[rs->n];
            memset(r, 0, sizeof(*r));
            int pos = 0;
            ok = sscanf(line, "image %31s %d %lf %lf %d %d %d %d %n", r->family, &r->hash_ok,
                        &r->median_ms, &r->min_ms, &r->ngt, &r->found, &r->fp, &r->ndets, &pos) == 8 &&
                 r->ndets >= 0 && pos > 0;
            if (ok) {
                snprintf(r->name, sizeof(r->name), "%s", line + pos);
                r->dets = calloc((size_t) r->ndets + 1, sizeof(det_t));
                rs->n++;
                expected = r->ndets;
                r->ndets = 0; // counted again while reading the "det" lines
            }
        } else if (!strncmp(line, "det ", 4) && rs->n > 0 && rs->r[rs->n - 1].ndets < expected) {
            result_t *r = &rs->r[rs->n - 1];
            det_t *t = &r->dets[r->ndets];
            ok = sscanf(line, "det %d %d %lf %lf %lf %lf %lf %lf %lf %lf", &t->id, &t->hamming,
                        &t->p[0][0], &t->p[0][1], &t->p[1][0], &t->p[1][1], &t->p[2][0], &t->p[2][1],
                        &t->p[3][0], &t->p[3][1]) == 10;
            r->ndets++;
        } else {
            ok = 0;
        }
    }
    fclose(f);
    if (rs->n > 0 && rs->r[rs->n - 1].ndets != expected)
        ok = 0;
    if (!ok) {
        fprintf(stderr, "%s is not an apriltag_bench results file (written with --save)\n", path);
        results_free(rs);
        return -1;
    }
    return 0;
}

// Compare the detections of one image in two runs. Detections are paired by
// id when their corners are within 4 px. Returns 1 if they are identical, up
// to a corner shift of eps pixels.
static int compare_dets(const result_t *a, const result_t *b, double eps, int *lost, int *gained,
                        int *hamming_diff, double *max_shift)
{
    char *used = calloc((size_t) a->ndets + 1, 1);
    int identical = a->ndets == b->ndets;
    *lost = 0;
    *gained = 0;
    *hamming_diff = 0;
    *max_shift = 0;
    for (int j = 0; j < b->ndets; j++) {
        const det_t *tb = &b->dets[j];
        int best = -1;
        double best_shift = 4;
        for (int i = 0; i < a->ndets; i++) {
            const det_t *ta = &a->dets[i];
            if (used[i] || ta->id != tb->id)
                continue;
            double shift = 0;
            for (int c = 0; c < 4; c++) {
                double dx = ta->p[c][0] - tb->p[c][0], dy = ta->p[c][1] - tb->p[c][1];
                double d = sqrt(dx*dx + dy*dy);
                shift = d > shift ? d : shift;
            }
            if (shift < best_shift) {
                best_shift = shift;
                best = i;
            }
        }
        if (best < 0) {
            (*gained)++;
            identical = 0;
            continue;
        }
        used[best] = 1;
        if (a->dets[best].hamming != tb->hamming) {
            *hamming_diff = 1;
            identical = 0;
        }
        if (best_shift > eps)
            identical = 0;
        *max_shift = best_shift > *max_shift ? best_shift : *max_shift;
    }
    for (int i = 0; i < a->ndets; i++)
        *lost += !used[i];
    free(used);
    return identical;
}

// Check this run against reference results (--verify). Returns the number of
// images that differ, are missing from either side, or were not rendered
// identically.
static int verify_results(const results_t *ref, const results_t *run, const char *path, double eps)
{
    printf("\nverification against %s (corner tolerance %g px)\n", path, eps);
    int nbad = 0;
    double max_shift = 0;
    for (int j = 0; j < run->n; j++) {
        const result_t *b = &run->r[j], *a = NULL;
        for (int i = 0; i < ref->n && !a; i++)
            if (!strcmp(ref->r[i].name, b->name))
                a = &ref->r[i];
        if (!a) {
            printf("%-26s not in the reference\n", b->name);
            nbad++;
            continue;
        }
        if (!b->hash_ok) {
            printf("%-26s scene not rendered identically to its reference hash\n", b->name);
            nbad++;
            continue;
        }
        int lost, gained, hamming_diff;
        double shift;
        if (!compare_dets(a, b, eps, &lost, &gained, &hamming_diff, &shift)) {
            printf("%-26s differs: max shift %.6f px%s, %d lost, %d new\n", b->name, shift,
                   hamming_diff ? ", hamming" : "", lost, gained);
            nbad++;
        }
        max_shift = shift > max_shift ? shift : max_shift;
    }
    for (int i = 0; i < ref->n; i++) {
        int found = 0;
        for (int j = 0; j < run->n && !found; j++)
            found = !strcmp(ref->r[i].name, run->r[j].name);
        if (!found) {
            printf("%-26s in the reference but not run\n", ref->r[i].name);
            nbad++;
        }
    }
    if (nbad)
        printf("FAILED: %d image(s) differ from the reference\n", nbad);
    else
        printf("OK: %d image(s) match the reference (max corner shift %.6f px)\n", run->n, max_shift);
    return nbad;
}

// Print the comparison of a saved run (before) with this run (after).
static void print_comparison(const results_t *before, const results_t *after, const char *path)
{
    printf("\ncomparison: before = %s, after = this run\n", path);
    if (before->nthreads != after->nthreads || before->refine_edges != after->refine_edges ||
        fabs(before->decimate - after->decimate) > 1e-6 || fabs(before->blur - after->blur) > 1e-6)
        printf("WARNING: different detector settings: before %d thread(s), decimate %.1f, blur %.1f, "
               "refine-edges %d\n", before->nthreads, before->decimate, before->blur, before->refine_edges);
    printf("%-26s %10s %10s %8s  %-12s %-8s %s\n",
           "image", "before_ms", "after_ms", "speedup", "found", "fp", "detections");
    double ta = 0, tb = 0;
    int ndiff = 0, ncommon = 0, nbadhash = 0;
    for (int j = 0; j < after->n; j++) {
        const result_t *b = &after->r[j], *a = NULL;
        for (int i = 0; i < before->n && !a; i++)
            if (!strcmp(before->r[i].name, b->name))
                a = &before->r[i];
        if (!a) {
            printf("%-26s %10s %10.3f %8s  (not in before)\n", b->name, "-", b->median_ms, "-");
            continue;
        }
        if (strcmp(a->family, b->family)) {
            printf("%-26s %10s %10.3f %8s  (different family: %s vs %s)\n",
                   b->name, "-", b->median_ms, "-", a->family, b->family);
            continue;
        }
        ncommon++;
        ta += a->median_ms;
        tb += b->median_ms;
        int bad = !a->hash_ok || !b->hash_ok;
        nbadhash += bad;

        char sp[16], found[32], fp[32], status[128];
        if (b->median_ms > 0)
            snprintf(sp, sizeof(sp), "%.2fx", a->median_ms / b->median_ms);
        else
            snprintf(sp, sizeof(sp), "-");
        if (b->ngt < 0) {
            if (a->found == b->found)
                snprintf(found, sizeof(found), "%d", b->found);
            else
                snprintf(found, sizeof(found), "%d->%d", a->found, b->found);
            snprintf(fp, sizeof(fp), "-");
        } else {
            if (a->found == b->found)
                snprintf(found, sizeof(found), "%d/%d", b->found, b->ngt);
            else
                snprintf(found, sizeof(found), "%d->%d/%d", a->found, b->found, b->ngt);
            if (a->fp == b->fp)
                snprintf(fp, sizeof(fp), "%d", b->fp);
            else
                snprintf(fp, sizeof(fp), "%d->%d", a->fp, b->fp);
        }
        int lost, gained, hamming_diff;
        double shift;
        if (compare_dets(a, b, 0, &lost, &gained, &hamming_diff, &shift)) {
            snprintf(status, sizeof(status), "identical");
        } else {
            ndiff++;
            int len = snprintf(status, sizeof(status), "differ:");
            const char *sep = " ";
            if (shift > 0) {
                len += snprintf(status + len, sizeof(status) - (size_t) len, "%smax shift %.4f px", sep, shift);
                sep = ", ";
            }
            if (hamming_diff) {
                len += snprintf(status + len, sizeof(status) - (size_t) len, "%shamming", sep);
                sep = ", ";
            }
            if (lost || gained)
                snprintf(status + len, sizeof(status) - (size_t) len, "%s%d lost, %d new", sep, lost, gained);
        }
        printf("%-25s%c %10.3f %10.3f %8s  %-12s %-8s %s\n", b->name, bad ? '!' : ' ',
               a->median_ms, b->median_ms, sp, found, fp, status);
    }
    if (ncommon) {
        char tot_sp[16];
        if (tb > 0)
            snprintf(tot_sp, sizeof(tot_sp), "%.2fx", ta / tb);
        else
            snprintf(tot_sp, sizeof(tot_sp), "-");
        printf("%-26s %10.3f %10.3f %8s  %-12s %-8s %s\n", "TOTAL", ta, tb, tot_sp, "", "",
               ndiff ? "" : "all detections identical");
    }
    if (ndiff)
        printf("detections differ on %d of %d image(s)\n", ndiff, ncommon);
    if (nbadhash)
        printf("WARNING: %d scene(s) marked '!' were not rendered identically in both runs\n", nbadhash);
}

// Draw the outline of a tag (thickness t), with a small square on its first corner.
static void draw_tag(image_u8x3_t *im, const double p[4][2], uint8_t rgb[3], int t)
{
    for (int c = 0; c < 4; c++)
        for (int oy = 0; oy < t; oy++)
            for (int ox = 0; ox < t; ox++)
                image_u8x3_draw_line(im, (float) (p[c][0] + ox - t / 2), (float) (p[c][1] + oy - t / 2),
                                     (float) (p[(c + 1) % 4][0] + ox - t / 2),
                                     (float) (p[(c + 1) % 4][1] + oy - t / 2), rgb);
    for (int y = (int) p[0][1] - 2*t; y <= (int) p[0][1] + 2*t; y++)
        for (int x = (int) p[0][0] - 2*t; x <= (int) p[0][0] + 2*t; x++)
            if (x >= 0 && y >= 0 && x < (int) im->width && y < (int) im->height)
                memcpy(&im->buf[y*im->stride + 3*x], rgb, 3);
}

// --draw: write DIR/<name>_detections.ppm, the image with the detections drawn
// over it (green: correct, red: false positive, yellow: ground-truth tag not
// detected, blue: detection of an image without ground truth), and
// DIR/<name>_detections.txt, the same information as text.
static int write_detections(const char *dir, const char *name, const image_u8_t *im, zarray_t *dets,
                            const gt_tag_t *gt, int ngt)
{
    static uint8_t green[3] = { 0, 220, 0 }, red[3] = { 255, 0, 0 }, yellow[3] = { 255, 220, 0 },
                   blue[3] = { 0, 120, 255 };
    // file name: the scene name, or the base name of the image file without extension
    char base[256];
    const char *slash = strrchr(name, '/'), *bslash = strrchr(name, '\\');
    const char *sep = (!slash || (bslash && bslash > slash)) ? bslash : slash;
    const char *b = sep ? sep + 1 : name;
    snprintf(base, sizeof(base), "%s", b);
    char *dot = strrchr(base, '.');
    if (dot && dot != base)
        *dot = 0;

    image_u8x3_t *out = image_u8x3_create((unsigned) im->width, (unsigned) im->height);
    for (int y = 0; y < im->height; y++)
        for (int x = 0; x < im->width; x++)
            memset(&out->buf[y*out->stride + 3*x], im->buf[y*im->stride + x], 3);
    int t = 1 + im->width / 1000;
    int ndets = zarray_size(dets);
    int *det_gt = malloc(sizeof(int) * (size_t) (ndets + 1));
    char *found = calloc((size_t) (ngt > 0 ? ngt : 1), 1);
    if (ngt >= 0)
        evaluate(dets, gt, ngt, det_gt);

    char path[1024];
    snprintf(path, sizeof(path), "%s/%s_detections.txt", dir, base);
    FILE *f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "cannot write %s\n", path);
        image_u8x3_destroy(out);
        free(det_gt);
        free(found);
        return -1;
    }
    fprintf(f, "# status id hamming x0 y0 x1 y1 x2 y2 x3 y3\n"
               "# status: ok (correct), fp (false positive), missed (ground-truth tag not detected), "
               "det (no ground truth)\n");
    for (int i = 0; i < ndets; i++) {
        apriltag_detection_t *det;
        zarray_get(dets, i, &det);
        const char *status = ngt < 0 ? "det" : det_gt[i] >= 0 ? "ok" : "fp";
        if (ngt >= 0 && det_gt[i] >= 0)
            found[det_gt[i]] = 1;
        fprintf(f, "%s %d %d %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f\n", status, det->id, det->hamming,
                det->p[0][0], det->p[0][1], det->p[1][0], det->p[1][1],
                det->p[2][0], det->p[2][1], det->p[3][0], det->p[3][1]);
    }
    for (int g = 0; g < ngt; g++) {
        if (found[g])
            continue;
        fprintf(f, "missed %d - %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f\n", gt[g].id,
                gt[g].p[0][0], gt[g].p[0][1], gt[g].p[1][0], gt[g].p[1][1],
                gt[g].p[2][0], gt[g].p[2][1], gt[g].p[3][0], gt[g].p[3][1]);
        draw_tag(out, gt[g].p, yellow, t);
    }
    fclose(f);
    for (int i = 0; i < ndets; i++) {
        apriltag_detection_t *det;
        zarray_get(dets, i, &det);
        draw_tag(out, (const double (*)[2]) det->p, ngt < 0 ? blue : det_gt[i] >= 0 ? green : red, t);
    }
    free(det_gt);
    free(found);

    snprintf(path, sizeof(path), "%s/%s_detections.ppm", dir, base);
    int err = image_u8x3_write_pnm(out, path);
    image_u8x3_destroy(out);
    if (err)
        fprintf(stderr, "cannot write %s\n", path);
    return err ? -1 : 0;
}

// Create a new, uniquely named directory in the system temporary directory.
static int make_temp_dir(char *dir, size_t size)
{
#ifdef _WIN32
    const char *base = getenv("TEMP");
    snprintf(dir, size, "%s\\apriltag_bench_XXXXXX", base && base[0] ? base : ".");
    return _mktemp_s(dir, strlen(dir) + 1) == 0 && _mkdir(dir) == 0;
#else
    const char *base = getenv("TMPDIR");
    snprintf(dir, size, "%s/apriltag_bench_XXXXXX", base && base[0] ? base : "/tmp");
    return mkdtemp(dir) != NULL;
#endif
}

// Create a directory if it does not exist yet (errors are reported when writing into it).
static void make_dir(const char *dir)
{
#ifdef _WIN32
    _mkdir(dir);
#else
    mkdir(dir, 0755);
#endif
}

// Write a rendered scene as DIR/<name>.pgm and its ground truth as DIR/<name>.txt.
static int write_scene(const char *dir, const char *name, image_u8_t *im, const gt_tag_t *gt, int ngt)
{
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s.pgm", dir, name);
    if (image_u8_write_pnm(im, path)) {
        fprintf(stderr, "cannot write %s\n", path);
        return -1;
    }
    snprintf(path, sizeof(path), "%s/%s.txt", dir, name);
    FILE *f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "cannot write %s\n", path);
        return -1;
    }
    fprintf(f, "# id x0 y0 x1 y1 x2 y2 x3 y3 (corners of the tag border, as found by the detector)\n");
    for (int g = 0; g < ngt; g++)
        fprintf(f, "%d %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f\n", gt[g].id,
                gt[g].p[0][0], gt[g].p[0][1], gt[g].p[1][0], gt[g].p[1][1],
                gt[g].p[2][0], gt[g].p[2][1], gt[g].p[3][0], gt[g].p[3][1]);
    fclose(f);
    return 0;
}

typedef struct {
    const char *name;
    int fam, hash_ok, ngt;
    image_u8_t *im;
    gt_tag_t *gt;
    zarray_t *dets;
    timing_t st;
    double median_ms, min_ms;
    int iters;
    unsigned nquads;
} bench_item_t;

int main(int argc, char *argv[])
{
    int rc = 1;
    apriltag_family_t *tfs[NFAMILIES] = { 0 };
    apriltag_detector_t *tds[NFAMILIES] = { 0 };
    results_t before = { 0 }, res = { 0 };
    bench_item_t *items = NULL;
    int nitems = 0;

    getopt_t *getopt = getopt_create();
    getopt_add_bool(getopt, 'h', "help", 0, "Show this help");
    getopt_add_bool(getopt, 'l', "list", 0, "List the synthetic scenes");
    getopt_add_bool(getopt, 'c', "check", 0, "Only render the scenes and check their reference hash");
    getopt_add_string(getopt, 'o', "out", "", "Write rendered scenes (.pgm + .txt) and --draw outputs to this directory");
    getopt_add_string(getopt, 's', "scenes", "", "Comma-separated name filters (e.g. 'many,4k,Circle')");
    getopt_add_string(getopt, 'f', "family", "tag36h11", "Tag family of your own images");
    getopt_add_int(getopt, 't', "threads", "1", "Use this many CPU threads");
    getopt_add_double(getopt, 'x', "decimate", "2.0", "Decimate input image by this factor");
    getopt_add_double(getopt, 'b', "blur", "0.0", "Apply low-pass blur to input; negative sharpens");
    getopt_add_bool(getopt, '0', "refine-edges", 1, "Spend more time trying to align edges of tags");
    getopt_add_int(getopt, 'i', "iters", "3", "Minimum number of timed runs per image");
    getopt_add_double(getopt, 'T', "min-time", "0.5", "Minimum timed duration per image (seconds)");
    getopt_add_int(getopt, 'r', "rounds", "1", "Time all the images this many times, keep the best median");
    getopt_add_bool(getopt, 'v', "verbose", 0, "Print the average time of each detector stage");
    getopt_add_bool(getopt, '\0', "draw", 0, "Also write <image>_detections.ppm/.txt (green: correct, red: false positive, yellow: missed)");
    getopt_add_string(getopt, '\0', "save", "", "Save the results (times, detections) to this file");
    getopt_add_string(getopt, '\0', "compare", "", "Compare with results saved by another build (--save)");
    getopt_add_string(getopt, '\0', "verify", "", "Check the detections against reference results (--save), with their detector settings; exit 1 if they differ");
    getopt_add_double(getopt, '\0', "tolerance", "0.001", "Corner shift (pixels) allowed by --verify");

    if (!getopt_parse(getopt, argc, argv, 1)) {
        printf("Usage: %s [options] [images...]\n", argv[0]);
        printf("Without images, benchmark the built-in synthetic scenes.\n");
        getopt_do_usage(getopt);
        goto cleanup;
    }
    if (getopt_get_bool(getopt, "help")) {
        printf("Usage: %s [options] [images...]\n", argv[0]);
        printf("Without images, benchmark the built-in synthetic scenes.\n");
        getopt_do_usage(getopt);
        rc = 0;
        goto cleanup;
    }

    if (getopt_get_bool(getopt, "list")) {
        printf("%-22s %-17s %10s %5s %6s %6s %5s\n", "scene", "family", "size", "tags", "noise", "blur", "bg");
        static const char *bgname[] = { "uniform", "gradient", "clutter", "squares" };
        for (int i = 0; i < NSCENES; i++) {
            const scene_t *sc = &scenes[i];
            char size[32];
            snprintf(size, sizeof(size), "%dx%d", sc->width, sc->height);
            printf("%-22s %-17s %10s %5d %6d %6d %s\n", sc->name, sc->family, size, sc->ntags, sc->noise,
                   sc->blur, bgname[sc->background]);
        }
        rc = 0;
        goto cleanup;
    }

    const char *filter = getopt_get_string(getopt, "scenes");
    const zarray_t *inputs = getopt_get_extra_args(getopt);
    int user_family = family_index(getopt_get_string(getopt, "family"));
    if (user_family < 0) {
        fprintf(stderr, "unknown tag family %s\n", getopt_get_string(getopt, "family"));
        goto cleanup;
    }

    res.nthreads = getopt_get_int(getopt, "threads");
    res.refine_edges = getopt_get_bool(getopt, "refine-edges");
    res.decimate = getopt_get_double(getopt, "decimate");
    res.blur = getopt_get_double(getopt, "blur");
    int min_iters = getopt_get_int(getopt, "iters");
    double min_time = getopt_get_double(getopt, "min-time");
    int rounds = getopt_get_int(getopt, "rounds");
    if (res.nthreads < 1 || res.decimate <= 0 || min_iters < 1 || min_time < 0 || rounds < 1) {
        fprintf(stderr, "invalid numeric option: require threads >= 1, decimate > 0, iters >= 1, "
                        "min-time >= 0, rounds >= 1\n");
        goto cleanup;
    }

    // read the results to compare with first, before writing anything
    const char *compare_path = getopt_get_string(getopt, "compare");
    const char *verify_path = getopt_get_string(getopt, "verify");
    double tolerance = getopt_get_double(getopt, "tolerance");
    if (compare_path[0] && verify_path[0]) {
        fprintf(stderr, "--compare and --verify cannot be used together\n");
        goto cleanup;
    }
    if (tolerance < 0) {
        fprintf(stderr, "invalid --tolerance: must be >= 0\n");
        goto cleanup;
    }
    if (compare_path[0] && results_load(&before, compare_path))
        goto cleanup;
    if (verify_path[0]) {
        if (results_load(&before, verify_path))
            goto cleanup;
        // detect with the settings of the reference, once per image (no timing)
        res.nthreads = before.nthreads;
        res.decimate = before.decimate;
        res.blur = before.blur;
        res.refine_edges = before.refine_edges;
        min_iters = 1;
        min_time = 0;
        rounds = 1;
    }

    const int use_scenes = zarray_size(inputs) == 0;
    const int draw = getopt_get_bool(getopt, "draw");
    char outdir[512];
    snprintf(outdir, sizeof(outdir), "%s", getopt_get_string(getopt, "out"));
    const int write_scenes = use_scenes && outdir[0] != 0;
    if (outdir[0] && (use_scenes || draw)) {
        make_dir(outdir);
    } else if (draw && !make_temp_dir(outdir, sizeof(outdir))) {
        fprintf(stderr, "cannot create a temporary directory\n");
        goto cleanup;
    }

    // --check: render the scenes and compare them to their hash
    if (getopt_get_bool(getopt, "check")) {
        int bad = 0;
        for (int i = 0; i < NSCENES; i++) {
            if (!scene_selected(scenes[i].name, filter))
                continue;
            static gt_tag_t gt[MAX_GT];
            int ngt;
            apriltag_family_t *tf = get_family(tfs, family_index(scenes[i].family));
            image_u8_t *im = render_scene(&scenes[i], tf, gt, &ngt);
            uint64_t hsh = image_hash(im);
            int ok = hsh == scenes[i].hash;
            bad += !ok;
            printf("%-22s %3d tags  hash 0x%016llxULL  %s\n", scenes[i].name, ngt,
                   (unsigned long long) hsh, ok ? "ok" : "MISMATCH");
            if (write_scenes && write_scene(outdir, scenes[i].name, im, gt, ngt)) {
                image_u8_destroy(im);
                goto cleanup;
            }
            image_u8_destroy(im);
        }
        if (bad)
            printf("%d scene(s) differ from the reference: the generator is not reproducible on this platform\n", bad);
        if (write_scenes)
            printf("scenes written to %s\n", outdir);
        rc = bad ? 1 : 0;
        goto cleanup;
    }

    int verbose = getopt_get_bool(getopt, "verbose");
    const char *save_path = getopt_get_string(getopt, "save");

    // load or render all the images first
    int nimages = use_scenes ? NSCENES : zarray_size(inputs);
    items = calloc((size_t) nimages + 1, sizeof(bench_item_t));
    int bad_hash = 0;
    for (int i = 0; i < nimages; i++) {
        bench_item_t *it = &items[nitems];
        it->ngt = -1; // no ground truth
        it->hash_ok = 1;
        it->fam = user_family;
        if (!use_scenes) {
            zarray_get(inputs, i, &it->name);
            it->im = load_image(it->name);
            if (!it->im) {
                fprintf(stderr, "cannot load %s\n", it->name);
                continue;
            }
        } else {
            if (!scene_selected(scenes[i].name, filter))
                continue;
            it->name = scenes[i].name;
            it->fam = family_index(scenes[i].family);
            it->gt = malloc(sizeof(gt_tag_t) * MAX_GT);
            it->im = render_scene(&scenes[i], get_family(tfs, it->fam), it->gt, &it->ngt);
            it->hash_ok = image_hash(it->im) == scenes[i].hash;
            bad_hash += !it->hash_ok;
            if (write_scenes && write_scene(outdir, it->name, it->im, it->gt, it->ngt)) {
                image_u8_destroy(it->im);
                free(it->gt);
                it->im = NULL;
                it->gt = NULL;
                goto cleanup;
            }
        }
        if (!tds[it->fam]) {
            apriltag_detector_t *td = tds[it->fam] = apriltag_detector_create();
            apriltag_detector_add_family(td, get_family(tfs, it->fam));
            td->nthreads = res.nthreads;
            td->quad_decimate = (float) res.decimate;
            td->quad_sigma = (float) res.blur;
            td->refine_edges = res.refine_edges;
        }
        nitems++;
    }

    // time them, round after round; keep the best median of each image
    for (int round = 0; round < rounds; round++) {
        if (rounds > 1)
            fprintf(stderr, "round %d/%d\r", round + 1, rounds);
        for (int i = 0; i < nitems; i++) {
            bench_item_t *it = &items[i];
            apriltag_detector_t *td = tds[it->fam];
            double med, mn;
            int iters;
            timing_t st;
            if (it->dets)
                apriltag_detections_destroy(it->dets);
            it->dets = time_detector(td, it->im, min_iters, min_time, &med, &mn, &iters, &st);
            it->nquads = td->nquads;
            if (round == 0 || med < it->median_ms) {
                it->median_ms = med;
                it->iters = iters;
                it->st = st;
            }
            if (round == 0 || mn < it->min_ms)
                it->min_ms = mn;
        }
    }
    if (rounds > 1)
        fprintf(stderr, "%20s\r", "");

    printf("apriltag_bench: %d thread(s), decimate %.1f, blur %.1f, refine-edges %d%s\n",
           res.nthreads, res.decimate, res.blur, res.refine_edges,
           rounds > 1 ? ", best median of the rounds" : "");
    printf("%-26s %10s %10s %9s %6s %9s %4s %7s %7s  %s\n",
           "image", "size", "median_ms", "min_ms", "iters", "found", "fp", "err_px", "quads", "family");
    res.r = calloc((size_t) nitems + 1, sizeof(result_t));
    double total = 0;
    for (int i = 0; i < nitems; i++) {
        bench_item_t *it = &items[i];
        result_t *r = &res.r[res.n++];
        snprintf(r->name, sizeof(r->name), "%s", it->name);
        snprintf(r->family, sizeof(r->family), "%s", families[it->fam].name);
        r->hash_ok = it->hash_ok;
        r->median_ms = it->median_ms;
        r->min_ms = it->min_ms;
        r->ngt = it->ngt;
        r->ndets = zarray_size(it->dets);
        r->dets = calloc((size_t) r->ndets + 1, sizeof(det_t));
        for (int d = 0; d < r->ndets; d++) {
            apriltag_detection_t *det;
            zarray_get(it->dets, d, &det);
            r->dets[d].id = det->id;
            r->dets[d].hamming = det->hamming;
            for (int c = 0; c < 4; c++) {
                r->dets[d].p[c][0] = round6(det->p[c][0]);
                r->dets[d].p[c][1] = round6(det->p[c][1]);
            }
        }
        total += it->median_ms;

        char size[32], found[32] = "-", fp[16] = "-", err[16] = "-";
        snprintf(size, sizeof(size), "%dx%d", it->im->width, it->im->height);
        if (it->ngt >= 0) {
            quality_t q = evaluate(it->dets, it->gt, it->ngt, NULL);
            r->found = q.found;
            r->fp = q.fp;
            snprintf(found, sizeof(found), "%d/%d", q.found, it->ngt);
            snprintf(fp, sizeof(fp), "%d", q.fp);
            if (q.nerr)
                snprintf(err, sizeof(err), "%.3f", sqrt(q.err2 / q.nerr));
        } else {
            r->found = r->ndets;
            snprintf(found, sizeof(found), "%d", r->ndets);
        }
        printf("%-25s%c %10s %10.3f %9.3f %6d %9s %4s %7s %7u  %s\n", it->name, it->hash_ok ? ' ' : '!',
               size, it->median_ms, it->min_ms, it->iters, found, fp, err, it->nquads, r->family);
        if (verbose)
            for (int s = 0; s < it->st.nstages; s++)
                printf("    %-30s %10.3f ms\n", it->st.stage_name[s], it->st.stage_ms[s] / it->st.nstage_samples);

        if (draw && write_detections(outdir, it->name, it->im, it->dets, it->gt, it->ngt))
            goto cleanup;
    }
    printf("total (sum of medians): %.3f ms over %d image(s)\n", total, res.n);
    if (bad_hash)
        printf("WARNING: %d scene(s) marked '!' differ from the reference images: "
               "timings are not comparable with other platforms\n", bad_hash);
    if (write_scenes && res.n)
        printf("scenes written to %s (.pgm + .txt ground truth)\n", outdir);
    if (draw && res.n)
        printf("detections drawn in %s (<image>_detections.ppm: green correct, red false positive, "
               "yellow missed, blue without ground truth; list in <image>_detections.txt)\n", outdir);
    if (save_path[0]) {
        if (results_save(&res, save_path))
            goto cleanup;
        printf("results saved to %s\n", save_path);
    }
    if (compare_path[0])
        print_comparison(&before, &res, compare_path);
    rc = 0;
    if (verify_path[0] && verify_results(&before, &res, verify_path, tolerance))
        rc = 1;

cleanup:
    for (int i = 0; i < nitems; i++) {
        if (items[i].dets)
            apriltag_detections_destroy(items[i].dets);
        if (items[i].im)
            image_u8_destroy(items[i].im);
        free(items[i].gt);
    }
    free(items);
    results_free(&before);
    results_free(&res);
    for (int f = 0; f < NFAMILIES; f++) {
        if (tds[f])
            apriltag_detector_destroy(tds[f]);
        if (tfs[f])
            families[f].destroy(tfs[f]);
    }
    getopt_destroy(getopt);
    return rc;
}
