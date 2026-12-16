<h1 align="center">Falcon</h1>

<p align="center"><b>The original Xbox Video Camera (OmniVision OV519 / OV530), emulated on an ESP32-S3</b></p>

<p align="center">
  <a href="https://github.com/Team-Resurgent/Falcon/blob/master/LICENSE.md"><img src="https://img.shields.io/badge/License-GPLv3-blue.svg" alt="License: GPL v3"></a>
  <a href="https://github.com/Team-Resurgent/Falcon/actions/workflows/release.yml"><img src="https://github.com/Team-Resurgent/Falcon/actions/workflows/release.yml/badge.svg" alt="Release"></a>
  <a href="https://discord.gg/VcdSfajQGK"><img src="https://img.shields.io/badge/chat-on%20discord-7289da.svg?logo=discord" alt="Discord"></a>
</p>

<p align="center">
  <a href="https://ko-fi.com/J3J7L5UMN"><img src="https://ko-fi.com/img/githubbutton_sm.svg" alt="ko-fi"></a>
  <a href="https://www.patreon.com/teamresurgent"><img src="https://img.shields.io/badge/Patreon-F96854?style=for-the-badge&logo=patreon&logoColor=white" alt="Patreon"></a>
</p>

<p align="center">
  <a href="https://github.com/Team-Resurgent/Falcon/releases/latest"><img src="https://img.shields.io/badge/download-latest-brightgreen.svg?style=for-the-badge&logo=github" alt="Download"></a>
</p>

Falcon makes an ESP32-S3 present itself as the **original Xbox Video Camera**
(OmniVision **OV530 / OV519**, the same bridge as the Sony EyeToy) so an
**unmodified** host — the Xbox Video Chat app, or Linux `gspca_ov519` on a PC —
sees a real camera. No app patching.

<p align="center">
  <img src="docs/xbox-video-chat-preview.png" alt="Falcon's test card live in the original Xbox Video Chat app" width="540"><br>
  <i>Falcon's animated test card, captured from an original Xbox running the retail Video Chat app.</i>
</p>

> ✅ **Working on a real Xbox.** The retail Xbox Video Chat app detects the device
> as a camera and shows live colour video from it.

**Milestone 1 (this repo):** stream a pre-encoded animated **MJPEG** test card (320×240
on the Xbox; 160×120 and 640×480 also supported) that the retail Xbox Video Chat app displays live in its self-view window.
Audio (the separate Xbox Communicator, a.k.a. "Hawk" — see
[Eagle](https://github.com/Team-Resurgent/Eagle)) and real camera input are future work.

## How it works

The Xbox Video Camera is a **vendor-specific** USB device (interface class `0xFF`,
one isochronous IN endpoint `0x81` with five alt-settings), **not** UVC. Its OV519
bridge has an on-chip JPEG engine, so the iso stream is Motion-JPEG framed with
OV519 markers (`FF FF FF 50` start-of-frame, `FF FF FF 51` end-of-frame).

Falcon reproduces this:
- **`usb_descriptors.c`** — byte-faithful device/config/string descriptors
  (VID/PID `045E:028C`, "Microsoft" / "Xbox Video Camera", the 5 iso alt-settings).
- **`ov519_control.c`** — answers the OV519 vendor register protocol (bRequest
  `0x01`) and fakes the OV7648 SCCB sensor so the host's detect/init passes
  (sensor IDs `0x1C/0x1D = 0x7F/0xA2`, `0x0A/0x0B = 0x76/0x48`).
- **`ov519_stream.c`** — packetizes the MJPEG frames with OV519 SOF/EOF framing.
- **`falcon_class.c`** — a custom TinyUSB class driver: owns interface 0, handles
  `SET_INTERFACE` (alt→bandwidth), drives the iso IN endpoint.
- **`tools/gen_checkerboard_jpegs.py`** — pre-encodes the animated test-card frames
  (all three sizes, `--multi`) into `main/checkerboard_jpegs.h`.

Spec + provenance: the reverse-engineering behind this is the Darkone83 /
Team Resurgent "Xbox-live-camera-research-project" (EEPROM descriptor, OV519 init,
MJPEG framing).

## Build & flash

ESP-IDF ≥ 5.5, ESP32-S3. The **native USB port is the camera**, so flash/log over
the **UART bridge (COM3)**:

```bash
idf.py set-target esp32s3
idf.py -p COM3 build flash monitor
```

Pick the USB identity in `menuconfig` → *Falcon camera emulator*:
- **Xbox Video Camera (045E:028C)** — for the real Xbox.
- **Sony EyeToy (054C:0155)** — for previewing on a Linux PC (gspca matches this id).

To regenerate the frames (e.g. different pattern/size):
```bash
python tools/gen_checkerboard_jpegs.py --out main/checkerboard_jpegs.h \
    --image tools/testcard.png --multi
```

The project builds with **no extra setup** — the two things below are handled for
you or are off by default:

- **dwc2 EP0-SETUP-DMA crash fix (automatic).** `esp_tinyusb` is a managed
  component (re-downloaded pristine), so a required one-line ESP32-S3 fix in its
  `dcd_dwc2.c` is re-applied by `patches/apply_tinyusb_patch.py`, which the build
  runs for you every configure (idempotent). Without it, DMA-mode streaming
  crashes ~2–3 s in on the Xbox. Details in [`patches/README.md`](patches/README.md).
- **WiFi debug logging (off by default).** No `wifi_creds.h` is needed to build.
  To mirror logs over UDP while the board is on a distant Xbox, enable
  *Falcon camera emulator → WiFi UDP live-log broadcast* in `menuconfig`, then
  `cp main/wifi_creds.h.example main/wifi_creds.h` and fill in your SSID/password
  (`wifi_creds.h` is gitignored). Keep it **off** for real Xbox tests — joining
  WiFi breaks the Xbox's timing-strict USB enumeration.

## Verify on a PC (no Xbox) — Linux

Build with the **EyeToy** identity (`menuconfig` → *Falcon camera emulator* →
*USB identity* → Sony EyeToy) and plug the **native USB** port into a Linux box:
```bash
dmesg | tail             # expect gspca_ov519 binding
v4l2-ctl --list-devices  # the camera appears
ffplay /dev/video0       # or guvcview / Cheese
```
Success = a stock viewer shows the live 320×240 stream.

This is a vendor-specific device (not UVC), so Windows has no in-box driver;
inspect it there with USB Device Tree Viewer for the descriptors, or
Wireshark+USBPcap to watch the OV519 control traffic and carve out a JPEG.

## Status / notes

- **Works:** on an original Xbox the retail *Xbox Video Chat* app enumerates the
  device, runs its full OV519/OV7648 init, and shows the animated test card in
  correct colour (see the screenshot above). Frames also decode on Linux
  `gspca_ov519`, PSCam4Windows and picojpeg.
- **Delivery:** a continuous, gap-free MJPEG over the iso IN endpoint (alt 3,
  768-byte packets at 320×240), received in full by the console's OHCI.
- **Xbox Video Chat compatibility (the "green screen" fix).** The retail app embeds a
  Windows `usbcamd`-style minidriver with a few hard requirements on the JPEG:
  - SOF0 (`FF C0`) must sit at **byte `0x24E`** — segment order SOI, APP0, DQT×2,
    DHT×4, SOF0, SOS. Anything else is rejected and the preview stays solid green.
  - The JPEG must be **4:2:0** (H2V2): the app maps it to I420 with 160×120 chroma
    planes. 4:1:1/4:2:2 give mis-registered colour.
  - The OV519 header format byte `[0x0A]` must be `0x01` (12 bpp I420); `0x00` is
    luma-only.
  `tools/jpeg_h4v1.py:encode_xbox420()` produces exactly this layout (and asserts it).
- **Limitations / future work:**
  - Video is a fixed pre-encoded test card (no real camera or live source yet);
    replace it with `tools/gen_checkerboard_jpegs.py --image <file> [--animate]`.
  - **Resolutions:** the firmware serves 160×120, 320×240 and 640×480 test cards,
    picked at stream start from the OV519 size registers the host programs
    (`0x10` = width/16, `0x11` = height/8). The Video Chat app only ever requests
    320×240 (verified on hardware); the other two sizes are checked offline by
    decoding them with the app's own JPEG decoder (176×144 / 352×288 reuse the
    160 / 320 register values and are scaled by the app).
  - No audio: the Xbox Communicator ("Hawk") is a separate device and isn't emulated
    here — see [Eagle](https://github.com/Team-Resurgent/Eagle) for that.
