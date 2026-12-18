# Changelog

## v1.0.0-beta2

### Changes

- Simplified Volc adapter lifecycle/event handling and reused `esp_llm_service` helpers
- Removed `CONFIG_ESP_LLM_VOLC_ENABLE` Kconfig option (component is always built when included in dependencies)

## v1.0.0-beta1

### Bug Fixes

- Fix memory safety issues in mbedtls entropy compat, HTTP webclient parser, AES auth, and cJSON/session cleanup
- Harden RTC engine teardown timeout, callback detachment, interrupt timer synchronization, and OSAL thread creation
- Fix OPUS downlink PTS calculation, reject unsupported PCM streams, and synchronize TTS state with EOS on disconnect/stop
- Zero credentials before free, propagate send errors, guard `cancel_response()` connectivity, and align `esp_llm_service` dependency to `~1.0.0-beta1`

### Notes

- The bundled `volc_conv_ai` sources are maintained with Espressif stability/security patches on top of the upstream SDK (tracked in [volc_conv_ai CHANGELOG](./components/volc_conv_ai/CHANGELOG.md)), while the prebuilt `libVolcEngineRTCLite.a` binary and Volcengine cloud services are provided as-is; defects or internal callback/teardown limitations originating inside the closed-source binary or cloud side are outside component maintenance scope. See [README.md](./README.md#third-party-prebuilt-library-notice).

## v0.5.0~1

### Changes

- Added component registry tags
- Build the bundled `volc_conv_ai` sources in this component. It is not a registry dependency.

## v0.5.0

### Features

- Initial version of `esp_llm_volc`
