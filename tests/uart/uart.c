// A check of the UARTs for picocalc-sim's CI. The transmit interrupt must come when the FIFO has
// drained to its trigger level, to a driver that fills the FIFO before it unmasks the interrupt.
// What the far end of a UART sends must arrive a character time apart at the rate the firmware
// set. ci/uart-test.sh sends the input with a script's uart0 send and uart1 send, and
// ci/uart-tcp-test.sh over the UARTs' TCP servers.
#include <stdio.h>
#include <string.h>

#include "hardware/irq.h"
#include "hardware/uart.h"
#include "pico/stdlib.h"

static int failed;

#define CHECK(ok, ...)                     \
    do {                                   \
        if (!(ok)) {                       \
            printf("UART FAIL: ");         \
            printf(__VA_ARGS__);           \
            printf("\n");                  \
            failed = 1;                    \
        }                                  \
    } while (0)

// Reads n bytes, noting when each arrived; false if they do not come within 10 s.
static bool read_timed(uart_inst_t *u, char *buf, uint64_t *at, int n)
{
    uint64_t until = time_us_64() + 10000000;
    for (int i = 0; i < n; i++) {
        while (!uart_is_readable(u))
            if (time_us_64() > until)
                return false;
        at[i] = time_us_64();
        buf[i] = (char)uart_getc(u);
    }
    buf[n] = 0;
    return true;
}

// Says the UART is ready every 200 ms until its first byte comes, so that a client that connects
// late still sees it. The line fits in UART0's transmit FIFO, so printing it leaves the first byte's
// time unaffected.
static void announce(uart_inst_t *u, const char *name)
{
    uint64_t until = time_us_64() + 10000000, next = 0;
    while (!uart_is_readable(u) && time_us_64() < until) {
        if (time_us_64() >= next) {
            printf("%s READY\n", name);
            next = time_us_64() + 200000;
        }
    }
}

static void check_input(uart_inst_t *u, const char *name, const char *want, unsigned min_us, unsigned max_us)
{
    char buf[32];
    uint64_t at[32];
    int n = (int)strlen(want);
    announce(u, name);
    if (!read_timed(u, buf, at, n)) {
        CHECK(0, "%s: no input within 10 s", name);
        return;
    }
    CHECK(!strcmp(buf, want), "%s: received '%s', not '%s'", name, buf, want);
    for (int i = 1; i < n; i++) {
        unsigned gap = (unsigned)(at[i] - at[i - 1]);
        CHECK(gap >= min_us && gap <= max_us, "%s: byte %d came %u us after the one before, not %u to %u",
              name, i, gap, min_us, max_us);
    }
}

static volatile uint64_t tx_irq_at;

static void on_uart1(void)
{
    tx_irq_at = time_us_64();
    uart_get_hw(uart1)->imsc = 0;
}

static void unmask(void)
{
    uart_get_hw(uart1)->imsc = UART_UARTIMSC_TXIM_BITS;
}

static void unmask_then_eighth(void)
{
    unmask();
    hw_write_masked(&uart_get_hw(uart1)->ifls, 0, UART_UARTIFLS_TXIFLSEL_BITS);
}

static void unmask_then_seven_eighths(void)
{
    unmask();
    hw_write_masked(&uart_get_hw(uart1)->ifls, 4, UART_UARTIFLS_TXIFLSEL_BITS);
}

// Fills UART1's transmit FIFO with the interrupt masked, calls start, and wants the interrupt
// once `sent` characters have gone.
static void check_tx_irq(const char *what, void (*start)(void), unsigned sent)
{
    uart_hw_t *hw = uart_get_hw(uart1);
    hw->imsc = 0;
    hw_write_masked(&hw->ifls, 2, UART_UARTIFLS_TXIFLSEL_BITS);
    while (hw->fr & UART_UARTFR_BUSY_BITS)
        tight_loop_contents();
    tx_irq_at = 0;
    uint64_t begin = time_us_64();
    while (!(hw->fr & UART_UARTFR_TXFF_BITS))
        hw->dr = 'u';
    start();
    // No UART register is read and the core never sleeps, so only the FIFO draining can raise it.
    while (!tx_irq_at && time_us_64() < begin + 10000)
        tight_loop_contents();
    hw->imsc = 0;
    if (!tx_irq_at) {
        CHECK(0, "UART1: no transmit interrupt %s", what);
        return;
    }
    // A character takes 86.8 us, and the chip may have one more in its shift register than the
    // FIFO counts, so the interrupt may come a character either side of the time worked out here.
    unsigned took = (unsigned)(tx_irq_at - begin), min_us = (sent - 2) * 87, max_us = (sent + 1) * 87;
    CHECK(took >= min_us && took <= max_us, "UART1: transmit interrupt %s came after %u us, not %u to %u", what,
          took, min_us, max_us);
}

static void check_tx_irqs(void)
{
    uart_init(uart1, 115200);
    irq_set_exclusive_handler(UART1_IRQ, on_uart1);
    irq_set_enabled(UART1_IRQ, true);
    check_tx_irq("unmasked after the FIFO was filled", unmask, 16);
    check_tx_irq("with the trigger level lowered after that", unmask_then_eighth, 28);
    check_tx_irq("with the trigger level raised after that", unmask_then_seven_eighths, 4);
    irq_set_enabled(UART1_IRQ, false);
}

int main(void)
{
    stdio_init_all();
    check_tx_irqs();
    // 10 bits at 115200 baud take 86.8 us, and at 9600 baud 1041.7 us.
    check_input(uart0, "UART0", "hello uart\r", 80, 94);
    uart_init(uart1, 9600);
    check_input(uart1, "UART1", "abc", 1030, 1055);
    if (!failed)
        printf("UART PASS: input paced at 115200 and 9600 baud, transmit interrupt at the trigger level\n");
    for (;;)
        tight_loop_contents();
}
