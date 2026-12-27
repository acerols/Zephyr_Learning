# SPDX-License-Identifier: Apache-2.0
if(CONFIG_SOC_STM32H563XX AND CONFIG_DCACHE AND CONFIG_CACHE_MANAGEMENT)
  zephyr_library()
  zephyr_library_sources(enable.c)
else()
  message(FATAL_ERROR "Requires STM32H563 with Zephyr D-cache management")
endif()
