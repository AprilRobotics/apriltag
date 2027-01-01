/* Copyright (C) 2013-2016, The Regents of The University of Michigan.
All rights reserved.
This software was developed in the APRIL Robotics Lab under the
direction of Edwin Olson, ebolson@umich.edu. This software may be
available under alternative licensing terms; contact the address above.
Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:
1. Redistributions of source code must retain the above copyright notice, this
   list of conditions and the following disclaimer.
2. Redistributions in binary form must reproduce the above copyright notice,
   this list of conditions and the following disclaimer in the documentation
   and/or other materials provided with the distribution.
THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE LIABLE FOR
ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
(INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND
ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
The views and conclusions contained in the software and documentation are those
of the authors and should not be interpreted as representing official policies,
either expressed or implied, of the Regents of The University of Michigan.
*/

// An alternative to apriltag_quad_thresh() which finds quads from image
// gradients. A threshold has to decide which pixels are black, and a shadow
// falling across the border of a tag can change that answer. The edge of the
// tag is in the same place either way.
//
// At full, half, and quarter resolution:
//   1. find edge pixels: local maxima of the gradient magnitude,
//   2. cluster neighboring edge pixels for as long as they fit a line,
//   3. connect lines that could be consecutive sides of a quad, and
//   4. output the closed loops of four.

#include <math.h>
#include <string.h>
#include <stdint.h>

#include "apriltag.h"
#include "common/image_u8.h"
#include "common/math_util.h"
#include "common/pthreads_cross.h"
#include "common/timeprofile.h"
#include "common/workerpool.h"
#include "common/zarray.h"

#define NSCALES 3

// how many candidates to consider for the next side of a quad.
#define MAX_CORNERS 8

// lines are indexed by their starting point, in cells of this many pixels.
#define CELL_SIZE 12

// How far apart the ends of two sides can be from the corner where they
// meet, as a fraction of their length. Corners are rounded by blur, and
// sides can be partly hidden.
#define MAX_CORNER_GAP 1.5f

struct edge_cluster
{
    int parent; // as in unionfind: the representative is its own parent
    int n;

    // sum of the gradients
    float gx, gy;

    // moments of the points, weighted by gradient magnitude
    double W, Mx, My, Mxx, Mxy, Myy;
};

// Directed so that the dark side is on the right (with y down): the sides of
// a black quad are in clockwise order, those of a white quad are not.
struct edge_line
{
    float x0, y0, x1, y1;
    float dx, dy; // unit vector
    float length;

    int next; // next line in the same cell, or -1
};

struct edge_corner
{
    int line; // the line which starts at this corner
    float x, y;
    float gap;
};

struct line_index
{
    zarray_t *lines;
    int w, h;
    int *cells; // first line in each cell, or -1
};

struct gradient_task
{
    apriltag_detector_t *td;
    image_u8_t *im;
    int scale;
    int tag_width;
    bool normal_border;
    bool reversed_border;

    zarray_t *quads;
};

static inline bool similar_direction(float ax, float ay, float bx, float by, float min_cos)
{
    float dot = ax*bx + ay*by;
    return dot > 0 && dot*dot >= min_cos*min_cos*(ax*ax + ay*ay)*(bx*bx + by*by);
}

// Computes the variance of a cluster along and across the best fit line.
static void cluster_variance(const struct edge_cluster *c, double *along, double *across, double *theta)
{
    double Ex = c->Mx / c->W, Ey = c->My / c->W;
    double Cxx = c->Mxx / c->W - Ex*Ex;
    double Cxy = c->Mxy / c->W - Ex*Ey;
    double Cyy = c->Myy / c->W - Ey*Ey;

    double d = sqrt((Cxx - Cyy)*(Cxx - Cyy) + 4*Cxy*Cxy);
    *along = .5*(Cxx + Cyy + d);
    *across = .5*(Cxx + Cyy - d);

    if (theta)
        *theta = .5*atan2(2*Cxy, Cxx - Cyy);
}

static int cluster_representative(struct edge_cluster *clusters, int id)
{
    while (clusters[id].parent != id) {
        clusters[id].parent = clusters[clusters[id].parent].parent;
        id = clusters[id].parent;
    }
    return id;
}

// Merges two clusters if the result would still be a line.
static void cluster_merge(struct edge_cluster *clusters, int aid, int bid)
{
    aid = cluster_representative(clusters, aid);
    bid = cluster_representative(clusters, bid);
    if (aid == bid)
        return;

    struct edge_cluster *a = &clusters[aid], *b = &clusters[bid];
    if (!similar_direction(a->gx, a->gy, b->gx, b->gy, 0.9f))
        return;

    struct edge_cluster m = {
        .parent = aid, .n = a->n + b->n,
        .gx = a->gx + b->gx, .gy = a->gy + b->gy,
        .W = a->W + b->W, .Mx = a->Mx + b->Mx, .My = a->My + b->My,
        .Mxx = a->Mxx + b->Mxx, .Mxy = a->Mxy + b->Mxy, .Myy = a->Myy + b->Myy
    };

    // small clusters are noisier, so allow them a bit more.
    double along, across;
    cluster_variance(&m, &along, &across, NULL);
    if (across > 0.25 + 1.5 / ((double) m.n*m.n))
        return;

    *a = m;
    b->parent = aid;
}

// Blurs an image with a 5x5 Gaussian kernel. Unlike image_u8_gaussian_blur,
// this doesn't round the result: in a shadow, an edge can be as weak as one
// gray level per pixel.
static float *blur(const image_u8_t *im, float sigma)
{
    int w = im->width, h = im->height;
    float k1 = expf(-.5f / (sigma*sigma)), k2 = expf(-2 / (sigma*sigma));
    float k0 = 1 / (1 + 2*k1 + 2*k2);
    k1 *= k0;
    k2 *= k0;

    float *tmp = malloc(sizeof(float)*w*h);
    float *out = malloc(sizeof(float)*w*h);

    for (int y = 0; y < h; y++) {
        const uint8_t *p = &im->buf[y*im->stride];
        for (int x = 0; x < w; x++)
            tmp[y*w + x] = k0*p[x] + k1*(p[imax(x-1, 0)] + p[imin(x+1, w-1)]) +
                k2*(p[imax(x-2, 0)] + p[imin(x+2, w-1)]);
    }

    for (int y = 0; y < h; y++) {
        const float *a = &tmp[imax(y-2, 0)*w], *b = &tmp[imax(y-1, 0)*w], *c = &tmp[y*w];
        const float *d = &tmp[imin(y+1, h-1)*w], *e = &tmp[imin(y+2, h-1)*w];
        for (int x = 0; x < w; x++)
            out[y*w + x] = k0*c[x] + k1*(b[x] + d[x]) + k2*(a[x] + e[x]);
    }

    free(tmp);
    return out;
}

// Finds edge pixels and clusters them into lines.
static struct edge_cluster *cluster_edges(const image_u8_t *im, float sigma, int *nclusters)
{
    int w = im->width, h = im->height;
    float *blurred = blur(im, sigma);
    float *gx = calloc(w*h, sizeof(float));
    float *gy = calloc(w*h, sizeof(float));
    float *mag = calloc(w*h, sizeof(float));

    for (int y = 1; y < h - 1; y++) {
        for (int i = y*w + 1; i < y*w + w - 1; i++) {
            gx[i] = .5f*(blurred[i+1] - blurred[i-1]);
            gy[i] = .5f*(blurred[i+w] - blurred[i-w]);
            mag[i] = sqrtf(gx[i]*gx[i] + gy[i]*gy[i]);
        }
    }
    free(blurred);

    // Most pixels aren't on an edge, so the median tells us how strong the
    // noise and texture are. (Sampling some of the pixels is good enough.)
    int hist[256] = { 0 }, nhist = 0;
    for (int i = 0; i < w*h; i += 13, nhist++)
        hist[(int) fminf(255, 8*mag[i])]++;
    int median = 0;
    for (int below = hist[0]; below < nhist / 2; below += hist[median])
        median++;
    float min_mag = fmaxf(0.6f, median / 8.0f); // XXX tunable

    int alloc = 4096, n = 0;
    struct edge_cluster *clusters = malloc(sizeof(struct edge_cluster)*alloc);

    // the cluster that each pixel belongs to, or -1 if it isn't on an edge.
    int *cluster_ids = malloc(sizeof(int)*w*h);
    memset(cluster_ids, -1, sizeof(int)*w*h);

    for (int y = 2; y < h - 2; y++) {
        for (int x = 2; x < w - 2; x++) {
            int i = y*w + x;
            if (mag[i] < min_mag)
                continue;

            // is this a maximum in the direction of the gradient?
            // (interpolate between the two nearest of the 8 neighbors.)
            bool horizontal = fabsf(gx[i]) > fabsf(gy[i]);
            float slope = horizontal ? gy[i] / gx[i] : gx[i] / gy[i];
            int side = horizontal ? 1 : w;
            int diagonal = side + (slope > 0 ? 1 : -1)*(horizontal ? w : 1);
            float a = fabsf(slope);
            if (mag[i] < (1-a)*mag[i+side] + a*mag[i+diagonal] ||
                mag[i] <= (1-a)*mag[i-side] + a*mag[i-diagonal])
                continue;

            if (n == alloc) {
                alloc *= 2;
                clusters = realloc(clusters, sizeof(struct edge_cluster)*alloc);
            }

            double W = mag[i], fx = x + .5, fy = y + .5;
            clusters[n] = (struct edge_cluster) {
                .parent = n, .n = 1, .gx = gx[i], .gy = gy[i],
                .W = W, .Mx = W*fx, .My = W*fy,
                .Mxx = W*fx*fx, .Mxy = W*fx*fy, .Myy = W*fy*fy
            };
            cluster_ids[i] = n;

            const int neighbors[4] = { i - 1, i - w, i - w - 1, i - w + 1 };
            for (int k = 0; k < 4; k++) {
                int j = neighbors[k];
                if (cluster_ids[j] >= 0 && similar_direction(gx[i], gy[i], gx[j], gy[j], 0.866f))
                    cluster_merge(clusters, n, cluster_ids[j]);
            }
            n++;
        }
    }

    free(gx);
    free(gy);
    free(mag);
    free(cluster_ids);

    *nclusters = n;
    return clusters;
}

static zarray_t *fit_edge_lines(const image_u8_t *im, float sigma)
{
    int nclusters;
    struct edge_cluster *clusters = cluster_edges(im, sigma, &nclusters);
    zarray_t *lines = zarray_create(sizeof(struct edge_line));

    for (int i = 0; i < nclusters; i++) {
        struct edge_cluster *c = &clusters[i];
        if (c->parent != i || c->n < 4)
            continue;

        // long lines may bend a little, due to lens distortion.
        double along, across, theta;
        cluster_variance(c, &along, &across, &theta);
        if (across > 0.35 + 0.0012*along)
            continue;

        // points spread evenly along a line have a variance of length^2 / 12.
        struct edge_line line = { .dx = cos(theta), .dy = sin(theta), .length = sqrt(12*along) };
        if (line.length < 4)
            continue;

        // dark side on the right
        if (c->gx*line.dy - c->gy*line.dx < 0) {
            line.dx = -line.dx;
            line.dy = -line.dy;
        }

        double Ex = c->Mx / c->W, Ey = c->My / c->W;
        line.x0 = Ex - .5f*line.length*line.dx;
        line.y0 = Ey - .5f*line.length*line.dy;
        line.x1 = Ex + .5f*line.length*line.dx;
        line.y1 = Ey + .5f*line.length*line.dy;
        zarray_add(lines, &line);
    }

    free(clusters);
    return lines;
}

static void line_index_init(struct line_index *index, zarray_t *lines, int w, int h)
{
    index->lines = lines;
    index->w = w / CELL_SIZE + 1;
    index->h = h / CELL_SIZE + 1;
    index->cells = malloc(sizeof(int)*index->w*index->h);
    memset(index->cells, -1, sizeof(int)*index->w*index->h);

    for (int i = 0; i < zarray_size(lines); i++) {
        struct edge_line *line;
        zarray_get_volatile(lines, i, &line);
        int cx = iclamp(line->x0 / CELL_SIZE, 0, index->w - 1);
        int cy = iclamp(line->y0 / CELL_SIZE, 0, index->h - 1);
        line->next = index->cells[cy*index->w + cx];
        index->cells[cy*index->w + cx] = i;
    }
}

// Finds lines that could be the next side after line a, and where the corner
// would be. Returns the number of corners, closest first.
static int find_corners(struct line_index *index, int aid, bool reversed_border, struct edge_corner *corners)
{
    struct edge_line *a;
    zarray_get_volatile(index->lines, aid, &a);

    float sign = reversed_border ? -1 : 1;
    float range = fminf(80, 7 + 2*MAX_CORNER_GAP*a->length);
    int cx0 = iclamp((a->x1 - range) / CELL_SIZE, 0, index->w - 1);
    int cx1 = iclamp((a->x1 + range) / CELL_SIZE, 0, index->w - 1);
    int cy0 = iclamp((a->y1 - range) / CELL_SIZE, 0, index->h - 1);
    int cy1 = iclamp((a->y1 + range) / CELL_SIZE, 0, index->h - 1);

    int ncorners = 0;
    for (int cy = cy0; cy <= cy1; cy++) {
        for (int cx = cx0; cx <= cx1; cx++) {
            struct edge_line *b;
            for (int bid = index->cells[cy*index->w + cx]; bid >= 0; bid = b->next) {
                zarray_get_volatile(index->lines, bid, &b);

                // sine of the angle between the sides
                float turn = sign*(a->dx*b->dy - a->dy*b->dx);
                if (turn < 0.26f)
                    continue;

                if (b->length < .08f*a->length || b->length > 12*a->length)
                    continue;

                // distance from the end of a to the corner, and from the corner
                // to the start of b. Negative if the lines cross.
                float ex = b->x0 - a->x1, ey = b->y0 - a->y1;
                float agap = sign*(ex*b->dy - ey*b->dx) / turn;
                float bgap = sign*(ey*a->dx - ex*a->dy) / turn;
                if (agap > fmaxf(3, MAX_CORNER_GAP*a->length) || agap < -2.5f - .06f*a->length ||
                    bgap > fmaxf(3, MAX_CORNER_GAP*b->length) || bgap < -2.5f - .06f*b->length)
                    continue;

                struct edge_corner corner = {
                    .line = bid, .x = a->x1 + agap*a->dx, .y = a->y1 + agap*a->dy,
                    .gap = fabsf(agap) + fabsf(bgap)
                };

                // insertion sort; the last one falls off when we're full.
                int pos = ncorners;
                while (pos > 0 && corners[pos-1].gap > corner.gap)
                    pos--;
                if (pos == MAX_CORNERS)
                    continue;
                if (ncorners < MAX_CORNERS)
                    ncorners++;
                memmove(&corners[pos+1], &corners[pos], sizeof(struct edge_corner)*(ncorners - 1 - pos));
                corners[pos] = corner;
            }
        }
    }

    return ncorners;
}

// Given four corners, output a quad if enough of its outline is an edge.
static void add_quad(struct gradient_task *task, zarray_t *lines, struct edge_corner *corners[4], bool reversed_border)
{
    float perimeter = 0, covered = 0, area = 0;
    for (int i = 0; i < 4; i++) {
        struct edge_corner *a = corners[i], *b = corners[(i+1) & 3];
        struct edge_line *line;
        zarray_get_volatile(lines, a->line, &line);

        float length = hypotf(b->x - a->x, b->y - a->y);
        if (line->length < 0.3f*length)
            return;
        perimeter += length;
        covered += fminf(line->length, length);
        area += .5f*(a->x*b->y - a->y*b->x);
    }

    if (covered < 0.6f*perimeter)
        return;

    // reject quads that are too small (or wound the wrong way).
    if ((reversed_border ? -area : area) < 0.95f*task->tag_width*task->tag_width)
        return;

    struct quad quad;
    memset(&quad, 0, sizeof(struct quad));
    quad.reversed_border = reversed_border;
    for (int i = 0; i < 4; i++) {
        int j = reversed_border ? 3 - i : i;
        quad.p[j][0] = corners[i]->x * task->scale;
        quad.p[j][1] = corners[i]->y * task->scale;
    }

    pthread_mutex_lock(&task->td->mutex);
    zarray_add(task->quads, &quad);
    pthread_mutex_unlock(&task->td->mutex);
}

static void find_quads(struct gradient_task *task, struct line_index *index, bool reversed_border)
{
    int n = zarray_size(index->lines);
    struct edge_corner (*corners)[MAX_CORNERS] = malloc(sizeof(*corners)*(n + 1));
    int *ncorners = malloc(sizeof(int)*(n + 1));

    for (int i = 0; i < n; i++)
        ncorners[i] = find_corners(index, i, reversed_border, corners[i]);

    // each loop is found four times; keep the one starting at the lowest index.
    for (int a = 0; a < n; a++) {
        for (int i = 0; i < ncorners[a]; i++) {
            int b = corners[a][i].line;
            if (b <= a)
                continue;

            for (int j = 0; j < ncorners[b]; j++) {
                int c = corners[b][j].line;
                if (c <= a)
                    continue;

                for (int k = 0; k < ncorners[c]; k++) {
                    int d = corners[c][k].line;
                    if (d <= a || d == b)
                        continue;

                    for (int l = 0; l < ncorners[d]; l++) {
                        if (corners[d][l].line != a)
                            continue;

                        struct edge_corner *loop[4] = {
                            &corners[a][i], &corners[b][j], &corners[c][k], &corners[d][l]
                        };
                        add_quad(task, index->lines, loop, reversed_border);
                    }
                }
            }
        }
    }

    free(corners);
    free(ncorners);
}

static void do_gradient_task(void *p)
{
    struct gradient_task *task = (struct gradient_task*) p;

    // less blur at full resolution, in order to keep small tags.
    zarray_t *lines = fit_edge_lines(task->im, task->scale == 1 ? 0.6f : 0.8f);

    struct line_index index;
    line_index_init(&index, lines, task->im->width, task->im->height);

    if (task->normal_border)
        find_quads(task, &index, false);
    if (task->reversed_border)
        find_quads(task, &index, true);

    free(index.cells);
    zarray_destroy(lines);
}

// average each 2x2 block.
static image_u8_t *half_image(const image_u8_t *im)
{
    image_u8_t *half = image_u8_create(im->width / 2, im->height / 2);

    for (int y = 0; y < half->height; y++) {
        for (int x = 0; x < half->width; x++) {
            const uint8_t *p = &im->buf[2*y*im->stride + 2*x];
            half->buf[y*half->stride + x] = (p[0] + p[1] + p[im->stride] + p[im->stride + 1] + 2) / 4;
        }
    }

    return half;
}

zarray_t *apriltag_quad_gradient(apriltag_detector_t *td, image_u8_t *im)
{
    zarray_t *quads = zarray_create(sizeof(struct quad));

    bool normal_border = false;
    bool reversed_border = false;
    int min_tag_width = 1000000;
    for (int i = 0; i < zarray_size(td->tag_families); i++) {
        apriltag_family_t *family;
        zarray_get(td->tag_families, i, &family);
        min_tag_width = imin(min_tag_width, family->width_at_border);
        normal_border |= !family->reversed_border;
        reversed_border |= family->reversed_border;
    }
    if (td->quad_decimate > 1)
        min_tag_width /= td->quad_decimate;

    struct gradient_task tasks[NSCALES];
    int ntasks = 0;
    for (int scale = 1; ntasks < NSCALES; scale *= 2) {
        if (scale > 1)
            im = half_image(im);

        tasks[ntasks].td = td;
        tasks[ntasks].im = im;
        tasks[ntasks].scale = scale;
        tasks[ntasks].tag_width = imax(3, min_tag_width / scale);
        tasks[ntasks].normal_border = normal_border;
        tasks[ntasks].reversed_border = reversed_border;
        tasks[ntasks].quads = quads;

        workerpool_add_task(td->wp, do_gradient_task, &tasks[ntasks]);
        ntasks++;
    }

    workerpool_run(td->wp);

    // the first image belongs to the caller.
    for (int i = 1; i < ntasks; i++)
        image_u8_destroy(tasks[i].im);

    timeprofile_stamp(td->tp, "gradient quads");

    return quads;
}
