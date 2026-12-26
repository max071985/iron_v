/*
 * src/wifi_os_adapter.h
 *
 * Header interface for the bare-metal Operating System Abstraction Layer (OSAL)
 * hosting Espressif closed-source Wi-Fi & PHY static libraries.
 */

#ifndef IRON_V_WIFI_OS_ADAPTER_H
#define IRON_V_WIFI_OS_ADAPTER_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "wifi_vendor_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Maximum simultaneously tracked software timers; the blob's call sites can ask for 25 at once */
#define WIFI_MAX_ACTIVE_TIMERS 32U
/* PHY PLL tracking period (ESP-IDF CONFIG_ESP_PHY_PLL_TRACK_PERIOD_MS default) */
#define WIFI_PHY_PLL_TRACK_PERIOD_US 1000000ULL

/* Failed heap requests are counted per class of this many bytes, up to 2 KB (a packet buffer is 1.7 KB) */
#define WIFI_HEAP_CLASS_BYTES 256U
#define WIFI_HEAP_CLASSES 8U
/* A request that cannot be served for this long: the heap is stuck, not just busy */
#define WIFI_HEAP_STUCK_US 120000000ULL
#define WIFI_HEAP_RESTART_MIN_UPTIME_US 60000000ULL

/* OSAL Subsystem lifecycle */
void wifi_os_adapter_init(void);
void wifi_os_adapter_poll(void);
void wifi_os_adapter_print_timers(void);
/* Main loop, after its task_yield(): restarts the chip when the blob's task is blocked for good or its
 * heap is damaged or stuck, and later after a failed driver init */
void wifi_os_adapter_watch_task(void);
/* Main loop only: says why on the console, commits pending settings and resets the chip */
void wifi_os_adapter_restart(const char *why);
#if !defined(__riscv)
/* Host tests: restarts asked for; the call returns there */
uint32_t wifi_os_adapter_host_restarts(void);
#endif

/* OSAL Static Arena telemetry query */
void wifi_os_adapter_get_heap_stats(size_t *used_bytes, size_t *free_bytes, size_t *peak_bytes);
void wifi_os_adapter_heap_peak_reset(void);
/* Failed heap allocations, peak blob timer slots in use, timer requests refused for lack of a slot */
void wifi_os_adapter_get_fault_stats(uint32_t *alloc_failures, uint32_t *timer_peak, uint32_t *timer_full);

/* WPA Supplicant callbacks registration */
void wifi_os_adapter_register_wpa_stubs(void);

/* Memory allocations within the OSAL static arena */
void *wifi_osi_malloc(size_t size);
void *wifi_osi_zalloc(size_t size);
void *wifi_osi_calloc(size_t n, size_t size);
void *wifi_osi_realloc(void *ptr, size_t size);
void  wifi_osi_free(void *ptr);

#ifdef __cplusplus
}
#endif

/* Blob task stack (the blob asks for its size in task_create) and its high-water fill pattern */
#define WIFI_TASK_STACK_BUF_SIZE 8192U
#define WIFI_TASK_STACK_FILL   0xA5U
uint32_t wifi_os_adapter_task_stack_free(uint32_t *out_size, uint32_t *out_requested);

#endif /* IRON_V_WIFI_OS_ADAPTER_H */
