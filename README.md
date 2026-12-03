# Mbox 2 (DIY) driver for macOS

A Core Audio driver for the Digidesign Mbox 2 and Mbox 2 Mini (USB ID 0dba:3000),
written after Avid's own drivers stopped working on modern macOS.

- 2 inputs and 2 outputs, 24-bit, 48 kHz
- Appears as **Mbox 2 (DIY)** in System Preferences > Sound and in every audio app
- A user-space plug-in (no kernel extension). Tested on Catalina (Intel) and macOS 26 (Apple Silicon M4)
- Reconnects automatically if the Mbox is unplugged and plugged back in

## Supported hardware

| Mbox 2 | Mbox 2 Mini |
|:---:|:---:|
| <img src="docs/mbox2.png" alt="Mbox 2, front and back" width="380"> | <img src="docs/mbox2-mini.png" alt="Mbox 2 Mini, front and back" width="380"> |
| 2 mic/line/DI inputs, S/PDIF, MIDI | 1 mic/line + 1 line/DI input |
| Tested: inputs 1 and 2, playback | Tested: inputs 1 and 2, playback |

Both report USB ID **0dba:3000** and use the same driver. Firmware 1.38 or newer is
recommended (check with `ioreg -p IOUSB -l -w0 | grep bcdDevice`: 312 = 1.38, 320 = 1.40).
The Mbox 2's S/PDIF and MIDI ports are not supported yet.

## Install

1. Run `bash make_installer.sh` once on a Mac with the Xcode Command Line Tools
   (`xcode-select --install`). It builds **MboxDIY-1.0.pkg** in this folder.
2. Double-click the .pkg. The first time, right-click it and choose **Open**, because
   the package is not notarised by Apple.
3. Plug in the Mbox. The green light comes on when the driver has booted it.

To remove the driver, double-click **Uninstall MboxDIY.command**.

For development, `bash install.sh` builds and installs straight from source.

## macOS 14 and later (usbaudiod)

Newer macOS runs **usbaudiod**, which grabs the Mbox's USB audio interfaces even though
it cannot use them. The installer adds a small helper (a launchd job,
`uk.co.hlsaudio.MboxDIY.helper`). It runs when an Mbox 2 is plugged in and at startup.
If usbaudiod is holding the Mbox, the helper restarts usbaudiod once, and the driver
takes the interfaces as they come free. It only acts on an Mbox 2 (0dba:3000).
Other class-compliant USB audio devices drop out for about a second when this happens.

Manual equivalent: `sudo killall usbaudiod`

## Using it

- Set apps to **48000 Hz**, the box's native rate.
- Use Mbox 2 (DIY) for both input and output. Everything then runs on the box's
  clock, so no aggregate device is needed.
- Hear yourself with no delay through the Mbox headphone output, using the Mix knob.
  Mute software input monitoring (for example Renoise's Line Input) to avoid an echo.

## How it works

`MboxDIY.c` runs inside coreaudiod. A real-time USB thread:

1. sends the Mbox 2 boot request (vendor request 0x85) until the box answers READY
2. selects interface 4 alt 2 (capture, endpoint 0x85) and interface 2 alt 2
   (playback, endpoint 0x03), and sets 48 kHz on the endpoints
3. streams 48 frames per 1 ms USB frame of 24-bit big-endian stereo each way

Timing is taken from the USB bus frame counter: the box is locked to the 1 ms USB tick.
Zero timestamps stay fixed until the next period. If they change between calls,
Core Audio re-plans its IO cycle and skips every other buffer.

The protocol details come from the Linux kernel's snd-usb-audio Mbox 2 support
(sound/usb/quirks.c and quirks-table.h).

## Troubleshooting

Watch the driver:

    log stream --predicate 'eventMessage CONTAINS "MboxDIY:"'

You should see "found Mbox 2", "boot READY" and "streaming (playback on)".
For detailed timing logs, rebuild with `-DMBOX_DIAG=1` added to the clang line.

`tools/` has two test programs:

- `mbox2probe.c` records straight from USB, without the driver. Uninstall the
  driver before running it.
- `halrec.c` records through Core Audio and reports any timestamp jumps.
