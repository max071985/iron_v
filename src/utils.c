#include "utils.h"
#include "io_constants.h"
#include "modem.h"
#include "regs/plic.h"
#include "wdt.h"
#include "dpc.h"

void read_line(char *buffer, int max_len)
{
    if (!buffer || max_len <= 0) return;

    while (!console_read_line_nonblocking(buffer, (size_t)max_len))
    {
        wdt_supervisor_tick();
        dpc_process_all();
    }
}

static char nibble_to_hex(uint8_t n)
{
    n &= 0x0F;
    return (n < 10) ? (char)('0' + n) : (char)('A' + (n - 10));
}

void put_hex(uint32_t val)
{
    console_puts("0x");
    for (int i = 28; i >= 0; i -= 4)
    {
        console_putc(nibble_to_hex((uint8_t)(val >> i)));
    }
}

void put_dec(uint32_t val)
{
    char buf[12];
    int idx = 0;

    if (val == 0)
    {
        console_putc('0');
        return;
    }

    while (val > 0)
    {
        buf[idx++] = (char)('0' + (val % 10));
        val /= 10;
    }

    for (int i = idx - 1; i >= 0; i--)
    {
        console_putc(buf[i]);
    }
}

int snprintf(char *buf, size_t size, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int res = mini_vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return res;
}

int sprintf(char *buf, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    /* Safe large upper bound for freestanding sprintf */
    int res = mini_vsnprintf(buf, 4096U, fmt, ap);
    va_end(ap);
    return res;
}

int puts(const char *s)
{
    if (s != NULL)
    {
        console_puts(s);
        console_puts("\r\n");
    }
    return 0;
}

int putchar(int c)
{
    console_putc((char)c);
    return c;
}

/* Linker section bounds (ld/link.ld) */
extern char _stext[], _etext[], _srodata[], _erodata[], _sdata[], _stack_top[];

mem_access_t check_mem_access(uint32_t addr)
{
    /* 1. Unaligned addresses are strictly invalid for 32-bit word access */
    if (addr & WORD_ALIGN_MASK)
    {
        return MEM_ACCESS_INVALID;
    }

    /* 2. Read-Only Code in HP IRAM */
    if (addr >= (uint32_t)_stext && addr < (uint32_t)_etext)
    {
        return MEM_ACCESS_READONLY;
    }

    /* 3. Read-Only Constant Data (.rodata) in HP DRAM */
    if (addr >= (uint32_t)_srodata && addr < (uint32_t)_erodata)
    {
        return MEM_ACCESS_READONLY;
    }

    /* 4. Read-Write Data, BSS, Heap, and Stack range in HP SRAM */
    if (addr >= (uint32_t)_sdata && addr < (uint32_t)_stack_top)
    {
        return MEM_ACCESS_READWRITE;
    }

    /* 5. LP SRAM (16 KB @ 0x50000000) */
    if (addr >= LP_SRAM_START_ADDR && addr < LP_SRAM_END_ADDR)
    {
        return MEM_ACCESS_READWRITE;
    }

    /* 6. Flash XIP Execution & Read-Only Space (0x42000000 - 0x42800000) */
    if (addr >= FLASH_XIP_START_ADDR && addr < FLASH_XIP_END_ADDR)
    {
        return MEM_ACCESS_READONLY;
    }

    /* 7. Memory-Mapped I/O Peripheral Space (0x60000000 - 0x600D0000) */
    if (addr >= PERIPHERAL_MMIO_START_ADDR && addr < PERIPHERAL_MMIO_END_ADDR)
    {
        /* Reject unmapped reserved peripheral holes (TRM Tab 5.3-2):
         * 0x60019000 - 0x6007FFFF (412 KB reserved hole, containing legacy USB 0x60043000)
         * 0x6009A000 - 0x600A2FFF (36 KB reserved hole, excluding MODEM_FE at 0x600A0000 - 0x600A0FFF)
         */
        if ((addr >= PERIPHERAL_MMIO_HOLE0_FIRST && addr <= PERIPHERAL_MMIO_HOLE0_LAST) ||
            (addr >= PERIPHERAL_MMIO_HOLE1_FIRST && addr <= PERIPHERAL_MMIO_HOLE1_LAST &&
             (addr < MODEM_FE_BASE_ADDR || addr >= MODEM_FE_END_ADDR)))
        {
            return MEM_ACCESS_INVALID;
        }
        return MEM_ACCESS_MMIO;
    }

    /* 8. Core-Local Interrupt & Timer Subsystem Space (PLIC/CLINT: 0x20000000 - 0x20002000) */
    if (addr >= CORE_LOCAL_PERI_START_ADDR && addr < CORE_LOCAL_PERI_END_ADDR)
    {
        return MEM_ACCESS_MMIO;
    }

    /* 9. Internal ROM (0x40000000 - 0x40050000) */
    if (addr >= INTERNAL_ROM_START_ADDR && addr < INTERNAL_ROM_END_ADDR)
    {
        return MEM_ACCESS_READONLY;
    }

    /* All other unmapped regions */
    return MEM_ACCESS_INVALID;
}
