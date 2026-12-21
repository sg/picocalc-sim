#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "picocalc-sim/bus.h"
#include "picocalc-sim/devices.h"
#include "picocalc-sim/keys.h"
#include "picocalc-sim/sim.h"

// The STM32F103 on the PicoCalc mainboard: an I2C slave at 0x1F that scans the keyboard into a
// FIFO and reports battery and backlight state. Every exchange is a register byte written
// (bit 7 set for a write, followed by the value), then two bytes read back: [state, key] for
// the FIFO register and [register, value] for most others, as pcsh's docs/southbridge.md describes.
// What some registers do depends on the firmware, as read from clockworkpi's sources and those
// of jcs's rewrite (git.jcsmith.fr/jackcartersmith/picocalc_BIOS).

enum {
    REG_TYP = 0x00,
    REG_VER = 0x01,
    REG_CFG = 0x02,
    REG_INT = 0x03,
    REG_KEY = 0x04,
    REG_BKL = 0x05,
    REG_DEB = 0x06,
    REG_FRQ = 0x07,
    REG_RST = 0x08,
    REG_FIF = 0x09,
    REG_BK2 = 0x0A,
    REG_BAT = 0x0B,
    REG_OFF = 0x0E,
    REG_COUNT = 0x20,
};

#define REG_WRITE 0x80
#define FIFO_SIZE 31
// The firmware scans the keys every 20 ms. A key held past 300 ms is sent again on the next scan,
// and then on the first scan more than 100 ms after it last was, which makes 120 ms.
#define SCAN_MS 20
#define HOLD_MS 300
#define REPEAT_MS 100
#define FIRST_REPEAT_MS ((HOLD_MS / SCAN_MS + 1) * SCAN_MS)
#define REPEAT_GAP_MS ((REPEAT_MS / SCAN_MS + 1) * SCAN_MS)

// jcs's register bits for what to do: in REG_OFF a full shutdown or a sleep after bits 5-0 in
// seconds, and in REG_RST the Pico's reset or everything's after the delay REG_CFG bits 3-2 choose.
#define JCS_OFF_MODE 0xC0
#define JCS_RST_MODE 0xC0
#define JCS_TYPE 0xCA

typedef enum { FW_1_2, FW_1_4, FW_1_6, FW_JCS } firmware_t;

static const struct {
    const char *name;
    firmware_t fw;
} firmwares[] = {
    {"1.2", FW_1_2}, {"1.4", FW_1_4}, {"1.6", FW_1_6}, {"1.7", FW_1_6}, {"jcs", FW_JCS},
};

// jcs's PWM levels, out of 511, for each step that can be written to the two backlight registers
static const uint16_t jcs_lcd_steps[] = {10, 20, 40, 60, 80, 110, 150, 200, 256, 440};
static const uint16_t jcs_kbd_steps[] = {0, 40, 110, 260};

typedef struct {
    uint8_t state;
    uint8_t key;
} fifo_item_t;

typedef struct {
    uint8_t physical;
    uint8_t reported;
    uint64_t next_us;
    bool repeated;
} held_key_t;

struct southbridge {
    pthread_mutex_t lock;
    firmware_t fw;
    uint8_t regs[REG_COUNT];
    // the backlights' brightness, 0 to 255, which with jcs's firmware is not what the registers hold
    uint8_t lcd_light, kbd_light;
    fifo_item_t fifo[FIFO_SIZE];
    int fifo_head;
    int fifo_count;
    uint8_t reply[2];
    bool caps_lock;
    bool lshift, rshift;
    held_key_t held[16];
    int nheld;
    // The level set at battery_at_us, and how far it moves each emulated microsecond, down or, while
    // charging, up.
    double battery;
    uint64_t battery_at_us;
    double battery_per_us;
    bool charging;
    uint64_t power_off_at_us;
    uint64_t reset_at_us;
    uint32_t generation;
};

// Worked out from emulated time when it is read, so a run that drains the battery stays the same
// from one run to the next.
static uint8_t battery_now(southbridge_t *sb)
{
    double moved = (double)(picocalc_sim_uptime_us() - sb->battery_at_us) * sb->battery_per_us;
    double level = sb->battery + (sb->charging ? moved : -moved);
    return (uint8_t)(level <= 0 ? 0 : level >= 100 ? 100 : level);
}

// What the keyboard controller sends for a key with Shift held. The keyboard has no keys of its
// own for paging or Home/End/Insert, so the controller reports those for shifted arrows,
// Tab, Del and Enter, and Break for Shift+Esc (see picocalc-z80's DEV_NOTES.md).
static uint8_t shifted(uint8_t key)
{
    if (key >= 'a' && key <= 'z')
        return (uint8_t)(key - 'a' + 'A');
    switch (key) {
    case '1': return '!';
    case '2': return '@';
    case '3': return '#';
    case '4': return '$';
    case '5': return '%';
    case '6': return '^';
    case '7': return '&';
    case '8': return '*';
    case '9': return '(';
    case '0': return ')';
    case '-': return '_';
    case '=': return '+';
    case '[': return '{';
    case ']': return '}';
    case '\\': return '|';
    case ';': return ':';
    case '\'': return '"';
    case ',': return '<';
    case '.': return '>';
    case '/': return '?';
    case '`': return '~';
    case PC_KEY_F1: return PC_KEY_F6;
    case PC_KEY_F2: return PC_KEY_F7;
    case PC_KEY_F3: return PC_KEY_F8;
    case PC_KEY_F4: return PC_KEY_F9;
    case PC_KEY_F5: return PC_KEY_F10;
    case PC_KEY_UP: return PC_KEY_PAGE_UP;
    case PC_KEY_DOWN: return PC_KEY_PAGE_DOWN;
    case PC_KEY_TAB: return PC_KEY_HOME;
    case PC_KEY_DEL: return PC_KEY_END;
    case PC_KEY_ENTER: return PC_KEY_INSERT;
    case PC_KEY_ESC: return PC_KEY_BREAK;
    default: return key;
    }
}

static bool is_modifier(uint8_t key)
{
    return key == PC_KEY_ALT || key == PC_KEY_LSHIFT || key == PC_KEY_RSHIFT || key == PC_KEY_SYM ||
           key == PC_KEY_CTRL;
}

static void push(southbridge_t *sb, uint8_t state, uint8_t key)
{
    if (sb->fifo_count == FIFO_SIZE)
        return;
    sb->fifo[(sb->fifo_head + sb->fifo_count) % FIFO_SIZE] = (fifo_item_t){state, key};
    sb->fifo_count++;
}

static uint8_t translate(const southbridge_t *sb, uint8_t key)
{
    bool shift = sb->lshift || sb->rshift;
    if (key >= 'a' && key <= 'z')
        return (shift != sb->caps_lock) ? shifted(key) : key;
    return shift ? shifted(key) : key;
}

void southbridge_key(southbridge_t *sb, uint8_t key, bool pressed)
{
    pthread_mutex_lock(&sb->lock);
    if (key == PC_KEY_LSHIFT)
        sb->lshift = pressed;
    else if (key == PC_KEY_RSHIFT)
        sb->rshift = pressed;
    else if (key == PC_KEY_CAPS_LOCK && pressed)
        sb->caps_lock = !sb->caps_lock;

    if (pressed) {
        uint8_t reported = is_modifier(key) || key == PC_KEY_CAPS_LOCK ? key : translate(sb, key);
        push(sb, PC_KEY_STATE_PRESSED, reported);
        if (sb->nheld < (int)(sizeof(sb->held) / sizeof(sb->held[0])))
            sb->held[sb->nheld++] =
                (held_key_t){key, reported, picocalc_sim_uptime_us() + FIRST_REPEAT_MS * 1000ull, false};
    } else {
        // The release carries the code the press reported, even if Shift changed in between.
        uint8_t reported = key;
        for (int i = 0; i < sb->nheld; i++) {
            if (sb->held[i].physical == key) {
                reported = sb->held[i].reported;
                sb->held[i] = sb->held[--sb->nheld];
                break;
            }
        }
        push(sb, PC_KEY_STATE_RELEASED, reported);
    }
    sb->generation++;
    pthread_mutex_unlock(&sb->lock);
}

// Keys that type are sent again as pressed, and the rest as held.
static bool repeats_as_pressed(uint8_t key)
{
    return (key >= 32 && key <= 127) || key == PC_KEY_ENTER || key == PC_KEY_TAB || key == PC_KEY_DEL ||
           key == PC_KEY_BACKSPACE || key == PC_KEY_UP || key == PC_KEY_DOWN || key == PC_KEY_LEFT ||
           key == PC_KEY_RIGHT;
}

// Sends again the keys that stay down, and runs a delayed power-off or reset.
void southbridge_tick(southbridge_t *sb)
{
    uint64_t now = picocalc_sim_uptime_us();
    pthread_mutex_lock(&sb->lock);
    for (int i = 0; i < sb->nheld; i++) {
        held_key_t *h = &sb->held[i];
        while (now >= h->next_us) {
            push(sb, repeats_as_pressed(h->reported) ? PC_KEY_STATE_PRESSED : PC_KEY_STATE_HOLD, h->reported);
            // clockworkpi's firmware starts the time since the last repeat at 0, so its second comes on
            // the very next scan
            bool next_scan = !h->repeated && sb->fw != FW_JCS;
            h->next_us += (next_scan ? SCAN_MS : REPEAT_GAP_MS) * 1000ull;
            h->repeated = true;
        }
    }
    bool power_off = sb->power_off_at_us && now >= sb->power_off_at_us;
    bool reset = sb->reset_at_us && now >= sb->reset_at_us;
    if (power_off)
        sb->power_off_at_us = 0;
    if (reset)
        sb->reset_at_us = 0;
    pthread_mutex_unlock(&sb->lock);

    if (reset)
        picocalc_sim_reboot("southbridge reset");
    if (power_off)
        southbridge_power_off(sb, "powered off by the southbridge");
}

void southbridge_power_off(southbridge_t *sb, const char *reason)
{
    pthread_mutex_lock(&sb->lock);
    sb->lcd_light = 0;
    sb->generation++;
    pthread_mutex_unlock(&sb->lock);
    picocalc_sim_stop(PICOCALC_SIM_POWERED_OFF, reason);
}

static void prepare_reply(southbridge_t *sb, uint8_t reg)
{
    bool official = sb->fw != FW_JCS;
    sb->reply[0] = reg;
    switch (reg) {
    case REG_VER:
        // clockworkpi's firmware gave its version only from 1.6, and before that answered 0
        sb->reply[0] = official ? 0 : reg;
        sb->reply[1] = sb->fw == FW_1_6 ? 0x16 : sb->fw == FW_JCS ? sb->regs[REG_VER] : 0;
        break;
    case REG_OFF:
        sb->reply[1] = official ? 1 : sb->regs[REG_OFF];
        if (sb->fw == FW_1_2)
            sb->reply[0] = sb->reply[1] = 0;
        break;
    case REG_FIF:
        if (sb->fifo_count) {
            fifo_item_t it = sb->fifo[sb->fifo_head];
            sb->fifo_head = (sb->fifo_head + 1) % FIFO_SIZE;
            sb->fifo_count--;
            sb->reply[0] = it.state;
            sb->reply[1] = it.key;
        } else {
            sb->reply[0] = 0;
            sb->reply[1] = 0;
        }
        break;
    case REG_KEY:
        sb->reply[0] = (uint8_t)(sb->fifo_count | (sb->caps_lock ? 0x20 : 0));
        sb->reply[1] = 0;
        break;
    case REG_BAT:
        sb->reply[1] = (uint8_t)(battery_now(sb) | (sb->charging ? 0x80 : 0));
        break;
    case REG_BKL:
    case REG_BK2:
        sb->reply[1] = sb->regs[reg];
        break;
    default:
        // clockworkpi's firmware answers 0 for a register it has no use for
        if (official)
            sb->reply[0] = sb->reply[1] = 0;
        else
            sb->reply[1] = reg < REG_COUNT ? sb->regs[reg] : 0;
        break;
    }
}

static uint8_t pwm9_to_light(unsigned pwm)
{
    return (uint8_t)(pwm >= 511 ? 255 : pwm * 255 / 511);
}

static void set_lcd_backlight(southbridge_t *sb, uint8_t value)
{
    switch (sb->fw) {
    case FW_1_6: {
        unsigned v = value / 16u * 16u;
        sb->regs[REG_BKL] = sb->lcd_light = (uint8_t)(v < 16 ? 16 : v > 240 ? 240 : v);
        break;
    }
    case FW_JCS: {
        // a step from 0 to 9, or a level from 10 to 255 as the official firmware takes it
        unsigned step = value % 10u;
        unsigned pwm = value < 10 ? jcs_lcd_steps[value] : (value - jcs_lcd_steps[0]) * 511u / 255u % 512u;
        sb->regs[REG_BKL] = (uint8_t)step;
        sb->lcd_light = pwm9_to_light(pwm);
        break;
    }
    default:
        sb->regs[REG_BKL] = sb->lcd_light = value;
        break;
    }
}

static void set_kbd_backlight(southbridge_t *sb, uint8_t value)
{
    switch (sb->fw) {
    case FW_1_6: {
        unsigned v = value / 32u * 32u;
        sb->regs[REG_BK2] = sb->kbd_light = (uint8_t)(v < 32 || v > 240 ? 0 : v);
        break;
    }
    case FW_JCS: {
        unsigned step = value % 4u;
        unsigned pwm = value < 4 ? jcs_kbd_steps[value] : (value - jcs_kbd_steps[0]) * 511u / 255u % 512u;
        sb->regs[REG_BK2] = (uint8_t)step;
        sb->kbd_light = pwm9_to_light(pwm);
        break;
    }
    default:
        sb->regs[REG_BK2] = sb->kbd_light = value < 20 ? 0 : value;
        break;
    }
}

static uint64_t seconds_us(unsigned s)
{
    return (uint64_t)s * 1000000ull;
}

static void write_register(southbridge_t *sb, uint8_t reg, uint8_t value)
{
    uint64_t now = picocalc_sim_uptime_us();
    switch (reg) {
    case REG_BKL:
        set_lcd_backlight(sb, value);
        break;
    case REG_BK2:
        set_kbd_backlight(sb, value);
        break;
    case REG_RST:
        if (sb->fw == FW_1_4 || sb->fw == FW_1_6) {
            sb->reset_at_us = now + seconds_us(value);
        } else if (sb->fw == FW_JCS && (value & JCS_RST_MODE)) {
            static const unsigned delay_ms[] = {200, 1000, 3000, 5000};
            sb->reset_at_us = now + delay_ms[(sb->regs[REG_CFG] >> 2) & 3] * 1000ull;
        }
        break;
    case REG_OFF:
        // clockworkpi's firmware makes any delay shorter than 6 seconds 6
        if (sb->fw == FW_1_4 || sb->fw == FW_1_6)
            sb->power_off_at_us = now + seconds_us(value < 6 ? 6 : value);
        else if (sb->fw == FW_JCS && (value & JCS_OFF_MODE))
            sb->power_off_at_us = now + seconds_us(value & 0x3fu);
        if (sb->fw == FW_JCS)
            sb->regs[REG_OFF] = value;
        break;
    default:
        if (sb->fw == FW_JCS && reg != REG_VER && reg != REG_TYP)
            sb->regs[reg] = value;
        break;
    }
}

static int sb_write(void *ctx, const uint8_t *src, size_t len, bool nostop)
{
    (void)nostop;
    southbridge_t *sb = ctx;
    if (len == 0)
        return 0;
    pthread_mutex_lock(&sb->lock);
    uint8_t reg = src[0] & 0x7f;
    if ((src[0] & REG_WRITE) && len >= 2 && reg < REG_COUNT) {
        write_register(sb, reg, src[1]);
        sb->generation++;
    } else if (reg == REG_RST && (sb->fw == FW_1_4 || sb->fw == FW_1_6)) {
        // clockworkpi's firmware resets a second after the register is read, as well as when written
        sb->reset_at_us = picocalc_sim_uptime_us() + seconds_us(1);
    }
    prepare_reply(sb, reg);
    pthread_mutex_unlock(&sb->lock);
    return (int)len;
}

static int sb_read(void *ctx, uint8_t *dst, size_t len, bool nostop)
{
    (void)nostop;
    southbridge_t *sb = ctx;
    pthread_mutex_lock(&sb->lock);
    for (size_t i = 0; i < len; i++)
        dst[i] = i < 2 ? sb->reply[i] : 0;
    pthread_mutex_unlock(&sb->lock);
    return (int)len;
}

// The firmware a name given to --kbd-firmware stands for, or -1; without a name, 1.6.
static int firmware_named(const char *name)
{
    if (!name)
        return FW_1_6;
    for (size_t i = 0; i < sizeof(firmwares) / sizeof(firmwares[0]); i++)
        if (!strcmp(name, firmwares[i].name))
            return (int)firmwares[i].fw;
    return -1;
}

bool southbridge_firmware_known(const char *name)
{
    return firmware_named(name) >= 0;
}

southbridge_t *southbridge_create(unsigned sda_pin, unsigned scl_pin, uint8_t addr)
{
    southbridge_t *sb = calloc(1, sizeof(*sb));
    pthread_mutex_init(&sb->lock, NULL);
    int fw = firmware_named(picocalc_sim_opts.kbd_firmware);
    if (fw < 0) {
        picocalc_sim_log("no keyboard controller firmware %s; using 1.6", picocalc_sim_opts.kbd_firmware);
        fw = FW_1_6;
    }
    sb->fw = (firmware_t)fw;
    // The screen starts lit in full, where clockworkpi's firmware starts it at 32, so that what the
    // firmware draws can be seen before it sets the light.
    if (sb->fw == FW_JCS) {
        sb->regs[REG_TYP] = JCS_TYPE;
        sb->regs[REG_VER] = 0x09;
        sb->regs[REG_CFG] = 0xc0;
        sb->regs[REG_BKL] = 9;
        sb->lcd_light = pwm9_to_light(jcs_lcd_steps[9]);
    } else {
        sb->regs[REG_BKL] = sb->lcd_light = 0xff;
    }
    sb->battery = 85;

    picocalc_sim_i2c_device_t *dev = calloc(1, sizeof(*dev));
    dev->name = "STM32 southbridge";
    dev->sda_pin = sda_pin;
    dev->scl_pin = scl_pin;
    dev->addr = addr;
    dev->write = sb_write;
    dev->read = sb_read;
    dev->ctx = sb;
    picocalc_sim_i2c_attach(dev);
    return sb;
}

void southbridge_destroy(southbridge_t *sb)
{
    pthread_mutex_destroy(&sb->lock);
    free(sb);
}

uint8_t southbridge_lcd_backlight(southbridge_t *sb)
{
    pthread_mutex_lock(&sb->lock);
    uint8_t v = sb->lcd_light;
    pthread_mutex_unlock(&sb->lock);
    return v;
}

uint8_t southbridge_kbd_backlight(southbridge_t *sb)
{
    pthread_mutex_lock(&sb->lock);
    uint8_t v = sb->kbd_light;
    pthread_mutex_unlock(&sb->lock);
    return v;
}

bool southbridge_caps_lock(southbridge_t *sb)
{
    pthread_mutex_lock(&sb->lock);
    bool v = sb->caps_lock;
    pthread_mutex_unlock(&sb->lock);
    return v;
}

bool southbridge_shift_held(southbridge_t *sb)
{
    pthread_mutex_lock(&sb->lock);
    bool v = sb->lshift || sb->rshift;
    pthread_mutex_unlock(&sb->lock);
    return v;
}

void southbridge_set_battery(southbridge_t *sb, uint8_t percent, bool charging)
{
    pthread_mutex_lock(&sb->lock);
    sb->battery = percent > 100 ? 100 : percent;
    sb->battery_at_us = picocalc_sim_uptime_us();
    sb->charging = charging;
    sb->generation++;
    pthread_mutex_unlock(&sb->lock);
}

void southbridge_set_battery_life(southbridge_t *sb, double minutes)
{
    pthread_mutex_lock(&sb->lock);
    // From the level it has reached, so the change does not move it.
    sb->battery = battery_now(sb);
    sb->battery_at_us = picocalc_sim_uptime_us();
    sb->battery_per_us = minutes > 0 ? 100.0 / (minutes * 60e6) : 0;
    pthread_mutex_unlock(&sb->lock);
}

uint8_t southbridge_battery(southbridge_t *sb)
{
    pthread_mutex_lock(&sb->lock);
    uint8_t v = battery_now(sb);
    pthread_mutex_unlock(&sb->lock);
    return v;
}

uint32_t southbridge_generation(southbridge_t *sb)
{
    pthread_mutex_lock(&sb->lock);
    uint32_t g = sb->generation;
    pthread_mutex_unlock(&sb->lock);
    return g;
}
