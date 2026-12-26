/*
 * src/power.c
 *
 * ESP32-C6 Low-Power SRAM Shared Mailbox, Retention & Sleep State Machine
 * TRM Chapter 3 (§3.7.1 Memory Access) & Chapter 12 (§12.4.2 PMU)
 *
 * Implements bidirectional communication with the LP core coprocessor via
 * retained LP SRAM mailbox (0x50003000), the power mode record, retained
 * scratchpad register access and the crash record.
 */

#include "power.h"
#include "lp_core.h"
#include "string.h"

/* ========================================================================= */
/* Subsystem Internal State Tracking                                         */
/* ========================================================================= */
static power_mode_t s_power_mode = PM_STATE_ACTIVE;
static bool s_power_initialized = false;
static uint32_t s_last_cmd = LP_CMD_NONE;
static uint32_t s_last_ack = LP_CMD_NONE;

/* ========================================================================= */
/* Hardware vs Host Unit-Testing Emulation Abstraction                       */
/* ========================================================================= */
#if defined(__riscv)

static inline void power_fence(void)
{
    asm volatile("fence rw, rw" ::: "memory");
}

static inline volatile lp_shared_mailbox_t *mailbox_ptr(void)
{
    return (volatile lp_shared_mailbox_t *)LP_MAILBOX_BASE;
}

#else

/* Host Emulation Environment */
static lp_shared_mailbox_t s_mock_mailbox;
static uint32_t s_mock_aon_store[POWER_AON_STORE_COUNT];

static inline void power_fence(void)
{
    __sync_synchronize();
}

static inline volatile lp_shared_mailbox_t *mailbox_ptr(void)
{
    return (volatile lp_shared_mailbox_t *)&s_mock_mailbox;
}

#endif /* __riscv */

/* ========================================================================= */
/* Power Subsystem Implementation                                            */
/* ========================================================================= */

int power_init(void)
{
    s_power_mode = PM_STATE_ACTIVE;
    s_last_cmd = LP_CMD_NONE;
    s_last_ack = LP_CMD_NONE;

    int mb_res = power_mailbox_init();
    if (mb_res != POWER_OK)
    {
        return mb_res;
    }

    s_power_initialized = true;
    return POWER_OK;
}

int power_mailbox_init(void)
{
    volatile lp_shared_mailbox_t *mb = mailbox_ptr();
    if (mb == NULL)
    {
        return POWER_ERR_NULL_PTR;
    }

    mb->magic               = LP_MAILBOX_MAGIC;
    mb->hp_to_lp_cmd        = LP_CMD_NONE;
    mb->lp_to_hp_ack        = LP_CMD_NONE;
    mb->wake_reason         = LP_WAKE_REASON_NONE;
    mb->periodic_wake_count = 0U;
    mb->sensor_telemetry_raw = 0U;
    mb->atomic_lock         = 0U;

    power_fence();
    return POWER_OK;
}

volatile lp_shared_mailbox_t *power_get_mailbox(void)
{
    return mailbox_ptr();
}

int power_send_cmd(uint32_t cmd, uint32_t timeout_cycles)
{
    if (cmd == LP_CMD_NONE)
    {
        return POWER_ERR_INVALID_CMD;
    }

    if (!lp_core_is_running())
    {
        return POWER_ERR_LP_NOT_RUNNING;
    }

    volatile lp_shared_mailbox_t *mb = mailbox_ptr();
    if (mb == NULL)
    {
        return POWER_ERR_NULL_PTR;
    }

#if defined(__riscv)
    /* Clear acknowledge and set command */
    mb->lp_to_hp_ack = LP_CMD_NONE;
    mb->hp_to_lp_cmd = cmd;
    power_fence();

    /* Trigger LP core coprocessor */
    lp_core_trigger_lp();

    /* Poll for acknowledgment with cycle timeout */
    for (uint32_t cycle = 0U; cycle < timeout_cycles; cycle++)
    {
        power_fence();
        uint32_t ack = mb->lp_to_hp_ack;
        if (ack == cmd)
        {
            s_last_cmd = cmd;
            s_last_ack = ack;
            return POWER_OK;
        }
        if ((ack & LP_ACK_ERROR_FLAG) != 0U)
        {
            s_last_cmd = cmd;
            s_last_ack = ack;
            return POWER_ERR_INVALID_CMD;
        }
        asm volatile("nop");
    }

    return POWER_ERR_TIMEOUT;

#else
    /* Host Mock Emulation */
    (void)timeout_cycles;
    if (cmd == LP_CMD_SAMPLE_TELEMETRY)
    {
        mb->periodic_wake_count++;
        mb->sensor_telemetry_raw = LP_TELEMETRY_HEADER_MASK | (mb->periodic_wake_count & 0xFFFFU);
        mb->lp_to_hp_ack = cmd;
        mb->hp_to_lp_cmd = LP_CMD_NONE;
        s_last_cmd = cmd;
        s_last_ack = cmd;
        return POWER_OK;
    }
    else if (cmd == LP_CMD_ENTER_SLEEP || cmd == LP_CMD_RESET_STATS)
    {
        mb->lp_to_hp_ack = cmd;
        mb->hp_to_lp_cmd = LP_CMD_NONE;
        s_last_cmd = cmd;
        s_last_ack = cmd;
        return POWER_OK;
    }
    return POWER_ERR_INVALID_CMD;
#endif
}

int power_sample_telemetry(uint32_t *out_telemetry, uint32_t timeout_cycles)
{
    if (out_telemetry == NULL)
    {
        return POWER_ERR_NULL_PTR;
    }

    int res = power_send_cmd(LP_CMD_SAMPLE_TELEMETRY, timeout_cycles);
    if (res != POWER_OK)
    {
        return res;
    }

    volatile lp_shared_mailbox_t *mb = mailbox_ptr();
    *out_telemetry = mb->sensor_telemetry_raw;
    return POWER_OK;
}

int power_set_mode(power_mode_t mode)
{
    switch (mode)
    {
        case PM_STATE_ACTIVE:
            s_power_mode = PM_STATE_ACTIVE;
            return POWER_OK;

        case PM_STATE_LIGHT_SLEEP:
            if (lp_core_is_running())
            {
                power_send_cmd(LP_CMD_ENTER_SLEEP, POWER_HANDSHAKE_TIMEOUT_CYCLES);
            }
            s_power_mode = PM_STATE_LIGHT_SLEEP;
            return POWER_OK;

        case PM_STATE_DEEP_SLEEP:
            /* No register write: PMU + 0x18 bit 31, once set here as a "peripheral power-down", is
             * HP_ACTIVE_BIAS.BIAS_SLEEP (regs/pmu.h). It puts the analog bias of the running chip in
             * its sleep mode and stays set over software resets. */
            s_power_mode = PM_STATE_DEEP_SLEEP;
            return POWER_OK;

        default:
            return POWER_ERR_INVALID_ARG;
    }
}

power_mode_t power_get_mode(void)
{
    return s_power_mode;
}

int power_get_telemetry(power_telemetry_t *telem)
{
    if (telem == NULL)
    {
        return POWER_ERR_NULL_PTR;
    }

    volatile lp_shared_mailbox_t *mb = mailbox_ptr();
    telem->current_mode     = s_power_mode;
    telem->mailbox_magic    = mb ? mb->magic : 0U;
    telem->last_cmd         = s_last_cmd;
    telem->last_ack         = mb ? mb->lp_to_hp_ack : 0U;
    telem->wake_count       = mb ? mb->periodic_wake_count : 0U;
    telem->sensor_raw       = mb ? mb->sensor_telemetry_raw : 0U;
    telem->aon_store0_val   = power_read_retained_store(0U);
    telem->lp_running       = lp_core_is_running();

    return POWER_OK;
}

uint32_t power_read_retained_store(uint32_t store_idx)
{
    if (store_idx >= POWER_AON_STORE_COUNT)
    {
        return 0U;
    }

#if defined(__riscv)
    return *LP_AON_STORE_REG(store_idx);
#else
    return s_mock_aon_store[store_idx];
#endif
}

int power_write_retained_store(uint32_t store_idx, uint32_t val)
{
    if (store_idx >= POWER_AON_STORE_COUNT)
    {
        return POWER_ERR_INVALID_ARG;
    }

#if defined(__riscv)
    *LP_AON_STORE_REG(store_idx) = val;
    power_fence();
#else
    s_mock_aon_store[store_idx] = val;
#endif

    return POWER_OK;
}

/* ========================================================================= */
/* Crash Record                                                              */
/* ========================================================================= */

static power_crash_t s_last_crash;
static bool s_last_crash_valid = false;
static bool s_crash_row_ended = false;

/* The upper half of the info word: marker and check value */
static uint32_t power_crash_check(uint32_t pc, uint32_t ra, uint32_t info)
{
    const uint32_t words[] = { pc, ra, info & (POWER_CRASH_INFO_MASK) };
    uint32_t h = POWER_CRASH_CHECK_SEED;
    for (uint32_t i = 0U; i < sizeof(words) / sizeof(words[0]); i++)
    {
        h = (h ^ words[i]) * 0x01000193U;    /* FNV-1a prime */
        h ^= h >> 15;
    }
    return POWER_CRASH_MARKER_BIT | ((h >> 1) & ~POWER_CRASH_INFO_MASK);
}

/* The info word if the record is valid, else 0 (a valid one has a count of at least 1) */
static uint32_t power_crash_info(void)
{
    uint32_t info = power_read_retained_store(POWER_CRASH_STORE_INFO);
    uint32_t check = power_crash_check(power_read_retained_store(POWER_CRASH_STORE_PC),
                                       power_read_retained_store(POWER_CRASH_STORE_RA), info);
    bool valid = (info & ~POWER_CRASH_INFO_MASK) == check && (info & POWER_CRASH_COUNT_MASK) != 0U;
    return valid ? info : 0U;
}

static void power_crash_write(uint32_t pc, uint32_t ra, uint32_t info)
{
    info &= POWER_CRASH_INFO_MASK;
    /* Invalid while the words do not belong together: a reset can come in between */
    (void)power_write_retained_store(POWER_CRASH_STORE_INFO, 0U);
    (void)power_write_retained_store(POWER_CRASH_STORE_PC, pc);
    (void)power_write_retained_store(POWER_CRASH_STORE_RA, ra);
    (void)power_write_retained_store(POWER_CRASH_STORE_INFO, info | power_crash_check(pc, ra, info));
}

uint32_t power_crash_save(uint32_t mcause, uint32_t pc, uint32_t ra)
{
    uint32_t count = power_crash_info() & POWER_CRASH_COUNT_MASK;
    if (count < POWER_CRASH_COUNT_MASK)
    {
        count++;
    }
    uint32_t code = mcause & ~(1U << 31);
    if (code > POWER_CRASH_CAUSE_MASK)
    {
        code = POWER_CRASH_CAUSE_MASK;
    }
    uint32_t info = POWER_CRASH_NEW_BIT | (code << POWER_CRASH_CAUSE_SHIFT) | count;
    if ((mcause & (1U << 31)) != 0U)
    {
        info |= POWER_CRASH_INTERRUPT_BIT;
    }
    power_crash_write(pc, ra, info);
    return count;
}

bool power_crash_take(power_crash_t *out)
{
    uint32_t info = power_crash_info();
    if ((info & POWER_CRASH_NEW_BIT) != 0U)
    {
        s_last_crash.pc = power_read_retained_store(POWER_CRASH_STORE_PC);
        s_last_crash.ra = power_read_retained_store(POWER_CRASH_STORE_RA);
        s_last_crash.cause = (info >> POWER_CRASH_CAUSE_SHIFT) & POWER_CRASH_CAUSE_MASK;
        s_last_crash.interrupt = (info & POWER_CRASH_INTERRUPT_BIT) != 0U;
        s_last_crash.count = info & POWER_CRASH_COUNT_MASK;
        s_last_crash_valid = true;
        /* Reported: a later restart without a crash must not show it again. The count stays. */
        power_crash_write(s_last_crash.pc, s_last_crash.ra, info & ~POWER_CRASH_NEW_BIT);
    }
    return power_crash_last(out);
}

bool power_crash_last(power_crash_t *out)
{
    if (out != NULL && s_last_crash_valid)
    {
        *out = s_last_crash;
    }
    return s_last_crash_valid;
}

void power_crash_tick(uint64_t uptime_us)
{
    if (!s_crash_row_ended && uptime_us >= POWER_CRASH_STABLE_US)
    {
        s_crash_row_ended = true;
        (void)power_write_retained_store(POWER_CRASH_STORE_INFO, 0U);
        (void)power_write_retained_store(POWER_CRASH_STORE_PC, 0U);
        (void)power_write_retained_store(POWER_CRASH_STORE_RA, 0U);
    }
}

uint32_t power_crash_delay_ms(uint32_t count)
{
    uint32_t delay = POWER_CRASH_DELAY_MS;
    for (uint32_t i = POWER_CRASH_FAST_RESTARTS; i < count && delay < POWER_CRASH_DELAY_MAX_MS; i++)
    {
        delay *= 2U;
    }
    return (delay < POWER_CRASH_DELAY_MAX_MS) ? delay : POWER_CRASH_DELAY_MAX_MS;
}

#if !defined(__riscv)
void power_mock_crash_reboot(void)
{
    memset(&s_last_crash, 0, sizeof(s_last_crash));
    s_last_crash_valid = false;
    s_crash_row_ended = false;
}
#endif
