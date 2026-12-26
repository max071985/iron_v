#include <stdint.h>
#include "config.h"
#include "io_constants.h"
#include "utils.h"
#include "string.h"
#include "clock.h"
#include "mmu.h"
#include "wdt.h"
#include "trap.h"
#include "interrupt.h"
#include "dpc.h"
#include "usb_serial.h"
#include "uart.h"
#include "console.h"
#include "timer.h"
#include "arena.h"
#include "systimer.h"
#include "task.h"
#include "pmp.h"
#include "lp_core.h"
#include "power.h"
#include "gpio.h"
#include "gdma.h"
#include "modem.h"
#include "wifi.h"
#include "hw_rng.h"
#include "wifi_os_adapter.h"
#include "net.h"
#include "tcp.h"
#include "http_server.h"
#include "dhcp.h"
#include "wifi_vendor_types.h"
#include "shell.h"
#include "efuse.h"
#include "ota.h"
#include "nvs.h"
#include "provisioning.h"
#include "wpa2_client.h"
#include "mdns.h"
#include "button.h"
#include "looptime.h"
#include "module.h"

void main(void)
{
    /* Initialize PCR clock tree to 160 MHz CPU PLL and 40 MHz APB */
    clock_init();

    /* Initialize Flash Cache & MSPI MMU (Maps Flash XIP 0x42000000) */
    mmu_init();

    /* Initialize eFuse Controller & Hardware Security Seals */
    efuse_init();

    /* Initialize high-resolution 64-bit hardware system timer (SYSTIMER 16 MHz) */
    systimer_init();

    /* Main-loop latency and flash IRQ-off telemetry from here on (REV-16) */
    looptime_reset(systimer_get_us());

    /* Initialize active multi-tier watchdog supervisor */
    wdt_init(WDT_DEFAULT_TIMEOUT_MS);

    /* Initialize RISC-V machine-mode trap vector table and handler */
    trap_init();

    /* Initialize Interrupt Matrix (INTMTX) and Core Interrupt Controller (PLIC_MX) */
    interrupt_init();

    /* Initialize Lock-Free SPSC DPC Queue Engine */
    dpc_init();

    /* Initialize Unified Dual-Console Layer (UART0 interrupt-driven & USB CDC-ACM) */
    console_init();

    /* A panic ends in a software reset: say so instead of looking like a normal restart */
    panic_report_last();

    /* Initialize Deterministic Static Arena Memory Allocator */
    arena_init();

    /* Initialize Hardware Periodic Timer (TIMG0 Timer 0 @ 10s period) */
    timer_init(TIMER_DEFAULT_INTERVAL_SEC);

    /* Initialize Cooperative Coroutine Scheduler */
    task_init();

    /* Initialize Dual-Slot Flash OTA Firmware Upgrade & Rollback Subsystem */
    ota_init();

    /* Initialize Non-Volatile Storage (NVS) & Golden Master Seal Subsystem */
    nvs_init();

    /* Initialize RISC-V Physical Memory Protection (PMP) & APM Fault Isolation */
    pmp_init();
    apm_init();

    /* Initialize Low-Power (LP) RISC-V Coprocessor Subsystem */
    lp_core_init();

    /* Initialize Power Management & Retained Shared Mailbox Subsystem */
    power_init();

    /* Initialize GPIO Matrix & IO_MUX Multi-Function Pin Subsystem */
    gpio_init();

    /* Initialize GDMA Multi-Channel Engine & Circular Buffer Descriptor Rings */
    gdma_init();

    /* Initialize Modem Clock & Power Control (MODEM_SYSCON / MODEM_LPCON) */
    modem_init();

    /* Brownout detector at ESP-IDF's level. It needs the analog I2C clock from modem_init(); until here,
     * after a power-up, the hardware's own default level protects. Before Wi-Fi draws its current. */
    if (power_brownout_init() != POWER_OK)
    {
        console_puts("[BOOT] Brownout level not set: the detector keeps its previous level\r\n");
    }

    /* Hardware RNG clock (REV-20): the Wi-Fi blob draws random numbers from wifi_init on */
    hw_rng_init();

    /* Initialize 802.11ax Wi-Fi 6 MAC Driver & Zero-Copy Packet Ring */
    if (wifi_init() != WIFI_OK)
    {
        console_puts("[BOOT] Wi-Fi unavailable: the serial console stays usable\r\n");
    }

    /* Initialize Bare-Metal Zero-Copy IPv4, ARP & ICMP Network Stack */
    net_init();

    /* Initialize Lightweight Bare-Metal TCP State Machine */
    tcp_init();

    /* Initialize Zero-Allocation Local REST/HTTP Server Engine */
    http_server_init();
    http_server_start(HTTP_SERVER_DEFAULT_PORT);

    /* Initialize Freestanding DHCP Server & DNS Captive Portal */
    dhcp_init();

    /* Initialize SoftAP Captive Portal Wi-Fi Provisioning Engine */
    provisioning_init();

    /* Initialize Bare-Metal WPA2-PSK Station Client & Multicast DNS Responder */
    wpa2_client_init();
    mdns_init();

    /* Initialize Interactive Console Shell & 24/7 Health Telemetry */
    shell_init();

    /* Setup button (BOOT, GPIO9): long press opens the setup SoftAP (REV-15) */
    button_setup_init();

    /* Modules of this profile (REV-33), e.g. the light (LED, last state from NVS) and the MQTT client */
    modules_init(systimer_get_us());

    /* NVS sector rewrites wait while a Wi-Fi join is in flight (REV-16) */
    nvs_set_commit_gate(provisioning_join_busy);

    /* Saved credentials: join as a station; none: open the setup SoftAP */
    provisioning_boot();

    console_puts("\r\n");
    shell_print_info();

    console_puts("Ready. Type 'help' for the command list.\r\n");
    console_puts(CONFIG_CONSOLE_PROMPT);
    console_flush();

    while (1)
    {
        uint64_t now_us = systimer_get_us();
        looptime_iter_begin(now_us);
        wdt_report_progress();
        wdt_supervisor_tick();
        power_crash_tick(now_us);
        dpc_process_all();
        looptime_mark(LOOP_CLIENT_DPC, systimer_get_us());
        tcp_tick();
        http_server_tick(now_us);
        looptime_mark(LOOP_CLIENT_TCP, systimer_get_us());
        dhcp_client_tick();
        wpa2_client_tick();
        looptime_mark(LOOP_CLIENT_DHCP, systimer_get_us());
        button_event_t button_ev = button_setup_poll(now_us);
        if (button_ev == BUTTON_EVENT_LONG_PRESS)
        {
            provisioning_on_setup_button(now_us);
        }
        else if (button_ev == BUTTON_EVENT_SHORT_PRESS)
        {
            modules_event(MODULE_EVENT_BUTTON_SHORT_PRESS, now_us);   /* light: local toggle */
        }
        looptime_mark(LOOP_CLIENT_BUTTON, systimer_get_us());
        provisioning_tick(now_us);
        looptime_mark(LOOP_CLIENT_PROV, systimer_get_us());
        mdns_tick(now_us);
        looptime_mark(LOOP_CLIENT_MDNS, systimer_get_us());
        modules_tick(now_us);
        looptime_mark(LOOP_CLIENT_MODULES, systimer_get_us());
        nvs_tick(now_us);
        looptime_mark(LOOP_CLIENT_NVS, systimer_get_us());
        wifi_os_adapter_poll();
        looptime_mark(LOOP_CLIENT_WIFI_POLL, systimer_get_us());
        wifi_poll_rx_traffic();
        looptime_mark(LOOP_CLIENT_RX, systimer_get_us());
        shell_tick();
        looptime_mark(LOOP_CLIENT_SHELL, systimer_get_us());
        task_yield();
        wifi_os_adapter_watch_task();
        now_us = systimer_get_us();
        looptime_mark(LOOP_CLIENT_YIELD, now_us);
        looptime_iter_end(now_us);

        loop_report_t rep;
        if (looptime_take_report(now_us, &rep))
        {
            looptime_print_report(&rep);
        }
    }
}
