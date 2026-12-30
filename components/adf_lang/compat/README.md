# ADF language binding dependency fixes

The Arduino SDK and the MicroPython firmware resolve registry components during
the IDF build. `dependencies.cmake` checks the selected version, source and target,
then applies patches with Git to copies in `build/adf_lang_compat`. The original
files and the component cache remain unchanged. Application code needs no extra
initialization.

| Released component | Scope | Reason |
| --- | --- | --- |
| esp_cam_sensor 2.6.0 | S3 Korvo-2 V3 DVP | Attach the camera V-SYNC handler to the shared GPIO interrupt service, which MicroPython already starts. |
| gmf_video 1.2.0 | S31 video | Allow idle time between software H.264 frames. The player service schedules rendering on the other core on dual-core S31. |
| esp_board_manager 1.0.0-beta1..beta2 | P4 Function EV on ESP-IDF 6.1.1 | Release the slot 0 D3 GPIO reservation after a successful four-line SD unmount. |
| ESP-IDF 6.0 through 6.0.2 | P4 Function EV with ESP-Hosted SDIO | Backport the 6.1 shared SDMMC controller lifetime fix so SD slot 0 can mount while slot 1 carries Wi-Fi. |

When changing a dependency, check the configuration messages and
`compile_commands.json`. A different registry release skips its patch. A patch
that fails to apply to the named release fails configuration. Review local
component overrides separately. Remove each workaround once the upstream fix
is in use, and update the P4 driver test to exercise the replacement source.
Before shipping a new SDK or firmware, check SD mounting and audio device
release with [Arduino DeviceCycles](../test_apps/arduino_ide/DeviceCycles/DeviceCycles.ino)
and [MicroPython device_cycles](../test_apps/micropython/device_cycles.py).
Run [LongVideo](../test_apps/arduino_ide/LongVideo/LongVideo.ino) on S31 and
check LCD startup and microphone input on P4.
