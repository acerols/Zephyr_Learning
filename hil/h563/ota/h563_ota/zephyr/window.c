#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/mgmt/mcumgr/transport/smp_udp.h>
#include <zephyr/shell/shell.h>
#include <string.h>

static const struct gpio_dt_spec button = GPIO_DT_SPEC_GET(DT_ALIAS(sw0), gpios);
static atomic_t action;
static atomic_t active;

static int command(const struct shell *sh, size_t argc, char **argv)
{
    if (argc == 1) {
        shell_print(sh, "OTA %s", atomic_get(&active) ? "open" : "closed");
    } else if (!strcmp(argv[1], "open")) {
        atomic_set(&action, 1);
    } else if (!strcmp(argv[1], "close")) {
        atomic_set(&action, 2);
    } else {
        return -EINVAL;
    }
    return 0;
}
SHELL_CMD_ARG_REGISTER(ota, NULL, "ota [open|close]", command, 1, 1);

/* Serialize all smp_udp_open/close calls in one thread. */
static void window(void *a, void *b, void *c)
{
    bool ready = gpio_is_ready_dt(&button) && gpio_pin_configure_dt(&button, GPIO_INPUT) == 0;
    int held = 0;
    int64_t deadline = 0;
    while (true) {
        k_sleep(K_MSEC(100));
        int request = atomic_set(&action, 0);
        if (ready && gpio_pin_get_dt(&button) > 0) {
            if (held < 21 && ++held == 20 && !request) {
                request = 1;
            }
        } else {
            held = 0;
        }
        if (request == 1) {
            if (!atomic_get(&active) && smp_udp_open() != 0) {
                printk("OTA open failed\n");
                continue;
            }
            atomic_set(&active, 1);
            deadline = k_uptime_get() + 120000;
            printk("OTA enabled UDP/1337 for 120 s\n");
        }
        if (atomic_get(&active) && (request == 2 || k_uptime_get() >= deadline)) {
            smp_udp_close();
            atomic_set(&active, 0);
            printk("OTA closed\n");
        }
    }
}
K_THREAD_DEFINE(ota_window, 2048, window, NULL, NULL, NULL, 8, 0, 1000);
