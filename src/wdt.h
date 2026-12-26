#ifndef WDT_H
#define WDT_H

#include <stdint.h>
#include <stdbool.h>
#include "regs/systimer.h"

/* Watchdog register unlock key (TRM §15.2.2.3) */
#define WDT_UNLOCK_KEY                  0x50D83AA1U

/* Watchdog timing and configuration defaults */
#define WDT_DEFAULT_TIMEOUT_MS          5000U
#define WDT_PRESCALER_DIV               80U     /* 80 MHz APB / 80 = 1 MHz (1 us tick) */
#define WDT_TICKS_PER_MS                1000U   /* 1000 ticks per ms at 1 MHz */
#define WDT_RESET_LENGTH_CYCLES         3U      /* Reset pulse duration: 32 clock cycles */

/* RTC watchdog (RWDT): backup for TIMG0, whose clock comes from the PLL. It counts RTC_SLOW_CLK, by
 * default the internal RC oscillator, nominally 136 kHz (ESP-IDF v5.4, components/soc/esp32c6/include/
 * soc/clk_tree_defs.h: SOC_CLK_RC_SLOW_FREQ_APPROX) and neither trimmed nor calibrated here. The
 * timeout is far enough above TIMG0's 5 s that TIMG0 fires first even with that clock at twice its
 * nominal rate. */
#define WDT_RTC_TIMEOUT_MS              20000U
#define WDT_RTC_CLK_HZ                  136000U
#define WDT_RTC_TIMEOUT_TICKS           (WDT_RTC_TIMEOUT_MS / 1000U * WDT_RTC_CLK_HZ)
#define WDT_RTC_ACTION_RESET_RTC        4U      /* RWDT only: system reset, the LP system included */
#define WDT_RTC_RESET_LENGTH            7U      /* 3.2 us, as ESP-IDF's wdt_hal_init() */

/* Stage 0 of the RWDT only: the hardware shifts the hold value left by 1 + eFuse WDT_DELAY_SEL
 * (TRM §15.2.2.2) */
static inline uint32_t wdt_rtc_stage0_hold(uint32_t ticks, uint32_t efuse_delay_sel)
{
    return ticks >> (1U + (efuse_delay_sel & 3U));
}

#include "systimer.h"

/* Watchdog supervision epoch and window boundaries */
#define WDT_EPOCH_PERIOD_MS             1000U   /* 1-second supervisory epoch */
#define WDT_EPOCH_PERIOD_TICKS          (WDT_EPOCH_PERIOD_MS * SYSTIMER_TICKS_PER_MS)

#define WDT_FEED_INTERVAL_MS            500U    /* Periodic feed interval within epoch (500 ms) */
#define WDT_FEED_INTERVAL_TICKS         (WDT_FEED_INTERVAL_MS * SYSTIMER_TICKS_PER_MS)

#define WDT_MIN_FEEDS_PER_EPOCH         1U      /* Minimum feeds required to maintain liveness */
#define WDT_MAX_FEEDS_PER_EPOCH         20U     /* Maximum allowed feeds per epoch (anti-spamming limit) */

/* Blocking waits stop feeding once the main loop has not completed an iteration for this long:
 * far above scans, joins, PHY calibration, flash erases and the on-target tests */
#define WDT_PROGRESS_LIMIT_US           60000000ULL

static inline bool wdt_progress_recent(uint64_t now_us, uint64_t last_progress_us)
{
    return (now_us - last_progress_us) < WDT_PROGRESS_LIMIT_US;
}

/* A task that waits for work in one known place marks every pass there; round-robin lets it run on
 * every main-loop iteration, so an idle task marks all the time. Blocked: no mark for
 * WDT_TASK_LIMIT_US of main-loop time. A long iteration counts as WDT_TASK_STEP_MAX_US only,
 * because the task cannot run during it. */
#define WDT_TASK_LIMIT_US               60000000ULL
#define WDT_TASK_STEP_MAX_US            10000ULL

typedef struct {
    uint32_t marks;
    uint64_t last_us;
    uint64_t silent_us;
} wdt_task_watch_t;

static inline bool wdt_task_blocked(wdt_task_watch_t *w, uint32_t marks, uint64_t now_us)
{
    uint64_t step_us = now_us - w->last_us;
    w->last_us = now_us;
    if (marks != w->marks)
    {
        w->marks = marks;
        w->silent_us = 0ULL;
        return false;
    }
    w->silent_us += (step_us < WDT_TASK_STEP_MAX_US) ? step_us : WDT_TASK_STEP_MAX_US;
    return w->silent_us >= WDT_TASK_LIMIT_US;
}

/* Watchdog stage timeout actions (TRM Table 15.2-1) */
typedef enum {
    WDT_ACTION_NO_EFFECT    = 0,
    WDT_ACTION_INTERRUPT    = 1,
    WDT_ACTION_RESET_CPU    = 2,
    WDT_ACTION_RESET_SYSTEM = 3
} wdt_stage_action_t;

/* Silicon reset causes recorded in LP_CLKRST_RESET_CAUSE_REG (TRM Table 8.1-1) */
typedef enum {
    RESET_CAUSE_CHIP_POWER_ON   = 0x01,
    RESET_CAUSE_SW_SYSTEM       = 0x03,
    RESET_CAUSE_DEEP_SLEEP      = 0x05,
    RESET_CAUSE_MWDT0_CORE      = 0x07,
    RESET_CAUSE_MWDT1_CORE      = 0x08,
    RESET_CAUSE_RWDT_CORE       = 0x09,
    RESET_CAUSE_MWDT0_CPU       = 0x0B,
    RESET_CAUSE_SW_CPU          = 0x0C,
    RESET_CAUSE_RWDT_CPU        = 0x0D,
    RESET_CAUSE_BROWNOUT        = 0x0F,
    RESET_CAUSE_RWDT_SYSTEM     = 0x10,
    RESET_CAUSE_MWDT1_CPU       = 0x11,
    RESET_CAUSE_SUPER_WATCHDOG  = 0x12,
    RESET_CAUSE_EFUSE_CRC       = 0x14,
    RESET_CAUSE_USB_UART        = 0x15,
    RESET_CAUSE_USB_JTAG        = 0x16
} soc_reset_cause_t;

typedef struct {
    uint32_t feed_interval_ms;      /* Hardware timeout in ms (e.g. 5000 ms) */
    uint32_t feed_count;            /* Feeds recorded in active clock epoch (resets to 0 each epoch) */
    uint32_t last_epoch_feeds;       /* Snapshot of feeds completed in previous epoch */
    uint32_t epoch_count;           /* Total elapsed 1-second supervisory epochs (uptime seconds) */
    uint32_t max_feeds_per_epoch;   /* Maximum allowable feeds per epoch */
    uint32_t timg0_timeout_ticks;   /* Hardware timeout ticks */
    uint8_t  active;                /* Supervisor state flag */
    uint32_t total_feed_count;      /* Monotonic cumulative feeds across all epochs */
} wdt_supervisor_t;

/* Initialize multi-tier watchdog supervisor with windowed epoch tracking */
void wdt_init(uint32_t timeout_ms);

/* Reload TIMG0 and the RTC watchdog and count the feed in the current epoch */
void wdt_feed(void);

/* Periodic supervisor tick to service watchdogs, advance epochs, and maintain liveness */
void wdt_supervisor_tick(void);

/* Main loop only, once per iteration */
void wdt_report_progress(void);

/* For wait loops that may never end: feed the watchdogs only while the main loop progresses */
void wdt_feed_if_progressing(void);

/* Temporarily disable watchdog hardware timer */
void wdt_disable(void);

/* Re-enable watchdog hardware timer */
void wdt_enable(void);

/* RTC watchdog alone (TRM §15.2). wdt_feed(), wdt_disable() and wdt_enable() include it. The super
 * watchdog (§15.3) stays off. */
void lp_wdt_feed(void);
void lp_wdt_disable(void);
void lp_wdt_enable(void);

/* Software system reset, also the end of a panic; flush the console first */
void wdt_restart_system(void) __attribute__((noreturn));

/* Query supervisor telemetry */
void wdt_get_status(wdt_supervisor_t *status);

/* Query hardware reset cause register */
soc_reset_cause_t wdt_get_reset_cause(void);

/* Get human-readable reset cause description */
const char *wdt_get_reset_cause_desc(soc_reset_cause_t cause);

#endif // WDT_H
