/* SPDX-License-Identifier: Apache-2.0 */
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/printk.h>

#define TFT_WIDTH 240U
#define TFT_HEIGHT 320U
#define STRIPE_HEIGHT 8U

static const struct device *const spi = DEVICE_DT_GET(DT_NODELABEL(spi0));
static const struct device *const display = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));
static uint8_t stripe[TFT_WIDTH * STRIPE_HEIGHT * 2U];

static bool display_test(void)
{
    static const uint16_t colors[] = {0xf800, 0x07e0, 0x001f, 0xffff, 0x0000};
    struct display_capabilities caps;
    const struct display_buffer_descriptor desc = {
        .buf_size = sizeof(stripe),
        .width = TFT_WIDTH,
        .height = STRIPE_HEIGHT,
        .pitch = TFT_WIDTH,
    };

    int ret = device_init(display);
    printk("ILI9341 init ret=%d\n", ret);
    if (ret != 0 || !device_is_ready(display)) {
        return false;
    }
    display_get_capabilities(display, &caps);
    if (caps.x_resolution != TFT_WIDTH || caps.y_resolution != TFT_HEIGHT ||
        caps.current_pixel_format != PIXEL_FORMAT_RGB_565) {
        printk("ILI9341 FAIL size or pixel format\n");
        return false;
    }

    /* RGB565 is sent MSB first. Use a small stripe rather than a framebuffer. */
    for (uint32_t y = 0; y < STRIPE_HEIGHT; ++y) {
        for (uint32_t x = 0; x < TFT_WIDTH; ++x) {
            uint16_t color = colors[x * ARRAY_SIZE(colors) / TFT_WIDTH];
            sys_put_be16(color, &stripe[(y * TFT_WIDTH + x) * 2U]);
        }
    }
    for (uint32_t y = 0; y < TFT_HEIGHT; y += STRIPE_HEIGHT) {
        ret = display_write(display, 0, y, &desc, stripe);
        if (ret != 0) {
            printk("ILI9341 FAIL row=%u ret=%d\n", y, ret);
            return false;
        }
    }

    ret = display_blanking_off(display);
    printk("ILI9341 color bars transfer ret=%d (visual check required)\n", ret);
    return ret == 0;
}

int main(void)
{
    k_sleep(K_MSEC(500));
    printk("RA4E2 SPI DISPLAY TEST START\n");
    if (!device_is_ready(spi)) {
        printk("SPI0 FAIL: device not ready\n");
        return 1;
    }

    bool display_ok = display_test();
    printk("ILI9341 SPI transfer %s\n", display_ok ? "PASS" : "FAIL");
    /* A write-only TFT cannot acknowledge pixels. Confirm color bars visually. */
    return display_ok ? 0 : 1;
}
