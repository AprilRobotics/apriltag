#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "apriltag.h"
#include "tagCircle49h12.h"

static image_u8_t *render_code(apriltag_family_t *family, uint64_t code, int rotation)
{
    apriltag_family_t source = *family;
    source.ncodes = 1;
    source.codes = &code;
    image_u8_t *pattern = apriltag_to_image(&source, 0);
    const int scale = 16;
    const int margin = 2 * scale;
    image_u8_t *image = image_u8_create(pattern->width * scale + 2 * margin,
                                      pattern->height * scale + 2 * margin);
    memset(image->buf, 255, image->stride * image->height);

    for (int row = 0; row < pattern->height * scale; row++) {
        for (int column = 0; column < pattern->width * scale; column++) {
            int source_row = row / scale;
            int source_column = column / scale;
            for (int turn = 0; turn < rotation; turn++) {
                int previous_row = source_row;
                source_row = source_column;
                source_column = pattern->width - 1 - previous_row;
            }
            image->buf[(row + margin) * image->stride + column + margin] =
                pattern->buf[source_row * pattern->stride + source_column];
        }
    }

    image_u8_destroy(pattern);
    return image;
}

int main(void)
{
    const struct {
        int id;
        uint64_t code;
    } cases[] = {
        {0, 0x0000c6c921d8614aUL},
        {65534, 0x0001e520c2997b43UL},
        {65535, 0x0000a786f286ba05UL},
        {65536, 0x00005a55565c9af4UL},
        {65697, 0x000092506b5ec3aaUL},
    };
    apriltag_family_t *family = tagCircle49h12_create();
    apriltag_detector_t *detector = apriltag_detector_create();
    detector->quad_decimate = 1;
    apriltag_detector_add_family_bits(detector, family, 3);
    int status = EXIT_SUCCESS;

    for (size_t index = 0; index < sizeof(cases) / sizeof(cases[0]); index++) {
        for (int rotation = 0; rotation < 4; rotation++) {
            for (int errors = 0; errors <= 3; errors++) {
                uint64_t code = cases[index].code ^ ((UINT64_C(1) << errors) - 1);
                image_u8_t *image = render_code(family, code, rotation);
                zarray_t *detections = apriltag_detector_detect(detector, image);
                int matches = 0;
                if (zarray_size(detections) == 1) {
                    apriltag_detection_t *detection;
                    zarray_get(detections, 0, &detection);
                    matches = detection->id == cases[index].id && detection->hamming == errors;
                }
                if (!matches) {
                    fprintf(stderr, "Failed to detect Circle49h12 ID %d, rotation %d, errors %d\n",
                            cases[index].id, rotation, errors);
                    status = EXIT_FAILURE;
                }
                apriltag_detections_destroy(detections);
                image_u8_destroy(image);
                if (status != EXIT_SUCCESS)
                    goto cleanup;
            }
        }
    }

cleanup:
    apriltag_detector_destroy(detector);
    tagCircle49h12_destroy(family);
    return status;
}
