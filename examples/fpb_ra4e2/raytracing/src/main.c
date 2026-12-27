/* SPDX-License-Identifier: Apache-2.0 */
#include <zephyr/device.h>
#include <zephyr/drivers/display.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/printk.h>
#include "raytrace.h"

#define WIDTH 240U
#define HEIGHT 320U
#define STRIPE_HEIGHT 4U

static const struct device *const lcd = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));
static uint8_t stripe[WIDTH * STRIPE_HEIGHT * 2U];

int main(void)
{
    k_sleep(K_MSEC(500));
    printk("RA4E2 ray tracing start\n");
    int ret = device_init(lcd);
    if (ret != 0 || !device_is_ready(lcd)) {
        printk("Display init failed: %d\n", ret);
        return 1;
    }
    struct display_capabilities caps;
    display_get_capabilities(lcd, &caps);
    if (caps.x_resolution != WIDTH || caps.y_resolution != HEIGHT ||
        caps.current_pixel_format != PIXEL_FORMAT_RGB_565) {
        printk("Unexpected LCD geometry or pixel format\n");
        return 1;
    }
    ret = display_blanking_off(lcd);
    if (ret != 0) {
        printk("Display blanking failed: %d\n", ret);
        return 1;
    }

    const struct display_buffer_descriptor desc = {
        .buf_size = sizeof(stripe),
        .width = WIDTH,
        .pitch = WIDTH,
        .height = STRIPE_HEIGHT,
    };
    uint32_t render_ms = 0U;
    uint32_t transfer_ms = 0U;
    uint32_t checksum = 2166136261U;
    uint32_t start = k_uptime_get_32();

    for (unsigned int y = 0; y < HEIGHT; y += STRIPE_HEIGHT) {
        uint32_t before = k_uptime_get_32();
        for (unsigned int row = 0; row < STRIPE_HEIGHT; ++row) {
            for (unsigned int x = 0; x < WIDTH; ++x) {
                uint16_t color = render_pixel(x, y + row, WIDTH, HEIGHT);
                unsigned int offset = (row * WIDTH + x) * 2U;
                sys_put_be16(color, &stripe[offset]);
                checksum = (checksum ^ stripe[offset]) * 16777619U;
                checksum = (checksum ^ stripe[offset + 1U]) * 16777619U;
            }
        }
        render_ms += k_uptime_get_32() - before;
        before = k_uptime_get_32();
        ret = display_write(lcd, 0, y, &desc, stripe);
        if (ret != 0) {
            printk("LCD write failed: y=%u err=%d\n", y, ret);
            return 1;
        }
        transfer_ms += k_uptime_get_32() - before;
    }

    printk("Ray tracing PASS pixels=%u render_ms=%u transfer_ms=%u total_ms=%u fnv=%08x\n",
           WIDTH * HEIGHT, render_ms, transfer_ms, k_uptime_get_32() - start, checksum);
    /* The TFT holds pixels in its GRAM; no need to redraw the static scene. */
    return 0;
}
