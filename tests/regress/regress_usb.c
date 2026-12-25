/* Regression tests: USB console output. src/usb_serial.c is compiled in here against a model of the endpoint */
#include "regress.h"
#include <string.h>
#include "systimer.h"
#include "wdt.h"
#include "dpc.h"
#include "io_constants.h"
#include "regs/pcr.h"
#include "regs/usb_device.h"

#define HOST_POLL_TICKS     (100ULL * SYSTIMER_TICKS_PER_US)
#define SENT_MAX            2048U

static uint32_t s_conf;             /* EP1_CONF as written by the driver */
static uint32_t s_byte[SENT_MAX];   /* one word per byte written to EP1 */
static uint32_t s_written;
static uint32_t s_taken;            /* bytes the host has received */
static uint32_t s_packets;
static uint32_t s_last_len;         /* of the last packet */
static uint64_t s_ticks;
static uint64_t s_taken_at;         /* when the host takes the packet */
static bool     s_waiting;          /* a packet waits for the host */
static bool     s_lost_done;        /* ... and will not go out until WR_DONE is written again */
static bool     s_reading;

/* The endpoint after each access: takes WR_DONE, frees the FIFO when the host has polled */
static void model_step(void)
{
    if ((s_conf & USB_DEVICE_EP1_CONF_WR_DONE_M) != 0U)
    {
        s_conf &= ~USB_DEVICE_EP1_CONF_WR_DONE_M;
        s_taken_at = s_waiting && !s_lost_done ? s_taken_at : s_ticks + HOST_POLL_TICKS;
        s_waiting = true;
        s_lost_done = false;
    }
    if (s_waiting && !s_lost_done && s_reading && s_ticks >= s_taken_at)
    {
        s_waiting = false;
        s_last_len = s_written - s_taken;
        s_taken = s_written;
        s_packets++;
    }
    s_conf = s_waiting ? (s_conf & ~USB_DEVICE_EP1_CONF_SERIAL_IN_EP_DATA_FREE_M)
                       : (s_conf | USB_DEVICE_EP1_CONF_SERIAL_IN_EP_DATA_FREE_M);
}

static volatile uint32_t *model_conf(void)
{
    model_step();
    return &s_conf;
}

static volatile uint32_t *model_fifo(void)
{
    REGRESS_ASSERT(s_written < SENT_MAX, "model buffer");
    return &s_byte[s_written++ % SENT_MAX];
}

static uint64_t model_ticks(void)
{
    s_ticks += SYSTIMER_TICKS_PER_US;
    return s_ticks;
}

#undef USB_DEVICE_EP1_CONF_REG
#undef USB_DEVICE_EP1_REG
#define USB_DEVICE_EP1_CONF_REG         model_conf()
#define USB_DEVICE_EP1_REG              model_fifo()
#define systimer_get_ticks              model_ticks
#define usb_serial_is_tx_ready          usb_test_is_tx_ready    /* test_freestanding.c has stubs of these */
#define usb_serial_is_rx_ready          usb_test_is_rx_ready
#define wdt_supervisor_tick()           ((void)0)
#define dpc_process_all()               ((void)0)
#include "../../src/usb_serial.c"

static void pass_ms(uint32_t ms)
{
    model_step();
    s_ticks += (uint64_t)ms * SYSTIMER_TICKS_PER_MS;
    model_step();
}

static void model_reset(bool reading)
{
    s_conf = USB_DEVICE_EP1_CONF_SERIAL_IN_EP_DATA_FREE_M;
    s_written = 0U;
    s_taken = 0U;
    s_packets = 0U;
    s_last_len = 0U;
    s_waiting = false;
    s_lost_done = false;
    s_reading = reading;
    s_tx_buffered_bytes = 0U;
    s_tx_zlp_due = false;
    s_tx_stalled = false;
}

static bool received(const char *text)
{
    size_t n = strlen(text);
    bool same = (s_taken == n);
    for (size_t i = 0U; same && i < n; i++)
    {
        same = (s_byte[i] == (uint32_t)(uint8_t)text[i]);
    }
    return same;
}

/* Echo sends one packet per character: the next one waits instead of being dropped */
static void regress_usb_no_gaps(void)
{
    model_reset(true);
    for (const char *p = "nvs stats"; *p != '\0'; p++)
    {
        (void)usb_serial_putc_blocking(*p);
        usb_serial_flush();
    }
    (void)usb_serial_puts("\r\nline\r\n");
    pass_ms(1U);
    REGRESS_ASSERT(received("nvs stats\r\nline\r\n"), "every character arrives");
}

/* After a cold power-up the endpoint holds a packet that goes out only when WR_DONE is written again */
static void regress_usb_leftover_packet(void)
{
    model_reset(true);
    s_waiting = true;
    s_lost_done = true;
    model_step();
    REGRESS_ASSERT(usb_serial_puts("a\n") == USB_SERIAL_ERR_TIMEOUT, "stuck at first");
    pass_ms(USB_SERIAL_TX_KICK_MS);
    REGRESS_ASSERT(usb_serial_puts("b\n") == USB_SERIAL_OK, "the output starts by itself");
    pass_ms(1U);
    REGRESS_ASSERT(received("b\n"), "and arrives");
}

/* A closed terminal costs one wait per USB_SERIAL_TX_KICK_MS, not one per string */
static void regress_usb_closed_terminal(void)
{
    model_reset(false);
    (void)usb_serial_puts("x\n");
    uint64_t start = s_ticks;
    for (uint32_t i = 0U; i < 50U; i++)
    {
        (void)usb_serial_puts("nobody reads this\n");
    }
    REGRESS_ASSERT(s_ticks - start < 2ULL * USB_SERIAL_TX_WAIT_MS * SYSTIMER_TICKS_PER_MS, "no wait per string");

    s_reading = true;
    pass_ms(USB_SERIAL_TX_KICK_MS);
    REGRESS_ASSERT(usb_serial_puts("back\n") == USB_SERIAL_OK, "output returns with the reader");
}

/* 64 bytes fill a packet; without a short one after it the host keeps waiting for more */
static void regress_usb_full_packet(void)
{
    model_reset(true);
    for (uint32_t i = 0U; i < USB_SERIAL_EP1_FIFO_SIZE; i++)
    {
        (void)usb_serial_putc_blocking('x');
    }
    usb_serial_flush();
    pass_ms(1U);
    REGRESS_ASSERT(s_taken == USB_SERIAL_EP1_FIFO_SIZE && s_packets == 2U && s_last_len == 0U, "empty packet ends it");
    usb_serial_flush();
    pass_ms(1U);
    REGRESS_ASSERT(s_packets == 2U, "only once");
}

void regress_usb(void)
{
    printf("  [TEST] regressions: usb console...\n");
    regress_usb_no_gaps();
    regress_usb_leftover_packet();
    regress_usb_closed_terminal();
    regress_usb_full_packet();
}
