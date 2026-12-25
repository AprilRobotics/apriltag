// The detector must not modify the image passed by the caller, whatever the
// quad_decimate and quad_sigma settings are.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <apriltag.h>
#include <tag36h11.h>
#include <common/pjpeg.h>

static bool
same_pixels(const image_u8_t *a, const image_u8_t *b)
{
    for (int y = 0; y < a->height; y++) {
        if (memcmp(&a->buf[y*a->stride], &b->buf[y*b->stride], a->width) != 0) {
            return false;
        }
    }

    return true;
}

int
main(int argc, char *argv[])
{
    if (argc != 2) {
        return EXIT_FAILURE;
    }

    pjpeg_t *pjpeg = pjpeg_create_from_file(argv[1], 0, NULL);
    if (pjpeg == NULL) {
        return EXIT_FAILURE;
    }
    image_u8_t *im_true = pjpeg_to_u8_baseline(pjpeg);

    apriltag_detector_t *td = apriltag_detector_create();
    apriltag_family_t *tf = tag36h11_create();
    apriltag_detector_add_family(td, tf);

    const float decimates[] = {1, 1.5, 2};
    const float sigmas[] = {0, 0.8, -0.8};

    bool ok = true;

    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) {
            td->quad_decimate = decimates[i];
            td->quad_sigma = sigmas[j];

            image_u8_t *im = image_u8_copy(im_true);
            zarray_t *detections = apriltag_detector_detect(td, im);
            const bool same = same_pixels(im, im_true);

            printf("quad_decimate %.1f, quad_sigma %4.1f: %i detections, image %s\n",
                   td->quad_decimate, td->quad_sigma, zarray_size(detections),
                   same ? "unchanged" : "MODIFIED");

            ok &= same && zarray_size(detections) > 0;

            apriltag_detections_destroy(detections);
            image_u8_destroy(im);
        }
    }

    apriltag_detector_destroy(td);
    tag36h11_destroy(tf);
    image_u8_destroy(im_true);
    pjpeg_destroy(pjpeg);

    return ok ? EXIT_SUCCESS : EXIT_FAILURE;
}
