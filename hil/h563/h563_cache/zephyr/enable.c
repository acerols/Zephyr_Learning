/* SPDX-License-Identifier: Apache-2.0 */
#include <errno.h>
#include <zephyr/init.h>
#include <zephyr/cache.h>
#include <stm32_ll_bus.h>
#include <stm32_ll_dcache.h>

static int h563_enable_dcache(void)
{
    LL_AHB1_GRP1_EnableClock(LL_AHB1_GRP1_PERIPH_DCACHE1);
    sys_cache_data_enable();
    return LL_DCACHE_IsEnabled(DCACHE1) ? 0 : -EIO;
}

SYS_INIT(h563_enable_dcache, PRE_KERNEL_2, 50);
