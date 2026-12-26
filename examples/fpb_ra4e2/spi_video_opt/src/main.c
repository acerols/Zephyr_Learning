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
static uint8_t packets[SLOTS][PACKET_BYTES];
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

/* Each lookup expands eight bit-packed pixels into four RGB565 words. */
static void expand_band(const uint8_t *payload, uint32_t band)
{
    const uint8_t *packed = payload + band * (PIXELS / 8U);
    uint32_t *out = rgb;
    for (size_t i = 0; i < PIXELS / 8U; ++i) {
        const uint32_t *p = unpack_lut[packed[i]];
        *out++ = p[0];
        *out++ = p[1];
        *out++ = p[2];
        *out++ = p[3];
    }
}

/* Address window commands use 8-bit SPI. Only pixel data uses wide words. */
static int set_window(void)
{
    const uint8_t x[] = {0, 0, 0, WIDTH - 1U};
    const uint8_t y[] = {0, 0, (HEIGHT - 1U) >> 8, (HEIGHT - 1U) & 0xffU};
    int rc = mipi_dbi_command_write(dbi, &cmd_config, 0x2a, x, sizeof(x));
    if (rc == 0) {
        rc = mipi_dbi_command_write(dbi, &cmd_config, 0x2b, y, sizeof(y));
    }
    if (rc == 0) {
        rc = mipi_dbi_command_write(dbi, &cmd_config, 0x2c, NULL, 0);
    }
    return rc;
}

#if VIDEO_PIPELINE
K_SEM_DEFINE(frame_ready, 0, SLOTS);
static volatile bool occupied[SLOTS];
static volatile bool rx_paused;
static volatile int rx_failure;
static size_t rx_offset;
static uint32_t rx_slot;
static uint32_t rx_start;
static uint32_t rx_cycles[SLOTS];

/* The host permits at most two unacknowledged complete packets. */
static void rx_callback(const struct device *dev, void *context)
{
    ARG_UNUSED(context);
    const int error = uart_err_check(dev);
    if (error != 0) {
        rx_failure = error;
        uart_irq_rx_disable(dev);
        k_sem_give(&frame_ready);
        return;
    }
    uart_irq_update(dev);
    if (!uart_irq_rx_ready(dev)) {
        return;
    }
    while (!occupied[rx_slot]) {
        if (rx_offset == 0U) {
            rx_start = k_cycle_get_32();
        }
        int count = uart_fifo_read(dev, packets[rx_slot] + rx_offset,
                                  PACKET_BYTES - rx_offset);
        if (count <= 0) {
            break;
        }
        rx_offset += (size_t)count;
        if (rx_offset == PACKET_BYTES) {
            rx_cycles[rx_slot] = k_cycle_get_32() - rx_start;
            occupied[rx_slot] = true;
            rx_slot = (rx_slot + 1U) % SLOTS;
            rx_offset = 0U;
            k_sem_give(&frame_ready);
        }
    }
    if (occupied[rx_slot]) {
        uart_irq_rx_disable(dev);
        rx_paused = true;
    }
}

static void release_slot(uint32_t slot)
{
    unsigned int key = irq_lock();
    occupied[slot] = false;
    if (rx_paused && !occupied[rx_slot]) {
        rx_paused = false;
        uart_irq_rx_enable(uart);
    }
    irq_unlock(key);
}
#else
static bool read_packet(uint8_t *dst)
{
    int64_t deadline = k_uptime_get() + 4000;
    for (size_t i = 0; i < PACKET_BYTES; ++i) {
        while (uart_poll_in(uart, &dst[i]) != 0) {
            if (k_uptime_get() >= deadline) {
                return false;
            }
        }
    }
    return true;
}
#endif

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

#if VIDEO_PIPELINE
    if (uart_irq_callback_user_data_set(uart, rx_callback, NULL) != 0) {
        printk("VIDEO IRQ INIT FAIL\n");
        return 1;
    }
    uart_irq_err_enable(uart);
    uart_irq_rx_enable(uart);
#endif
    printk("VIDEO READY 240x320 MONO UART3000000 wide=%d window=%u\n", VIDEO_WIDE, SLOTS);

    for (uint32_t seq = 0; ; ++seq) {
        const uint32_t slot = seq % SLOTS;
        uint8_t *packet = packets[slot];
        uint32_t rx_time;
#if VIDEO_PIPELINE
        if (k_sem_take(&frame_ready, K_SECONDS(5)) != 0 || rx_failure || !occupied[slot]) {
            printk("VIDEO RX FAIL %d\n", rx_failure);
            return 1;
        }
        rx_time = rx_cycles[slot];
#else
        const uint32_t rx_begin = k_cycle_get_32();
        if (!read_packet(packet) || uart_err_check(uart) != 0) {
            printk("VIDEO RX FAIL\n");
            return 1;
        }
        rx_time = k_cycle_get_32() - rx_begin;
#endif
        const uint32_t verify_start = k_cycle_get_32();
        if (memcmp(packet, "ZMON", 4) != 0 || sys_get_le32(packet + 4) != seq ||
            checksum(packet + 8, FRAME_BYTES) != sys_get_le32(packet + 8 + FRAME_BYTES)) {
            printk("VIDEO FRAME FAIL %u\n", seq);
            return 1;
        }
        const uint32_t verify_time = k_cycle_get_32() - verify_start;
        uint32_t expand_time = 0;
        uint32_t draw_time = 0;
        const uint32_t window_start = k_cycle_get_32();
        if (set_window() != 0) {
            printk("VIDEO WINDOW FAIL\n");
            return 1;
        }
        draw_time += k_cycle_get_32() - window_start;
        for (uint32_t band = 0; band < BANDS; ++band) {
            const uint32_t expand_begin = k_cycle_get_32();
            expand_band(packet + 8, band);
            const uint32_t draw_begin = k_cycle_get_32();
            expand_time += draw_begin - expand_begin;
            desc.frame_incomplete = band + 1U != BANDS;
            const int ret = mipi_dbi_write_display(dbi, &pixel_config,
                                                  (const uint8_t *)rgb, &desc,
                                                  PIXEL_FORMAT_RGB_565);
            draw_time += k_cycle_get_32() - draw_begin;
            if (ret != 0) {
                printk("VIDEO DRAW FAIL %u %u %d\n", seq, band, ret);
                return 1;
            }
        }
#if VIDEO_PIPELINE
        release_slot(slot);
#endif
        printk("FRAME %u PASS rx_us=%u verify_us=%u expand_us=%u draw_us=%u\n",
               seq, k_cyc_to_us_floor32(rx_time), k_cyc_to_us_floor32(verify_time),
               k_cyc_to_us_floor32(expand_time), k_cyc_to_us_floor32(draw_time));
    }
}
