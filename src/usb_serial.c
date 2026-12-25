/*
 * src/usb_serial.c
 *
 * ESP32-C6 USB-Serial-JTAG CDC-ACM Hardware Driver
 * TRM Chapter 32 (USB Serial/JTAG Controller, §32.1-§32.7)
 */

#include "usb_serial.h"
#include "io_constants.h"
#include "regs/pcr.h"
#include "systimer.h"
#include "wdt.h"
#include "dpc.h"

static usb_serial_dev_t g_usb_serial_dev;
static uint32_t s_tx_buffered_bytes = 0U;
static bool     s_tx_zlp_due = false;       /* the last packet was full: only a short one ends the transfer */
static bool     s_tx_stalled = false;       /* the host stopped reading: output is dropped without waiting */
static uint64_t s_tx_kick_ticks = 0ULL;

void usb_serial_init(void)
{
    /* 1. Enable USB_DEVICE clock in PCR and deassert reset (TRM §8.4 & §32.3) */
    *PCR_USB_DEVICE_CONF_REG |= PCR_USB_DEVICE_CONF_USB_DEVICE_CLK_EN_M;
    *PCR_USB_DEVICE_CONF_REG &= ~PCR_USB_DEVICE_CONF_USB_DEVICE_RST_EN_M;
    FENCE();

    /* Disable chip reset triggered by RTS/DTR to suppress spurious terminal connection resets (TRM §32.3) */
    *USB_DEVICE_CHIP_RST_REG |= USB_DEVICE_CHIP_RST_USB_UART_CHIP_RST_DIS_M;
    FENCE();

    /* 2. Reset transmit state and telemetry */
    g_usb_serial_dev.tx_dropped_bytes = 0U;
    g_usb_serial_dev.tx_bytes_total = 0U;
    g_usb_serial_dev.rx_bytes_total = 0U;
    s_tx_buffered_bytes = 0U;
    s_tx_zlp_due = false;
    s_tx_stalled = false;

    /* 3. Mask interrupts by default (unmasked when registering DPC handlers) */
    *USB_DEVICE_INT_ENA_REG = 0U;
    *USB_DEVICE_INT_CLR_REG = USB_SERIAL_INT_ALL_CLR_MASK;
    FENCE();
}

int usb_serial_is_tx_ready(void)
{
    return ((*USB_DEVICE_EP1_CONF_REG & USB_DEVICE_EP1_CONF_SERIAL_IN_EP_DATA_FREE_M) != 0U);
}

int usb_serial_is_rx_ready(void)
{
    return ((*USB_DEVICE_EP1_CONF_REG & USB_DEVICE_EP1_CONF_SERIAL_OUT_EP_DATA_AVAIL_M) != 0U);
}

/* Hands the FIFO to the host as one packet */
static void usb_tx_commit(void)
{
    *USB_DEVICE_EP1_CONF_REG |= USB_DEVICE_EP1_CONF_WR_DONE_M;
    FENCE();
    s_tx_zlp_due = (s_tx_buffered_bytes >= USB_SERIAL_EP1_FIFO_SIZE);
    s_tx_buffered_bytes = 0U;
}

/* True once the host has taken the previous packet; it normally does so well within a millisecond.
 * After one timeout nothing waits any more, so that a closed terminal does not slow the board down.
 * A packet left over from before the host configured the port (cold power-up) never goes out by itself:
 * WR_DONE is written again every USB_SERIAL_TX_KICK_MS. */
static bool usb_tx_ready_wait(void)
{
    if (usb_serial_is_tx_ready())
    {
        s_tx_stalled = false;
        return true;
    }

    uint64_t start = systimer_get_ticks();
    if (s_tx_stalled)
    {
        if ((start - s_tx_kick_ticks) < (uint64_t)USB_SERIAL_TX_KICK_MS * SYSTIMER_TICKS_PER_MS)
        {
            return false;
        }
        usb_tx_commit();
    }
    for (uint32_t polls = 0U; polls < USB_SERIAL_TX_WAIT_MAX_POLLS &&
         (systimer_get_ticks() - start) < (uint64_t)USB_SERIAL_TX_WAIT_MS * SYSTIMER_TICKS_PER_MS; polls++)
    {
        if (usb_serial_is_tx_ready())
        {
            s_tx_stalled = false;
            return true;
        }
    }
    s_tx_stalled = true;
    s_tx_kick_ticks = start;
    return false;
}

static void usb_tx_push(char c)
{
    *USB_DEVICE_EP1_REG = (uint32_t)(uint8_t)c;
    FENCE();
    s_tx_buffered_bytes++;
    g_usb_serial_dev.tx_bytes_total++;

    if (c == '\n' || s_tx_buffered_bytes >= USB_SERIAL_EP1_FIFO_SIZE)
    {
        usb_tx_commit();
    }
}

int usb_serial_putc_nonblocking(char c)
{
    if (s_tx_buffered_bytes == 0U && !usb_serial_is_tx_ready())
    {
        g_usb_serial_dev.tx_dropped_bytes++;
        return USB_SERIAL_ERR_TIMEOUT;
    }
    usb_tx_push(c);
    return USB_SERIAL_OK;
}

int usb_serial_putc_blocking(char c)
{
    if (s_tx_buffered_bytes == 0U && !usb_tx_ready_wait())
    {
        g_usb_serial_dev.tx_dropped_bytes++;
        return USB_SERIAL_ERR_TIMEOUT;
    }
    usb_tx_push(c);
    return USB_SERIAL_OK;
}

int usb_serial_puts(const char *str)
{
    if (!str) return USB_SERIAL_ERR_INVALID;

    while (*str)
    {
        int res = usb_serial_putc_blocking(*str++);
        if (res != USB_SERIAL_OK)
        {
            return res;
        }
    }
    return USB_SERIAL_OK;
}

int usb_serial_write(const uint8_t *data, size_t len)
{
    if (!data) return USB_SERIAL_ERR_INVALID;

    for (size_t i = 0; i < len; i++)
    {
        int res = usb_serial_putc_blocking((char)data[i]);
        if (res != USB_SERIAL_OK)
        {
            return res;
        }
    }
    return USB_SERIAL_OK;
}

void usb_serial_flush(void)
{
    if (s_tx_buffered_bytes > 0U || (s_tx_zlp_due && usb_tx_ready_wait()))
    {
        usb_tx_commit();
    }
}

int usb_serial_getc_nonblocking(char *c)
{
    if (!c) return USB_SERIAL_ERR_INVALID;

    if (!usb_serial_is_rx_ready())
    {
        return USB_SERIAL_ERR_NODATA;
    }

    uint32_t val = *USB_DEVICE_EP1_REG;
    *c = (char)(val & USB_DEVICE_EP1_RDWR_BYTE_M);
    FENCE();

    g_usb_serial_dev.rx_bytes_total++;
    return USB_SERIAL_OK;
}

int usb_serial_getc_blocking(char *c)
{
    if (!c) return USB_SERIAL_ERR_INVALID;

    while (!usb_serial_is_rx_ready())
    {
        wdt_supervisor_tick();
        dpc_process_all();
    }

    uint32_t val = *USB_DEVICE_EP1_REG;
    *c = (char)(val & USB_DEVICE_EP1_RDWR_BYTE_M);
    FENCE();

    g_usb_serial_dev.rx_bytes_total++;
    return USB_SERIAL_OK;
}

size_t usb_serial_read(uint8_t *buffer, size_t max_len)
{
    if (!buffer || max_len == 0U) return 0U;

    size_t count = 0U;
    while (count < max_len && usb_serial_is_rx_ready())
    {
        char c = '\0';
        if (usb_serial_getc_nonblocking(&c) == USB_SERIAL_OK)
        {
            buffer[count++] = (uint8_t)c;
        }
        else
        {
            break;
        }
    }
    return count;
}

void usb_serial_get_dev(usb_serial_dev_t *out_dev)
{
    if (!out_dev) return;
    *out_dev = g_usb_serial_dev;
}
