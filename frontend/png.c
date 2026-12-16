#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "picocalc-sim/frontend.h"

// Dependency-free image writers: PNG with stored (uncompressed) deflate blocks inside a valid zlib
// stream, and 24-bit BMP.

static uint32_t crc_table[256];

static void crc_init(void)
{
    for (uint32_t n = 0; n < 256; n++) {
        uint32_t c = n;
        for (int k = 0; k < 8; k++)
            c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1;
        crc_table[n] = c;
    }
}

static uint32_t crc_update(uint32_t crc, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        crc = crc_table[(crc ^ p[i]) & 0xff] ^ (crc >> 8);
    return crc;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

// Appends a chunk to out, which has room for it.
static size_t chunk(uint8_t *out, const char *type, const uint8_t *data, size_t len)
{
    put32(out, (uint32_t)len);
    memcpy(out + 4, type, 4);
    if (len)
        memcpy(out + 8, data, len);
    put32(out + 8 + len, crc_update(0xffffffffu, out + 4, 4 + len) ^ 0xffffffffu);
    return 12 + len;
}

uint8_t *picocalc_sim_png_encode(const uint32_t *argb, int width, int height, size_t *len)
{
    if (!crc_table[1])
        crc_init();

    size_t row = 1 + (size_t)width * 3;
    size_t raw_len = row * (size_t)height;
    uint8_t *raw = malloc(raw_len);
    if (!raw)
        return NULL;
    for (int y = 0; y < height; y++) {
        uint8_t *r = raw + row * (size_t)y;
        r[0] = 0;
        for (int x = 0; x < width; x++) {
            uint32_t px = argb[(size_t)y * (size_t)width + (size_t)x];
            r[1 + x * 3] = (uint8_t)(px >> 16);
            r[2 + x * 3] = (uint8_t)(px >> 8);
            r[3 + x * 3] = (uint8_t)px;
        }
    }

    size_t blocks = (raw_len + 65534) / 65535;
    size_t z_len = 2 + raw_len + blocks * 5 + 4;
    uint8_t *z = malloc(z_len), *png = malloc(8 + 3 * 12 + 13 + z_len);
    if (!z || !png) {
        free(raw);
        free(z);
        free(png);
        return NULL;
    }
    size_t zp = 0;
    z[zp++] = 0x78;
    z[zp++] = 0x01;
    uint32_t a = 1, b = 0;
    for (size_t off = 0; off < raw_len; off += 65535) {
        size_t n = raw_len - off < 65535 ? raw_len - off : 65535;
        z[zp++] = off + n >= raw_len ? 1 : 0;
        z[zp++] = (uint8_t)n;
        z[zp++] = (uint8_t)(n >> 8);
        z[zp++] = (uint8_t)~n;
        z[zp++] = (uint8_t)(~n >> 8);
        memcpy(z + zp, raw + off, n);
        zp += n;
        for (size_t i = 0; i < n; i++) {
            a = (a + raw[off + i]) % 65521;
            b = (b + a) % 65521;
        }
    }
    put32(z + zp, b << 16 | a);
    zp += 4;

    uint8_t ihdr[13];
    put32(ihdr, (uint32_t)width);
    put32(ihdr + 4, (uint32_t)height);
    ihdr[8] = 8;
    ihdr[9] = 2;
    ihdr[10] = ihdr[11] = ihdr[12] = 0;

    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    memcpy(png, sig, 8);
    size_t n = 8;
    n += chunk(png + n, "IHDR", ihdr, 13);
    n += chunk(png + n, "IDAT", z, zp);
    n += chunk(png + n, "IEND", NULL, 0);
    free(raw);
    free(z);
    *len = n;
    return png;
}

bool picocalc_sim_png_write(const char *path, const uint32_t *argb, int width, int height)
{
    size_t len;
    uint8_t *png = picocalc_sim_png_encode(argb, width, height, &len);
    if (!png)
        return false;
    FILE *f = fopen(path, "wb");
    bool ok = f != NULL;
    if (ok) {
        ok = fwrite(png, 1, len, f) == len;
        ok = (fclose(f) == 0) && ok;
    }
    // The caller reports why a write failed.
    int err = errno;
    free(png);
    errno = err;
    return ok;
}

static void put32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

uint8_t *picocalc_sim_bmp_encode(const uint32_t *argb, int width, int height, size_t *len)
{
    // 24-bit rows, bottom row first, each padded to a multiple of 4 bytes.
    size_t row = ((size_t)width * 3 + 3) & ~(size_t)3, pixels = row * (size_t)height, n = 14 + 40 + pixels;
    uint8_t *bmp = calloc(1, n);
    if (!bmp)
        return NULL;
    bmp[0] = 'B';
    bmp[1] = 'M';
    put32le(bmp + 2, (uint32_t)n);
    put32le(bmp + 10, 14 + 40);
    put32le(bmp + 14, 40);
    put32le(bmp + 18, (uint32_t)width);
    put32le(bmp + 22, (uint32_t)height);
    bmp[26] = 1;
    bmp[28] = 24;
    put32le(bmp + 34, (uint32_t)pixels);
    for (int y = 0; y < height; y++) {
        uint8_t *r = bmp + 14 + 40 + row * (size_t)(height - 1 - y);
        for (int x = 0; x < width; x++) {
            uint32_t px = argb[(size_t)y * (size_t)width + (size_t)x];
            r[x * 3] = (uint8_t)px;
            r[x * 3 + 1] = (uint8_t)(px >> 8);
            r[x * 3 + 2] = (uint8_t)(px >> 16);
        }
    }
    *len = n;
    return bmp;
}
