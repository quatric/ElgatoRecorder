/*
 * Elgato Video Capture V2 (0fd9:0037) over libusb: the Conexant cx231xx bridge's
 * register, I2C and isochronous protocol, as the Linux cx231xx driver uses it.
 *
 * Every register this file changes is journaled first and put back by
 * elgato_close(), so the device is left as it was found.
 */
#include "elgato.h"
#include "known_devices.h"
#include "sysaudio.h"

#include <libusb.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* bridge registers and requests (Linux cx231xx) */
#define REG_TRANSPORT  0x04
#define REG_ENDPOINTS  0x18
#define REG_POWER      0x74
#define REQ_REG_WRITE  0x0C
#define REQ_REG_READ   0x0D
#define REG_ALL_BYTES  0x0F
#define AFE_ADDR       0x30
#define DECODER_ADDR   0x44

#define CONTROL_IFACE  1
#define AUDIO_IFACE    2
#define VIDEO_IFACE    3
#define VIDEO_EP       0x84
#define AUDIO_EP       0x83
#define VIDEO_ALT      3
#define AUDIO_ALT      1
#define VIDEO_PACKET   2892
#define AUDIO_PACKET   28
#define PACKETS        256
#define NUM_XFERS      6
#define CTRL_TIMEOUT_MS 2000

static int g_verbose;

static void dbg(int level, const char *fmt, ...)
{
    if (g_verbose < level)
        return;
    va_list ap;
    va_start(ap, fmt);
    fputs("elgato: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

void elgato_set_verbose(int level) { g_verbose = level; }

const char *elgato_strerror(int err)
{
    switch (err) {
    case ELGATO_ERR_NO_DEVICE: return "No Elgato capture device found";
    case ELGATO_ERR_I2C: return "I2C transfer failed";
    case ELGATO_ERR_TIMEOUT: return "timed out waiting for the device";
    case ELGATO_ERR_NO_MEMORY: return "out of memory";
    case ELGATO_ERR_NORM: return "only NTSC is supported";
    case ELGATO_ERR_READBACK: return "a bridge register did not keep the value written to it";
    case ELGATO_ERR_NO_DRIVER:
        return "an Elgato is plugged in, but its video function (MI_01) does not have the WinUSB "
               "driver, so it cannot be opened";
    }
    return libusb_strerror((enum libusb_error)err);
}

static void msleep(int ms) { usleep((useconds_t)ms * 1000); }

/* ---- the field parser ---- */

int elgato_parser_init(elgato_parser_t *p, elgato_frame_cb cb, void *user)
{
    memset(p, 0, sizeof(*p));
    p->top = malloc((size_t)ELGATO_FIELD_LINES * ELGATO_LINE_BYTES);
    p->bottom = malloc((size_t)ELGATO_FIELD_LINES * ELGATO_LINE_BYTES);
    p->frame = malloc((size_t)ELGATO_HEIGHT * ELGATO_LINE_BYTES);
    p->cap = 4096;
    p->buf = malloc(p->cap);
    p->code = -1;
    p->cb = cb;
    p->user = user;
    if (!p->top || !p->bottom || !p->frame || !p->buf) {
        elgato_parser_free(p);
        return ELGATO_ERR_NO_MEMORY;
    }
    return 0;
}

void elgato_parser_free(elgato_parser_t *p)
{
    free(p->top);
    free(p->bottom);
    free(p->frame);
    free(p->buf);
    memset(p, 0, sizeof(*p));
}

/* A field has ended: field 0 is kept, field 1 completes the frame. Lost lines drop the field. */
static void end_field(elgato_parser_t *p)
{
    int complete = p->synchronized && p->rows == ELGATO_FIELD_LINES && !p->bad;
    p->synchronized = 1;
    p->rows = 0;
    p->bad = 0;
    if (p->code == 0x80) {
        /* the lines just collected are in `bottom`, the scratch field */
        uint8_t *t = p->top;
        p->top = p->bottom;
        p->bottom = t;
        p->have_top = complete;
        return;
    }
    int have = p->have_top;
    p->have_top = 0;
    if (!complete || !have)
        return;
    for (int i = 0; i < ELGATO_FIELD_LINES; i++)
        for (int f = 0; f < 2; f++) {
            const uint8_t *s = (f ? p->bottom : p->top) + (size_t)i * ELGATO_LINE_BYTES;
            uint8_t *d = p->frame + (size_t)(2 * i + f) * ELGATO_LINE_BYTES;
            for (int k = 0; k < ELGATO_LINE_BYTES; k += 2) { /* UYVY -> YUYV */
                d[k] = s[k + 1];
                d[k + 1] = s[k];
            }
        }
    if (p->cb) {
        elgato_frame_t fr = { p->frame, ELGATO_WIDTH, ELGATO_HEIGHT, p->sequence++, 1 };
        p->cb(&fr, p->user);
    }
}

int elgato_parser_feed(elgato_parser_t *p, const uint8_t *data, size_t len)
{
    if (!len)
        return 0;
    if (!data)
        return ELGATO_ERR_NO_MEMORY;
    size_t n = p->tail + len;
    if (n + 16 > p->cap) {
        uint8_t *nb = realloc(p->buf, n + 4096);
        if (!nb)
            return ELGATO_ERR_NO_MEMORY;
        p->buf = nb;
        p->cap = n + 4096;
    }
    memcpy(p->buf + p->tail, data, len);
    uint8_t *b = p->buf;
    long prev = -1;
    size_t i = 0;
    while (n >= 4 && i + 3 < n) {
        uint8_t *f = memchr(b + i, 0xff, n - 3 - i);
        if (!f)
            break;
        size_t m = (size_t)(f - b);
        if (f[1] || f[2] || (f[3] != 0x80 && f[3] != 0xc0)) {
            i = m + 1;
            continue;
        }
        int code = f[3];
        if (prev >= 0) {
            size_t row = m - ((size_t)prev + 4);
            if (p->rows < ELGATO_FIELD_LINES) {
                if (row == ELGATO_LINE_BYTES)
                    memcpy(p->bottom + (size_t)p->rows * ELGATO_LINE_BYTES, b + prev + 4, row);
                else
                    p->bad = 1;
                p->rows++;
            }
            if (code != p->code)
                end_field(p);
        }
        p->code = code;
        prev = (long)m;
        i = m + 4;
    }
    if (prev < 0) {
        /* keep at most a partial line if the payload had no line start */
        if (n <= ELGATO_LINE_BYTES + 4) {
            p->tail = n;
        } else {
            memmove(b, b + n - 3, 3);
            p->tail = 3;
        }
        return 0;
    }
    size_t keep = n - (size_t)prev;
    if (keep > ELGATO_LINE_BYTES + 7) {
        /* a line start with no following one: sync is lost */
        memmove(b, b + n - 3, 3);
        p->tail = 3;
        p->rows = 0;
        p->bad = 0;
        p->have_top = 0;
        p->synchronized = 0;
    } else {
        memmove(b, b + prev, keep);
        p->tail = keep;
    }
    return 0;
}

/* ---- the device ---- */

typedef struct iso_stream {
    struct elgato *owner;
    int iface;
    uint8_t ep;
    int psize;
    void (*sink)(struct elgato *dev, const uint8_t *p, size_t len);
    struct libusb_transfer *xfers[NUM_XFERS];
    uint8_t *bufs[NUM_XFERS];
    uint8_t *join;           /* a transfer's valid packets, back to back */
    volatile int running;
    int active;
    int align; /* bytes in a whole sample frame; 0 = no trimming */
} iso_stream_t;

enum { J_BRIDGE, J_I2C, J_RELEASE };
typedef struct {
    int kind;
    uint8_t dev, alen, size;
    uint16_t reg;
    uint32_t val;
} journal_t;
#define JOURNAL_MAX 192

struct elgato {
    libusb_context *ctx;
    libusb_device_handle *h;
    elgato_input_t input;
    int released;
    journal_t journal[JOURNAL_MAX];
    int njournal;
    int audio_claimed, video_claimed;

    iso_stream_t video, audio;
    pthread_t thread;
    int thread_started;
    volatile int thread_quit;
    elgato_parser_t parser;
    int parser_ready;
    elgato_audio_cb audio_cb;
    void *audio_user;
    sa_input_t *sys_audio;
    int a_chan, a_sub, a_bits; /* the audio streaming format from the descriptors */
};

static void video_sink(elgato_t *dev, const uint8_t *p, size_t len);
static void audio_sink(elgato_t *dev, const uint8_t *p, size_t len);

/* ---- bridge registers and the internal I2C master ---- */

static int ctl(elgato_t *dev, uint8_t type, uint8_t req, uint16_t value, uint16_t index, uint8_t *buf, int len)
{
    int r = libusb_control_transfer(dev->h, type, req, value, index, buf, (uint16_t)len, CTRL_TIMEOUT_MS);
    if (r < 0) {
        dbg(1, "control %02x/%02x value %04x index %04x: %s", type, req, value, index, libusb_strerror(r));
        return r;
    }
    return r == len ? 0 : ELGATO_ERR_I2C;
}

static int bridge_read(elgato_t *dev, uint16_t reg, uint32_t *out)
{
    uint8_t b[4] = { 0 };
    int r = ctl(dev, 0xC0, REQ_REG_READ, REG_ALL_BYTES, reg, b, 4);
    if (!r)
        *out = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
    return r;
}

static int bridge_write_checked(elgato_t *dev, uint16_t reg, uint32_t v)
{
    uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
    int r = ctl(dev, 0x40, REQ_REG_WRITE, REG_ALL_BYTES, reg, b, 4);
    if (r)
        return r;
    if (reg == REG_POWER)
        msleep(20);
    uint32_t back;
    if ((r = bridge_read(dev, reg, &back)))
        return r;
    if (back != v) {
        dbg(0, "bridge register 0x%02x read back 0x%08x, expected 0x%08x", reg, back, v);
        return ELGATO_ERR_READBACK;
    }
    return 0;
}

static int i2c_read(elgato_t *dev, int device, int reg, int alen, int size, uint32_t *out)
{
    uint8_t b[4] = { 0 };
    uint16_t value = (uint16_t)((device << 9) | 0x20 | (alen << 2) | 1);
    int r = ctl(dev, 0xC0, 4, value, (uint16_t)reg, b, size);
    if (!r)
        *out = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
    return r;
}

static int i2c_write(elgato_t *dev, int device, int reg, int alen, int size, uint32_t v)
{
    uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
    uint16_t value = (uint16_t)((device << 9) | 0x20 | (alen << 2) | 1);
    return ctl(dev, 0x40, 0, value, (uint16_t)reg, b, size);
}

static void jpush(elgato_t *dev, journal_t j)
{
    if (dev->njournal < JOURNAL_MAX)
        dev->journal[dev->njournal++] = j;
    else
        dbg(0, "restore journal full");
}

/* Read-modify-write one I2C register, remembering the old value so close can put it back. */
static int change(elgato_t *dev, int device, int reg, int size, uint32_t clear, uint32_t enable, int alen)
{
    uint32_t prev;
    int r = i2c_read(dev, device, reg, alen, size, &prev);
    if (r)
        return r;
    jpush(dev, (journal_t){ J_I2C, (uint8_t)device, (uint8_t)alen, (uint8_t)size, (uint16_t)reg, prev });
    return i2c_write(dev, device, reg, alen, size, (prev & ~clear) | enable);
}

#define TRY(x) do { int r_ = (x); if (r_) return r_; } while (0)
#define DEC(reg, size, clear, enable) TRY(change(dev, DECODER_ADDR, reg, size, clear, enable, 2))

/* the bridge's own bits in a register, saved for close */
static int bridge_or(elgato_t *dev, uint16_t reg, uint32_t mask)
{
    uint32_t prev;
    TRY(bridge_read(dev, reg, &prev));
    jpush(dev, (journal_t){ J_BRIDGE, 0, 0, 4, reg, prev });
    return bridge_write_checked(dev, reg, prev | mask);
}

/* The analog front end must be clocked and calibrated before the decoder answers. */
static int clock_front_end(elgato_t *dev)
{
    static const int saved[] = { 0x00, 0x01, 0x02, 0x05, 0x08, 0x0B, 0x23, 0x43, 0x63, 0x27, 0x47, 0x67,
                                 0x22, 0x42, 0x62 };
    static const int clamps[] = { 0x23, 0x43, 0x63 }, reset[] = { 0x27, 0x47, 0x67 },
                     calibration[] = { 0x22, 0x42, 0x62 };
    for (size_t i = 0; i < sizeof(saved) / sizeof(saved[0]); i++) {
        uint32_t v;
        TRY(i2c_read(dev, AFE_ADDR, saved[i], 2, 1, &v));
        jpush(dev, (journal_t){ J_I2C, AFE_ADDR, 2, 1, (uint16_t)saved[i], v });
    }
    TRY(i2c_write(dev, AFE_ADDR, 0x01, 2, 1, 0x3C));
    TRY(i2c_write(dev, AFE_ADDR, 0x00, 2, 1, 0x42));
    TRY(i2c_write(dev, AFE_ADDR, 0x05, 2, 1, 0x0F));
    int latched = 0;
    for (int i = 0; i < 10 && !latched; i++) {
        uint32_t v = 0;
        TRY(i2c_write(dev, AFE_ADDR, 0x08, 2, 1, 0x18));
        TRY(i2c_read(dev, AFE_ADDR, 0x08, 2, 1, &v));
        if (v == 0x18)
            latched = 1;
        else
            msleep(5);
    }
    if (!latched) {
        dbg(0, "the analog PLL power setting did not latch");
        return ELGATO_ERR_READBACK;
    }
    TRY(i2c_write(dev, AFE_ADDR, 0x02, 2, 1, 0x40));
    msleep(5);
    TRY(i2c_write(dev, AFE_ADDR, 0x02, 2, 1, 0));
    for (int i = 0; i < 3; i++)
        TRY(i2c_write(dev, AFE_ADDR, clamps[i], 2, 1, 0));
    TRY(i2c_write(dev, AFE_ADDR, 0x0B, 2, 1, 2));
    for (int i = 0; i < 3; i++)
        TRY(i2c_write(dev, AFE_ADDR, reset[i], 2, 1, 0x17));
    for (int i = 0; i < 3; i++)
        TRY(i2c_write(dev, AFE_ADDR, calibration[i], 2, 1, 0x10));
    msleep(5);
    for (int i = 0; i < 3; i++)
        TRY(i2c_write(dev, AFE_ADDR, reset[i], 2, 1, 0x07));
    return 0;
}

/* The settings that differ between Composite and S-Video. */
static int route_input(elgato_t *dev, int composite)
{
    TRY(change(dev, AFE_ADDR, 0x028, 1, 0x30, composite ? 0x10 : 0, 2));
    if (!composite)
        TRY(change(dev, AFE_ADDR, 0x048, 1, 0x30, 0, 2));
    /* ADC2 carries chroma in S-Video mode, and its audio route is cleared */
    DEC(0x104, 4, 0x01FFB1A0, composite ? 0x01000010 : 0x01001010);
    DEC(0x400, 4, 0x60F, composite ? 0x21 : 0x221);
    return 0;
}

int elgato_init(elgato_t *dev, elgato_input_t input, elgato_norm_t norm)
{
    if (!dev)
        return ELGATO_ERR_NO_DEVICE;
    if (norm == ELGATO_NORM_PAL)
        return ELGATO_ERR_NORM;
    int r = libusb_claim_interface(dev->h, CONTROL_IFACE);
    if (r) {
        dbg(0, "cannot claim interface %d: %s", CONTROL_IFACE, libusb_strerror(r));
        return r;
    }
    jpush(dev, (journal_t){ J_RELEASE, 0, 0, 0, CONTROL_IFACE, 0 });

    uint32_t power;
    TRY(bridge_read(dev, REG_POWER, &power));
    jpush(dev, (journal_t){ J_BRIDGE, 0, 0, 4, REG_POWER, power });
    static const uint32_t stages[] = { 0x08, 0x48, 0x78 };
    for (int i = 0; i < 3; i++)
        TRY(bridge_write_checked(dev, REG_POWER, (power & ~0x17Fu) | stages[i]));
    TRY(clock_front_end(dev));

    DEC(0x102, 1, 1, 1);
    TRY(i2c_write(dev, DECODER_ADDR, 0x102, 2, 1, 0));
    DEC(0x002, 1, 0xFF, 0x76);
    DEC(0x001, 1, 0xFF, 0x40);
    TRY(route_input(dev, input == ELGATO_INPUT_COMPOSITE));
    DEC(0x33C, 4, 0, 0x80000000u);
    DEC(0x340, 4, 0xFFFFFFFFu, 0x0DF7DF83);
    DEC(0x488, 4, 0, 0x18000000);
    DEC(0x401, 1, 0xFF, 0xE8);
    DEC(0x404, 4, 3, 0x82);
    DEC(0x115, 1, 0, 0x0C);
    DEC(0x116, 1, 0, 0x04);
    /* stereo line-in; the endpoint itself is only enabled by elgato_audio_start */
    TRY(change(dev, 0x4C, 0x0F, 1, 0xFF, 0, 1));
    TRY(change(dev, 0x4C, 0x0E, 1, 0xFF, 0x80, 1));
    DEC(0x810, 1, 0, 1);
    DEC(0x124, 4, 0xFFFFFFFFu, 0);
    DEC(0x91C, 4, 0, 0x01000000);
    DEC(0x910, 4, 0xFFFFFFFFu, 0);
    DEC(0x800, 4, 0xFFFFFFFFu, 0x03000001);
    DEC(0x8D0, 4, 0xFFFFFFFFu, 0x00063073);
    /* PATH1_VOL_CTL: the AVC threshold, and the volume byte the cx231xx driver sets (0x24); left at 0 it is
     * full scale and a line-level source clips */
    /* ELGATO_AUDIO_VOLUME=0..255 overrides the byte (higher is quieter, about 0.5 dB a step) while this is tuned */
    const char *ev = getenv("ELGATO_AUDIO_VOLUME");
    unsigned vol = ev && *ev ? (unsigned)strtoul(ev, NULL, 0) : 0x24;
    DEC(0x8D4, 4, 0xFF, 0x7FFF0000u | (vol > 255 ? 255 : vol));
    DEC(0x8DC, 4, 0, 0x7FFF0000);
    DEC(0x810, 1, 1, 0);
    dev->input = input;
    return 0;
}

int elgato_set_input(elgato_t *dev, elgato_input_t input)
{
    int r = route_input(dev, input == ELGATO_INPUT_COMPOSITE);
    if (!r)
        dev->input = input;
    return r;
}

int elgato_get_info(elgato_t *dev, elgato_info_t *info)
{
    (void)dev;
    memset(info, 0, sizeof(*info));
    info->decoder_addr = DECODER_ADDR;
    info->integrated_decoder = 1;
    info->alt_setting = VIDEO_ALT;
    info->iso_packet_size = VIDEO_PACKET;
    return 0;
}

elgato_norm_t elgato_current_norm(elgato_t *dev) { (void)dev; return ELGATO_NORM_NTSC; }
int elgato_set_show_line21(elgato_t *dev, int on) { (void)dev; (void)on; return 0; }
int elgato_set_brightness(elgato_t *dev, int v) { (void)dev; (void)v; return 0; }
int elgato_set_contrast(elgato_t *dev, int v) { (void)dev; (void)v; return 0; }
int elgato_set_saturation(elgato_t *dev, int v) { (void)dev; (void)v; return 0; }
int elgato_set_hue(elgato_t *dev, int v) { (void)dev; (void)v; return 0; }
int elgato_set_sharpness(elgato_t *dev, int v) { (void)dev; (void)v; return 0; }

/* ---- open and close ---- */

static int is_wanted(const struct libusb_device_descriptor *d, uint16_t vid, uint16_t pid, const char **name)
{
    if (vid && pid) {
        *name = "requested device";
        return d->idVendor == vid && d->idProduct == pid;
    }
    for (size_t i = 0; i < KNOWN_DEVICE_COUNT; i++)
        if (d->idVendor == known_devices[i].vid && d->idProduct == known_devices[i].pid) {
            *name = known_devices[i].name;
            return 1;
        }
    return 0;
}

/* Walk the bus instead of libusb_open_device_with_vid_pid(), which hides why
 * a device that is plugged in could not be opened (on Windows: no WinUSB). */
static libusb_device_handle *find_and_open(libusb_context *ctx, uint16_t vid, uint16_t pid, int *found,
                                           int *open_err)
{
    libusb_device **list;
    libusb_device_handle *h = NULL;
    ssize_t n = libusb_get_device_list(ctx, &list);
    if (n < 0) {
        *open_err = (int)n;
        return NULL;
    }
    for (ssize_t i = 0; i < n && !h; i++) {
        struct libusb_device_descriptor d;
        const char *name = NULL;
        if (libusb_get_device_descriptor(list[i], &d) || !is_wanted(&d, vid, pid, &name))
            continue;
        (*found)++;
        int r = libusb_open(list[i], &h);
        if (r) {
            dbg(0, "found %s (%04x:%04x) but cannot open it: %s", name, d.idVendor, d.idProduct,
                libusb_strerror(r));
            *open_err = r;
            h = NULL;
        } else {
            dbg(1, "found %s (%04x:%04x)", name, d.idVendor, d.idProduct);
        }
    }
    libusb_free_device_list(list, 1);
    return h;
}

int elgato_open(elgato_t **out, uint16_t vid, uint16_t pid)
{
    elgato_t *dev = calloc(1, sizeof(*dev));
    if (!dev)
        return ELGATO_ERR_NO_MEMORY;
    int r = libusb_init_context(&dev->ctx, NULL, 0);
    if (r) {
        free(dev);
        return r;
    }
    int found = 0, err = 0;
    dev->h = find_and_open(dev->ctx, vid, pid, &found, &err);
    if (!dev->h) {
        libusb_exit(dev->ctx);
        free(dev);
        if (!found)
            return ELGATO_ERR_NO_DEVICE;
#ifdef _WIN32
        if (err == LIBUSB_ERROR_NOT_SUPPORTED || err == LIBUSB_ERROR_NOT_FOUND)
            return ELGATO_ERR_NO_DRIVER;
#endif
        return err ? err : ELGATO_ERR_NO_DEVICE;
    }
    /* On Linux, cx231xx and snd-usb-audio own the interfaces: take them while we run, give them back at exit */
    libusb_set_auto_detach_kernel_driver(dev->h, 1);
    *out = dev;
    return 0;
}

#ifdef _WIN32
/* WinUSB keeps its isochronous pipes busy until the handle closes: reopen and check the alternates. */
static void verify_alternates(elgato_t *dev)
{
    int found = 0, err = 0;
    libusb_device_handle *h = find_and_open(dev->ctx, 0, 0, &found, &err);
    if (!h)
        return;
    if (libusb_claim_interface(h, CONTROL_IFACE) == 0) {
        const int ifaces[] = { VIDEO_IFACE, AUDIO_IFACE };
        for (int i = 0; i < 2; i++) {
            uint8_t alt = 0xff;
            if (libusb_claim_interface(h, ifaces[i]))
                continue;
            if (libusb_control_transfer(h, 0x81, 0x0A, 0, (uint16_t)ifaces[i], &alt, 1, CTRL_TIMEOUT_MS) == 1 &&
                alt != 0)
                libusb_set_interface_alt_setting(h, ifaces[i], 0);
            libusb_release_interface(h, ifaces[i]);
        }
        libusb_release_interface(h, CONTROL_IFACE);
    }
    libusb_close(h);
}
#endif

void elgato_close(elgato_t *dev)
{
    if (!dev)
        return;
    elgato_audio_stop(dev);
    elgato_stop(dev);
    if (dev->h) {
        int used_streams = dev->video_claimed || dev->audio_claimed;
        for (int i = dev->njournal - 1; i >= 0; i--) {
            const journal_t *j = &dev->journal[i];
            if (j->kind == J_BRIDGE)
                bridge_write_checked(dev, j->reg, j->val);
            else if (j->kind == J_I2C)
                i2c_write(dev, j->dev, j->reg, j->alen, j->size, j->val);
            else
                libusb_release_interface(dev->h, j->reg);
        }
        libusb_close(dev->h);
#ifdef _WIN32
        if (used_streams)
            verify_alternates(dev);
#else
        (void)used_streams;
#endif
    }
    if (dev->ctx)
        libusb_exit(dev->ctx);
    if (dev->parser_ready)
        elgato_parser_free(&dev->parser);
    free(dev);
}

/* ---- isochronous streaming ---- */

/* One libusb event thread serves both streams; it runs while either is active. */
static void *event_thread(void *arg)
{
    elgato_t *dev = arg;
    while (!__atomic_load_n(&dev->thread_quit, __ATOMIC_ACQUIRE)) {
        struct timeval tv = { 0, 100000 };
        libusb_handle_events_timeout_completed(dev->ctx, &tv, NULL);
    }
    return NULL;
}

static void LIBUSB_CALL iso_cb(struct libusb_transfer *xfer)
{
    iso_stream_t *s = xfer->user_data;
    int running = __atomic_load_n(&s->running, __ATOMIC_ACQUIRE);
    if (xfer->status == LIBUSB_TRANSFER_COMPLETED) {
        size_t n = 0;
        for (int i = 0; i < xfer->num_iso_packets; i++) {
            struct libusb_iso_packet_descriptor *pd = &xfer->iso_packet_desc[i];
            size_t len = pd->actual_length;
            if (pd->status != LIBUSB_TRANSFER_COMPLETED || !len || len > (size_t)s->psize)
                continue;
            if (s->ep == AUDIO_EP)
                len -= s->align > 0 ? len % (size_t)s->align : 0;
            memcpy(s->join + n, libusb_get_iso_packet_buffer_simple(xfer, (unsigned)i), len);
            n += len;
        }
        if (n && running)
            s->sink(s->owner, s->join, n);
    } else if (xfer->status != LIBUSB_TRANSFER_CANCELLED) {
        dbg(0, "isochronous transfer on endpoint 0x%02x ended with status %d", s->ep, xfer->status);
    }
    if (__atomic_load_n(&s->running, __ATOMIC_ACQUIRE) && xfer->status != LIBUSB_TRANSFER_NO_DEVICE &&
        libusb_submit_transfer(xfer) == 0)
        return;
    __atomic_sub_fetch(&s->active, 1, __ATOMIC_SEQ_CST);
}

static void stop_event_thread(elgato_t *dev)
{
    if (!__atomic_load_n(&dev->video.running, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&dev->audio.running, __ATOMIC_ACQUIRE) && dev->thread_started) {
        __atomic_store_n(&dev->thread_quit, 1, __ATOMIC_RELEASE);
        pthread_join(dev->thread, NULL);
        dev->thread_started = 0;
    }
}

static void stream_stop(elgato_t *dev, iso_stream_t *s)
{
    if (!__atomic_load_n(&s->running, __ATOMIC_ACQUIRE) && !__atomic_load_n(&s->active, __ATOMIC_SEQ_CST)) {
        stop_event_thread(dev);
        return;
    }
    __atomic_store_n(&s->running, 0, __ATOMIC_RELEASE);
    for (int i = 0; i < NUM_XFERS; i++)
        if (s->xfers[i])
            libusb_cancel_transfer(s->xfers[i]);
    /* the event thread reaps the cancelled transfers */
    for (int t = 0; t < 2000 && __atomic_load_n(&s->active, __ATOMIC_SEQ_CST) > 0; t++)
        msleep(1);
    int still_active = __atomic_load_n(&s->active, __ATOMIC_SEQ_CST);
    if (still_active > 0) {
        dbg(0, "timed out waiting for %d transfers on endpoint 0x%02x to cancel", still_active, s->ep);
    } else {
        for (int i = 0; i < NUM_XFERS; i++) {
            if (s->xfers[i])
                libusb_free_transfer(s->xfers[i]);
            free(s->bufs[i]);
            s->xfers[i] = NULL;
            s->bufs[i] = NULL;
        }
        free(s->join);
        s->join = NULL;
    }
    libusb_set_interface_alt_setting(dev->h, s->iface, 0);
    stop_event_thread(dev);
}

/* The alternate setting and the bridge's endpoint enables are already set; queue the transfers. */
static int stream_start(elgato_t *dev, iso_stream_t *s)
{
    int r = 0;
    s->join = malloc((size_t)s->psize * PACKETS);
    if (!s->join)
        return ELGATO_ERR_NO_MEMORY;
    if (!dev->thread_started) {
        __atomic_store_n(&dev->thread_quit, 0, __ATOMIC_RELEASE);
        if (pthread_create(&dev->thread, NULL, event_thread, dev)) {
            free(s->join);
            s->join = NULL;
            return ELGATO_ERR_NO_MEMORY;
        }
        dev->thread_started = 1;
    }
    __atomic_store_n(&s->running, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < NUM_XFERS; i++) {
        s->xfers[i] = libusb_alloc_transfer(PACKETS);
        s->bufs[i] = malloc((size_t)s->psize * PACKETS);
        if (!s->xfers[i] || !s->bufs[i]) {
            r = ELGATO_ERR_NO_MEMORY;
            break;
        }
        libusb_fill_iso_transfer(s->xfers[i], dev->h, s->ep, s->bufs[i], s->psize * PACKETS, PACKETS, iso_cb, s, 0);
        libusb_set_iso_packet_lengths(s->xfers[i], (unsigned)s->psize);
        __atomic_add_fetch(&s->active, 1, __ATOMIC_SEQ_CST);
        if ((r = libusb_submit_transfer(s->xfers[i]))) {
            __atomic_sub_fetch(&s->active, 1, __ATOMIC_SEQ_CST);
            dbg(0, "submit transfer on endpoint 0x%02x: %s", s->ep, libusb_strerror(r));
            break;
        }
    }
    if (r)
        stream_stop(dev, s);
    return r;
}

static int claim_stream_interface(elgato_t *dev, int iface, int *claimed)
{
    if (*claimed)
        return 0;
    int r = libusb_claim_interface(dev->h, iface);
    if (r)
        return r;
    jpush(dev, (journal_t){ J_RELEASE, 0, 0, 0, (uint16_t)iface, 0 });
    *claimed = 1;
    return 0;
}

static void video_sink(elgato_t *dev, const uint8_t *p, size_t len) { elgato_parser_feed(&dev->parser, p, len); }

int elgato_start(elgato_t *dev, elgato_frame_cb cb, void *user)
{
    int r;
    if (dev->video.running)
        return 0;
    if (dev->parser_ready)
        elgato_parser_free(&dev->parser);
    if ((r = elgato_parser_init(&dev->parser, cb, user)))
        return r;
    dev->parser_ready = 1;
    if ((r = claim_stream_interface(dev, VIDEO_IFACE, &dev->video_claimed))) {
        dbg(0, "cannot claim the video interface: %s", libusb_strerror(r));
        return r;
    }
    if ((r = libusb_set_interface_alt_setting(dev->h, VIDEO_IFACE, VIDEO_ALT))) {
        dbg(0, "cannot select the video alternate setting: %s", libusb_strerror(r));
        return r;
    }
    if ((r = bridge_or(dev, REG_TRANSPORT, 0x100)) || (r = bridge_or(dev, REG_ENDPOINTS, 0x08)))
        return r;
    dev->video = (iso_stream_t){ .owner = dev, .iface = VIDEO_IFACE, .ep = VIDEO_EP, .psize = VIDEO_PACKET,
                                 .sink = video_sink };
    return stream_start(dev, &dev->video);
}

void elgato_stop(elgato_t *dev) { stream_stop(dev, &dev->video); }

/* ---- audio: the line-in's USB audio streaming endpoint, read directly ---- */

/* Samples arrive as the descriptors say (channels, bytes per sample); the callers want 16-bit stereo in the CPU's order. */
static void audio_sink(elgato_t *dev, const uint8_t *p, size_t len)
{
    if (!dev->audio_cb)
        return;
    int ch = dev->a_chan, sub = dev->a_sub, frame = ch * sub;
    int16_t s[512];
    while (len >= (size_t)frame) {
        size_t n = len / (size_t)frame;
        if (n > 256)
            n = 256;
        for (size_t i = 0; i < n; i++, p += frame) {
            for (int c = 0; c < 2; c++) {
                const uint8_t *q = p + (c < ch ? c : 0) * sub; /* mono plays on both sides */
                /* little-endian signed; keep the top 16 bits (8-bit samples are signed too) */
                s[2 * i + c] = sub == 1 ? (int16_t)(q[0] << 8) : (int16_t)(q[sub - 2] | q[sub - 1] << 8);
            }
        }
        dev->audio_cb(s, (int)n, dev->audio_user);
        len -= n * (size_t)frame;
    }
}

/* The audio endpoint's packet size and the stream's format, read from the configuration descriptor
 * (the box's firmware has changed between revisions). Falls back to 48 kHz 16-bit stereo, 28 bytes. */
static void audio_format(elgato_t *dev, int *psize, int *rate)
{
    *psize = AUDIO_PACKET, *rate = 48000;
    dev->a_chan = 2, dev->a_sub = 2, dev->a_bits = 16;
    struct libusb_config_descriptor *cfg = NULL;
    if (libusb_get_active_config_descriptor(libusb_get_device(dev->h), &cfg) || !cfg)
        return;
    for (int i = 0; i < cfg->bNumInterfaces; i++) {
        const struct libusb_interface *itf = &cfg->interface[i];
        for (int a = 0; a < itf->num_altsetting; a++) {
            const struct libusb_interface_descriptor *d = &itf->altsetting[a];
            if (d->bInterfaceNumber != AUDIO_IFACE || d->bAlternateSetting != AUDIO_ALT)
                continue;
            for (int e = 0; e < d->bNumEndpoints; e++) {
                const struct libusb_endpoint_descriptor *ep = &d->endpoint[e];
                if (ep->bEndpointAddress != AUDIO_EP)
                    continue;
                int w = ep->wMaxPacketSize, size = (w & 0x7ff) * (1 + ((w >> 11) & 3));
                if (size >= 4 && size <= 3 * 1024)
                    *psize = size;
            }
            /* class-specific FORMAT_TYPE_I: channels, bytes and bits per sample, then the sampling rate(s) */
            for (int o = 0; o + 8 < d->extra_length;) {
                const uint8_t *x = d->extra + o;
                if (x[0] < 2)
                    break;
                if (x[0] >= 8 && x[1] == 0x24 && x[2] == 2 && x[3] == 1) {
                    int ch = x[4], sub = x[5], bits = x[6];
                    if (ch >= 1 && ch <= 8 && sub >= 1 && sub <= 4 && bits >= 8 && bits <= sub * 8) {
                        dev->a_chan = ch, dev->a_sub = sub, dev->a_bits = bits;
                        if (x[0] >= 11 && (x[8] | x[9] << 8 | x[10] << 16))
                            *rate = x[8] | x[9] << 8 | x[10] << 16;
                    }
                }
                o += x[0];
            }
        }
    }
    libusb_free_config_descriptor(cfg);
}

/* The OS audio input device for this box (Core Audio, WASAPI or ALSA). */
static int start_system_audio(elgato_t *dev, elgato_audio_cb cb, void *user, int *rate)
{
    struct libusb_device_descriptor dd;
    char product[128] = "";
    libusb_get_device_descriptor(libusb_get_device(dev->h), &dd);
    if (dd.iProduct)
        libusb_get_string_descriptor_ascii(dev->h, dd.iProduct, (unsigned char *)product, sizeof(product));
    dev->sys_audio = sa_input_start(dd.idVendor, dd.idProduct, product, cb, user, rate);
    if (!dev->sys_audio)
        return LIBUSB_ERROR_NOT_FOUND;
    dbg(1, "audio through the system input device (%s) at %d Hz", sa_backend_name(), rate ? *rate : 0);
    return 0;
}

int elgato_audio_start(elgato_t *dev, elgato_audio_cb cb, void *user, int *rate)
{
    int r;
    if (dev->audio.running || dev->sys_audio)
        return 0;
    /* Line In selected: never touch the box's own audio interface */
    if (sa_line_in())
        return start_system_audio(dev, cb, user, rate);
    if ((r = claim_stream_interface(dev, AUDIO_IFACE, &dev->audio_claimed)) ||
        (r = libusb_set_interface_alt_setting(dev->h, AUDIO_IFACE, AUDIO_ALT)) ||
        (r = bridge_or(dev, REG_TRANSPORT, 0x9300)) || (r = bridge_or(dev, REG_ENDPOINTS, 0x0C))) {
        /* The OS audio driver owns the interface: record from its input device instead. */
        if (start_system_audio(dev, cb, user, rate) == 0)
            return 0;
        dbg(0, "cannot open the audio interface: %s", elgato_strerror(r));
        return r;
    }
    dev->audio_cb = cb;
    dev->audio_user = user;
    int psize, arate;
    audio_format(dev, &psize, &arate);
    dbg(1, "audio endpoint: %d-byte packets, %d Hz, %d channels of %d bits in %d bytes", psize, arate, dev->a_chan,
        dev->a_bits, dev->a_sub);
    if (rate)
        *rate = arate;
    dev->audio = (iso_stream_t){ .owner = dev, .iface = AUDIO_IFACE, .ep = AUDIO_EP, .psize = psize,
                                 .align = dev->a_chan * dev->a_sub, .sink = audio_sink };
    return stream_start(dev, &dev->audio);
}

void elgato_audio_stop(elgato_t *dev)
{
    if (dev->sys_audio) {
        sa_input_stop(dev->sys_audio);
        dev->sys_audio = NULL;
    }
    stream_stop(dev, &dev->audio);
}
