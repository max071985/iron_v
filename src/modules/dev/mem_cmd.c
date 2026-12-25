/*
 * Iron V - `peek` and `poke`: read or write any 32-bit word from the console.
 * Developer module only: the production image must not offer raw memory access.
 */
#include "io_constants.h"
#include "shell.h"
#include "console.h"
#include "utils.h"
#include "string.h"

static void dev_peek_shell(char *args)
{
    uint32_t addr = 0;
    char *arg = args;
    if (s_htoi(&arg, &addr))
    {
        mem_access_t access = check_mem_access(addr);
        if (access == MEM_ACCESS_INVALID)
        {
            console_puts("ERROR: Address ");
            put_hex(addr);
            console_puts(" is out of bounds or not 4-byte aligned. Read rejected.\r\n");
        }
        else
        {
            uint32_t val = *(volatile uint32_t *)(uintptr_t)addr;
            console_puts("[");
            put_hex(addr);
            console_puts("] = ");
            put_hex(val);
            if (access == MEM_ACCESS_READONLY)
            {
                console_puts(" (READ-ONLY)");
            }
            else if (access == MEM_ACCESS_MMIO)
            {
                console_puts(" (MMIO)");
            }
            console_puts("\r\n");
        }
    }
    else
    {
        console_puts("Usage: peek <hex_address>\r\n");
    }
}

static void dev_poke_shell(char *args)
{
    uint32_t addr = 0, val = 0;
    char *arg = args;
    if (s_htoi(&arg, &addr) && s_htoi(&arg, &val))
    {
        mem_access_t access = check_mem_access(addr);
        if (access == MEM_ACCESS_INVALID)
        {
            console_puts("ERROR: Address ");
            put_hex(addr);
            console_puts(" is out of bounds or not 4-byte aligned. Write rejected.\r\n");
        }
        else if (access == MEM_ACCESS_READONLY)
        {
            console_puts("ERROR: Address ");
            put_hex(addr);
            console_puts(" is in READ-ONLY memory. Write prohibited to prevent crash/corruption.\r\n");
        }
        else
        {
            *(volatile uint32_t *)(uintptr_t)addr = val;
            FENCE();
            console_puts("Written [");
            put_hex(addr);
            console_puts("] = ");
            put_hex(val);
            console_puts("\r\n");
        }
    }
    else
    {
        console_puts("Usage: poke <hex_address> <hex_value>\r\n");
    }
}

SHELL_COMMAND_DEFINE(s_peek_cmd, {
    .name = "peek",
    .help = "peek <hex_addr>     - Read 32-bit word from hex address",
    .run  = dev_peek_shell,
});

SHELL_COMMAND_DEFINE(s_poke_cmd, {
    .name = "poke",
    .help = "poke <addr> <val>   - Write 32-bit hex value to address",
    .run  = dev_poke_shell,
});
