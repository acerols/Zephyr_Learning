/* SPDX-License-Identifier: Apache-2.0 */
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>

static const struct device *const uart = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));

/* Observed over SWD to prove the MCU received the test bytes. */
volatile unsigned int echo_count;

int main(void)
{
    static const char ready[] = "RA4E2 Zephyr UART echo ready\r\n";
    unsigned char byte;

    if (!device_is_ready(uart)) {
        return 1;
    }

    for (size_t i = 0; i < sizeof(ready) - 1; ++i) {
        uart_poll_out(uart, ready[i]);
    }

    /* Echo exactly one received byte, including binary values. */
    for (;;) {
        if (uart_poll_in(uart, &byte) == 0) {
            uart_poll_out(uart, byte);
            ++echo_count;
        } else {
            k_busy_wait(5);
        }
    }
}
