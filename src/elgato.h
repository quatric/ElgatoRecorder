/*
 * elgato - userspace driver for the Elgato Video Capture V2 (0fd9:0037, a Conexant
 * cx231xx bridge with an integrated video decoder).
 *
 * Pure libusb, no vendor driver. Video (NTSC 720x480, UYVY) arrives on the
 * isochronous endpoint 0x84 of interface 3, and stereo 48 kHz line-in audio on
 * endpoint 0x83 of interface 2. Windows needs WinUSB on the A/V function (MI_01);
 * elgato-driver.exe installs it. macOS and Linux need nothing (Linux detaches
 * cx231xx while the app runs).
 */
#ifndef ELGATO_H
#define ELGATO_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct elgato elgato_t;

/* Errors are negative: a libusb_error value, or one of these. */
#define ELGATO_ERR_NO_DEVICE (-1001)
#define ELGATO_ERR_I2C       (-1002)
#define ELGATO_ERR_TIMEOUT   (-1003)
#define ELGATO_ERR_NO_MEMORY (-1004)
#define ELGATO_ERR_NO_DRIVER (-1005) /* Windows: present, but not bound to WinUSB */
#define ELGATO_ERR_NORM      (-1006) /* only NTSC is supported */
#define ELGATO_ERR_READBACK  (-1007) /* a bridge register did not take the value written */

typedef enum {
    ELGATO_INPUT_COMPOSITE = 0,
    ELGATO_INPUT_SVIDEO = 1,
} elgato_input_t;

typedef enum {
    ELGATO_NORM_AUTO = 0, /* NTSC */
    ELGATO_NORM_NTSC = 1, /* 525 lines / 59.94 Hz -> 720x480 */
    ELGATO_NORM_PAL = 2,  /* not supported by this driver */
} elgato_norm_t;

typedef struct {
    const uint8_t *data;   /* interleaved YUYV (Y0 Cb Y1 Cr), stride = width*2 */
    int width;
    int height;
    uint64_t sequence;
    int top_field_first;   /* always 1 */
} elgato_frame_t;

typedef void (*elgato_frame_cb)(const elgato_frame_t *frame, void *user);

typedef struct {
    uint8_t chip_id;
    uint8_t chip_cfg;
    uint8_t decoder_addr;
    uint8_t decoder_ver;
    uint8_t decoder_status;
    int integrated_decoder;
    int has_ac97;
    int vendor_audio;
    int alt_setting;
    int iso_packet_size;
} elgato_info_t;

/* Open the first Elgato V2 (vid/pid of 0 = built-in list). */
int elgato_open(elgato_t **out, uint16_t vid, uint16_t pid);
/* Stops streaming and puts every bridge register back the way it was found. */
void elgato_close(elgato_t *dev);

/* Power up the bridge, the analog front end, the decoder and the audio path. */
int elgato_init(elgato_t *dev, elgato_input_t input, elgato_norm_t norm);
int elgato_get_info(elgato_t *dev, elgato_info_t *info);
elgato_norm_t elgato_current_norm(elgato_t *dev);
int elgato_set_input(elgato_t *dev, elgato_input_t input);
/* The Elgato never captures the VBI lines, so line 21 is not available. */
int elgato_set_show_line21(elgato_t *dev, int on);

/* Picture controls, 0..255 with 128 = default. The decoder's controls are not mapped yet, so these
 * only record the value. */
int elgato_set_brightness(elgato_t *dev, int v);
int elgato_set_contrast(elgato_t *dev, int v);
int elgato_set_saturation(elgato_t *dev, int v);
int elgato_set_hue(elgato_t *dev, int v);
int elgato_set_sharpness(elgato_t *dev, int v);

/* Streaming: start launches an event thread that invokes cb per frame. */
int elgato_start(elgato_t *dev, elgato_frame_cb cb, void *user);
void elgato_stop(elgato_t *dev);

/* Audio: interleaved signed 16-bit stereo; rate (48000) is returned via *rate. */
typedef void (*elgato_audio_cb)(const int16_t *samples, int frames, void *user);
int elgato_audio_start(elgato_t *dev, elgato_audio_cb cb, void *user, int *rate);
void elgato_audio_stop(elgato_t *dev);

const char *elgato_strerror(int err);
void elgato_set_verbose(int level);

/*
 * Field parser, separate from USB so it can be unit tested. Feed it the payload of
 * each isochronous transfer in order: BT.656-style lines, each starting with
 * FF 00 00 80 (field 0) or FF 00 00 C0 (field 1) and holding 720 UYVY pixels.
 * Two complete 240-line fields become one 720x480 frame.
 */
#define ELGATO_WIDTH       720
#define ELGATO_HEIGHT      480
#define ELGATO_FIELD_LINES 240
#define ELGATO_LINE_BYTES  (ELGATO_WIDTH * 2)

typedef struct {
    uint8_t *buf;             /* carry-over plus the payload being scanned */
    size_t cap, tail;         /* tail: bytes kept from the previous payload */
    uint8_t *top, *bottom;    /* FIELD_LINES * LINE_BYTES each */
    uint8_t *frame;           /* WIDTH * HEIGHT * 2, YUYV */
    int code;                 /* code of the field being collected, -1 = none */
    int rows, bad;            /* lines kept in the current field; any of the wrong length */
    int have_top, synchronized;
    uint64_t sequence;
    elgato_frame_cb cb;
    void *user;
} elgato_parser_t;

int elgato_parser_init(elgato_parser_t *p, elgato_frame_cb cb, void *user);
void elgato_parser_free(elgato_parser_t *p);
int elgato_parser_feed(elgato_parser_t *p, const uint8_t *data, size_t len);

#ifdef __cplusplus
}
#endif
#endif
