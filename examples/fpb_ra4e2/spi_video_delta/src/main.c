/* SPDX-License-Identifier: Apache-2.0 */
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/mipi_dbi.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/printk.h>
#include <bsp_api.h>
#include <string.h>

#define WIDTH 240U
#define HEIGHT 320U
#define ROWS 16U
#define BANDS (HEIGHT / ROWS)
#define PIXELS (WIDTH * ROWS)
#define FRAME_BYTES (WIDTH * HEIGHT / 8U)
#define PACKET_BYTES (FRAME_BYTES + 12U)
#ifndef VIDEO_PIPELINE
#define VIDEO_PIPELINE 0
#endif
#ifndef VIDEO_WIDE
#define VIDEO_WIDE 0
#endif
#define SLOTS (VIDEO_PIPELINE ? 2U : 1U)
#define TFT_NODE DT_NODELABEL(tft)

static const struct device *const display = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));
static const struct device *const uart = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));
static const struct device *const dbi = DEVICE_DT_GET(DT_PARENT(TFT_NODE));
static const struct mipi_dbi_config cmd_config = {
    .mode = MIPI_DBI_MODE_SPI_4WIRE,
    .config = MIPI_DBI_SPI_CONFIG_DT(TFT_NODE, SPI_OP_MODE_MASTER | SPI_WORD_SET(8), 0),
};
static const struct mipi_dbi_config pixel_config = {
    .mode = MIPI_DBI_MODE_SPI_4WIRE,
    .config = MIPI_DBI_SPI_CONFIG_DT(TFT_NODE, SPI_OP_MODE_MASTER |
                                  SPI_WORD_SET(VIDEO_WIDE ? 32 : 8), 0),
};
static uint32_t rgb[PIXELS / 2U];
static struct display_buffer_descriptor desc = {
    .buf_size = sizeof(rgb), .width = WIDTH, .height = ROWS, .pitch = WIDTH,
};
static const uint32_t unpack_lut[256][4] = {
#include "unpack_lut.inc"
};

static uint32_t checksum(const uint8_t *p, size_t n)
{
    uint32_t hash = 2166136261U;
    for (size_t i = 0; i < n; ++i) {
        hash = (hash ^ p[i]) * 16777619U;
    }
    return hash;
}

/* Each packet carries one or more byte-aligned dirty rectangles.
 * The sender chooses raw or PackBits independently per rectangle. */
#define MAX_PAYLOAD (FRAME_BYTES + 200U)
static uint8_t payload[MAX_PAYLOAD];

static bool read_exact(uint8_t *dst, size_t len)
{
    int64_t deadline = k_uptime_get() + 4000;
    for (size_t i = 0; i < len; ++i) {
        while (uart_poll_in(uart, &dst[i]) != 0) {
            if (k_uptime_get() >= deadline) {
                return false;
            }
        }
    }
    return true;
}

static int set_window(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
    uint8_t x[] = {x0 >> 8, x0 & 255U, x1 >> 8, x1 & 255U};
    uint8_t y[] = {y0 >> 8, y0 & 255U, y1 >> 8, y1 & 255U};
    int rc = mipi_dbi_command_write(dbi, &cmd_config, 0x2a, x, sizeof(x));
    if (rc == 0) {
        rc = mipi_dbi_command_write(dbi, &cmd_config, 0x2b, y, sizeof(y));
    }
    if (rc == 0) {
        rc = mipi_dbi_command_write(dbi, &cmd_config, 0x2c, NULL, 0);
    }
    return rc;
}

struct decoder {
    const uint8_t *data;
    size_t size;
    size_t pos;
    size_t remaining;
    bool run;
    uint8_t value;
    bool packed;
};

static bool next_byte(struct decoder *d, uint8_t *out)
{
    if (!d->packed) {
        if (d->pos == d->size) {
            return false;
        }
        *out = d->data[d->pos++];
        return true;
    }
    if (d->remaining == 0U) {
        if (d->pos == d->size) {
            return false;
        }
        uint8_t hdr = d->data[d->pos++];
        d->run = (hdr & 0x80U) != 0;
        d->remaining = (hdr & 0x7fU) + 1U;
        if (d->run) {
            if (d->pos == d->size) {
                return false;
            }
            d->value = d->data[d->pos++];
        }
    }
    if (d->run) {
        *out = d->value;
    } else {
        if (d->pos == d->size) {
            return false;
        }
        *out = d->data[d->pos++];
    }
    --d->remaining;
    return true;
}

static int draw_rect(const uint8_t *data, size_t size, uint32_t x, uint32_t y,
                     uint32_t w, uint32_t h, bool packed,
                     uint32_t *expand_time, uint32_t *draw_time)
{
    struct decoder dec = {.data = data, .size = size, .packed = packed};
    uint32_t begin = k_cycle_get_32();
    if (set_window(x * 8U, y, (x + w) * 8U - 1U, y + h - 1U) != 0) {
        return -1;
    }
    *draw_time += k_cycle_get_32() - begin;
    for (uint32_t row = 0; row < h; ) {
        uint32_t rows = MIN(ROWS, h - row);
        begin = k_cycle_get_32();
        uint32_t *out = rgb;
        for (uint32_t i = 0; i < w * rows; ++i) {
            uint8_t value;
            if (!next_byte(&dec, &value)) {
                return -2;
            }
            const uint32_t *p = unpack_lut[value];
            *out++ = p[0];
            *out++ = p[1];
            *out++ = p[2];
            *out++ = p[3];
        }
        uint32_t draw_begin = k_cycle_get_32();
        *expand_time += draw_begin - begin;
        desc.width = w * 8U;
        desc.height = rows;
        desc.pitch = desc.width;
        desc.buf_size = 2U * desc.width * rows;
        desc.frame_incomplete = row + rows != h;
        int rc = mipi_dbi_write_display(dbi, &pixel_config,
                                        (const uint8_t *)rgb, &desc,
                                        PIXEL_FORMAT_RGB_565);
        *draw_time += k_cycle_get_32() - draw_begin;
        if (rc != 0) {
            return rc;
        }
        row += rows;
    }
    return dec.pos == dec.size && dec.remaining == 0 ? 0 : -3;
}

int main(void)
{
    k_sleep(K_MSEC(500));
    if (!device_is_ready(uart) || device_init(display) != 0 || !device_is_ready(display)) {
        printk("VIDEO INIT FAIL\n");
        return 1;
    }
    struct display_capabilities caps;
    display_get_capabilities(display, &caps);
    if (caps.x_resolution != WIDTH || caps.y_resolution != HEIGHT ||
        caps.current_pixel_format != PIXEL_FORMAT_RGB_565) {
        printk("VIDEO FORMAT FAIL\n");
        return 1;
    }

    uint32_t pclk = R_FSP_SystemClockHzGet(FSP_PRIV_CLOCK_PCLKA);
    uint32_t spbr = R_SPI0->SPBR;
    uint32_t brdv = (R_SPI0->SPCMD[0] >> R_SPI0_SPCMD_BRDV_Pos) & 3U;
    printk("SPI PCLKA=%u SPBR=%u BRDV=%u SCK=%u Hz\n", pclk, spbr, brdv,
           pclk / (2U * (spbr + 1U) * (1U << brdv)));
    if (display_blanking_off(display) != 0) {
        printk("VIDEO UNBLANK FAIL\n");
        return 1;
    }

    printk("VIDEO READY 240x320 DELTA UART3000000\n");
    for (uint32_t seq = 0; ; ++seq) {
        uint8_t header[12], tail[4];
        uint32_t started = k_cycle_get_32();
        if (!read_exact(header, sizeof(header))) {
            printk("VIDEO HEADER FAIL\n");
            return 1;
        }
        uint32_t len = sys_get_le32(header + 8);
        if (memcmp(header, "ZDEL", 4) != 0 || sys_get_le32(header + 4) != seq ||
            len > sizeof(payload) || !read_exact(payload, len) ||
            !read_exact(tail, sizeof(tail)) || uart_err_check(uart) != 0) {
            printk("VIDEO RX FAIL\n");
            return 1;
        }
        uint32_t rx = k_cycle_get_32() - started;
        started = k_cycle_get_32();
        if (checksum(payload, len) != sys_get_le32(tail)) {
            printk("VIDEO CHECKSUM FAIL\n");
            return 1;
        }
        /* Check rectangle bounds before modifying the display. */
        for (size_t i = 0; i < len;) {
            if (len - i < 9U) {
                printk("VIDEO RECT FAIL\n");
                return 1;
            }
            const uint8_t *p = payload + i;
            uint32_t x=p[0], y=sys_get_le16(p+1), w=p[3], h=sys_get_le16(p+4);
            uint32_t n=sys_get_le16(p+7);
            if (!w || !h || x+w > WIDTH/8U || y+h > HEIGHT || p[6] > 1U ||
                n > len-i-9U || (!p[6] && n != w*h)) {
                printk("VIDEO BOUNDS FAIL\n");
                return 1;
            }
            i += 9U + n;
        }
        uint32_t verify = k_cycle_get_32() - started;
        uint32_t expand = 0, draw = 0, pixels = 0;
        for (size_t i = 0; i < len;) {
            const uint8_t *p = payload + i;
            uint32_t x=p[0], y=sys_get_le16(p+1), w=p[3], h=sys_get_le16(p+4);
            uint32_t n=sys_get_le16(p+7);
            if (draw_rect(p+9, n, x, y, w, h, p[6], &expand, &draw) != 0) {
                printk("VIDEO DRAW FAIL\n");
                return 1;
            }
            pixels += w * h * 8U;
            i += 9U + n;
        }
        printk("FRAME %u PASS rx_us=%u verify_us=%u expand_us=%u draw_us=%u pixels=%u bytes=%u\n",
               seq, k_cyc_to_us_floor32(rx), k_cyc_to_us_floor32(verify),
               k_cyc_to_us_floor32(expand), k_cyc_to_us_floor32(draw), pixels, len+16U);
    }
}
