/* SPDX-License-Identifier: Apache-2.0 */
#include "raytrace.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>

static bool near(float a, float b)
{
    return fabsf(a - b) < 0.0001f;
}

int main(int argc, char **argv)
{
    const sphere s = {{0, 0, 5}, 1, {1, 0, 0}, 0};
    hit h;
    assert(hit_sphere((ray){{0, 0, 0}, {0, 0, 1}}, s, 0.001f, 100, &h));
    assert(near(h.t, 4) && near(h.point.z, 4) && near(h.normal.z, -1));
    assert(!hit_sphere((ray){{0, 0, 0}, {0, 1, 0}}, s, 0.001f, 100, &h));
    assert(hit_sphere((ray){{0, 0, 5}, {0, 0, 1}}, s, 0.001f, 100, &h));
    assert(near(h.t, 1));
    assert(!hit_sphere((ray){{0, 0, 0}, {0, 0, 1}}, s, 0.001f, 3, &h));
    assert(hit_sphere((ray){{1, 0, 0}, {0, 0, 1}}, s, 0.001f, 100, &h));
    assert(near(h.t, 5));
    assert(!hit_sphere((ray){{0, 0, 0}, {0, 0, 0}}, s, 0.001f, 100, &h));
    assert(hit_ground((ray){{0, 1, 0}, {0, -1, 0}}, 0.001f, 100, &h));
    assert(near(h.t, 2) && near(h.normal.y, 1));
    assert(!hit_ground((ray){{0, 1, 0}, {1, 0, 0}}, 0.001f, 100, &h));
    vec3 reflected = vec_reflect((vec3){1, -1, 0}, (vec3){0, 1, 0});
    assert(near(reflected.x, 1) && near(reflected.y, 1));
    assert(rgb565((vec3){1, 0, 0}) == 0xf800);
    assert(rgb565((vec3){0, 1, 0}) == 0x07e0);
    assert(rgb565((vec3){0, 0, 1}) == 0x001f);
    assert(rgb565((vec3){-1, 2, 0}) == 0x07e0);

    FILE *ppm = argc > 1 ? fopen(argv[1], "wb") : NULL;
    if (argc > 1 && ppm == NULL) {
        return 1;
    }
    if (ppm) {
        fprintf(ppm, "P6\n240 320\n255\n");
    }
    uint32_t checksum = 2166136261U;
    unsigned int diverse = 0;
    uint16_t previous = 0;
    for (unsigned int y = 0; y < 320; ++y) {
        for (unsigned int x = 0; x < 240; ++x) {
            uint16_t pixel = render_pixel(x, y, 240, 320);
            checksum = (checksum ^ (pixel >> 8)) * 16777619U;
            checksum = (checksum ^ (pixel & 255U)) * 16777619U;
            diverse += pixel != previous;
            previous = pixel;
            if (ppm) {
                fputc(((pixel >> 11) & 31U) * 255U / 31U, ppm);
                fputc(((pixel >> 5) & 63U) * 255U / 63U, ppm);
                fputc((pixel & 31U) * 255U / 31U, ppm);
            }
        }
    }
#ifndef RAYTRACE_PREVIEW_ONLY
    /* Staged lessons may intentionally render a nearly uniform image. */
    assert(diverse > 1000);
#endif
    if (ppm && fclose(ppm) != 0) {
        return 1;
    }
    printf("Host tests PASS; pixels=76800 changes=%u fnv=%08x\n", diverse, checksum);
    return 0;
}
