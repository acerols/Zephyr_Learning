/* SPDX-License-Identifier: Apache-2.0 */
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/counter.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

#define PERIOD_MS 100U
#define EVENTS 5U

static const struct device *const adc = DEVICE_DT_GET(DT_NODELABEL(adc0));
static const struct device *const agt = DEVICE_DT_GET(DT_CHILD(DT_NODELABEL(agt0), counter));
K_SEM_DEFINE(agt_sem, 0, EVENTS);
static uint32_t timestamps[EVENTS];
static volatile uint32_t event_count;
static volatile uint32_t isr_count;

static void top_callback(const struct device *dev, void *data)
{
    ARG_UNUSED(dev);
    ARG_UNUSED(data);

    if (event_count < EVENTS) {
        timestamps[event_count++] = k_uptime_get_32();
        if (k_is_in_isr()) {
            ++isr_count;
        }
        k_sem_give(&agt_sem);
    }
}

static bool kernel_timer_test(void)
{
    struct k_timer timer;
    uint32_t start = k_uptime_get_32();
    bool pass = true;

    k_timer_init(&timer, NULL, NULL);
    k_timer_start(&timer, K_MSEC(PERIOD_MS), K_MSEC(PERIOD_MS));

    for (int i = 0; i < 3; ++i) {
        uint32_t expirations = k_timer_status_sync(&timer);
        uint32_t now = k_uptime_get_32();
        uint32_t elapsed = now - start;
        printk("K_TIMER event=%d elapsed_ms=%u expirations=%u\n", i + 1, elapsed, expirations);
        pass &= (expirations == 1 && elapsed >= 95 && elapsed <= 105);
        start = now;
    }
    k_timer_stop(&timer);
    printk("K_TIMER %s\n", pass ? "PASS" : "FAIL");
    return pass;
}

static bool agt_test(void)
{
    if (!device_is_ready(agt)) {
        printk("AGTW0 FAIL device not ready\n");
        return false;
    }

    uint32_t freq = counter_get_frequency(agt);
    uint32_t period = counter_us_to_ticks(agt, PERIOD_MS * 1000U);
    struct counter_top_cfg cfg = {
        .ticks = period,
        .callback = top_callback,
    };
    printk("AGTW0 freq=%u period_ticks=%u\n", freq, period);
    if (freq != 50000000U || period != 5000000U) {
        printk("AGTW0 FAIL frequency or period\n");
        return false;
    }

    int ret = counter_set_top_value(agt, &cfg);
    if (ret != 0) {
        printk("AGTW0 FAIL set_top=%d\n", ret);
        return false;
    }
    ret = counter_start(agt);
    if (ret != 0) {
        printk("AGTW0 FAIL start=%d\n", ret);
        return false;
    }

    uint32_t count1 = 0, count2 = 0;
    int r1 = counter_get_value(agt, &count1);
    k_sleep(K_MSEC(10));
    int r2 = counter_get_value(agt, &count2);
    printk("AGTW0 downcounter first=%u second=%u ret=%d,%d\n", count1, count2, r1, r2);

    bool pass = r1 == 0 && r2 == 0 && count2 < count1;
    for (uint32_t i = 0; i < EVENTS; ++i) {
        if (k_sem_take(&agt_sem, K_SECONDS(1)) != 0) {
            printk("AGTW0 FAIL ISR timeout event=%u\n", i);
            pass = false;
            break;
        }
        if (i > 0) {
            uint32_t interval = timestamps[i] - timestamps[i - 1];
            printk("AGTW0 ISR event=%u interval_ms=%u\n", i + 1, interval);
            pass &= interval >= 95 && interval <= 105;
        }
    }

    ret = counter_stop(agt);
    pass &= ret == 0 && event_count == EVENTS && isr_count == EVENTS;
    printk("AGTW0 ISR count=%u interrupt_context=%u stop=%d %s\n",
           event_count, isr_count, ret, pass ? "PASS" : "FAIL");
    return pass;
}

static bool adc_test(void)
{
    if (!device_is_ready(adc)) {
        printk("ADC0 FAIL device not ready\n");
        return false;
    }

    struct adc_channel_cfg cfg = {
        .gain = ADC_GAIN_1,
        .reference = ADC_REF_EXTERNAL0,
        .acquisition_time = ADC_ACQ_TIME_DEFAULT,
        .channel_id = 0,
    };
    /* RA ADC uses VREFH, as selected by the driver. */
    int ret = adc_channel_setup(adc, &cfg);
    printk("ADC0 channel=AN000(P000) resolution=12 setup=%d\n", ret);
    if (ret != 0) {
        return false;
    }

    bool pass = true;
    for (int i = 0; i < 8; ++i) {
        uint16_t sample = UINT16_MAX;
        struct adc_sequence seq = {
            .channels = BIT(0),
            .buffer = &sample,
            .buffer_size = sizeof(sample),
            .resolution = 12,
        };
        ret = adc_read(adc, &seq);
        printk("ADC0 sample=%d raw=%u ret=%d\n", i + 1, sample, ret);
        pass &= ret == 0 && sample <= 4095;
        k_sleep(K_MSEC(20));
    }
    printk("ADC0 %s\n", pass ? "PASS" : "FAIL");
    return pass;
}

int main(void)
{
    /* Allow the host to open the receive-only UART before the report. */
    k_sleep(K_MSEC(500));
    printk("RA4E2 PERIPHERAL TEST START\n");
    bool kernel_ok = kernel_timer_test();
    bool agt_ok = agt_test();
    bool adc_ok = adc_test();
    printk("RA4E2 PERIPHERAL TEST %s\n", kernel_ok && agt_ok && adc_ok ? "PASS" : "FAIL");
    return 0;
}
