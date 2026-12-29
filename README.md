# con-venience Firmware

[![CI](https://github.com/HuanYitiao/con-venience-ESP-IDF-firmware/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/HuanYitiao/con-venience-ESP-IDF-firmware/actions/workflows/ci.yml)
[![ESP-IDF](https://img.shields.io/badge/ESP--IDF-v6.1-E7352C)](https://docs.espressif.com/projects/esp-idf/en/v6.1/esp32c6/)
[![Target](https://img.shields.io/badge/target-ESP32--C6-blue)](https://www.espressif.com/en/products/socs/esp32-c6)
[![Last commit](https://img.shields.io/github/last-commit/HuanYitiao/con-venience-ESP-IDF-firmware)](https://github.com/HuanYitiao/con-venience-ESP-IDF-firmware/commits/main)

con-venience is a wearable social device for fursuiters: two wearers touch their devices together to exchange contact cards.

This is its ESP-IDF firmware. It replaces the Arduino firmware, [con-venience-firmware](https://github.com/HuanYitiao/con-venience-firmware), does everything the old firmware does, pairs with devices that still run it, and reads and writes the same SD cards. How the port went, and the pitfalls found on the way, are in the [migration log](docs/migration.md).

## Install

No ESP-IDF needed.

**Web flasher:** open the [con-venience flasher](https://huanyitiao.github.io/con-venience-ESP-IDF-firmware/) in Chrome or Edge on a computer, plug the board in, press a button so it is on, then press Install and pick the port named `USB JTAG/serial debug unit`. It always has the latest build.

**esptool:** download `con-venience-<version>.bin` from the [releases](https://github.com/HuanYitiao/con-venience-ESP-IDF-firmware/releases) and write it from address 0. esptool comes with Python (`pip install esptool`) or as a [standalone program](https://github.com/espressif/esptool/releases).

```bash
esptool --chip esp32c6 -p <port> write-flash 0x0 con-venience-v2.0.0.bin
```

The port is the ESP32-C6's own USB (`Espressif USB JTAG`); the other one, a USB-UART bridge, does not get the chip into download mode on this board. On Windows it is a COM port and needs no driver. While the board is off its port is gone: press a button first. The profile and friends on the SD card are not touched; the battery gauge starts over.

Found a bug? [Open an issue](https://github.com/HuanYitiao/con-venience-ESP-IDF-firmware/issues/new?template=bug.yml) with the version from the main menu.

## Plan

Releases are named after animals, in alphabetical order.

| Status | Version | Content |
|---|---|---|
| ✅ | 1.0 Arctic Fox | First release: migrated firmware, flashable without ESP-IDF |
| ✅ | 2.0 Bobcat | Songs on profiles, firmware updates from the phone |
| ⬜ | 3.0 Cheetah | Revamped profile setup page, improvements before NordicFuzzCon |

See the [release notes](https://github.com/HuanYitiao/con-venience-ESP-IDF-firmware/releases) for what each version added.

## Hardware

- MCU: ESP32-C6 DevKit, soldered onto the board
- Display: JLX256128G-931, ST75256, 256×128, 4 gray levels
- Storage: MicroSD
- I/O expander: MCP23017
- Audio: MAX98357A
- Real-time clock: PCF85063A
- Power: 3× AA alkaline cells, or USB

Pins are in [board_pins.h](middleware/board/include/board_pins.h), datasheets in [docs/drivers](docs/drivers).

## Build and flash

Requires ESP-IDF v6.1. The target is `esp32c6`.

```bash
source ~/esp/esp-idf/export.sh
idf.py build
idf.py -p /dev/serial/by-id/usb-Espressif_USB_JTAG* flash monitor
```

The board shows up as two serial ports, the ESP32-C6's own USB (`Espressif USB JTAG`) and a USB-UART bridge (`1a86`); the log comes out on both. Their `/dev/ttyACM` numbers depend on the order they appear, so name them by id. While the board is off the ESP32-C6's own port is gone, so press a button (or reinsert the cells) before flashing.

Configuration changes go in [sdkconfig.defaults](sdkconfig.defaults).

### Hardware tests

[tests/hw_tests](tests/hw_tests) holds one test per driver and for the contacts store. Set `HW_TEST` in [hw_tests.h](tests/hw_tests/include/hw_tests.h) to the test you want and flash; the board then runs only that test. Set it back to `HW_TEST_NONE` before committing.


## SD card

The card is FAT32. The firmware does not format it, and cards from the old firmware work as they are.

```
/self_profile/profile.json         own profile
/self_profile/avatar.bin           own avatar, 128×128, 2 bits per pixel
/friends_profiles/<uuid>/          one directory per friend, same files
/friends_deleted/                  deleted friends, to restore by hand on a PC
```

The Wi-Fi portal pages (`profile-generator.html`, `jszip.min.js`, `lame.min.js`) are embedded in the firmware from the [`web/`](web/) folder and no longer need to be on the SD card.

## Layout

```
main/            app_main: boot order
middleware/      drivers; must not depend on application
application/     ui, contacts, fsm, pairing, portal, supervisor
tests/hw_tests/  hardware tests, one at a time (HW_TEST)
tools/           pcf2lvgl.py: bitmap fonts for LVGL
docs/            migration log, datasheets
flasher/         web flasher page, published by CI on a version tag
web/             Wi-Fi portal pages, embedded in the firmware at build time
```

The [migration log](docs/migration.md#directory-layout) has the full tree, and notes on each module under "Pitfalls".

## License

Covered by the license of the con-venience project.
