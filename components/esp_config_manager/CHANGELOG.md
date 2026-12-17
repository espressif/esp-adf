# Changelog

## v1.0.0-beta2

### Bug Fixes

- Flush explicitly before `fclose()` in FS storage writes so buffered errors propagate under picolibc

### Changes

- Enable `config_manager_example` CI coverage on ESP32-S3, ESP32-P4, and ESP32-S31

## v1.0.0-beta1

### Features

- Added `defaults_no_persist` so invalid slots are kept until the next explicit save

### Bugfix

- Rejected a wrapping `payload_len` before the CRC read
- Tried the backup after any primary failure, and did not persist defaults over a storage or decrypt error
- Loaded a record written with a larger `default_size` by growing the read buffer
- Left the backup untouched when the primary write failed, and kept an FS blob in the `.tmp` file when rename failed
- Rewrote a missing or different backup from a valid primary
- Treated only `ENOENT` as a missing file, and failed the write when `fclose` failed
- Wrote encrypted flash partitions with 16-byte alignment and erased only the sectors in use
- Rejected unpaired crypto hooks, oversized callback lengths, and primary/backup that name the same target
- Declared ESP-IDF `>=5.4.0`. The library does not use an IDF 5.5-only API, and the in-tree dependents and CI still build with 5.4

### Changes

- Passed the stored schema version into `merge_fn`
- Documented the load fallback, lock contract, and load error outputs

### Breaking changes

- `esp_config_merge_fn` takes `loaded_schema_version` after `loaded_len`
- `esp_config_manager_save` takes `size_t len`

## v0.5.0

### Features

- Initial version of `esp_config_manager`
- Dual-slot configuration storage with primary and backup records
- Record validation with magic, schema version, payload length, and CRC32
- Automatic load fallback from primary to backup to defaults
- Default-value merge support for schema evolution and appended fields
- Synchronous primary repair when the backup slot is the valid source
- Pluggable storage backends through `esp_config_storage_ops_t`
- Optional encryption and decryption hooks for stored configuration blobs
