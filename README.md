# Bluetooth Bridge for Sendspin

**[Open the firmware installer](https://jatatech.github.io/bluetooth-bridge-for-sendspin/)** · [Preview the touchscreen](https://jatatech.github.io/bluetooth-bridge-for-sendspin/#touch)

Use a Bluetooth speaker or headphones as a player in Music Assistant. An ESP32-S31 receives audio over Wi-Fi from a [Sendspin](https://www.sendspin-audio.com/) server and sends it to the speaker over Bluetooth Classic.

The touchscreen version also works as a remote. Turn off both audio outputs and you can control another room without playing anything on the display.

| Touch Bridge playing a track | After eight seconds without a tap |
| --- | --- |
| ![Player showing album art, playback controls and volume](docs/player.png) | ![Listening view with the controls hidden](docs/listening.png) |

## Choose a board

| Firmware | Waveshare board | Audio | Where to buy |
| --- | --- | --- | --- |
| Bluetooth Bridge | ESP32-S31-Zero with **32 MB flash** (N32R16 or N32R32) | One Bluetooth speaker or headset | [AliExpress](https://www.aliexpress.com/item/1005013549669646.html) · [Waveshare](https://www.waveshare.com/esp32-s31-zero.htm) |
| Touch Bridge | ESP32-S31-Touch-LCD-4.3C **N16R16** (16 MB flash, 16 MB PSRAM) | Built-in speaker, Bluetooth, both or neither | [AliExpress](https://www.aliexpress.com/item/1005013555342597.html) · [Waveshare](https://www.waveshare.com/esp32-s31-touch-lcd-4.3c.htm) |

Choose **ESP32-S31** when ordering. The similarly named ESP32-S3 won’t work. On the Zero, the **N32** in the model number means 32 MB of flash.

For Bluetooth, use a Classic A2DP device that supports SBC and either Just Works pairing or PIN `0000`.

## Install

Both boards report the same chip over USB. Check the flash size and model before installing.

Open the [firmware installer](https://jatatech.github.io/bluetooth-bridge-for-sendspin/) in desktop Chrome or Edge. Connect the board with a USB data cable, choose **Connect** for your board, select the serial port and choose **Install**.

Leave **Erase device** unchecked to keep your Wi-Fi settings and pairings.

[Run the installer locally](docs/development.md#local-installer) · [Flash with PlatformIO](docs/development.md#build-and-flash)

## Connect to Wi-Fi

On Touch, open **Settings → Setup**. For browser setup on either board, join the open `bridge-xxxxxx` Wi-Fi network and go to [192.168.4.1](http://192.168.4.1/).

Enter your 2.4 GHz WPA2 Personal network, password (8–63 bytes) and Sendspin server address. Use the hostname or IP address alone. The port defaults to `8927`. Save and restart. When editing the same network later, leave the password blank to keep it.

Rejoin your usual Wi-Fi and open `http://bridge-xxxxxx.local/`, using the same six characters as the setup network. You can also use the bridge’s IP address from your router.

If your Wi-Fi details change, restart the bridge. After 30 seconds without a connection, the setup network opens for up to 10 minutes. It closes as soon as the bridge connects.

Set up in a private place and use a trusted network. The setup network is open and the page uses HTTP. Anyone who can reach the bridge can change its settings.

## Update over Wi-Fi

The bridge checks for updates at startup and daily while online. On Touch, a mint badge in the top-right corner of the **Settings** button means an update is available. Open **Firmware** on the bridge’s web page or **Settings → Firmware** on Touch.

Select **Install update** and confirm. Keep the bridge powered until it restarts. If the new firmware resets during startup, the bridge reverts to the previous version.

The [installer](https://jatatech.github.io/bluetooth-bridge-for-sendspin/) uses Cloudflare Web Analytics for page visits. A separate counter records successful installs by board and method. It receives no device ID, settings or pairing details. [How the counts work](docs/development.md#installation-counts)

## Pair and play

1. Put the Bluetooth speaker in pairing mode and disconnect any phone using it. Choose **Scan for devices** on the web or **Settings → Bluetooth → Scan Devices** on Touch, then **Connect**. Skip this step for the built-in speaker.
2. Allow pairing for five minutes on the bridge. In Music Assistant or another server with encrypted Sendspin pairing, select **Bluetooth Bridge for Sendspin** or **Touch Bridge for Sendspin**. Enter all six digits, including any leading zeroes.
3. Start a track at low volume. If Bluetooth audio lags behind other rooms, [adjust the output delay](docs/development.md#sync-and-audio).

To switch speakers, forget the current device before scanning again. To remove a server pairing, unpair on the server while connected. Changing the server address leaves existing pairings in place.

## Using the touchscreen

Tap once to bring the controls back without pausing the track. Open [Sound & display](docs/sound-display.png) to change the backlight or choose which speakers play. Turning Bluetooth off keeps your speaker selection for next time.

For [control panel mode](docs/control-panel.png), switch off both speakers. The bridge reconnects with the same pairing. Choose a group on the server or use **Switch group** if available. Turn either speaker back on to use the display as a player again.

If playback stops and the group has no track title, the panel shows **Ready to control**. Tap the screen to reveal any available playback and volume controls for eight seconds. A stream without a title still shows the player while it plays.

[Development guide](docs/development.md) · [Board pin assignments](src/board.h) · [Installer source](installer/)

---

Sendspin is a [trademark of the Open Home Foundation](https://www.sendspin-audio.com/licensing/). This independent project is not affiliated with, endorsed by or certified by the Foundation.
