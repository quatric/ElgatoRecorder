/* Feeds synthetic cx231xx line data through the field parser, in odd-sized chunks. */
#include "elgato.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define L ELGATO_LINE_BYTES

static int frames, failures;
static uint8_t last[ELGATO_HEIGHT * L];

static void on_frame(const elgato_frame_t *f, void *user)
{
    (void)user;
    frames++;
    memcpy(last, f->data, sizeof(last));
}

/* byte value encodes the frame number, the frame row and the column */
static uint8_t pattern(int frame, int row, int col) { return (uint8_t)(row * 7 + col * 3 + frame * 31); }

/* one line: start code, then 720 UYVY pixels (`cut` bytes short to make a bad line) */
static size_t put_line(uint8_t *out, int field, int frame, int row, int cut)
{
    out[0] = 0xff; out[1] = 0; out[2] = 0; out[3] = field ? 0xc0 : 0x80;
    int n = L - cut;
    for (int c = 0; c < n; c++) {
        uint8_t v = pattern(frame, row, c);
        out[4 + c] = v == 0xff ? 0xfe : v; /* 0xff would look like a line start */
    }
    return 4 + (size_t)n;
}

static void run(int nframes, int broken_frame, int expect_frames, int expect_last)
{
    size_t cap = (size_t)nframes * ELGATO_HEIGHT * (L + 4) + 4 * (L + 4);
    /* field 0 is all of the even rows, then field 1 all of the odd ones */
    uint8_t *t = malloc(cap), *o = t;
    for (int f = 0; f < nframes; f++)
        for (int fld = 0; fld < 2; fld++)
            for (int i = 0; i < ELGATO_FIELD_LINES; i++) {
                int y = 2 * i + fld;
                o += put_line(o, fld, f, y, f == broken_frame && y == 101 ? 10 : 0);
            }
    o += put_line(o, 0, nframes, 0, 0);
    o += put_line(o, 0, nframes, 1, 0);

    elgato_parser_t p;
    frames = 0;
    if (elgato_parser_init(&p, on_frame, NULL)) {
        puts("FAIL: init");
        exit(1);
    }
    for (size_t off = 0, n; off < (size_t)(o - t); off += n) {
        n = 2891 + (off / 2891) % 7; /* chunk sizes that never line up with the lines */
        if (n > (size_t)(o - t) - off)
            n = (size_t)(o - t) - off;
        elgato_parser_feed(&p, t + off, n);
    }
    elgato_parser_free(&p);
    if (frames != expect_frames) {
        printf("FAIL: %d frames, expected %d\n", frames, expect_frames);
        failures++;
        free(t);
        return;
    }
    for (int y = 0; y < ELGATO_HEIGHT; y++)
        for (int c = 0; c < L; c += 2) {
            /* YUYV out of UYVY in: each pair swapped */
            uint8_t a = pattern(expect_last, y, c + 1), b = pattern(expect_last, y, c);
            a = a == 0xff ? 0xfe : a;
            b = b == 0xff ? 0xfe : b;
            if (last[y * L + c] != a || last[y * L + c + 1] != b) {
                printf("FAIL: pixel mismatch at row %d column %d\n", y, c);
                failures++;
                        free(t);
                return;
            }
        }
    printf("ok: %d frames, last is frame %d\n", frames, expect_last);
    free(t);
}

int main(void)
{
    run(5, -1, 4, 4); /* the first frame only gets the parser in sync */
    run(5, 2, 3, 4);  /* a short line drops its whole frame */

    elgato_parser_t p;
    if (elgato_parser_init(&p, on_frame, NULL) != 0 ||
        elgato_parser_feed(&p, NULL, 0) != 0 ||
        elgato_parser_feed(&p, NULL, 16) == 0) {
        puts("FAIL: null/empty feed edge cases");
        failures++;
    }
    elgato_parser_free(&p);

    return failures ? 1 : 0;
}
