/*
 * src/power.c
 *
 * ESP32-C6 Low-Power SRAM Shared Mailbox, Retention & Sleep State Machine
 * TRM Chapter 3 (§3.7.1 Memory Access) & Chapter 12 (§12.4.2 PMU)
 *
 * Implements bidirectional communication with the LP core coprocessor via
 * retained LP SRAM mailbox (0x50003000), the power mode record, retained
 * scratchpad register access, the crash record and the brownout detector.
 */

#include "power.h"
#include "lp_core.h"
#include "string.h"
#include "regs/lp_ana.h"
#include "regs/i2c_ana.h"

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

/* ========================================================================= */
/* Brownout Detector                                                         */
/* ========================================================================= */

#if defined(__riscv)

static inline uint32_t bod_read(volatile uint32_t *reg)
{
    return *reg;
}

static inline void bod_write(volatile uint32_t *reg, uint32_t val)
{
    *reg = val;
    power_fence();
}

#else

static power_mock_brownout_t s_mock_bod;

power_mock_brownout_t *power_mock_brownout(void)
{
    return &s_mock_bod;
}

void power_mock_crash_reboot(void)
{
    memset(&s_last_crash, 0, sizeof(s_last_crash));
    s_last_crash_valid = false;
    s_crash_row_ended = false;
}

static uint32_t *bod_mock_reg(volatile uint32_t *reg)
{
    if (reg == LP_ANA_BOD_MODE0_CNTL_REG) return &s_mock_bod.bod_mode0;
    if (reg == LP_ANA_BOD_MODE1_CNTL_REG) return &s_mock_bod.bod_mode1;
    if (reg == LP_ANA_FIB_ENABLE_REG) return &s_mock_bod.fib_enable;
    if (reg == I2C_ANA_MST_ANA_CONF1_REG) return &s_mock_bod.ana_conf1;
    if (reg == I2C_ANA_MST_ANA_CONF2_REG) return &s_mock_bod.ana_conf2;
    return (reg == I2C_ANA_MST_I2C_CTRL_REG(0U)) ? &s_mock_bod.i2c_ctrl[0] : &s_mock_bod.i2c_ctrl[1];
}

static uint32_t bod_read(volatile uint32_t *reg)
{
    return *bod_mock_reg(reg);
}

/* A transfer ends at once, on the master ANA_CONF2 selects for the slave only */
static void bod_write(volatile uint32_t *reg, uint32_t val)
{
    uint32_t *mock = bod_mock_reg(reg);
    *mock = val;
    uint32_t master = ((s_mock_bod.ana_conf2 & POWER_I2C_ULP_CAL_MST_SEL_BIT) != 0U) ? 0U : 1U;
    if (mock != &s_mock_bod.i2c_ctrl[0] && mock != &s_mock_bod.i2c_ctrl[1])
    {
        return;
    }
    s_mock_bod.ana_conf1_at_transfer = s_mock_bod.ana_conf1;
    if (s_mock_bod.stuck)
    {
        *mock |= I2C_ANA_MST_BUSY_BIT;
    }
    else if (mock == &s_mock_bod.i2c_ctrl[master] &&
             (val & (I2C_ANA_MST_SLAVE_ADDR_MASK | I2C_ANA_MST_SLAVE_REG_ADDR_MASK)) ==
                 I2C_ANA_MST_CMD_READ(POWER_I2C_BOD_SLAVE, POWER_I2C_BOD_THRESHOLD_REG))
    {
        if ((val & I2C_ANA_MST_READ_WRITE_BIT) != 0U)
        {
            s_mock_bod.threshold_reg = (uint8_t)((val & I2C_ANA_MST_DATA_MASK) >> I2C_ANA_MST_DATA_SHIFT);
        }
        *mock = (val & ~I2C_ANA_MST_DATA_MASK) | ((uint32_t)s_mock_bod.threshold_reg << I2C_ANA_MST_DATA_SHIFT);
    }
}

#endif /* __riscv */

static bool bod_i2c_idle(volatile uint32_t *ctrl)
{
    for (uint32_t i = 0U; i < POWER_I2C_POLL_LIMIT; i++)
    {
        if ((bod_read(ctrl) & I2C_ANA_MST_BUSY_BIT) == 0U)
        {
            return true;
        }
    }
    return false;
}

/* One transfer with the threshold register; *data is what the bus returned */
static bool bod_i2c_transfer(volatile uint32_t *ctrl, uint32_t cmd, uint32_t *data)
{
    if (!bod_i2c_idle(ctrl))
    {
        return false;
    }
    bod_write(ctrl, cmd);
    if (!bod_i2c_idle(ctrl))
    {
        return false;
    }
    *data = (bod_read(ctrl) & I2C_ANA_MST_DATA_MASK) >> I2C_ANA_MST_DATA_SHIFT;
    return true;
}

/* REGI2C_WRITE_MASK(I2C_BOD, I2C_BOD_THRESHOLD, level) as in regi2c_enable_block() and
 * regi2c_write_mask_impl() of esp_rom_hp_regi2c_esp32c6.c, with bounded waits and a read back.
 * ANA_CONF1 selects the slave; it is put back because the PHY library uses the same master. */
static bool bod_set_threshold(uint32_t level)
{
    volatile uint32_t *ctrl =
        I2C_ANA_MST_I2C_CTRL_REG(((bod_read(I2C_ANA_MST_ANA_CONF2_REG) & POWER_I2C_ULP_CAL_MST_SEL_BIT) != 0U) ? 0U : 1U);
    uint32_t conf1 = bod_read(I2C_ANA_MST_ANA_CONF1_REG);
    uint32_t val = 0U;

    bod_write(I2C_ANA_MST_ANA_CONF1_REG, I2C_ANA_MST_ANA_CONF1_DEFAULT_MASK & ~I2C_ANA_MST_ANA_CONF1_ULP_CAL_RD_BIT);

    bool ok = bod_i2c_transfer(ctrl, I2C_ANA_MST_CMD_READ(POWER_I2C_BOD_SLAVE, POWER_I2C_BOD_THRESHOLD_REG), &val);
    if (ok)
    {
        val = (val & ~POWER_I2C_BOD_THRESHOLD_MASK) | level;
        ok = bod_i2c_transfer(ctrl, I2C_ANA_MST_CMD_WRITE(POWER_I2C_BOD_SLAVE, POWER_I2C_BOD_THRESHOLD_REG, val), &val) &&
             bod_i2c_transfer(ctrl, I2C_ANA_MST_CMD_READ(POWER_I2C_BOD_SLAVE, POWER_I2C_BOD_THRESHOLD_REG), &val) &&
             (val & POWER_I2C_BOD_THRESHOLD_MASK) == level;
    }

    bod_write(I2C_ANA_MST_ANA_CONF1_REG, conf1);
    return ok;
}

/* ESP-IDF v5.4: brownout_hal_config() (components/hal/brownout_hal.c, components/hal/esp32c6/include/
 * hal/brownout_ll.h) with the configuration esp_brownout_init() uses without its interrupt.
 *
 * Mode 1, a direct system reset, is on from power-up (TRM §12.4.4) and modem_enable_rf_synthesizer()
 * writes the same setting; it stays, as in ESP-IDF's bootloader (brownout_ll_ana_reset_enable(true)).
 * Mode 0 comes on top with ESP-IDF's settings. Both use the threshold set here and both report
 * RESET_CAUSE_BROWNOUT, because mode 0 is set to a system reset: a chip reset would read as power-on. */
int power_brownout_init(void)
{
    if (!bod_set_threshold(POWER_BROWNOUT_LEVEL))
    {
        return POWER_ERR_TIMEOUT;
    }

    bod_write(LP_ANA_FIB_ENABLE_REG, bod_read(LP_ANA_FIB_ENABLE_REG) & ~POWER_BROWNOUT_FIB_MODE1_BIT);
    bod_write(LP_ANA_BOD_MODE1_CNTL_REG, bod_read(LP_ANA_BOD_MODE1_CNTL_REG) | LP_ANA_BOD_MODE1_CNTL_BOD_MODE1_RESET_ENA_M);

    uint32_t mode0 = bod_read(LP_ANA_BOD_MODE0_CNTL_REG);
    mode0 &= ~(LP_ANA_BOD_MODE0_CNTL_BOD_MODE0_INTR_WAIT_M | LP_ANA_BOD_MODE0_CNTL_BOD_MODE0_CNT_CLR_M);
    mode0 |= LP_ANA_BOD_MODE0_CNTL_BOD_MODE0_INTR_WAIT_V(POWER_BROWNOUT_INTR_WAIT) |
             LP_ANA_BOD_MODE0_CNTL_BOD_MODE0_CLOSE_FLASH_ENA_M |
             LP_ANA_BOD_MODE0_CNTL_BOD_MODE0_PD_RF_ENA_M;
    bod_write(LP_ANA_BOD_MODE0_CNTL_REG, mode0);
    bod_write(LP_ANA_BOD_MODE0_CNTL_REG, mode0 | LP_ANA_BOD_MODE0_CNTL_BOD_MODE0_CNT_CLR_M);
    bod_write(LP_ANA_BOD_MODE0_CNTL_REG, mode0);

    mode0 |= LP_ANA_BOD_MODE0_CNTL_BOD_MODE0_RESET_WAIT_V(POWER_BROWNOUT_RESET_WAIT) |
             LP_ANA_BOD_MODE0_CNTL_BOD_MODE0_RESET_SEL_M |     /* 1 = system reset */
             LP_ANA_BOD_MODE0_CNTL_BOD_MODE0_RESET_ENA_M;
    bod_write(LP_ANA_BOD_MODE0_CNTL_REG, mode0);

    /* INTR_ENA switches mode 0 on (brownout_ll_bod_enable); the interrupt itself stays off in INT_ENA */
    bod_write(LP_ANA_BOD_MODE0_CNTL_REG, mode0 | LP_ANA_BOD_MODE0_CNTL_BOD_MODE0_INTR_ENA_M);
    return POWER_OK;
}
