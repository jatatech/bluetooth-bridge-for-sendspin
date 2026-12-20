"""Package the two PlatformIO builds and ESP Web Tools as a static Pages site."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import tarfile
from urllib.request import urlopen

ROOT = Path(__file__).resolve().parents[1]
PIO = ROOT / ".pio"
SITE = PIO / "pages"
EWT = "esp-web-tools-10.5.2.tgz"
EWT_SHA256 = "35681b4f1910a95f51a592ad9701f059ff60d2902ad94df9e1ad7ee59ab6b7ca"
OTA_DATA = 0x1A000
OTA_DATA_SIZE = 0x2000
APP = 0x20000
SLOT_SIZE = 6 * 1024 * 1024


def install_web_tools(destination):
    # Include the published browser bundle, lazy-loaded chip drivers and licence.
    archive = PIO / EWT
    if not archive.exists():
        with urlopen(f"https://registry.npmjs.org/esp-web-tools/-/{EWT}", timeout=30) as response:
            archive.write_bytes(response.read())
    if hashlib.sha256(archive.read_bytes()).hexdigest() != EWT_SHA256:
        raise ValueError(f"Unexpected ESP Web Tools download. Check {archive} before retrying.")
    destination.mkdir()
    with tarfile.open(archive) as package:
        for member in package:
            path = Path(member.name)
            if path.parent == Path("package/dist/web") or member.name == "package/LICENSE":
                if member.isfile():
                    (destination / path.name).write_bytes(package.extractfile(member).read())
    if not (destination / "install-button.js").exists() or not list(destination.glob("esp32s31-*.js")):
        raise ValueError("Missing ESP Web Tools entry point or S31 loader")

    # ESP Web Tools 10.5.2 hardcodes the ESPLoader target. Leave the ROM
    # handshake, esptool-js fallback and serial console at 115200.
    dialog, = destination.glob("install-dialog-*.js")
    source = dialog.read_text()
    target = "baudrate:115200,enableTracing:"
    if source.count(target) != 1:
        raise ValueError("Review the flash baud rate before updating ESP Web Tools")
    source = source.replace(target, "baudrate:921600,enableTracing:")

    # The bundled transport remembers DTR=true but misses the subsequent false.
    # setRTS replays that stale value, holding BOOT during the post-flash reset.
    target = "t&&(this._DTR_state=t)"
    if source.count(target) != 1:
        raise ValueError("Review DTR handling before updating ESP Web Tools")
    source = source.replace(target, "void 0!==t&&(this._DTR_state=t)")

    # The dialog receives "finished" once, after writeFlash, reset and disconnect.
    # Expose only the manifest path, never the serial port or device details.
    target = 'this._installState=t,"finished"===t.state?'
    if source.count(target) != 1:
        raise ValueError("Review the install completion callback before updating ESP Web Tools")
    source = source.replace(target, 'this._installState=t,"finished"===t.state&&'
                            'window.dispatchEvent(new CustomEvent("bridge-installed",'
                            '{detail:this.manifestPath})),"finished"===t.state?')
    dialog.write_text("// Bluetooth Bridge for Sendspin: 921600 baud, DTR fix and USB completion event.\n" + source)


def write_notices():
    """Collect third-party notices from the versions used for this build."""
    components = ROOT / "managed_components"
    project = json.loads((PIO / "build/touch/project_description.json").read_text())
    idf = Path(project["idf_path"])
    files = {
        "ESP Web Tools": SITE / "esp-web-tools/LICENSE",
        "ESP-IDF": idf / "LICENSE",
        "ESP32-S31 Bluetooth controller": idf / "components/bt/controller/lib_esp32s31/esp32s31-bt-lib/NOTICE",
        "FreeRTOS": idf / "components/freertos/FreeRTOS-Kernel/LICENSE.md",
        "lwIP": idf / "components/lwip/lwip/COPYING",
        "wpa_supplicant": idf / "components/wpa_supplicant/COPYING",
        "Mbed TLS": idf / "components/mbedtls/mbedtls/LICENSE",
        "libsodium": components / "esphome__libsodium/libsodium/LICENSE",
        "libopus": components / "esphome__micro-opus/lib/opus/COPYING",
        "microOggDemuxer": components / "esphome__micro-opus/lib/micro-ogg-demuxer/LICENSE",
    }
    for name in project["build_components"]:
        if "__" not in name or not (components / name).is_dir():
            continue
        for path in sorted((components / name).iterdir()):
            if path.name.lower() in {"license", "license.txt", "licence.txt", "notice", "copying"}:
                files[f"{name.replace('__', '/')} ({path.name})"] = path

    notices = {}
    for name, path in files.items():
        notices.setdefault(path.read_text(encoding="utf-8").strip(), []).append(name)
    with (SITE / "third-party-notices.txt").open("w", encoding="utf-8") as out:
        for notice, names in notices.items():
            print("\n".join(names), "=" * 72, notice, "", sep="\n", file=out)


def validate_partitions(image):
    # Match the ESP-IDF records, checksum and erased tail. USB must leave NVS
    # and PHY data intact, even when upgrading from the old factory layout.
    entries = (
        (1, 2, 0x9000, 0x10000, b"nvs"),
        (1, 1, 0x19000, 0x1000, b"phy_init"),
        (1, 0, OTA_DATA, OTA_DATA_SIZE, b"otadata"),
        (0, 0x10, APP, SLOT_SIZE, b"ota_0"),
        (0, 0x11, APP + SLOT_SIZE, SLOT_SIZE, b"ota_1"),
    )
    records = b"".join(struct.pack("<HBBII16sI", 0x50AA, *entry, 0) for entry in entries)
    trailer = b"\xeb\xeb" + b"\xff" * 14 + hashlib.md5(records, usedforsecurity=False).digest()
    if image != (records + trailer).ljust(0xC00, b"\xff"):
        raise ValueError("Partition layout changed. Review settings preservation before publishing.")


def package_board(env, name, size, expected_version):
    source = PIO / "build" / env
    args = json.loads((source / "flasher_args.json").read_text())
    if args["extra_esptool_args"]["chip"] != "esp32s31" or args["flash_settings"] != {
        "flash_mode": "dio", "flash_freq": "80m", "flash_size": f"{size}MB"
    }:
        raise ValueError(f"{env}: unexpected chip or flash settings")

    destination = SITE / env
    destination.mkdir()
    parts = []
    # PlatformIO renames the IDF outputs. Leave the gap containing NVS untouched.
    for role, filename in (("bootloader", "bootloader.bin"), ("partition-table", "partitions.bin"),
                           ("app", "firmware.bin")):
        image = (source / filename).read_bytes()
        offset = int(args[role]["offset"], 0)
        if role == "partition-table":
            validate_partitions(image)
        else:
            # ESP image magic, DIO, flash size + 80 MHz, S31 chip ID, appended SHA-256.
            flash_config = bytes([2, {32: 0x5F, 16: 0x4F}[size]])
            if (len(image) < 56 or image[0] != 0xE9 or image[2:4] != flash_config
                    or image[12:14] != b"\x20\x00" or image[23] != 1
                    or hashlib.sha256(image[:-32]).digest() != image[-32:]):
                raise ValueError(f"{env}: invalid or mismatched {filename}")
        start, limit = {"bootloader": (0x2000, 0x8000), "partition-table": (0x8000, 0x9000),
                        "app": (APP, APP + SLOT_SIZE)}[role]
        if offset != start or not image or offset + len(image) > limit:
            raise ValueError(f"{env}: unexpected flash range for {filename}")
        if role == "app":
            # esp_app_desc_t starts immediately after the image and first segment headers.
            magic, version, project = struct.unpack_from("<I12x32s32s", image, 32)
            version = version.split(b"\0", 1)[0].decode("ascii")
            if (magic != 0xABCD5432 or project.split(b"\0", 1)[0] != f"bt_bridge_{env}".encode()
                    or name.encode() + b"\0" not in image or version != expected_version):
                raise ValueError(f"{env}: wrong bridge firmware or version")
            update = {"version": version, "board": env, "size": len(image),
                      "sha256": hashlib.sha256(image).hexdigest()}
            (destination / "update.json").write_text(json.dumps(update, indent=2) + "\n")

            # Always boot the USB image in ota_0, even after a previous update to ota_1.
            (destination / "otadata.bin").write_bytes(b"\xff" * OTA_DATA_SIZE)
            parts.append({"path": "otadata.bin", "offset": OTA_DATA})
        (destination / filename).write_bytes(image)
        parts.append({"path": filename, "offset": offset})

    manifest = {
        "name": name, "version": version,
        "new_install_prompt_erase": True,
        "new_install_improv_wait_time": 0,
        "builds": [{"chipFamily": "ESP32-S31", "parts": parts}],
    }
    (destination / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")


def main():
    version = os.getenv("BRIDGE_VERSION", "local")
    if SITE.exists():
        shutil.rmtree(SITE)
    SITE.mkdir()
    package_board("s31", "Bluetooth Bridge for Sendspin", 32, version)
    package_board("touch", "Touch Bridge for Sendspin", 16, version)
    install_web_tools(SITE / "esp-web-tools")
    write_notices()
    for filename in ("index.html", "style.css", "wave.svg"):
        shutil.copyfile(ROOT / "installer" / filename, SITE / filename)
    stats = (ROOT / "installer/stats.js").read_text()
    for key in ("INSTALL_COUNTER_HOST", "CF_WEB_ANALYTICS_TOKEN"):
        stats = stats.replace(f'"{key}"', json.dumps(os.getenv(key, "")))
    (SITE / "stats.js").write_text(stats)
    screens = SITE / "screens"
    screens.mkdir()
    for filename in ("player.png", "listening.png", "control-panel.png", "sound-display.png"):
        shutil.copyfile(ROOT / "docs" / filename, screens / filename)
    print(f"Built {version} installer in {SITE}")


if __name__ == "__main__":
    main()
