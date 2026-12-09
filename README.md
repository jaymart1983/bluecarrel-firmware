# Bluecarrel firmware

E-reader firmware for the **Xteink X4 Pro**, built to pair with the
[Bluecarrel](https://github.com/jaymart1983/bluecarrel-app) Android app. The phone keeps the reader's library,
reading positions and firmware in sync with your own
[Calibre-Web Automated](https://github.com/crocodilestick/Calibre-Web-Automated) server over Bluetooth.

```text
Kindle (optional: shelfback) ──▶ Calibre-Web Automated (HTTPS) ──▶ Bluecarrel app (Android) ──▶ Xteink X4 Pro (this firmware)
```

- **Companion Android app:** [jaymart1983/bluecarrel-app](https://github.com/jaymart1983/bluecarrel-app) — connects to CWA over HTTPS and syncs books, reading positions and firmware over Bluetooth.
- **Optional Kindle ingest:** [jaymart1983/shelfback](https://github.com/jaymart1983/shelfback) — automatically pulls your Kindle books into Calibre-Web Automated and prepares covers for e-ink readers.

It started as a fork of [CrossPoint Reader](https://github.com/crosspoint-reader/crosspoint-reader) and keeps its EPUB
engine and reading experience; see [Credits](#credits).

## Quick start

1. **Install the [Bluecarrel Android app](https://github.com/jaymart1983/bluecarrel-app/releases)** (`v1.0.28+`) on your phone.
2. **Flash this firmware** onto your X4 Pro — either **directly from your Android phone over a USB-C cable** (easiest, no computer needed) or from a computer with `esptool` (recommended if you want a 16 MB backup of stock firmware first). See [First install over USB](#first-install-over-usb) below.
3. **Make sure your microSD card is formatted FAT32** and inserted in the reader (Bluecarrel stores synced EPUBs and its `.crosspoint/` cache on the card).
4. **Configure Calibre-Web Automated** with HTTPS, OPDS, and KOReader Sync enabled — see the **[CWA Setup Guide](https://github.com/jaymart1983/bluecarrel-app/blob/main/docs/cwa-setup.md)**, then enter your server URL and login under **More → Calibre** in the app.
5. **Pair over Bluetooth:** on the reader, tap **Power → Settings**. In the app, tap **More → Bluetooth → Pair** and type the 6-digit passkey shown on the reader.
6. **Sync books:** browse your library in the app's **Store** tab and mark books **Offline** — they copy to the reader automatically, and reading progress syncs back to CWA (`kosync`).

## Download

Prebuilt images are on the [Releases page](https://github.com/jaymart1983/bluecarrel-firmware/releases)
([latest release](https://github.com/jaymart1983/bluecarrel-firmware/releases/latest)). Tags ending in `-test` are
pre-releases. Each release has:

| File | Use |
|---|---|
| `bluecarrel-x4pro-<version>-full.bin` | First install over USB (bootloader, partition table and firmware) |
| `bluecarrel-x4pro-<version>.bin` | Firmware only: USB reinstall, or hosting your own update page |
| `bluecarrel-x4pro-<version>.bin.sig` | Signature for the firmware image; copy to `/firmware/firmware.bin.sig` for a hand-copied update |
| `firmware.json` | Update-page manifest for the app, including the signature |
| `SHA256SUMS` | Checksums |

## Features

- **Bluetooth link to the app.** Pair once: open the reader's Settings page (Control Centre → Settings), start pairing
  in the app, and type the passkey the reader shows. The phone reconnects on its own and shows up by its own name.
- **Library from your server.** Books you keep offline in the app are copied to the reader; removing one removes it
  from both. The reader's Store browses your Calibre library through the phone.
- **Reading positions** sync to KOReader-compatible `kosync` through the app while you read.
- **Firmware updates over Bluetooth.** The app sends a new signed build; the reader verifies it and offers
  **Update Now / Later / Cancel**. Later installs the next time the reader sleeps, or turn on automatic install.
- **Touch page turns.** The screen is a 4x4 grid: the middle two cells on the left turn back, on the right turn
  forward. Links in books open with a tap. The touchscreen switch in the Control Centre turns touch off.
- **Controls.** Tap Power to open or close the Control Centre, hold it to sleep, double tap for the frontlight. There
  is no on-screen Back button; hold a side key for Back or Select outside a book.
- **No refresh flashes.** Nothing flashes the whole screen while you read. Use the Control Centre's Refresh tile, or
  hold its Home tile, when you want a clean screen.
- **USB Drive (on demand).** Plugging in a USB cable charges normally and keeps the USB serial port available for
  `esptool`. To mount the SD card as a USB drive, plug the cable in, tap Power to open the Control Centre, and tap
  **USB Drive** (eject or press any button to return to the reader).

The X4 Pro build is Bluetooth only: no Wi-Fi, web server, WebDAV, OPDS browser or HTTP updates are compiled in.

See the [User Guide](./USER_GUIDE.md) for everything else.

## Security

- **Encrypted pairing.** Bluetooth uses LE Secure Connections with a passkey shown on the reader, and pairing is only
  possible while the reader's Settings page is open. After that, the app and the reader prove a shared secret to each
  other on every connection.
- **Signed updates.** Firmware sent by the app or copied to `/firmware` installs only if it is signed with the project
  key and newer than the running version.
- **Not protected:** anyone with USB access can flash any firmware with `esptool` (there is no secure boot), and the
  **SD Card Firmware Update** picker in Settings installs unsigned images you choose on the device.
- The app only talks to the library server and update page over HTTPS.

Design: [docs/security-v2.md](./docs/security-v2.md).

## First install over USB

### Option A: Directly from your Android phone (easiest — no computer required)

If you have the [Bluecarrel Android app](https://github.com/jaymart1983/bluecarrel-app/releases) (`v1.0.28+`) and a USB-C **data** cable:

1. Wake the X4 Pro and plug it into your phone with a USB-C data cable.
2. In the Bluecarrel app:
   - **Not paired yet:** tap the **USB-C** pill that appears in the top bar (or **More → Connect over USB-C**), select the Xteink X4 Pro in the USB picker, and approve Android's USB permission prompt.
   - **Already paired:** a green USB icon appears inside your reader's top-bar pill — tap the pill → **Firmware**.
3. Tap **Flash latest over USB-C**. The app downloads the latest signed release, flashes the ESP32-S3, and verifies the write with MD5.

*(If you want a 16 MB backup of your reader's stock firmware first so you can revert to stock later, run Option B step 3 on a computer before flashing.)*

### Option B: From a computer with `esptool` (Windows, macOS, Linux)

You need Python 3 (`python3` / `python`) and a USB-C **data** cable (charge-only cables will not show a serial port).

#### 1. Install `esptool`

```bash
pip install esptool
```

*(On Linux, if you get a permission error opening `/dev/ttyACM0`, add your user to the `dialout` group — `sudo usermod -aG dialout "$USER"` — and log out/in, or run with `sudo`.)*

#### 2. Connect the X4 Pro and find its serial port

Wake the reader and plug it into your computer over USB-C. (The X4 Pro only exposes its USB serial port while awake. On Bluecarrel firmware, plugging in does not auto-mount USB Drive, so the serial port stays ready for flashing.)

| OS | Typical `<port>` | How to find it |
|---|---|---|
| **Windows** | `COM3` (or `COM4`, etc.) | Open **Device Manager → Ports (COM & LPT)** and look for **USB Serial Device (COMx)**. |
| **macOS** | `/dev/cu.usbmodem1101` | Run `ls /dev/cu.usbmodem*` |
| **Linux** | `/dev/ttyACM0` | Run `ls /dev/ttyACM*` |

#### 3. Back up the stock firmware first

Save a full 16 MB backup of your reader's flash so you can always return to stock:

```bash
python -m esptool --chip esp32s3 --port <port> --baud 921600 read_flash 0 0x1000000 x4pro-stock-full-16MB.bin
```

*(On macOS/Linux you may need `python3 -m esptool`.)* Keep that file private: it is a copy of your device's flash.

#### 4. Flash the full Bluecarrel release image

Download `bluecarrel-x4pro-<version>-full.bin` from the [latest release](https://github.com/jaymart1983/bluecarrel-firmware/releases/latest) and flash it starting at `0x0`:

```bash
python -m esptool --chip esp32s3 --port <port> --baud 921600 write_flash 0x0 bluecarrel-x4pro-<version>-full.bin
```

When `esptool` finishes (`Hard resetting via RTS pin...`), the reader reboots into Bluecarrel. Unplug USB, tap **Power → Settings**, and pair with the [Bluecarrel Android app](https://github.com/jaymart1983/bluecarrel-app#setup).

### Reinstalling firmware only (advanced / custom builds)

To flash an app-only `.bin` (for example your own build), clear the OTA boot selection partition (`otadata`) as well, or the reader may keep booting the other app slot after a Bluetooth update:

```bash
python -m esptool --chip esp32s3 --port <port> --baud 921600 erase_region 0xe000 0x2000
python -m esptool --chip esp32s3 --port <port> --baud 921600 write_flash 0x10000 bluecarrel-x4pro-<version>.bin
```

### Returning to stock

Write your backup back to `0x0`:

```bash
python -m esptool --chip esp32s3 --port <port> --baud 921600 write_flash 0x0 x4pro-stock-full-16MB.bin
```

## Updates

After the first install, updates arrive over Bluetooth from the app — no USB cable needed. By default the app checks
this repository's latest release automatically. To host your own update page, point **Settings → Updates → Update page**
in the app at any `https://` folder holding a release's `firmware.json` and `.bin`. The manifest must carry a valid
signature, and the reader installs only images signed with the key it was built with.

## Build

Needs [PlatformIO](https://platformio.org/). Clone with submodules:

```bash
git clone --recursive https://github.com/jaymart1983/bluecarrel-firmware.git
cd bluecarrel-firmware
pio run -e x4pro
```

- The image is `.pio/build/x4pro/firmware.bin` (`x4pro-gh_release` is the release build, without serial logging).
- The version the reader shows and reports is a build stamp (`yyyyMMdd.HHmm`, UTC), generated into
  `src/network/BuildStamp.h` at build time. Set `X4_BUILD_STAMP` to pin it.
- Fixes this project needs in the `freeink-sdk` submodule are kept as patches in `scripts/freeink_patches/` and applied
  automatically.
- Releases are built by GitHub Actions when a tag `x4pro-<yyyyMMdd.HHmm>` is pushed (`.github/workflows/release.yml`),
  and signed with the `FIRMWARE_SIGNING_KEY` repository secret. A tag `x4pro-<stamp>-test` publishes a pre-release.

### Signing your own firmware

A reader only installs Bluetooth and `/firmware` updates signed with the key compiled into it. To run and update your own
builds:

1. Create an EC P-256 key and keep it private. Never commit it.

   ```bash
   openssl ecparam -name prime256v1 -genkey -noout -out firmware-signing-key.pem
   ```

2. Replace the public key in `src/network/FirmwareSigningKey.h` with yours (DER SubjectPublicKeyInfo bytes):

   ```bash
   openssl pkey -in firmware-signing-key.pem -pubout -outform DER | xxd -i
   ```

3. Build, install that build once over USB (see [First install over USB](#first-install-over-usb)), then sign each
   update:

   ```bash
   FIRMWARE_SIGNING_KEY_FILE=firmware-signing-key.pem scripts/make_firmware_json.sh <update-page-dir>
   ```

   This writes the `.bin`, its `.bin.sig` and `firmware.json` into the folder, and refuses if the key does not match
   `FirmwareSigningKey.h`.

A reader with your key refuses official releases, and the reverse.

Developer notes: [AGENTS.md](./AGENTS.md). Bluetooth protocol: [docs/ble-transfer-protocol.md](./docs/ble-transfer-protocol.md).

## Credits

Built on [CrossPoint Reader](https://github.com/crosspoint-reader/crosspoint-reader) by Dave Allie and the CrossPoint
contributors, and the [FreeInk SDK](https://github.com/Free-Ink/freeink-sdk). The upstream README, which still applies
to the other boards this tree builds, is kept at
[docs/upstream-crosspoint-readme.md](./docs/upstream-crosspoint-readme.md).

## License

MIT. See [LICENSE](./LICENSE).
