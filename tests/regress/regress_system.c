/* Regression tests: crash record, crash loop delay, RTC watchdog timeout, OTA commands */

/* Compile check: gpio.h before the headers that include regs/pcr.h, regs/gpio.h and regs/io_mux.h
 * (it defined the same names again; an error under -Werror). Keep these three first. */
#include "gpio.h"
#include "systimer.h"
#include "io_constants.h"

#include "regress.h"
#include "string.h"
#include "shell.h"
#include "power.h"
#include "wdt.h"
#include "ota.h"
#include "modem.h"

#define SYS_MCAUSE_ILLEGAL      2U
#define SYS_PC                  0x42001234U
#define SYS_RA                  0x42005678U

static void sys_clear_store(uint32_t fill)
{
    (void)power_write_retained_store(POWER_CRASH_STORE_PC, fill);
    (void)power_write_retained_store(POWER_CRASH_STORE_RA, fill);
    (void)power_write_retained_store(POWER_CRASH_STORE_INFO, fill);
    power_mock_crash_reboot();
}

/* A panic looked like a normal restart */
static void test_crash_record(void)
{
    power_crash_t crash;
    system_health_telemetry_t h;

    sys_clear_store(0U);
    REGRESS_ASSERT(!power_crash_take(&crash), "cleared registers are no crash");
    sys_clear_store(0xFFFFFFFFU);
    REGRESS_ASSERT(!power_crash_take(&crash), "registers full of ones are no crash");
    shell_get_health_telemetry(&h);
    REGRESS_ASSERT((shell_health_problems(&h) & SHELL_HEALTH_CRASH) == 0U, "no crash in health");

    sys_clear_store(0U);
    uint32_t others[POWER_AON_STORE_COUNT];
    for (uint32_t i = 0U; i < POWER_AON_STORE_COUNT; i++)
    {
        others[i] = power_read_retained_store(i);
    }
    REGRESS_ASSERT(power_crash_save(SYS_MCAUSE_ILLEGAL, SYS_PC, SYS_RA) == 1U, "first crash");
    for (uint32_t i = 0U; i < POWER_CRASH_STORE_INFO; i++)
    {
        REGRESS_ASSERT(power_read_retained_store(i) == others[i], "STORE0 to STORE4 are not touched");
    }
    REGRESS_ASSERT(power_read_retained_store(5U) > 0x4000U, "the ROM must not take the record for a wake stub");
    REGRESS_ASSERT(power_read_retained_store(8U) == others[8] && power_read_retained_store(9U) == others[9],
                   "STORE8 and STORE9 are not touched");

    power_mock_crash_reboot();
    REGRESS_ASSERT(power_crash_take(&crash), "crash reported at the next boot");
    REGRESS_ASSERT(crash.pc == SYS_PC && crash.ra == SYS_RA && crash.cause == SYS_MCAUSE_ILLEGAL &&
                   !crash.interrupt && crash.count == 1U, "crash fields");
    shell_get_health_telemetry(&h);
    REGRESS_ASSERT((shell_health_problems(&h) & SHELL_HEALTH_CRASH) != 0U && h.crash_pc == SYS_PC &&
                   h.crash_ra == SYS_RA, "health fails with the crash PC");

    power_mock_crash_reboot();
    REGRESS_ASSERT(power_read_retained_store(5U) > 0x4000U, "nor after it was reported");
    REGRESS_ASSERT(!power_crash_take(&crash) && !power_crash_last(NULL), "reported once, not after the next restart");

    REGRESS_ASSERT(power_crash_save(0x80000007U, 0U, 0U) == 2U, "interrupt panic counted");
    power_mock_crash_reboot();
    REGRESS_ASSERT(power_crash_take(&crash) && crash.interrupt && crash.cause == 7U && crash.pc == 0U, "interrupt flag");
    (void)power_crash_save(POWER_CRASH_NO_FRAME, 0U, 0U);
    power_mock_crash_reboot();
    REGRESS_ASSERT(power_crash_take(&crash) && crash.cause == POWER_CRASH_NO_FRAME, "panic without a frame");
    (void)power_crash_save(0x7FFFFFFFU, 0U, 0U);
    power_mock_crash_reboot();
    REGRESS_ASSERT(power_crash_take(&crash) && crash.cause == POWER_CRASH_CAUSE_MASK && !crash.interrupt &&
                   crash.count == 4U, "a large cause does not reach the other fields");

    /* Every single flipped bit makes the record invalid */
    for (uint32_t bit = 0U; bit < 96U; bit++)
    {
        sys_clear_store(0U);
        (void)power_crash_save(SYS_MCAUSE_ILLEGAL, SYS_PC, SYS_RA);
        uint32_t idx = POWER_CRASH_STORE_INFO + bit / 32U;
        (void)power_write_retained_store(idx, power_read_retained_store(idx) ^ (1U << (bit % 32U)));
        REGRESS_ASSERT(!power_crash_take(&crash), "damaged record ignored");
    }
    sys_clear_store(0U);
}

/* A crash at every boot restarted at full rate forever */
static void test_crash_loop_delay(void)
{
    static const uint32_t want_ms[] = { 3000U, 3000U, 3000U, 3000U, 6000U, 12000U, 24000U, 48000U, 60000U, 60000U };
    for (uint32_t i = 0U; i < sizeof(want_ms) / sizeof(want_ms[0]); i++)
    {
        REGRESS_ASSERT(power_crash_delay_ms(i) == want_ms[i], "delay grows and is capped");
    }
    REGRESS_ASSERT(power_crash_delay_ms(UINT32_MAX) == POWER_CRASH_DELAY_MAX_MS, "delay cap");

    sys_clear_store(0U);
    uint32_t count = 0U;
    for (uint32_t i = 0U; i < 300U; i++)
    {
        count = power_crash_save(SYS_MCAUSE_ILLEGAL, SYS_PC, SYS_RA);
        power_mock_crash_reboot();
        (void)power_crash_take(NULL);
        power_crash_tick(POWER_CRASH_STABLE_US - 1ULL);
    }
    REGRESS_ASSERT(count == POWER_CRASH_COUNT_MASK, "count saturates and survives short runs");

    power_crash_tick(POWER_CRASH_STABLE_US);
    REGRESS_ASSERT(power_crash_last(NULL), "health still shows the crash of this boot");
    REGRESS_ASSERT(power_crash_save(SYS_MCAUSE_ILLEGAL, SYS_PC, SYS_RA) == 1U, "a stable run ends the row");
    power_crash_tick(POWER_CRASH_STABLE_US + 1ULL);
    REGRESS_ASSERT(power_read_retained_store(POWER_CRASH_STORE_INFO) != 0U, "cleared once per boot only");
    sys_clear_store(0U);
}

/* The backup must not fire before TIMG0, whatever the slow clock's tolerance */
static void test_rtc_watchdog_timeout(void)
{
    REGRESS_ASSERT(WDT_RTC_TIMEOUT_TICKS == 2720000U, "20 s of a 136 kHz clock");
    for (uint32_t sel = 0U; sel < 4U; sel++)
    {
        uint32_t ticks = wdt_rtc_stage0_hold(WDT_RTC_TIMEOUT_TICKS, sel) << (1U + sel);
        REGRESS_ASSERT(ticks <= WDT_RTC_TIMEOUT_TICKS && ticks > WDT_RTC_TIMEOUT_TICKS - 32U, "eFuse multiplier undone");
        REGRESS_ASSERT((uint64_t)ticks * 1000U / (2U * WDT_RTC_CLK_HZ) >= 9900U, "above TIMG0 with a clock twice as fast");
    }
    REGRESS_ASSERT(WDT_DEFAULT_TIMEOUT_MS == 5000U, "the TIMG0 timeout the margin is computed for");
}

/* `ota switch` promised new firmware after a reboot, but the ROM always loads Slot 0 */
static void test_ota_commands_refuse(void)
{
    char sw[] = "ota switch 1";
    char rb[] = "ota rollback";
    ota_status_report_t rep;
    ota_mock_reset();
    (void)ota_init();
    (void)ota_get_status(&rep);
    uint32_t seq = rep.active_seq;
    shell_execute(sw);
    shell_execute(rb);
    (void)ota_get_status(&rep);
    REGRESS_ASSERT(rep.active_slot == OTA_SLOT_0 && rep.active_seq == seq && rep.flash_writes == 0U,
                   "the shell commands leave the records alone");
}

/* The radio kept the last run's receive descriptors over a restart, which damaged the Wi-Fi heap */
static void test_radio_reset_once(void)
{
    (void)modem_init();
    REGRESS_ASSERT(modem_mock_radio_resets() == 1U, "the first init resets the radio");
    (void)modem_init();
    REGRESS_ASSERT(modem_mock_radio_resets() == 1U, "a later init leaves a running radio alone");
}

void regress_system(void)
{
    printf("  [TEST] regressions: system...\n");
    test_crash_record();
    test_crash_loop_delay();
    test_rtc_watchdog_timeout();
    test_ota_commands_refuse();
    test_radio_reset_once();
}
