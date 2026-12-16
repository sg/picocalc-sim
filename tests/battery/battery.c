// Reads the battery level from the PicoCalc's keyboard controller once a second for picocalc-sim's
// CI, which runs it with different --battery, --charging and --battery-life settings
// (ci/battery-test.sh).
#include <stdio.h>

#include "hardware/gpio.h"
#include "hardware/i2c.h"
#include "pico/stdlib.h"

#define CONTROLLER 0x1f
#define REG_BAT 0x0b

int main(void)
{
    stdio_init_all();
    i2c_init(i2c1, 10000);
    gpio_set_function(6, GPIO_FUNC_I2C);
    gpio_set_function(7, GPIO_FUNC_I2C);
    gpio_pull_up(6);
    gpio_pull_up(7);
    for (int s = 0; s <= 6; s++) {
        uint8_t reg = REG_BAT, reply[2] = {0, 0};
        int ok = i2c_write_blocking(i2c1, CONTROLLER, &reg, 1, false) == 1 &&
                 i2c_read_blocking(i2c1, CONTROLLER, reply, 2, false) == 2;
        if (ok)
            printf("BATTERY %d s: %d%%%s\n", s, reply[1] & 0x7f, (reply[1] & 0x80) ? " charging" : "");
        else
            printf("BATTERY %d s: no answer\n", s);
        sleep_ms(1000);
    }
    printf("BATTERY DONE\n");
    for (;;)
        tight_loop_contents();
}
