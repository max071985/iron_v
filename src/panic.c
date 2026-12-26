#include "trap.h"
#include "utils.h"
#include "console.h"
#include "io_constants.h"
#include "interrupt.h"
#include "systimer.h"
#include "power.h"
#include "wdt.h"

/* The wait before the reset can be longer than the watchdog timeouts, see power_crash_delay_ms() */
#define PANIC_WDT_FEED_TICKS      (500ULL * SYSTIMER_TICKS_PER_MS)
/* Polls without a counter change after which SYSTIMER is taken as stopped (panic before systimer_init) */
#define PANIC_TIMER_STALL_POLLS   1000000U

const char *trap_get_exception_desc(uint32_t cause)
{
    switch (cause)
    {
        case EXC_INSN_ADDR_MISALIGNED:  return "Instruction Address Misaligned";
        case EXC_INSN_ACCESS_FAULT:     return "Instruction Access Fault";
        case EXC_ILLEGAL_INSN:          return "Illegal Instruction";
        case EXC_BREAKPOINT:            return "Breakpoint / EBREAK";
        case EXC_LOAD_ADDR_MISALIGNED:  return "Load Address Misaligned";
        case EXC_LOAD_ACCESS_FAULT:     return "Load Access Fault";
        case EXC_STORE_ADDR_MISALIGNED: return "Store/AMO Address Misaligned";
        case EXC_STORE_ACCESS_FAULT:    return "Store/AMO Access Fault";
        case EXC_ECALL_U_MODE:          return "Environment Call from U-Mode";
        case EXC_ECALL_M_MODE:          return "Environment Call from M-Mode";
        default:                        return "Reserved / Unknown Exception";
    }
}

static void print_reg(const char *name, uint32_t val)
{
    console_puts("  ");
    console_puts(name);
    console_puts(" = ");
    put_hex(val);
}

void panic_print_stack_preview(const trapframe_t *tf)
{
    console_puts("----------------------------------------------------------------------\r\n");
    if (!tf)
    {
        console_puts("  (NULL trapframe)\r\n");
        return;
    }

    console_puts(" Stack Memory Preview (SP = ");
    put_hex(tf->sp);
    console_puts("):\r\n");

    if (((tf->sp & PANIC_SP_ALIGNMENT_MASK) == 0U) &&
        (tf->sp >= HP_SRAM_START_ADDR) &&
        (tf->sp <= (HP_SRAM_END_ADDR - (PANIC_STACK_WORDS * sizeof(uint32_t)))))
    {
        uint32_t *sp_ptr = (uint32_t *)tf->sp;
        for (uint32_t i = 0U; i < PANIC_STACK_WORDS; i++)
        {
            console_puts("  [");
            put_hex((uint32_t)(sp_ptr + i));
            console_puts("] = ");
            put_hex(sp_ptr[i]);
            console_puts("\r\n");
        }
    }
    else
    {
        console_puts("  (SP out of DRAM bounds)\r\n");
    }
}

/* Software system reset after a delay that leaves time to read the dump. Polls only: no interrupts,
 * scheduler or flash code. The watchdogs are fed only while the timer runs, so the wait always ends. */
static void __attribute__((noreturn)) panic_reset(uint32_t delay_ms)
{
    (void)interrupt_global_save_and_disable();

    uint64_t delay = (uint64_t)delay_ms * SYSTIMER_TICKS_PER_MS;
    uint64_t start = systimer_get_ticks();
    uint64_t last = start;
    uint64_t fed = start;
    uint32_t stalled = 0U;
    wdt_feed();
    while (stalled < PANIC_TIMER_STALL_POLLS)
    {
        uint64_t now = systimer_get_ticks();
        if ((now - start) >= delay)
        {
            break;
        }
        if ((now - fed) >= PANIC_WDT_FEED_TICKS)
        {
            wdt_feed();
            fed = now;
        }
        stalled = (now == last) ? (stalled + 1U) : 0U;
        last = now;
    }

    wdt_restart_system();
}

/* Last lines of the dump, then the restart */
static void __attribute__((noreturn)) panic_restart(uint32_t crashes)
{
    uint32_t delay_ms = power_crash_delay_ms(crashes);

    console_puts("======================================================================\r\n");
    console_puts(" RESTARTING IN ");
    put_dec(delay_ms / 1000U);
    console_puts(" SECONDS (crash ");
    put_dec(crashes);
    console_puts(" in a row)\r\n");
    console_puts("======================================================================\r\n");
    console_flush();
    panic_reset(delay_ms);
}

void panic_report_last(void)
{
    power_crash_t crash;
    if (!power_crash_take(&crash))
    {
        return;
    }
    console_puts("[CRASH] Last restart: crash, ");
    console_puts(crash.interrupt ? "Interrupt" : trap_get_exception_desc(crash.cause));
    console_puts(", PC ");
    put_hex(crash.pc);
    console_puts(", RA ");
    put_hex(crash.ra);
    console_puts(" (");
    put_dec(crash.count);
    console_puts(" in a row)\r\n");
}

void panic_dump(const trapframe_t *tf)
{
    static uint32_t s_crashes;    /* not 0: this panic hit while an earlier one was printing */

    if (s_crashes != 0U)
    {
        /* Keep the first record and print nothing: the console may be what failed */
        panic_reset(power_crash_delay_ms(s_crashes));
    }

    /* Before any output, so that the record exists whatever happens next */
    s_crashes = (tf != NULL) ? power_crash_save(tf->mcause, tf->mepc, tf->ra)
                             : power_crash_save(POWER_CRASH_NO_FRAME, 0U, 0U);

    console_puts("\r\n======================================================================\r\n");
    console_puts("                     !!! FATAL KERNEL PANIC !!!                       \r\n");
    console_puts("======================================================================\r\n");

    if (!tf)
    {
        console_puts("Panic called with NULL trapframe.\r\n");
        panic_restart(s_crashes);
    }

    uint32_t is_interrupt = (tf->mcause & MCAUSE_INTERRUPT_FLAG) != 0U;
    uint32_t code = tf->mcause & MCAUSE_CAUSE_CODE_MASK;

    console_puts(" Trap Type:  ");
    if (is_interrupt)
    {
        console_puts("INTERRUPT (ID: ");
        put_dec(code);
        console_puts(")\r\n");
    }
    else
    {
        console_puts("SYNCHRONOUS EXCEPTION\r\n");
        console_puts(" Cause:      ");
        console_puts(trap_get_exception_desc(code));
        console_puts(" (");
        put_hex(code);
        console_puts(")\r\n");
    }

    console_puts(" MEPC:       ");
    put_hex(tf->mepc);
    console_puts(" (Faulting Instruction PC)\r\n");

    console_puts(" MTVAL:      ");
    put_hex(tf->mtval);
    console_puts(" (Bad Address / Value)\r\n");

    console_puts(" MSTATUS:    ");
    put_hex(tf->mstatus);
    console_puts("\r\n");

    console_puts("----------------------------------------------------------------------\r\n");
    console_puts(" General Purpose Register Dump:\r\n");
    print_reg("ra", tf->ra); print_reg("sp", tf->sp); print_reg("gp", tf->gp); console_puts("\r\n");
    print_reg("tp", tf->tp); print_reg("t0", tf->t0); print_reg("t1", tf->t1); console_puts("\r\n");
    print_reg("t2", tf->t2); print_reg("s0", tf->s0); print_reg("s1", tf->s1); console_puts("\r\n");
    print_reg("a0", tf->a0); print_reg("a1", tf->a1); print_reg("a2", tf->a2); console_puts("\r\n");
    print_reg("a3", tf->a3); print_reg("a4", tf->a4); print_reg("a5", tf->a5); console_puts("\r\n");
    print_reg("a6", tf->a6); print_reg("a7", tf->a7); print_reg("s2", tf->s2); console_puts("\r\n");
    print_reg("s3", tf->s3); print_reg("s4", tf->s4); print_reg("s5", tf->s5); console_puts("\r\n");
    print_reg("s6", tf->s6); print_reg("s7", tf->s7); print_reg("s8", tf->s8); console_puts("\r\n");
    print_reg("s9", tf->s9); print_reg("s10", tf->s10); print_reg("s11", tf->s11); console_puts("\r\n");
    print_reg("t3", tf->t3); print_reg("t4", tf->t4); print_reg("t5", tf->t5); console_puts("\r\n");
    print_reg("t6", tf->t6); console_puts("\r\n");

    panic_print_stack_preview(tf);

    panic_restart(s_crashes);
}
