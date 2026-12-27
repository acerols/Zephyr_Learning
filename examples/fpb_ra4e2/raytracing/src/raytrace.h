/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RAYTRACE_H
#define RAYTRACE_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    float x, y, z;
} vec3;

typedef struct {
    vec3 origin, direction;
} ray;

typedef struct {
    vec3 center;
    float radius;
    vec3 color;
    float reflectivity;
} sphere;

typedef struct {
    float t;
    vec3 point, normal, color;
    float reflectivity;
} hit;

vec3 vec_add(vec3 a, vec3 b);
vec3 vec_sub(vec3 a, vec3 b);
vec3 vec_scale(vec3 a, float s);
float vec_dot(vec3 a, vec3 b);
vec3 vec_normalize(vec3 a);
vec3 vec_reflect(vec3 incoming, vec3 normal);
bool hit_sphere(ray r, sphere s, float t_min, float t_max, hit *out);
bool hit_ground(ray r, float t_min, float t_max, hit *out);
uint16_t rgb565(vec3 linear_color);
uint16_t render_pixel(unsigned int x, unsigned int y,
                      unsigned int width, unsigned int height);

#endif
