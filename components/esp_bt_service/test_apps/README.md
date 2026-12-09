# esp_bt_service Test Apps

On-device Unity suite for `esp_bt_service`. Most cases run against fake Bluetooth backends, so they pass on every target. The four stack cases bring up the real host, and the received-audio cases decode tones with the real decoders. `main/TEST_REPORT.md` lists every case with its result.

The suite is not run in CI. Bring a board and follow the steps below.

## Layout

```
test_apps/
├── CMakeLists.txt
├── partitions.csv                    # 3 MB app partition: the decoders do not fit the default 1.5 MB
├── sdkconfig.defaults
├── sdkconfig.defaults.esp32
├── sdkconfig.defaults.esp32s3
├── sdkconfig.defaults.esp32s3.nimble  # esp32s3 with the NimBLE host, used instead of sdkconfig.defaults
├── sdkconfig.defaults.esp32s31
├── pytest_esp_bt_service_test_apps.py
└── main/
    ├── app_main.c                    # runs every case tagged [esp_bt_service]
    ├── fake_bt_backend.[ch]          # fake hub, audio and PAN backends, fake package streams
    ├── test_bt_service_ut.[ch]       # service fixtures and the shared event subscriber
    ├── ut_media_sink.[ch]            # media sink service that measures the received audio
    ├── test_bt_service_*.c           # one file per test group
    └── TEST_REPORT.md
```

## Targets

| Target | `SDKCONFIG_DEFAULTS` | Cases | Hardware |
| --- | --- | --- | --- |
| esp32s31 | `sdkconfig.defaults;sdkconfig.defaults.esp32s31` | all, with the real Classic stack, the PAN module and the dial tool | an ESP32-S31 board with Classic Bluetooth and 16 MB flash |
| esp32 | `sdkconfig.defaults;sdkconfig.defaults.esp32` | all but PAN, with the real Classic stack | an ESP32 board with Classic Bluetooth, such as Lyrat Mini |
| esp32s3 | `sdkconfig.defaults;sdkconfig.defaults.esp32s3` | fake-backend cases only, as the chip has no Classic Bluetooth | any ESP32-S3 board |
| esp32s3, NimBLE | `sdkconfig.defaults.esp32s3.nimble;sdkconfig.defaults.esp32s3` | fake-backend cases only | any ESP32-S3 board |

All four configurations build. The esp32s31 configuration is the reference: it is the one that has been run on a board, with ESP-IDF 6.2 and 6.3.

## Build, Flash and Run

```bash
. $IDF_PATH/export.sh
cd components/esp_bt_service/test_apps
idf.py set-target esp32s31
idf.py build
idf.py -p PORT flash monitor
```

For another target, change `set-target`; its `sdkconfig.defaults.<target>` file is picked up by name. The NimBLE variant replaces the base defaults file:

```bash
idf.py -DSDKCONFIG_DEFAULTS="sdkconfig.defaults.esp32s3.nimble;sdkconfig.defaults.esp32s3" build
```

The suite starts on its own and ends with `N Tests 0 Failures 0 Ignored` followed by `ESP_BT_SERVICE_UT_DONE`.

## Run Through pytest

`pytest_esp_bt_service_test_apps.py` is parametrized for esp32s3, esp32 and esp32s31. It builds and flashes the app and waits for the same two lines, and needs an ESP-IDF Python environment with `pytest-embedded-idf` and `pytest-embedded-serial-esp`. It uses the `build` directory of the steps above, so `set-target` has to match:

```bash
cd components/esp_bt_service/test_apps
pytest pytest_esp_bt_service_test_apps.py --target esp32s31
```
