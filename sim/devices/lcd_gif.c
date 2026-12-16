#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "picocalc-sim/devices.h"
#include "picocalc-sim/sim.h"

// Records the LCD as an animated GIF in emulated time. Between slices the emulation thread looks at
// the LCD every FRAME_US and queues a copy when it has changed; a thread of the recorder's own
// compresses the queue, so the machine is not held up by it. Each frame of the file holds only the
// rectangle that changed, with the unchanged pixels in it transparent, and has its own colour table.

#define W PICOCALC_SIM_LCD_WIDTH
#define H PICOCALC_SIM_LCD_HEIGHT
// GIF delays count hundredths of a second, and browsers slow any delay under two of them to ten.
#define FRAME_US 20000
#define QUEUE 8

typedef struct {
    uint32_t px[W * H];
    uint64_t at_us;
} frame_t;

static struct {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    atomic_bool on;
    bool ending;
    uint64_t end_us;
    frame_t *queue;
    unsigned head, n;
    pthread_t thread;
    FILE *f;
    char path[512];

    // Kept by the emulation thread.
    uint64_t start_us, next_us;
    uint32_t lcd_gen;
    uint8_t backlight;
    bool sampled;
    uint32_t last[W * H], scratch[W * H];

    // Kept by the recorder's thread: the image the file shows so far, and the frame waiting for
    // the next one to say how long it is shown.
    uint32_t canvas[W * H], held[W * H];
    uint64_t held_at;
    bool have_held, wrote_one;
    uint8_t idx[W * H];
} g = {.lock = PTHREAD_MUTEX_INITIALIZER, .changed = PTHREAD_COND_INITIALIZER};

// LZW, as GIF uses it: codes of 3 to 12 bits packed from the low bit, in blocks of up to 255 bytes.
#define HASH 8192
static uint32_t hash_key[HASH];
static uint16_t hash_code[HASH];

typedef struct {
    FILE *f;
    uint8_t block[256];
    unsigned n, bits;
    uint32_t acc;
} bits_t;

static void put_code(bits_t *o, unsigned code, unsigned size)
{
    o->acc |= (uint32_t)code << o->bits;
    o->bits += size;
    while (o->bits >= 8) {
        o->block[1 + o->n++] = (uint8_t)o->acc;
        o->acc >>= 8;
        o->bits -= 8;
        if (o->n == 255) {
            o->block[0] = 255;
            fwrite(o->block, 1, 256, o->f);
            o->n = 0;
        }
    }
}

static void lzw(FILE *f, const uint8_t *idx, size_t n, unsigned min)
{
    bits_t o = {.f = f};
    unsigned clear = 1u << min, eoi = clear + 1, next = eoi + 1, size = min + 1;
    fputc((int)min, f);
    memset(hash_key, 0, sizeof(hash_key));
    put_code(&o, clear, size);
    unsigned prefix = idx[0];
    for (size_t i = 1; i < n; i++) {
        uint32_t key = (prefix << 8 | idx[i]) + 1;
        unsigned h = (key * 2654435761u) >> 19;
        while (hash_key[h] && hash_key[h] != key)
            h = (h + 1) & (HASH - 1);
        if (hash_key[h]) {
            prefix = hash_code[h];
            continue;
        }
        put_code(&o, prefix, size);
        // The decoder adds each entry a code later than the encoder, so the width grows as soon
        // as the entry about to be made needs it.
        if (next >= 1u << size && size < 12)
            size++;
        if (next < 4096) {
            hash_key[h] = key;
            hash_code[h] = (uint16_t)next++;
        } else {
            put_code(&o, clear, size);
            memset(hash_key, 0, sizeof(hash_key));
            next = eoi + 1;
            size = min + 1;
        }
        prefix = idx[i];
    }
    put_code(&o, prefix, size);
    if (next >= 1u << size && size < 12)
        size++;
    put_code(&o, eoi, size);
    put_code(&o, 0, (8 - o.bits) % 8);
    if (o.n) {
        o.block[0] = (uint8_t)o.n;
        fwrite(o.block, 1, o.n + 1, f);
    }
    fputc(0, f);
}

// The top bits of a channel, repeated down to fill the byte, so white stays white.
static uint8_t keep_bits(uint8_t v, unsigned bits)
{
    uint8_t top = (uint8_t)(v & (0xff << (8 - bits)));
    uint8_t out = top;
    for (unsigned s = bits; s < 8; s += bits)
        out |= (uint8_t)(top >> s);
    return out;
}

static uint32_t reduce(uint32_t c, const uint8_t *bits)
{
    return (uint32_t)keep_bits((uint8_t)(c >> 16), bits[0]) << 16 | (uint32_t)keep_bits((uint8_t)(c >> 8), bits[1]) << 8 |
           keep_bits((uint8_t)c, bits[2]);
}

static void put16(FILE *f, unsigned v)
{
    fputc((int)(v & 0xff), f);
    fputc((int)(v >> 8), f);
}

// Writes the frame px, shown for delay hundredths of a second, over what the file shows so far.
static void write_frame(const uint32_t *px, unsigned delay)
{
    unsigned x0 = 0, y0 = 0, x1 = W - 1, y1 = H - 1;
    if (g.wrote_one) {
        x0 = W, y0 = H, x1 = 0, y1 = 0;
        for (unsigned y = 0; y < H; y++)
            for (unsigned x = 0; x < W; x++)
                if (px[y * W + x] != g.canvas[y * W + x]) {
                    x0 = x < x0 ? x : x0;
                    x1 = x > x1 ? x : x1;
                    y0 = y < y0 ? y : y0;
                    y1 = y > y1 ? y : y1;
                }
        // Nothing changed: a single transparent pixel still carries the delay.
        if (x0 > x1)
            x0 = x1 = y0 = y1 = 0;
    }
    unsigned w = x1 - x0 + 1, h = y1 - y0 + 1;

    // Exact colours when the changed pixels have few enough of them, and otherwise fewer bits of
    // each channel until they fit.
    static const uint8_t depths[][3] = {{8, 8, 8}, {5, 6, 5}, {4, 5, 4}, {4, 4, 4}, {3, 4, 3}, {3, 3, 3}, {2, 3, 2}};
    uint32_t palette[256];
    unsigned colours = 0;
    bool transparent = false;
    for (size_t d = 0; d < sizeof(depths) / sizeof(depths[0]); d++) {
        uint32_t keys[1024];
        uint8_t slot_index[1024];
        memset(keys, 0xff, sizeof(keys));
        colours = 0;
        transparent = false;
        bool fits = true;
        for (unsigned y = y0; y <= y1 && fits; y++)
            for (unsigned x = x0; x <= x1; x++) {
                uint32_t c = px[y * W + x];
                uint8_t *out = &g.idx[(y - y0) * w + (x - x0)];
                if (g.wrote_one && c == g.canvas[y * W + x]) {
                    transparent = true;
                    *out = 0xff;
                    continue;
                }
                c = reduce(c, depths[d]) & 0xffffff;
                unsigned s = (c * 2654435761u) >> 22;
                while (keys[s] != 0xffffffffu && keys[s] != c)
                    s = (s + 1) & 1023;
                if (keys[s] == 0xffffffffu) {
                    if (colours == 255) {
                        fits = false;
                        break;
                    }
                    keys[s] = c;
                    slot_index[s] = (uint8_t)colours;
                    palette[colours++] = c;
                }
                *out = slot_index[s];
            }
        if (fits)
            break;
    }
    unsigned entries = colours + (transparent ? 1 : 0), bits = 1;
    while ((1u << bits) < entries)
        bits++;
    if (transparent)
        for (size_t i = 0; i < (size_t)w * h; i++)
            if (g.idx[i] == 0xff)
                g.idx[i] = (uint8_t)colours;

    FILE *f = g.f;
    // Each frame is drawn over the last, which is what lets it hold only what changed.
    const uint8_t gce[] = {0x21, 0xf9, 4, (uint8_t)(1 << 2 | (transparent ? 1 : 0)), (uint8_t)delay, (uint8_t)(delay >> 8),
                           (uint8_t)colours, 0};
    fwrite(gce, 1, sizeof(gce), f);
    fputc(0x2c, f);
    put16(f, x0);
    put16(f, y0);
    put16(f, w);
    put16(f, h);
    fputc((int)(0x80 | (bits - 1)), f);
    for (unsigned i = 0; i < 1u << bits; i++) {
        uint32_t c = i < colours ? palette[i] : 0;
        const uint8_t rgb[3] = {(uint8_t)(c >> 16), (uint8_t)(c >> 8), (uint8_t)c};
        fwrite(rgb, 1, 3, f);
    }
    lzw(f, g.idx, (size_t)w * h, bits < 2 ? 2 : bits);

    for (unsigned y = y0; y <= y1; y++)
        memcpy(&g.canvas[y * W + x0], &px[y * W + x0], w * sizeof(uint32_t));
    g.wrote_one = true;
}

static unsigned hundredths(uint64_t at_us)
{
    return (unsigned)((at_us - g.start_us) / 10000);
}

static void write_held(uint64_t until_us)
{
    unsigned delay = hundredths(until_us) - hundredths(g.held_at);
    write_frame(g.held, delay < 2 ? 2 : delay > 0xffff ? 0xffff : delay);
}

static void *writer(void *arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g.lock);
        while (!g.n && !g.ending)
            pthread_cond_wait(&g.changed, &g.lock);
        if (!g.n) {
            pthread_mutex_unlock(&g.lock);
            break;
        }
        // The slot is the recorder's until n says otherwise, as the emulation thread fills others.
        frame_t *fr = &g.queue[g.head];
        pthread_mutex_unlock(&g.lock);
        if (g.have_held)
            write_held(fr->at_us);
        memcpy(g.held, fr->px, sizeof(g.held));
        g.held_at = fr->at_us;
        g.have_held = true;
        pthread_mutex_lock(&g.lock);
        g.head = (g.head + 1) % QUEUE;
        g.n--;
        pthread_cond_broadcast(&g.changed);
        pthread_mutex_unlock(&g.lock);
    }
    if (g.have_held)
        write_held(g.end_us);
    fputc(0x3b, g.f);
    bool failed = ferror(g.f) != 0;
    if (fclose(g.f) != 0 || failed)
        picocalc_sim_log("cannot write %s: %s", g.path, errno ? strerror(errno) : "write failed");
    else
        picocalc_sim_log("saved %s", g.path);
    return NULL;
}

bool picocalc_gif_record(const char *path, char *why, size_t whylen)
{
    picocalc_gif_close();
    FILE *f = fopen(path, "wb");
    if (!f) {
        if (why)
            snprintf(why, whylen, "%s", errno == ENOENT ? "the folder does not exist" : strerror(errno));
        picocalc_sim_log("cannot write %s: %s", path, strerror(errno));
        return false;
    }
    frame_t *queue = malloc(QUEUE * sizeof(frame_t));
    if (!queue) {
        fclose(f);
        if (why)
            snprintf(why, whylen, "out of memory");
        return false;
    }
    fwrite("GIF89a", 1, 6, f);
    put16(f, W);
    put16(f, H);
    // No global colour table, as every frame has its own; 8 bits of each channel.
    const uint8_t screen[] = {0x70, 0, 0};
    fwrite(screen, 1, sizeof(screen), f);
    // Played over and over.
    const uint8_t loop[] = {0x21, 0xff, 11, 'N', 'E', 'T', 'S', 'C', 'A', 'P', 'E', '2', '.', '0', 3, 1, 0, 0, 0};
    fwrite(loop, 1, sizeof(loop), f);

    snprintf(g.path, sizeof(g.path), "%s", path);
    g.f = f;
    g.queue = queue;
    g.head = g.n = 0;
    g.ending = false;
    g.have_held = g.wrote_one = false;
    g.start_us = g.next_us = picocalc_sim_uptime_us();
    g.sampled = false;
    if (pthread_create(&g.thread, NULL, writer, NULL) != 0) {
        fclose(f);
        free(queue);
        g.queue = NULL;
        if (why)
            snprintf(why, whylen, "cannot start a thread");
        return false;
    }
    atomic_store(&g.on, true);
    return true;
}

bool picocalc_gif_recording(void)
{
    return atomic_load(&g.on);
}

void picocalc_gif_close(void)
{
    pthread_mutex_lock(&g.lock);
    if (!atomic_load(&g.on)) {
        pthread_mutex_unlock(&g.lock);
        return;
    }
    atomic_store(&g.on, false);
    g.ending = true;
    g.end_us = picocalc_sim_uptime_us();
    pthread_cond_broadcast(&g.changed);
    pthread_mutex_unlock(&g.lock);
    pthread_join(g.thread, NULL);
    free(g.queue);
    g.queue = NULL;
}

void picocalc_gif_sample(st7365p_t *lcd, southbridge_t *sb)
{
    if (!atomic_load_explicit(&g.on, memory_order_acquire))
        return;
    uint64_t now = picocalc_sim_uptime_us();
    if (now < g.next_us)
        return;
    // Frames fall on a grid of FRAME_US from the start, however far past it the slice ran.
    uint64_t at = now - (now - g.start_us) % FRAME_US;
    g.next_us = at + FRAME_US;
    uint32_t gen = st7365p_generation(lcd);
    uint8_t backlight = southbridge_lcd_backlight(sb);
    if (g.sampled && gen == g.lcd_gen && backlight == g.backlight)
        return;
    g.lcd_gen = gen;
    g.backlight = backlight;
    st7365p_render(lcd, g.scratch, backlight);
    if (g.sampled && !memcmp(g.scratch, g.last, sizeof(g.last)))
        return;
    memcpy(g.last, g.scratch, sizeof(g.last));
    g.sampled = true;

    pthread_mutex_lock(&g.lock);
    while (g.n == QUEUE && atomic_load(&g.on))
        pthread_cond_wait(&g.changed, &g.lock);
    if (atomic_load(&g.on)) {
        frame_t *fr = &g.queue[(g.head + g.n) % QUEUE];
        memcpy(fr->px, g.scratch, sizeof(fr->px));
        fr->at_us = at;
        g.n++;
        pthread_cond_broadcast(&g.changed);
    }
    pthread_mutex_unlock(&g.lock);
}
