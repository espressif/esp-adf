# Changelog

## v1.0.0-beta1

### Bug Fixes

- Fix `_ctype_` compatibility table for ESP-IDF 6 picolibc and isolate from newlib builds
- Harden engine/intercom lifecycle, callback quiescing, reconnect concurrency, and backend borrow guards
- Validate config lengths, JSON tokens, prompt templates, and intercom PCM stream constraints
- Fix ASR/subtitle event payload types, OPUS/PCM PTS calculation, IMAGE-mode gating, and credential zeroization

### Notes

- The prebuilt `libbrtc.a` binary (`components/brtc`) and Baidu cloud services are provided as-is; defects or internal callback/teardown limitations originating inside the closed-source binary or cloud side are outside component maintenance scope. See [README.md](./README.md#third-party-prebuilt-library-notice).

## v0.5.0~1

### Changes

- Added component registry tags

## v0.5.0

### Features

- Initial version of `esp_llm_baidu`
