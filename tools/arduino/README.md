# ADF Arduino board package

Start with BoardInfo and FirstTone without a card. From a sketch folder go up three levels to `ESPADF/extras/` for both guides, a LAN streaming helper and `examples.json`. Packaging checks all 13 pairs against the shared example list. Packaging also produces `esp-adf-samples.zip` with checksums and host-side Python hints.

Media files stay local. With the three example files in `adf_examples/lang/sdcard/`, `package_boards.py --export-sdcard` copies them to a separate `sdcard/` output directory outside the archives. CI retains the bootloader ELF with the native build for debugging.

This directory builds an installable Arduino Boards Manager package with native ADF/GMF backends and board-specific ESP Board Manager configuration. Arduino IDE compiles each sketch independently against the supplied SDK. The package currently provides ESP32-S3 Korvo-2 V3, ESP32-S31 Korvo-1 and ESP32-P4X Function EV (rev 3.1+) profiles with 16 MB Flash and PSRAM.

## Arduino IDE usage

1. Add `https://github.com/espressif/esp-adf/releases/download/arduino-latest/package_esp_adf_index.json` (or `package_esp_adf_index_cn.json` for China-mirror toolchains, or a local `package_esp_adf_index.json` URL) to **Preferences > Additional boards manager URLs**.
2. Install **ESP-ADF Arduino** from Boards Manager.
3. Select **ESP32-S3 Korvo-2 V3 (ADF)**, **ESP32-S31 Korvo-1 (ADF)** or **ESP32-P4X Function EV (rev 3.1+) (ADF)** and the connected serial port.
4. Open a sketch from **File > Examples > ESPADF**, then Verify and Upload.

Start with the [task-based sketches and SD setup](../../adf_examples/lang/README.md).

Copy `tone.wav`, `vad_trigger.mp3` and `clip.mp4` from your local `sdcard/` to the card root. Back up `adf_demo.wav` and `adf_wake.wav` before recording. Open Serial Monitor at 115200 baud.

No ESP-IDF setup or `idf.py bmgr` step is required for a user installing a built package. A package generated with a loopback URL is a local development artifact; it is not a published community release.

The `WakeWord` starter waits for a WakeNet event. The package includes the “Hi, Lexin” WakeNet model and uploads it to a 512 KiB `model` partition. Control calls do not establish spoken wake-word recognition accuracy.

## Building a package

To generate the standalone samples without ESP-IDF run `python3 tools/arduino/package_samples.py --output build/samples` at the repository root. Board packaging also produces this archive.

S3 and S31 use OpenH264 software encoding. The capture service defaults to at least 40 KiB of stack for each video encoder worker, following the native video capture example. Preserve that budget if replacing the global service scheduler.

Maintainers need ESP-IDF v6.1.1, the Arduino-ESP32 4.0.0 source distribution, and the Board Manager Python helper in the exported SDK environment. The compiler and upload-tool metadata are pinned to the official ESP32 China-mirror index used by the tested package.

```sh
export IDF_PATH=/path/to/esp-idf-v6.1.1
. "$IDF_PATH/export.sh"
export IDF_CCACHE_ENABLE=1

python tools/arduino/build_sdk.py \
  --arduino-core /path/to/arduino-esp32-4.0.0 \
  --work /tmp/adf-sdk-build \
  --sdk /tmp/adf-sdk

python tools/arduino/package_boards.py \
  --arduino-core /path/to/arduino-esp32-4.0.0 \
  --sdk /tmp/adf-sdk \
  --esp32-index /path/to/package_esp32_index_cn.json \
  --output /tmp/adf-board-dist \
  --base-url http://127.0.0.1:18189 \
  --version 0.1.0-dev

python -m http.server 18189 --bind 127.0.0.1 --directory /tmp/adf-board-dist
```

Each SDK build precompiles native components only, importing the upstream Arduino Kconfig. Arduino IDE builds the upstream Arduino core and each user sketch normally. Public C headers, the C++ facade, and all packaged sketches are included in the package.

The exporter retains archive basenames because ESP-IDF linker fragments use them for IRAM/DRAM placement. Separate archive directories avoid collisions. Compiler include paths and library references are relocatable; generated flags must not contain build-host paths.

The partition table starts at `0x10000`. The factory app starts at `0x20000` and has `0x760000` bytes. WakeNet uses 512 KiB at `0x780000`. Upload and merged images stay below the MicroPython filesystem at `0x800000`. The build hook checks the SDK partition table, image bounds and model SHA-256. Linux hosts need `python3` for this hook.

Back up scripts and settings before switching runtimes. Full-chip erase, older SDKs and images padded to 16 MB can overwrite files. The two layouts use different NVS offsets, so settings may be lost. BoardInfo reports OTA availability separately from compiled support. The default factory-only layout requires a USB update.

The ESP-IDF v6.1.1 P4 profile includes version-scoped startup compatibility code selecting the chip team's recommended reset-default L1 D-cache arbitration to avoid intermittent dual-core bus timeouts. See [IDFGH-18624](https://github.com/espressif/esp-idf/issues/19369). Remove and retest this compatibility code when upgrading to an SDK containing the upstream fix.

## Additional boards and validation

Add board metadata to [`tools/adf_lang/boards.json`](../adf_lang/boards.json), build its native SDK with `build_sdk.py --board BOARD_ID`, and include that profile in the package. Set `arduino.arch` to `xtensa` (S3) or `riscv32` (P4 and S31). The package includes the compiler dependencies required by the selected boards. The exporter verifies the generated Board Manager board name against the profile. A board profile includes its SDK configuration and generated device/peripheral tables; selecting a chip type alone does not provide those physical-board settings.

Changes to ESP-IDF, native configuration, Flash layout, or component ABI require rebuilding the SDK profile. The default layout uses a single factory application. For a 16 MB dual-slot build, set `ADF_LANG_OTA_LAYOUT=dual` before running the Arduino or MicroPython build script in an empty build directory. Back up files and settings before changing layouts. Install all images over USB. Each app slot is 7 MiB, WakeNet moves to `0xe20000` and the filesystem starts at `0xea0000` with 1.375 MiB available. Check `AdfOta::available()` or `adf.Ota.available()` before updating. Only use an app built for the same board and layout.

The `adf_lang_arduino_board_package` CI matrix builds each board's SDK and package, installs it through Arduino CLI, and independently compiles all packaged sketches. CI compilation does not replace board testing.


Run `python3 tools/adf_lang/boards.py` to list supported profiles. Only entries with an `arduino` configuration are packaged for Arduino. Set `ADF_LANG_MP_BOARD` explicitly when multiple MicroPython profiles share a target. Board Manager owns the buses and peripherals.
