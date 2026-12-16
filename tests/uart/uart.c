// A check of UART input for picocalc-sim's CI: what the far end of a UART sends must arrive a
// character time apart at the rate the firmware set. ci/uart-test.sh sends the input with a
// script's uart0 send and uart1 send, and ci/uart-tcp-test.sh over the UARTs' TCP servers.
#include <stdio.h>
#include <string.h>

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

int main(void)
{
    stdio_init_all();
    // 10 bits at 115200 baud take 86.8 us, and at 9600 baud 1041.7 us.
    check_input(uart0, "UART0", "hello uart\r", 80, 94);
    uart_init(uart1, 9600);
    check_input(uart1, "UART1", "abc", 1030, 1055);
    if (!failed)
        printf("UART PASS: input paced at 115200 and 9600 baud\n");
    for (;;)
        tight_loop_contents();
}
