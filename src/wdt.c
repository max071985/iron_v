#include "wdt.h"
#include "io_constants.h"
#include "utils.h"
#include "interrupt.h"
#include "regs/lp_aon.h"
#include "regs/efuse.h"

static wdt_supervisor_t g_wdt_supervisor = {
    .feed_interval_ms = 0,
    .feed_count = 0,
    .last_epoch_feeds = 0,
    .epoch_count = 0,
    .max_feeds_per_epoch = WDT_MAX_FEEDS_PER_EPOCH,
    .timg0_timeout_ticks = 0,
    .active = 0,
    .total_feed_count = 0
};

static uint64_t g_wdt_epoch_start_ticks = 0;
static uint64_t g_wdt_last_feed_ticks = 0;
static uint64_t g_wdt_progress_us = 0;    /* last main-loop iteration (boot counts from wdt_init) */

static inline uint64_t wdt_get_systimer_ticks(void)
{
    return systimer_get_ticks();
}

/* RTC watchdog (RWDT) as a backup that needs no PLL. Register sequence and values as in ESP-IDF v5.4:
 * wdt_hal_init(), wdt_hal_config_stage() and wdt_hal_enable() (components/hal/wdt_hal_iram.c and
 * components/hal/esp32c6/include/hal/lpwdt_ll.h). Stages as in its esp_restart_noos()
 * (components/esp_system/port/soc/esp32c6/system_internal.c): first a core reset, which keeps the
 * LP_AON store registers, then a reset that includes the LP system if the first one did not help. */
static void wdt_rtc_start(void)
{
    uint32_t delay_sel = (*EFUSE_RD_REPEAT_DATA1_REG & EFUSE_RD_REPEAT_DATA1_WDT_DELAY_SEL_M) >>
                         EFUSE_RD_REPEAT_DATA1_WDT_DELAY_SEL_S;
    uint32_t cfg = LP_WDT_WDTCONFIG0_WDT_STG0_V((uint32_t)WDT_ACTION_RESET_SYSTEM) |
                   LP_WDT_WDTCONFIG0_WDT_STG1_V(WDT_RTC_ACTION_RESET_RTC) |
                   LP_WDT_WDTCONFIG0_WDT_CPU_RESET_LENGTH_V(WDT_RTC_RESET_LENGTH) |
                   LP_WDT_WDTCONFIG0_WDT_SYS_RESET_LENGTH_V(WDT_RTC_RESET_LENGTH) |
                   LP_WDT_WDTCONFIG0_WDT_PROCPU_RESET_EN_M |
                   LP_WDT_WDTCONFIG0_WDT_PAUSE_IN_SLP_M;

    *RTC_WDT_WPROTECT_REG = TIMG_WDT_WKEY;
    FENCE();
    /* Off, the ROM's flash boot mode included (TRM §15.2.2.4). It may still be counting from before a
     * software reset, which does not reach the LP system. */
    *RTC_WDT_CONFIG0_REG = 0;
    FENCE();
    *LP_WDT_CONFIG1_REG = wdt_rtc_stage0_hold(WDT_RTC_TIMEOUT_TICKS, delay_sel);
    *LP_WDT_CONFIG2_REG = WDT_RTC_TIMEOUT_TICKS;
    *RTC_WDT_CONFIG0_REG = cfg;
    FENCE();
    *LP_WDT_WDTFEED_REG = LP_WDT_WDTFEED_RTC_WDT_FEED_M;
    FENCE();
    *RTC_WDT_CONFIG0_REG = cfg | LP_WDT_WDTCONFIG0_WDT_EN_M;
    FENCE();
    *RTC_WDT_WPROTECT_REG = 0;
    FENCE();
}

/* Every feed of TIMG0 goes through here, so the two watchdogs cannot be fed apart */
static void wdt_feed_hw(void)
{
    *TIMG0_WDTWPROTECT = TIMG_WDT_WKEY;
    FENCE();
    *TIMG0_WDTFEED = 1;
    FENCE();
    lp_wdt_feed();
}

void wdt_init(uint32_t timeout_ms)
{
    /* Apply default timeout if 0 provided */
    if (timeout_ms == 0)
    {
        timeout_ms = WDT_DEFAULT_TIMEOUT_MS;
    }

    /* 1. Stop Super Watchdog (SWD) to prevent analog domain resets (TRM §15.3) */
    *RTC_WDT_SWD_WPROTECT_REG = TIMG_WDT_WKEY;
    FENCE();
    *RTC_WDT_SWD_CONFIG_REG |= LP_WDT_SWD_CONF_SWD_DISABLE_M;
    FENCE();
    *RTC_WDT_SWD_WPROTECT_REG = 0;
    FENCE();

    /* 2. RTC watchdog: from the ROM's flash boot protection to the backup of TIMG0 */
    wdt_rtc_start();

    /* 3. Stop TIMG1 watchdog to prevent conflicting resets */
    *TIMG1_WDTWPROTECT = TIMG_WDT_WKEY;
    FENCE();
    *TIMG1_WDTCONFIG0 = TIMG1_WDTCONFIG0_WDT_CONF_UPDATE_EN_M;
    FENCE();
    *TIMG1_WDTWPROTECT = 0;
    FENCE();

    /* 4. Stop TIMG0 Flash Boot Mode and clear boot state (TRM §15.2.2.4) */
    *TIMG0_WDTWPROTECT = TIMG_WDT_WKEY;
    FENCE();
    *TIMG0_WDTCONFIG0 = TIMG0_WDTCONFIG0_WDT_CONF_UPDATE_EN_M;
    FENCE();

    /* 5. Configure TIMG0 WDT functional clock in PCR (PLL_F80M_CLK @ 80 MHz, TRM §8.4) */
    *PCR_TIMERGROUP0_WDT_CLK_CONF_REG = (1U << PCR_TIMERGROUP0_WDT_CLK_CONF_TG0_WDT_CLK_SEL_S) |
                                        PCR_TIMERGROUP0_WDT_CLK_CONF_TG0_WDT_CLK_EN_M;
    FENCE();

    /* 6. Configure TIMG0 MWDT Prescaler (80 MHz / 80 = 1 MHz tick rate = 1 us/tick) */
    *TIMG0_WDTCONFIG1_REG = (WDT_PRESCALER_DIV << TIMG0_WDTCONFIG1_WDT_CLK_PRESCALE_S) |
                            TIMG0_WDTCONFIG1_WDT_DIVCNT_RST_M;
    FENCE();

    /* 7. Configure Stage 0 timeout hold cycles */
    uint32_t timeout_ticks = timeout_ms * WDT_TICKS_PER_MS;
    g_wdt_supervisor.timg0_timeout_ticks = timeout_ticks;
    *TIMG0_WDTCONFIG2_REG = timeout_ticks;
    FENCE();

    /* 8. Configure Stage 0 action and enable MWDT
     * Setting TIMG0_WDTCONFIG0_WDT_CONF_UPDATE_EN_M latches all WDTCONFIG registers.
     * TIMG0_WDTCONFIG0_WDT_FLASHBOOT_MOD_EN_M is 0 (flash boot mode terminated).
     */
    uint32_t wdt_cfg = TIMG0_WDTCONFIG0_WDT_EN_M |
                       (WDT_ACTION_RESET_SYSTEM << TIMG0_WDTCONFIG0_WDT_STG0_S) |
                       TIMG0_WDTCONFIG0_WDT_PROCPU_RESET_EN_M |
                       (WDT_RESET_LENGTH_CYCLES << TIMG0_WDTCONFIG0_WDT_SYS_RESET_LENGTH_S) |
                       TIMG0_WDTCONFIG0_WDT_CONF_UPDATE_EN_M;
    *TIMG0_WDTCONFIG0 = wdt_cfg;
    FENCE();

    /* 9. Initial reload/feed and leave write protection unlocked for reliable servicing */
    *TIMG0_WDTFEED = 1;
    FENCE();
    *TIMG0_WDTWPROTECT = TIMG_WDT_WKEY;
    FENCE();

    uint64_t now = wdt_get_systimer_ticks();
    g_wdt_epoch_start_ticks = now;
    g_wdt_last_feed_ticks = now;
    g_wdt_progress_us = systimer_get_us();

    g_wdt_supervisor.feed_interval_ms = timeout_ms;
    g_wdt_supervisor.feed_count = 1;
    g_wdt_supervisor.last_epoch_feeds = 0;
    g_wdt_supervisor.epoch_count = 0;
    g_wdt_supervisor.max_feeds_per_epoch = WDT_MAX_FEEDS_PER_EPOCH;
    g_wdt_supervisor.active = 1;
    g_wdt_supervisor.total_feed_count = 1;

    uart_puts("[WDT] Active windowed epoch supervisor armed (TIMG0 MWDT, SYSTIMER epoch 1000ms; RTC WDT backup 20 s).\r\n");
}

void wdt_feed(void)
{
    if (!g_wdt_supervisor.active) return;

    wdt_feed_hw();

    if (g_wdt_supervisor.feed_count < g_wdt_supervisor.max_feeds_per_epoch)
    {
        g_wdt_supervisor.feed_count++;
    }
    g_wdt_supervisor.total_feed_count++;
    g_wdt_last_feed_ticks = wdt_get_systimer_ticks();
}

void wdt_supervisor_tick(void)
{
    if (!g_wdt_supervisor.active) return;

    uint64_t current_ticks = wdt_get_systimer_ticks();

    /* 1. Check if 1-second supervisory clock epoch has elapsed */
    if (current_ticks - g_wdt_epoch_start_ticks >= WDT_EPOCH_PERIOD_TICKS)
    {
        /* Check if minimum liveness feed requirement was satisfied during epoch */
        if (g_wdt_supervisor.feed_count >= WDT_MIN_FEEDS_PER_EPOCH)
        {
            /* Healthy epoch: refresh the hardware watchdogs */
            wdt_feed_hw();
            g_wdt_last_feed_ticks = current_ticks;
            g_wdt_supervisor.total_feed_count++;
        }

        /* Snapshot current epoch feeds and reset counter to zero for next epoch */
        g_wdt_supervisor.last_epoch_feeds = g_wdt_supervisor.feed_count;
        g_wdt_supervisor.feed_count = 0;
        g_wdt_supervisor.epoch_count++;
        g_wdt_epoch_start_ticks = current_ticks;
    }
    /* 2. Check periodic feed interval within active epoch */
    else if (current_ticks - g_wdt_last_feed_ticks >= WDT_FEED_INTERVAL_TICKS)
    {
        wdt_feed();
    }
}

void wdt_report_progress(void)
{
    g_wdt_progress_us = systimer_get_us();
}

void wdt_feed_if_progressing(void)
{
    if (wdt_progress_recent(systimer_get_us(), g_wdt_progress_us))
    {
        wdt_feed();
    }
}

void wdt_disable(void)
{
    *TIMG0_WDTWPROTECT = TIMG_WDT_WKEY;
    FENCE();
    *TIMG0_WDTCONFIG0 &= ~TIMG0_WDTCONFIG0_WDT_EN_M;
    *TIMG0_WDTCONFIG0 |= TIMG0_WDTCONFIG0_WDT_CONF_UPDATE_EN_M;
    FENCE();
    *TIMG0_WDTWPROTECT = 0;
    FENCE();
    g_wdt_supervisor.active = 0;

    lp_wdt_disable();
}

void wdt_enable(void)
{
    *TIMG0_WDTWPROTECT = TIMG_WDT_WKEY;
    FENCE();
    *TIMG0_WDTCONFIG0 |= TIMG0_WDTCONFIG0_WDT_EN_M | TIMG0_WDTCONFIG0_WDT_CONF_UPDATE_EN_M;
    *TIMG0_WDTFEED = 1;
    FENCE();
    *TIMG0_WDTWPROTECT = 0;
    FENCE();
    g_wdt_supervisor.active = 1;
    g_wdt_epoch_start_ticks = wdt_get_systimer_ticks();
    g_wdt_last_feed_ticks = g_wdt_epoch_start_ticks;
    g_wdt_supervisor.feed_count = 1;

    lp_wdt_enable();
}

void lp_wdt_feed(void)
{
    *RTC_WDT_WPROTECT_REG = TIMG_WDT_WKEY;
    FENCE();
    *LP_WDT_WDTFEED_REG = LP_WDT_WDTFEED_RTC_WDT_FEED_M;
    FENCE();
    *RTC_WDT_SWD_WPROTECT_REG = TIMG_WDT_WKEY;
    FENCE();
    *RTC_WDT_SWD_CONFIG_REG |= LP_WDT_SWD_CONF_SWD_FEED_M;
    FENCE();
    *RTC_WDT_SWD_WPROTECT_REG = 0;
    *RTC_WDT_WPROTECT_REG = 0;
    FENCE();
}

void lp_wdt_disable(void)
{
    /* 1. Disable Super Watchdog (SWD) */
    *RTC_WDT_SWD_WPROTECT_REG = TIMG_WDT_WKEY;
    FENCE();
    *RTC_WDT_SWD_CONFIG_REG |= LP_WDT_SWD_CONF_SWD_DISABLE_M;
    FENCE();
    *RTC_WDT_SWD_WPROTECT_REG = 0;
    FENCE();

    /* 2. Disable RTC Watchdog */
    *RTC_WDT_WPROTECT_REG = TIMG_WDT_WKEY;
    FENCE();
    *RTC_WDT_CONFIG0_REG &= ~LP_WDT_WDTCONFIG0_WDT_EN_M;
    FENCE();
    *RTC_WDT_WPROTECT_REG = 0;
    FENCE();
}

void lp_wdt_enable(void)
{
    *RTC_WDT_WPROTECT_REG = TIMG_WDT_WKEY;
    FENCE();
    *LP_WDT_WDTFEED_REG = LP_WDT_WDTFEED_RTC_WDT_FEED_M;
    FENCE();
    *RTC_WDT_CONFIG0_REG |= LP_WDT_WDTCONFIG0_WDT_EN_M;   /* stages and timeouts: still as wdt_init() left them */
    FENCE();
    *RTC_WDT_WPROTECT_REG = 0;
    FENCE();
}

void wdt_restart_system(void)
{
    (void)interrupt_global_save_and_disable();
    lp_wdt_feed();   /* keeps counting through the reset: the next boot gets the whole timeout */
    *LP_AON_SYS_CFG_REG |= LP_AON_SYS_CFG_HPSYS_SW_RESET_M;
    while (1)
    {
        asm volatile("wfi");
    }
}

void wdt_get_status(wdt_supervisor_t *status)
{
    if (!status) return;
    *status = g_wdt_supervisor;
}

soc_reset_cause_t wdt_get_reset_cause(void)
{
    return (soc_reset_cause_t)(*LP_CLKRST_RESET_CAUSE_REG & LP_CLKRST_RESET_CAUSE_RESET_CAUSE_M);
}

const char *wdt_get_reset_cause_desc(soc_reset_cause_t cause)
{
    switch (cause)
    {
        case RESET_CAUSE_CHIP_POWER_ON:   return "Power-On / Chip Reset";
        case RESET_CAUSE_SW_SYSTEM:       return "Software System Reset";
        case RESET_CAUSE_DEEP_SLEEP:      return "Deep-Sleep Wakeup Reset";
        case RESET_CAUSE_MWDT0_CORE:      return "MWDT0 Core Reset";
        case RESET_CAUSE_MWDT1_CORE:      return "MWDT1 Core Reset";
        case RESET_CAUSE_RWDT_CORE:       return "RWDT Core Reset";
        case RESET_CAUSE_MWDT0_CPU:       return "MWDT0 CPU Reset";
        case RESET_CAUSE_SW_CPU:          return "Software CPU Reset";
        case RESET_CAUSE_RWDT_CPU:        return "RWDT CPU Reset";
        case RESET_CAUSE_BROWNOUT:        return "Brownout Reset";
        case RESET_CAUSE_RWDT_SYSTEM:     return "RWDT System Reset";
        case RESET_CAUSE_MWDT1_CPU:       return "MWDT1 CPU Reset";
        case RESET_CAUSE_SUPER_WATCHDOG:  return "Super Watchdog (SWD) Reset";
        case RESET_CAUSE_EFUSE_CRC:       return "eFuse CRC Reset";
        case RESET_CAUSE_USB_UART:        return "USB Serial/UART Reset";
        case RESET_CAUSE_USB_JTAG:        return "USB JTAG Reset";
        default:                          return "Unknown Reset Source";
    }
}
