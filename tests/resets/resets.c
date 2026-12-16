// A check for picocalc-sim's CI that resetting a peripheral block while it has an event queued, a
// UART still transmitting or an SPI still shifting frames out, loses none of the chip's other
// events: a timer alarm queued after the block's event must still fire.
#include <stdio.h>

#include "hardware/resets.h"
#include "hardware/spi.h"
#include "hardware/uart.h"
#include "pico/stdlib.h"

static int failed;
static volatile bool fired;

static int64_t on_alarm(alarm_id_t id, void *user)
{
    (void)id;
    (void)user;
    fired = true;
    return 0;
}

// Resets the blocks in bits with an alarm due after the event start() queued, and waits for it.
static void check(const char *name, void (*start)(void), uint32_t bits)
{
    fired = false;
    add_alarm_in_us(2000, on_alarm, NULL, true);
    start();
    reset_block(bits);
    unreset_block_wait(bits);
    uint64_t until = time_us_64() + 20000;
    while (!fired && time_us_64() < until)
        tight_loop_contents();
    if (!fired) {
        printf("RESET FAIL: a timer alarm was lost when %s was reset with an event queued\n", name);
        failed = 1;
    }
}

// One character at 115200 baud takes 87 us, so its transmit event is due before the alarm.
static void start_uart1(void)
{
    uart_init(uart1, 115200);
    uart_get_hw(uart1)->imsc = UART_UARTIMSC_TXIM_BITS;
    uart_putc_raw(uart1, 'x');
}

// At 100 kHz each frame takes 80 us, so the event for the first is due before the alarm.
static void start_spi0(void)
{
    spi_init(spi0, 100000);
    spi_get_hw(spi0)->imsc = SPI_SSPIMSC_TXIM_BITS;
    for (int i = 0; i < 8; i++)
        spi_get_hw(spi0)->dr = 0xa5;
}

int main(void)
{
    stdio_init_all();
    check("UART1", start_uart1, RESETS_RESET_UART1_BITS);
    check("SPI0", start_spi0, RESETS_RESET_SPI0_BITS);
    if (!failed)
        printf("RESET PASS: UART1 and SPI0 reset mid-transfer, alarms kept\n");
    for (;;)
        tight_loop_contents();
}
