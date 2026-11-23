/* USB IDs of the supported capture boxes, shared by the driver and the Windows driver installer. */
#ifndef ELGATO_KNOWN_DEVICES_H
#define ELGATO_KNOWN_DEVICES_H

#include <stdint.h>

static const struct {
    uint16_t vid, pid;
    const char *name;
    int mi; /* the interface that gets WinUSB on Windows: MI_01 groups the audio and video interfaces 1-3 */
} known_devices[] = {
    { 0x0fd9, 0x0037, "Elgato Video Capture", 1 },
};

#define KNOWN_DEVICE_COUNT (sizeof(known_devices) / sizeof(known_devices[0]))

#endif
