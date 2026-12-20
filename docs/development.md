# Building Bluetooth Bridge for Sendspin

## Build and flash

Install PlatformIO Core and Git. The first build downloads ESP-IDF and the toolchain and needs several GB of free space. From the project root, choose the command for your board.

| Board | Build | Flash over USB |
| --- | --- | --- |
| ESP32-S31, 32 MB (default) | `pio run -e s31` | `pio run -e s31 -t upload` |
| Waveshare 4.3C, 16 MB | `pio run -e touch` | `pio run -e touch -t upload` |

Use `pio device monitor -b 115200` for logs. If several ports are available, pass `--upload-port <port>` to the upload command and `--port <port>` to the monitor. The bridge serves [its settings page](../src/index.html) from the application image. A normal upload preserves the settings partition. A full erase clears it.

[platformio.ini](../platformio.ini) pins [S31 support](https://github.com/naelolaiz/platform-espressif32/tree/87beab60446b1dffdcfec12d90676c715c5ca97f) with ESP-IDF 6.1.0. The tools live in `~/.platformio/packages-s31` to avoid collisions with identically named packages. Commit [dependencies.lock](../dependencies.lock) with dependency changes.

Both targets use [common defaults](../sdkconfig.defaults) and [board-specific defaults](../config/). After changing defaults, move the generated `sdkconfig.s31` or `sdkconfig.touch` aside and run `pio run -e <environment> -t clean` before rebuilding that board.

The bridge stores Wi-Fi settings, the Bluetooth target, Touch preferences and the Sendspin identity in NVS.

## Local installer

Build both targets before packaging. The installer uses Python's standard library. Its packaged-site checks use Node.js 22 or later. The host tests need a C++20 compiler and the ArduinoJson headers downloaded by PlatformIO.

```sh
pio run -e s31 -e touch
tests/run.sh
python3 installer/build.py
node tests/installer.mjs
python3 -m http.server 8793 --bind 127.0.0.1 --directory .pio/pages
```

Open [the installer](http://127.0.0.1:8793/) in Chrome or Edge. Use HTTPS when hosting elsewhere. The four previews are 800 × 480 LVGL renders with sample artwork. The installer and README use the same PNGs in this directory.

Keep `third-party-notices.txt` with the installer. The build collects these notices from ESP Web Tools, ESP-IDF and the downloaded components. Check them when changing dependencies.

The [packager](../installer/build.py) verifies ESP Web Tools 10.5.2 and serves its S31 loader locally. The loader is bundled even though the [documented chip list](https://esphome.github.io/esp-web-tools/) omits it. We patch the flash speed to 921,600 baud. Initial connection and logs use 115,200 baud. If the host can't switch speeds or the board stops responding during the switch, esptool-js retries at 115,200.

The bundled serial driver remembers when DTR is asserted but misses its release. The packager fixes this so the final reset starts the firmware instead of returning to download mode. When upgrading ESP Web Tools, check whether the fix is still needed and verify that Touch starts without pressing Reset.

Each USB manifest writes four files. A single padded image would overwrite the 64 KiB settings partition between the partition table and the application. Keep the erase prompt enabled. Without it ESP Web Tools defaults to erasing devices that don't use Improv Serial.

| File | Offset | Contents |
| --- | --- | --- |
| `bootloader.bin` | `0x2000` | DIO, 80 MHz, board-specific flash size |
| `partitions.bin` | `0x8000` | Shared [partition layout](../partitions.csv) |
| `otadata.bin` | `0x1a000` | Reset the boot selection to the first slot |
| `firmware.bin` | `0x20000` | First application slot, up to 6 MiB |

## Wi-Fi updates

The second 6 MiB slot starts at `0x620000`. USB installs replace the bootloader, partition table and first image. The settings partition stays at `0x9000` and the PHY data at `0x19000`. Wi-Fi updates only replace the inactive image and change the boot selection.

The bridge sets its clock with `time.cloudflare.com` so it can check certificate dates. It checks the [installer](https://jatatech.github.io/bluetooth-bridge-for-sendspin/) for `s31/update.json` or `touch/update.json` at startup and every 24 hours, retrying after an hour on error. A local build shows `local` and can install a published release. The release tag is the firmware version. The bridge compares the three numbers in order and offers only newer versions.

After confirmation the bridge downloads `firmware.bin` from the same directory over HTTPS. It verifies the size, SHA-256, ESP image, board and confirmed version before selecting the new slot. The release metadata and image share the same trust in the Pages deployment. A reset before the new firmware completes 20 seconds of normal operation triggers ESP-IDF rollback. Startup confirmation works offline.

## Installation counts

The published installer loads Cloudflare Web Analytics only on its own GitHub Pages path. The [counter Worker](../counters/worker.mjs) stores four totals in D1. USB counts a completed ESP Web Tools flash. Wi-Fi counts a new image after startup confirmation. Checks, downloads and ordinary restarts do not increment a counter. Each report is an empty POST with the method and board in the path. No event history is stored by the Worker. Blocked or forged requests and repeated installs can affect totals, so use them as estimates of installs, not unique users.

Open **D1 → bridge-install-counts → Studio → installs** or run the following from `counters/` with access to the Cloudflare account.

```sh
npx wrangler d1 execute bridge-install-counts --remote --command "SELECT * FROM installs ORDER BY board, method"
```

The Pages workflow reads two public Actions variables, `INSTALL_COUNTER_HOST` (hostname only) and `CF_WEB_ANALYTICS_TOKEN` (the site beacon from the JavaScript snippet). Neither requires an API key. The Worker deploys separately with `npx wrangler deploy` from `counters/`. The [schema](../counters/schema.sql) can be reapplied without resetting the totals.

## Sync and audio

The [Sendspin client](https://github.com/Sendspin/sendspin-cpp/tree/aaf82f90133f5b03efd4342299c740e92f0f0652) handles pairing, synchronisation and decoding. The bridge offers 48 kHz Opus first, then 44.1 kHz FLAC and PCM. Output is 44.1 kHz stereo. Starting volume is 25% on Bluetooth Bridge and 35% on Touch.

Two delays affect different speakers. Use a click track to adjust them in order.

1. Compare Bluetooth with a wired player in the same group. Increase the Sendspin output delay on the server if Bluetooth sounds late. The default is 180 ms. Speaker-only playback bypasses this compensation.
2. On Touch with both speakers enabled, increase **Settings → Bluetooth → Speaker delay (BT sync)** if the built-in speaker sounds early. This delays only the built-in speaker, from 0 to 1,000 ms, initially 500 ms. Recheck after switching Bluetooth devices.

The [playback queues](../src/playback.h) hold 96 Bluetooth blocks and 112 speaker blocks of up to 128 stereo frames each in PSRAM. Bluetooth sets the timing when both outputs are connected. If the speaker queue fills, the bridge drops the oldest mirrored block and logs it. During pauses the Bluetooth link may carry silence. The local amplifier turns off when idle while the I²S clocks continue running.

## Touch hardware

See [board.h](../src/board.h) for pin assignments. The Waveshare panel uses a [16 MHz falling-edge RGB clock](https://github.com/waveshareteam/waveshare_boards/blob/ea1460dd27fbe620810666b599d283141ce2b08b/boards/esp32_s31_touch_lcd_4_3c/board_devices.yaml#L29-L40) and [inverted 5 kHz PWM on GPIO47](https://github.com/waveshareteam/waveshare_boards/blob/ea1460dd27fbe620810666b599d283141ce2b08b/boards/esp32_s31_touch_lcd_4_3c/board_peripherals.yaml#L37-L47). LVGL uses one framebuffer and a 40-line drawing buffer. The player samples the 352 × 352 JPEG cover to tint the background and shows a record when artwork is missing.

The GT911 interrupt on GPIO2 wakes the UI task. Touch reads run every 6 ms during contact and every 40 ms while idle. Polling runs every 6 ms if interrupt registration fails. Measure visible latency on the panel with high-frame-rate video.

## Before a release

`tests/run.sh` checks settings, release metadata, version ordering, cover colours and both audio paths with simulated queues and a clock. It covers partial writes, rate changes, frame accounting, tick wrap, consecutive speaker streams and a stalled secondary output.

On real hardware, check the following before distributing new firmware.

- On each board, install from scratch on a spare unit, then update without erasing. Check that the local page opens directly and that saved Wi-Fi and pairings survive a restart. Try a stereo test track, mute, volume, pause, seek and resume. Play for at least 15 minutes against a wired reference.
- Check that a new board offers open setup immediately. With a saved but unavailable network, check that setup opens after 30 seconds and closes after 10 minutes or on connection. Drop Wi-Fi after a successful connection and check that the bridge retries without reopening setup.
- On both boards, try an interrupted download and a successful Wi-Fi update. Check the running version, saved settings and pairings. On a spare board, reset during the first 20 seconds of the new image to check rollback.
- On Touch, start with the build under test already running. Install a newer version from the touchscreen and watch the progress bar and screen edges for flicker or scrolling until restart. After an interrupted download, check that the error stays readable and touch still works.
- On Touch, play two tracks with Bluetooth off, then switch outputs. Check for clicks, dropped audio and tearing. Try a live stream, missing artwork, two different covers, unavailable skip controls and play/pause from both the display and the server.
- Check quick taps, long drags, typing, keyboard dismissal and saving during playback. After eight idle seconds, tap the hidden pause control and check that playback continues. Check the right edge of the player and settings screens at low and high brightness. Restart at a middle brightness and confirm it was saved.
- Disable both outputs, follow a playing group, adjust group volume and restart. Check that group controls and artwork return. Re-enable the speaker at low volume and check playback without pairing again.

## Publish to GitHub Pages

Push a stable version tag on the commit you want to release. For example, to publish a patch after `v1.0.0` from an up-to-date `main` checkout, run

```sh
git tag -a v1.0.1 -m "Release v1.0.1"
git push origin v1.0.1
```

[Publish bridge installer](../.github/workflows/installer.yml) builds and tests both boards, then deploys the USB installer and Wi-Fi files together from `.pio/pages`. The tag appears in the USB confirmation and on the bridge. Pushing a branch or prerelease tag leaves the live site alone.

For recovery, re-run the latest stable tag in Actions or use `gh workflow run installer.yml --ref v1.0.1` with the current tag. The deploy job rejects older tags. To revert a firmware change, tag the corrected commit with a higher version. Keep the Pages source set to **GitHub Actions** and allow `v*.*.*` tags in the `github-pages` environment.

Check the installer buttons, previews and both update files after deployment. Each board's `update.json` should match its version and the SHA-256 of its `firmware.bin`.
