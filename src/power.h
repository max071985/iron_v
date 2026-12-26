/*
 * src/power.h
 *
 * ESP32-C6 Low-Power SRAM Shared Mailbox, Retention & Sleep State Machine
 * TRM Chapter 3 (§3.7.1 Memory Access) & Chapter 12 (§12.4.2 PMU)
 *
 * Provides bidirectional communication with the LP core coprocessor via
 * retained LP SRAM mailbox (0x50003000), a power mode record (nothing sleeps yet),
 * retained scratchpad memory access, the crash record kept over a restart, and
 * the brownout detector.
 */

#ifndef POWER_H
#define POWER_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* ========================================================================= */
/* Memory Cartography & Retained Mailbox Bases                               */
/* ========================================================================= */
#define LP_SHARED_MEM_BASE               0x50003000U
#define LP_MAILBOX_BASE                  0x50003000U
#define LP_MAILBOX_MAGIC                 0x49524F4EU  /* "IRON" */

/* Retained Always-On (LP_AON) Register Bases */
#define LP_AON_BASE_ADDR                 0x600B1000U
#define LP_AON_STORE0_OFFSET             0x00U
#define POWER_AON_STORE_COUNT            10U          /* STORE0 through STORE9 */

/* ========================================================================= */
/* Parameterized Register Accessor Macros (AGENTS.md Compliance)             */
/* ========================================================================= */
#define LP_AON_STORE_REG(idx)            ((volatile uint32_t *)((uintptr_t)(LP_AON_BASE_ADDR + LP_AON_STORE0_OFFSET + ((idx) * 4U))))

/* ========================================================================= */
/* Command & Wakeup Opcodes                                                  */
/* ========================================================================= */
#define LP_CMD_NONE                      0x00000000U
#define LP_CMD_SAMPLE_TELEMETRY          0x00000001U
#define LP_CMD_ENTER_SLEEP               0x00000002U
#define LP_CMD_RESET_STATS               0x00000003U

#define LP_WAKE_REASON_NONE              0x00000000U
#define LP_WAKE_REASON_HP_TRIGGER        0x00000001U
#define LP_WAKE_REASON_TIMER             0x00000002U
#define LP_WAKE_REASON_IO                0x00000003U

#define LP_TELEMETRY_HEADER_MASK         0x49520000U
#define LP_ACK_ERROR_FLAG                0x80000000U

/* ========================================================================= */
/* Operational Timing & Timeout Limits                                       */
/* ========================================================================= */
#define POWER_HANDSHAKE_TIMEOUT_CYCLES   200000U      /* ~1.25 ms @ 160 MHz CPU PLL */
#define POWER_RETRY_CEILING              10U

/* ========================================================================= */
/* Crash Record (retained LP_AON store registers)                            */
/* ========================================================================= */
/* STORE5 to STORE7 survive the software reset that ends a panic. ESP-IDF v5.4 gives them to the
 * deep-sleep wake stub only (components/esp_rom/esp32c6/include/esp32c6/rom/rtc.h) and passes its own
 * panic hint over a restart in STORE6 (components/esp_system/port/soc/esp32c6/reset_reason.c). The
 * ROM touches them only in its functions for that stub, where STORE5 is the stub's length: bit 31
 * there makes the ROM reject the rest unread. STORE4 is not free: the ROM reads bit 0 at
 * every boot and then prints no boot messages. STORE2: Wi-Fi init retries (wifi.h). */
#define POWER_CRASH_STORE_INFO           5U
#define POWER_CRASH_STORE_PC             6U
#define POWER_CRASH_STORE_RA             7U

/* STORE5: marker | check value over PC, RA and the low half | new | interrupt | cause | crashes in a row */
#define POWER_CRASH_MARKER_BIT           (1U << 31)
#define POWER_CRASH_INFO_MASK            0xFFFFU      /* below the marker and the 15 check bits */
#define POWER_CRASH_NEW_BIT              (1U << 15)   /* not yet reported by a boot */
#define POWER_CRASH_INTERRUPT_BIT        (1U << 14)
#define POWER_CRASH_CAUSE_SHIFT          8U
#define POWER_CRASH_CAUSE_MASK           0x3FU
#define POWER_CRASH_COUNT_MASK           0xFFU
#define POWER_CRASH_CHECK_SEED           0x43525348U  /* "CRSH"; cleared registers never pass */
#define POWER_CRASH_NO_FRAME             0x3FU        /* cause: panic without a trap frame */

/* Restart delay after a crash: the short one for the first crashes, then doubled per crash up to the
 * limit, so a crash at every boot neither runs at full rate nor wears the flash. The count starts
 * again after a stable uptime. */
#define POWER_CRASH_DELAY_MS             3000U
#define POWER_CRASH_DELAY_MAX_MS         60000U
#define POWER_CRASH_FAST_RESTARTS        3U
#define POWER_CRASH_STABLE_US            600000000ULL /* 10 minutes */

typedef struct {
    uint32_t pc;
    uint32_t ra;
    uint32_t cause;                      /* mcause code, at most POWER_CRASH_CAUSE_MASK */
    bool     interrupt;                  /* mcause interrupt flag */
    uint32_t count;                      /* crashes in a row, this one included */
} power_crash_t;

/* ========================================================================= */
/* Brownout Detector                                                         */
/* ========================================================================= */
/* ESP-IDF's default level for the ESP32-C6, about 2.51 V (v5.4,
 * components/esp_system/port/soc/esp32c6/Kconfig.system: ESP_BROWNOUT_DET_LVL_SEL_7) */
#define POWER_BROWNOUT_LEVEL             7U
#define POWER_BROWNOUT_INTR_WAIT         2U           /* LP_FAST_CLK cycles, as brownout_hal_config() */
#define POWER_BROWNOUT_RESET_WAIT        0x3FFU
#define POWER_BROWNOUT_FIB_MODE1_BIT     (1U << 1)    /* brownout_ll.h: BROWNOUT_DETECTOR_LL_FIB_ENABLE */

/* The threshold sits behind the analog I2C bus (components/soc/esp32c6/include/soc/regi2c_brownout.h,
 * components/esp_rom/patches/esp_rom_hp_regi2c_esp32c6.c) */
#define POWER_I2C_BOD_SLAVE              0x61U
#define POWER_I2C_BOD_THRESHOLD_REG      5U
#define POWER_I2C_BOD_THRESHOLD_MASK     0x07U
#define POWER_I2C_ULP_CAL_MST_SEL_BIT    (1U << 10)   /* ANA_CONF2: 1 = I2C0 master, 0 = I2C1 */
#define POWER_I2C_POLL_LIMIT             100000U      /* one transfer takes microseconds */

/* ========================================================================= */
/* Driver Status & Error Enumeration                                         */
/* ========================================================================= */
typedef enum {
    POWER_OK                     = 0,
    POWER_ERR_NULL_PTR           = -1,
    POWER_ERR_TIMEOUT            = -2,
    POWER_ERR_INVALID_CMD        = -3,
    POWER_ERR_NOT_INITIALIZED    = -4,
    POWER_ERR_BUSY               = -5,
    POWER_ERR_LP_NOT_RUNNING     = -6,
    POWER_ERR_INVALID_ARG        = -7
} power_status_t;

/* ========================================================================= */
/* System Power Mode State Enumeration                                       */
/* ========================================================================= */
typedef enum {
    PM_STATE_ACTIVE              = 0,
    PM_STATE_LIGHT_SLEEP         = 1,
    PM_STATE_DEEP_SLEEP          = 2
} power_mode_t;

/* ========================================================================= */
/* Retained Shared Mailbox Structure (Single-Writer Protocol)                */
/* ========================================================================= */
typedef struct {
    volatile uint32_t magic;              /* 0x49524F4E ("IRON") */
    volatile uint32_t hp_to_lp_cmd;       /* Command opcode from HP to LP */
    volatile uint32_t lp_to_hp_ack;       /* Acknowledgment from LP to HP */
    volatile uint32_t wake_reason;        /* Wakeup reason code */
    volatile uint32_t periodic_wake_count;/* Autonomous wake count */
    volatile uint32_t sensor_telemetry_raw;/* Sensor telemetry */
    volatile uint32_t atomic_lock;        /* Synchronization spinlock */
} __attribute__((packed, aligned(4))) lp_shared_mailbox_t;

/* ========================================================================= */
/* Power Subsystem Telemetry Snapshot                                        */
/* ========================================================================= */
typedef struct {
    power_mode_t current_mode;
    uint32_t mailbox_magic;
    uint32_t last_cmd;
    uint32_t last_ack;
    uint32_t wake_count;
    uint32_t sensor_raw;
    uint32_t aon_store0_val;
    bool lp_running;
} power_telemetry_t;

/* ========================================================================= */
/* Public Driver API Declarations                                            */
/* ========================================================================= */

/*
 * power_init
 * Initializes the power management state machine, mailbox, and retained scratchpad.
 */
int power_init(void);

/*
 * power_mailbox_init
 * Initializes shared mailbox memory fields with the golden magic pattern.
 */
int power_mailbox_init(void);

/*
 * power_get_mailbox
 * Returns pointer to the hardware/emulated shared mailbox structure.
 */
volatile lp_shared_mailbox_t *power_get_mailbox(void);

/*
 * power_send_cmd
 * Sends a command opcode to the LP core coprocessor and awaits acknowledgment.
 */
int power_send_cmd(uint32_t cmd, uint32_t timeout_cycles);

/*
 * power_sample_telemetry
 * Requests a telemetry sample from the LP core and returns the raw telemetry word.
 */
int power_sample_telemetry(uint32_t *out_telemetry, uint32_t timeout_cycles);

/*
 * power_set_mode
 * Records the mode (and tells a running LP core about light sleep). Sleep is not implemented: the
 * CPU keeps running in every mode.
 */
int power_set_mode(power_mode_t mode);

/*
 * power_get_mode
 * Returns the recorded power mode.
 */
power_mode_t power_get_mode(void);

/*
 * power_get_telemetry
 * Populates snapshot of power subsystem and mailbox status.
 */
int power_get_telemetry(power_telemetry_t *telem);

/*
 * power_read_retained_store
 * Reads 32-bit value from retained LP_AON scratchpad register (STORE0 through STORE9).
 */
uint32_t power_read_retained_store(uint32_t store_idx);

/*
 * power_write_retained_store
 * Writes 32-bit value to retained LP_AON scratchpad register.
 */
int power_write_retained_store(uint32_t store_idx, uint32_t val);

/*
 * power_crash_save
 * Panic path only: records a crash, returns the number of crashes in a row. mcause as in the CSR,
 * or POWER_CRASH_NO_FRAME. No interrupts, scheduler or flash code.
 */
uint32_t power_crash_save(uint32_t mcause, uint32_t pc, uint32_t ra);

/*
 * power_crash_take
 * At boot, once: true if the last restart followed a crash. Marks the record as reported.
 */
bool power_crash_take(power_crash_t *out);

/*
 * power_crash_last
 * What power_crash_take() found at this boot; false if there was no crash.
 */
bool power_crash_last(power_crash_t *out);

/*
 * power_crash_tick
 * Main loop: ends the row of crashes after POWER_CRASH_STABLE_US of uptime.
 */
void power_crash_tick(uint64_t uptime_us);

/*
 * power_crash_delay_ms
 * Wait before the restart after the given number of crashes in a row.
 */
uint32_t power_crash_delay_ms(uint32_t count);

/*
 * power_brownout_init
 * Sets the brownout threshold and a system reset on brownout (reset cause RESET_CAUSE_BROWNOUT).
 * Call after modem_init(), which clocks the analog I2C master. POWER_ERR_TIMEOUT: the threshold could
 * not be set and nothing else was changed.
 */
int power_brownout_init(void);

#if !defined(__riscv)
/* Host tests: the emulated brownout registers; stuck = the I2C master never finishes */
typedef struct {
    uint32_t bod_mode0;
    uint32_t bod_mode1;
    uint32_t fib_enable;
    uint32_t ana_conf1;
    uint32_t ana_conf2;
    uint32_t i2c_ctrl[2];
    uint32_t ana_conf1_at_transfer;
    uint8_t  threshold_reg;
    bool     stuck;
} power_mock_brownout_t;
power_mock_brownout_t *power_mock_brownout(void);
void power_mock_crash_reboot(void);      /* forgets what lives in RAM; the store registers stay */
#endif

#endif // POWER_H
