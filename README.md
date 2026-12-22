# ElgatoRecorder

Preview and record from the analog Elgato Video Capture (V2, USB `0fd9:0037`) on Windows, macOS and Linux. Choose Composite or S-Video, save PNG snapshots, and record H.264/AAC MP4 (or MPEG-2, DV, or lossless FFV1) with an optional stop timer. Use the red and white RCA jacks for audio with either video input.

It is a C port of the Python/Tk ElgatoRecorder. The cx231xx USB transport (registers, I2C, isochronous video and audio, NTSC field assembly) is written in C on top of a vendored libusb, so there is no Python, no vendor driver and nothing to install on macOS or Linux. Windows installs its USB driver for you.

The recording, GUI, audio and build layers come from [DazzleRecorder](https://github.com/quatric/DazzleRecorder): native Win32, X11 and Cocoa front ends, and a small bundled static `ffmpeg`.

## Install

Download the build for your system from the [releases](../../releases).

- **Windows** (`*-windows-setup.exe`): the installer also installs the USB driver (WinUSB, or libusbK on Windows XP to 8.0) for the Elgato's A/V function. This is the same step Zadig does by hand. If you unzip the portable build instead, ElgatoRecorder offers to install the driver the first time it finds the device; it needs administrator rights once. `elgato-driver.exe status|uninstall` manages it.
- **macOS**: open the app. No driver is needed. Close any other app that has the device open.
- **Linux**: no driver is needed, and the app takes the device from `cx231xx` and `snd-usb-audio` while it runs. For access without root, copy `99-elgato.rules` to `/etc/udev/rules.d/` and replug the device.

## Upscaling

H.264 recordings can be scaled up to 720p, 1080p, 4K or a custom WIDTHxHEIGHT: the Size list in the Mac window,
**File ▸ Upscale H.264 Recordings** on Windows and older Macs, the Size button under Advanced on Linux, or
`--upscale SIZE` with `-x` on the command line. A preset follows the picture's shape (960x720 for 4:3, 1280x720 for
widescreen); a custom size gets black bars where the shape differs. Upscaled recordings are always deinterlaced.
4K needs a fast computer. On Linux, type a custom size into `settings.ini` as `upscale=1280x960`.

## Command line

```sh
elgato-capture --info
elgato-capture -x clip.mp4 -t 60            # one minute of H.264, Ctrl-C to stop early
elgato-capture | ffplay -f yuv4mpegpipe -
```

## Crash reports

If ElgatoRecorder crashes, it leaves a few lines in the temporary folder: what crashed and where, the call stack's addresses, the
program's version, the name and version of the operating system and the type of CPU. There are no file names, nothing from your
video or sound and nothing about you (Sentry's servers note the country and city a report comes from; the address itself is
not stored). The next time you start the program that note is sent to the developer's Sentry and
deleted, so a crash that happens to you can be fixed. Nothing is sent when nothing crashed.

It needs nothing installed: it uses the `curl` that comes with macOS, Linux and Windows 10 and later, and on a computer without
it, or with software too old to reach Sentry (Windows XP and 7, old Macs), nothing is sent and nothing else changes. To switch it
off, set the environment variable `DO_NOT_TRACK=1` (or `NO_CRASH_REPORT=1`). The code is `src/crashreport.h`.

## Limits

- NTSC only (720x480, 59.94 fields/s). PAL is rejected.
- The decoder's brightness, contrast, hue, saturation and sharpness sliders are not wired to the bridge, and line 21 / closed captions are not captured.
- Windows NTSC Composite was verified on a physical V2 with the Python version. S-Video routing needs an end-to-end test with an S-Video source, and the macOS and Linux paths of this C port have not been tried against hardware yet.
- The original Elgato Video Capture (`0fd9:0033`, em28xx) is not supported.

## Build

```sh
make test                    # macOS: parser and caption tests
make BUNDLE_FFMPEG=0 all     # macOS app and elgato-capture, no ffmpeg build
scripts/build-all.sh x86_64-linux-gnu.2.31 x86_64-windows-gnu   # needs Zig, see the script
```

CI (`.github/workflows/release.yml`) builds macOS Universal 2 (10.9+), legacy Mac OS X 10.3+ for PowerPC and Intel, Windows x86_64, x86 and ARM64 (XP and 7 compatible x86/x86_64), and Linux x86_64, x86, ARM64 and ARMv7 on glibc, plus x86_64 and ARM64 on musl. Pushing a `v*` tag publishes a release.

## Credits

The USB request encodings and register map follow Linux's [cx231xx driver](https://codebrowser.dev/linux/linux/drivers/media/usb/cx231xx/). libusb is vendored under LGPL 2.1.

The app icon is the Elgato Video Capture software's 256-pixel icon. The artwork belongs to its rights holder; check redistribution rights before publishing a release that includes it.


## Updates

ElgatoRecorder checks GitHub for a newer release when it starts and offers to install it (the Linux build asks with zenity or kdialog, and only shows the release page address without one). Set `ELGATORECORDER_NO_UPDATE_CHECK=1` to turn the check off.

---

## Contact

- Email: quatricsoftware@gmail.com
- Discord: https://discord.gg/GDsUqK498S
