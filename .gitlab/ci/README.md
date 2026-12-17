# GitLab CI Configuration Guide

CI pipelines in this repository are included from the shared `ci-tools` templates (`/ci/gitlab_templates/standard-pipeline.yml`).

Repository-level configuration files:

| File | Purpose |
|------|---------|
| `.gitlab-ci.yml` | Remote `ci-tools` ref, discovery mode (`apps_yaml`), runner tags, and repo deploy targets |
| `.gitlab/ci/ci-config.yml` | Active `IDF_VERSIONS`, `LATEST_IDF_VERSION`, and `SUPPORT_BOARDS` (including per-chip `parallel` shards) |
| `.gitlab/ci/.build_test_rules.yml` | Optional app/target/IDF exclusion rules (`disable`, `disable_build`, `disable_test`) |
| `tools/ci/apps.yaml` | App build/test manifest (`EXAMPLES` and `TEST_APPS`) with chip, board, and IDF version range |

---

## `ci-config.yml`

### `LATEST_IDF_VERSION` (required)

Expanded as `${LATEST_IDF_VERSION}` in `SUPPORT_BOARDS` and `tools/ci/apps.yaml`.
Must stay synchronized with the newest version entry in `IDF_VERSIONS`.

```yaml
LATEST_IDF_VERSION: release/v6.1
```

### `IDF_VERSIONS`

Defines enabled IDF versions and per-version Docker images (`BUILD_IMAGE`, `TEST_IMAGE`, and optional extra variables such as `AUDIO_LOOPBACK_TEST_IMAGE`).

```yaml
IDF_VERSIONS:
  - v5.5.3:
      BUILD_IMAGE: "$CI_DOCKER_REGISTRY/esp-env-v5.5:3"
      TEST_IMAGE: "$CI_DOCKER_REGISTRY/target-test-env-v5.5:2"
  - release/v6.1:
      BUILD_IMAGE: "$NEW_CI_IDF_DOCKER_REGISTRY/ci/images/idf-v6.1:1"
      TEST_IMAGE: "$NEW_CI_IDF_DOCKER_REGISTRY/ci/images/idf-v6.1-target-test:1"
```

### `SUPPORT_BOARDS`

Registers supported chips, boards (`board_name` for `esp_board_manager`), supported IDF ranges, and optional `parallel` shard counts (`build_examples`, `build_ut`, `test_examples`, `test_ut`).

```yaml
SUPPORT_BOARDS:
  - ESP32_S3_KORVO2_V3:
      chip: "esp32s3"
      board_name: "esp32_s3_korvo_2_3"
      idf_version: ">=4.4,<=${LATEST_IDF_VERSION}"
      parallel:
        build_examples: 4
        build_ut: 2
        test_examples: 2
        test_ut: 2
  - ESP32_S31_KORVO_1:
      chip: "esp32s31"
      board_name: "esp32_s31_korvo_1"
      idf_version: ">=6.1,<=${LATEST_IDF_VERSION}"
      parallel:
        build_examples: 4
        build_ut: 2
        test_examples: 2
        test_ut: 2
```

---

## `apps.yaml`

Defines apps under `EXAMPLES` and `TEST_APPS`:

```yaml
EXAMPLES:
  - app_dir: adf_examples/ai_agent/esp_llm_coze_agent_app
    board:
      esp32s3:
        - ESP32_S3_KORVO2_V3: v5.5-${LATEST_IDF_VERSION}
      esp32p4:
        - ESP32_P4_FUNCTION_EV: v5.5-${LATEST_IDF_VERSION}
      esp32s31:
        - ESP32_S31_KORVO_1: v6.1-${LATEST_IDF_VERSION}
```

**`idf_range` formats:**

| Format | Meaning |
|--------|---------|
| `v5.5-${LATEST_IDF_VERSION}` | From `v5.5` through `LATEST_IDF_VERSION` |
| `>=6.1,<=${LATEST_IDF_VERSION}` | Semver range |
| _(bare board string)_ | Applies to all IDF versions |
