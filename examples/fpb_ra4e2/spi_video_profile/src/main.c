/* SPDX-License-Identifier: Apache-2.0 */
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/printk.h>
#include <bsp_api.h>

#define WIDTH 240U
#define HEIGHT 320U
#define ROWS 32U
#define BANDS (HEIGHT / ROWS)
#define PIXELS (WIDTH * ROWS)
#define FRAME_BYTES (WIDTH * HEIGHT / 8U)

static const struct device *const display = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));
static const struct device *const uart = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));
static uint8_t payload[FRAME_BYTES];
static uint8_t rgb[PIXELS * 2U];
static const struct display_buffer_descriptor desc = {
    .buf_size = sizeof(rgb), .width = WIDTH, .height = ROWS, .pitch = WIDTH,
};

static bool read_bytes(uint8_t *dst, size_t n)
{
    int64_t deadline = k_uptime_get() + 2000;
    for (size_t i = 0; i < n; ++i) {
        while (uart_poll_in(uart, &dst[i]) != 0) {
            if (k_uptime_get() >= deadline) {
                return false;
            }
        }
    }
    return true;
}

static uint32_t checksum(const uint8_t *p, size_t n)
{
    uint32_t hash = 2166136261U;
    for (size_t i = 0; i < n; ++i) {
        hash = (hash ^ p[i]) * 16777619U;
    }
    return hash;
}

/* MSB first, black = 0, white = 1; expand one 32-row stripe. */
static void expand_band(uint32_t band)
{
    const uint8_t *packed = payload + band * (PIXELS / 8U);
    uint8_t *out = rgb;

    for (size_t i = 0; i < PIXELS / 8U; ++i) {
        const uint8_t bits = packed[i];
        for (uint8_t mask = 0x80U; mask != 0U; mask >>= 1) {
            const uint8_t color = (bits & mask) != 0U ? 0xffU : 0U;
            *out++ = color;
            *out++ = color;
        }
    }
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
    uint32_t sck = pclk / (2U * (spbr + 1U) * (1U << brdv));
    printk("SPI PCLKA=%u SPBR=%u BRDV=%u SCK=%u Hz\n", pclk, spbr, brdv, sck);
    for (uint32_t y = 0; y < HEIGHT; y += ROWS) {
        if (display_write(display, 0, y, &desc, rgb) != 0) {
            printk("VIDEO CLEAR FAIL\n");
            return 1;
        }
    }
    if (display_blanking_off(display) != 0) {
        printk("VIDEO UNBLANK FAIL\n");
        return 1;
    }

    printk("VIDEO READY 240x320 MONO UART3000000 DTC=%d\n", IS_ENABLED(CONFIG_SPI_RA_DTC));
    uint32_t expected_seq = 0;
    static const uint8_t magic[] = {'Z', 'M', 'O', 'N'};

    for (;;) {
        uint8_t byte;
        size_t matched = 0;
        while (matched < sizeof(magic)) {
            if (!read_bytes(&byte, 1)) {
                matched = 0;
                continue;
            }
            matched = byte == magic[matched] ? matched + 1U : (byte == magic[0]);
        }

        const uint32_t rx_start = k_cycle_get_32();
        uint8_t header[4];
        uint8_t hash[4];
        if (!read_bytes(header, sizeof(header)) ||
            !read_bytes(payload, sizeof(payload)) ||
            !read_bytes(hash, sizeof(hash))) {
            printk("VIDEO RX FAIL\n");
            continue;
        }

        const uint32_t rx_end = k_cycle_get_32();
        const uint32_t seq = sys_get_le32(header);
        if (seq != expected_seq || uart_err_check(uart) != 0 ||
            checksum(payload, sizeof(payload)) != sys_get_le32(hash)) {
            printk("VIDEO FRAME FAIL %u\n", seq);
            continue;
        }

        const uint32_t verify_end = k_cycle_get_32();
        uint32_t expand_cycles = 0U;
        uint32_t draw_cycles = 0U;
        for (uint32_t band = 0; band < BANDS; ++band) {
            const uint32_t expand_start = k_cycle_get_32();
            expand_band(band);
            const uint32_t draw_start = k_cycle_get_32();
            expand_cycles += draw_start - expand_start;
            const int ret = display_write(display, 0, band * ROWS, &desc, rgb);
            draw_cycles += k_cycle_get_32() - draw_start;
            if (ret != 0) {
                printk("VIDEO DRAW FAIL %u %u %d\n", seq, band, ret);
                return 1;
            }
        }

        /* Acknowledge only after the complete frame has reached the display. */
        printk("FRAME %u PASS rx_us=%u verify_us=%u expand_us=%u draw_us=%u\n",
               seq, k_cyc_to_us_floor32(rx_end - rx_start),
               k_cyc_to_us_floor32(verify_end - rx_end),
               k_cyc_to_us_floor32(expand_cycles),
               k_cyc_to_us_floor32(draw_cycles));
        ++expected_seq;
    }
}
