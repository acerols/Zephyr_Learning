/* SPDX-License-Identifier: Apache-2.0 */
#include "raytrace.h"

#include <math.h>
#include <stddef.h>

#define EPSILON 0.001f
#define FAR_LIMIT 100.0f

static const sphere spheres[] = {
    {{-0.85f, -0.20f, 4.0f}, 0.80f, {0.85f, 0.15f, 0.06f}, 0.15f},
    {{ 0.85f, -0.35f, 4.8f}, 0.65f, {0.08f, 0.35f, 0.90f}, 0.55f},
    {{ 0.15f,  0.65f, 6.1f}, 0.75f, {0.10f, 0.80f, 0.25f}, 0.10f},
};

static const vec3 light_position = {-3.0f, 5.0f, 0.0f};

vec3 vec_add(vec3 a, vec3 b)
{
    return (vec3){a.x + b.x, a.y + b.y, a.z + b.z};
}

vec3 vec_sub(vec3 a, vec3 b)
{
    return (vec3){a.x - b.x, a.y - b.y, a.z - b.z};
}

vec3 vec_scale(vec3 a, float s)
{
    return (vec3){a.x * s, a.y * s, a.z * s};
}

float vec_dot(vec3 a, vec3 b)
{
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

vec3 vec_normalize(vec3 a)
{
    float length = sqrtf(vec_dot(a, a));
    return length > 0.0f ? vec_scale(a, 1.0f / length) : (vec3){0};
}

vec3 vec_reflect(vec3 incoming, vec3 normal)
{
    return vec_sub(incoming, vec_scale(normal, 2.0f * vec_dot(incoming, normal)));
}

bool hit_sphere(ray r, sphere s, float t_min, float t_max, hit *out)
{
    vec3 oc = vec_sub(r.origin, s.center);
    float a = vec_dot(r.direction, r.direction);
    float half_b = vec_dot(oc, r.direction);
    float c = vec_dot(oc, oc) - s.radius * s.radius;
    float discriminant = half_b * half_b - a * c;

    if (a <= 0.0f || s.radius <= 0.0f || discriminant < 0.0f) {
        return false;
    }

    /* Try the near root first, then the far root (e.g. camera inside). */
    float root = sqrtf(discriminant);
    float t = (-half_b - root) / a;
    if (t <= t_min || t >= t_max) {
        t = (-half_b + root) / a;
        if (t <= t_min || t >= t_max) {
            return false;
        }
    }

    out->t = t;
    out->point = vec_add(r.origin, vec_scale(r.direction, t));
    out->normal = vec_scale(vec_sub(out->point, s.center), 1.0f / s.radius);
    out->color = s.color;
    out->reflectivity = s.reflectivity;
    return true;
}

bool hit_ground(ray r, float t_min, float t_max, hit *out)
{
    /* The ground plane is y = -1. Only the upper face is visible. */
    if (r.direction.y >= -EPSILON) {
        return false;
    }
    float t = (-1.0f - r.origin.y) / r.direction.y;
    if (t <= t_min || t >= t_max) {
        return false;
    }
    out->t = t;
    out->point = vec_add(r.origin, vec_scale(r.direction, t));
    out->normal = (vec3){0.0f, 1.0f, 0.0f};
    int checker = (int)floorf(out->point.x) + (int)floorf(out->point.z);
    float brightness = checker % 2 == 0 ? 0.70f : 0.18f;
    out->color = (vec3){brightness, brightness, brightness};
    out->reflectivity = 0.18f;
    return true;
}

static bool hit_scene(ray r, float t_min, float t_max, hit *out)
{
    hit candidate;
    bool found = hit_ground(r, t_min, t_max, out);
    if (found) {
        t_max = out->t;
    }
    for (size_t i = 0; i < sizeof(spheres) / sizeof(spheres[0]); ++i) {
        if (hit_sphere(r, spheres[i], t_min, t_max, &candidate)) {
            *out = candidate;
            t_max = candidate.t;
            found = true;
        }
    }
    return found;
}

static float clamp01(float v)
{
    return fminf(fmaxf(v, 0.0f), 1.0f);
}

static vec3 sky(vec3 direction)
{
    float blend = clamp01(0.5f * (direction.y + 1.0f));
    return vec_add(vec_scale((vec3){0.85f, 0.90f, 1.0f}, 1.0f - blend),
                   vec_scale((vec3){0.12f, 0.35f, 0.75f}, blend));
}

static vec3 shade(ray r, hit h)
{
    vec3 toward_light = vec_sub(light_position, h.point);
    float light_distance = sqrtf(vec_dot(toward_light, toward_light));
    vec3 light = vec_scale(toward_light, 1.0f / light_distance);
    float diffuse = clamp01(vec_dot(h.normal, light));
    float specular = 0.0f;
    hit blocker;
    ray shadow = {vec_add(h.point, vec_scale(h.normal, EPSILON)), light};

    /* Restrict shadow rays to the segment between the surface and light. */
    if (diffuse > 0.0f && !hit_scene(shadow, EPSILON, light_distance - EPSILON, &blocker)) {
        vec3 reflected_light = vec_reflect(vec_scale(light, -1.0f), h.normal);
        float highlight = clamp01(vec_dot(reflected_light, vec_scale(r.direction, -1.0f)));

        /* Fixed exponent of 16 using four squarings. */
        highlight *= highlight;
        highlight *= highlight;
        highlight *= highlight;
        highlight *= highlight;
        specular = 0.35f * highlight;
    } else {
        diffuse = 0.0f;
    }

    return vec_add(vec_scale(h.color, 0.14f + 0.72f * diffuse),
                   (vec3){specular, specular, specular});
}

static vec3 trace(ray r)
{
    hit h;
    if (!hit_scene(r, EPSILON, FAR_LIMIT, &h)) {
        return sky(r.direction);
    }
    vec3 direct = shade(r, h);

    /* One reflection bounce bounds runtime and stack use. */
    ray reflected = {
        vec_add(h.point, vec_scale(h.normal, EPSILON)),
        vec_reflect(r.direction, h.normal),
    };
    hit second;
    vec3 reflection = hit_scene(reflected, EPSILON, FAR_LIMIT, &second)
                          ? shade(reflected, second) : sky(reflected.direction);
    return vec_add(vec_scale(direct, 1.0f - h.reflectivity),
                   vec_scale(reflection, h.reflectivity));
}

uint16_t rgb565(vec3 linear_color)
{
    /* Approximate display gamma 2.0, then quantize to 5/6/5 bits. */
    unsigned int r = (unsigned int)(sqrtf(clamp01(linear_color.x)) * 31.0f + 0.5f);
    unsigned int g = (unsigned int)(sqrtf(clamp01(linear_color.y)) * 63.0f + 0.5f);
    unsigned int b = (unsigned int)(sqrtf(clamp01(linear_color.z)) * 31.0f + 0.5f);
    return (uint16_t)((r << 11) | (g << 5) | b);
}

uint16_t render_pixel(unsigned int x, unsigned int y,
                      unsigned int width, unsigned int height)
{
    /* One sample at each pixel center; square pixels; horizontal FOV ~53 degrees. */
    float u = ((float)x + 0.5f - (float)width * 0.5f) / (float)width;
    float v = ((float)height * 0.5f - (float)y - 0.5f) / (float)width;
    ray primary = {{0.0f, 0.65f, 0.0f}, vec_normalize((vec3){u, v - 0.13f, 1.0f})};
    return rgb565(trace(primary));
}
