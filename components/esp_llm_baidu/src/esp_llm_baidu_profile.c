/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * Agent audio profile (same mapping as multimodal_assistant_app):
 *   OPUS — app encodes/decodes OPUS; SDK does not transcode;
 *           AudioIn = opus, rtc_ac/AudioOut = opus.
 *   PCM  — app sends/plays PCM; SDK encodes/decodes G.722;
 *           AudioIn = pcm, rtc_ac/AudioOut = g722.
 */

#include "sdkconfig.h"

#include "esp_log.h"
#include "esp_llm_baidu_internal.h"

static const char *TAG = "ESP_LLM_BAIDU";

static bool baidu_audio_is_opus(const esp_llm_baidu_cfg_t *cfg)
{
    const esp_media_track_info_t *info = esp_llm_stream_info(&cfg->service, ESP_LLM_MEDIA_STREAM_AUDIO_UP);
    if (info == NULL) {
        info = esp_llm_stream_info(&cfg->service, ESP_LLM_MEDIA_STREAM_AUDIO_DN);
    }
    return info != NULL && info->info.audio.codec == ESP_FOURCC_OPUS;
}

static esp_err_t baidu_validate_audio(const esp_media_audio_info_t *audio,
                                      uint32_t expected_rate, bool allow_opus)
{
    bool codec_ok = (audio->codec == ESP_FOURCC_PCM) || (allow_opus && audio->codec == ESP_FOURCC_OPUS);
    if (!codec_ok || audio->channel != 1U || audio->bits_per_sample != 16 ||
        audio->sample_rate != expected_rate) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    return ESP_OK;
}

static esp_err_t baidu_validate_video(const esp_media_video_info_t *video)
{
    if ((video->codec != ESP_FOURCC_H264 && video->codec != ESP_FOURCC_MJPG) ||
        video->width == 0 || video->height == 0) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    return ESP_OK;
}

esp_err_t baidu_validate_streams(const esp_llm_baidu_cfg_t *cfg,
                                 const esp_llm_baidu_resolved_scene_t *scene)
{
    bool allow_opus = cfg->mode == ESP_LLM_BAIDU_MODE_AGENT;
    uint32_t expected_rate = cfg->mode == ESP_LLM_BAIDU_MODE_INTERCOM ?
                             ESP_LLM_BAIDU_INTERCOM_SAMPLE_RATE : ESP_LLM_BAIDU_AGENT_SAMPLE_RATE;
    static const esp_llm_media_stream_t audio_streams[] = {
        ESP_LLM_MEDIA_STREAM_AUDIO_UP, ESP_LLM_MEDIA_STREAM_AUDIO_DN,
    };
    for (size_t i = 0; i < 2; i++) {
        const esp_media_track_info_t *info = esp_llm_stream_info(&cfg->service, audio_streams[i]);
        if (info != NULL && baidu_validate_audio(&info->info.audio, expected_rate, allow_opus) != ESP_OK) {
            ESP_LOGE(TAG, "Validate streams failed: audio %s format is not supported",
                     i == 0 ? "uplink" : "downlink");
            return ESP_ERR_NOT_SUPPORTED;
        }
    }
    const esp_media_track_info_t *a_up = esp_llm_stream_info(&cfg->service, ESP_LLM_MEDIA_STREAM_AUDIO_UP);
    const esp_media_track_info_t *a_dn = esp_llm_stream_info(&cfg->service, ESP_LLM_MEDIA_STREAM_AUDIO_DN);
    if (a_up != NULL && a_dn != NULL && a_up->info.audio.codec != a_dn->info.audio.codec) {
        ESP_LOGE(TAG, "Validate streams failed: audio uplink and downlink codecs must match");
        return ESP_ERR_NOT_SUPPORTED;
    }
    const esp_media_track_info_t *v_up = esp_llm_stream_info(&cfg->service, ESP_LLM_MEDIA_STREAM_VIDEO_UP);
    if (v_up != NULL) {
        if (cfg->mode == ESP_LLM_BAIDU_MODE_AGENT &&
            (scene == NULL || !scene->enable_visual ||
             cfg->vision.vision_mode == ESP_LLM_BAIDU_VISION_MODE_NONE)) {
            ESP_LOGE(TAG, "Validate streams failed: video uplink is not enabled for this scene");
            return ESP_ERR_NOT_SUPPORTED;
        }
        if (baidu_validate_video(&v_up->info.video) != ESP_OK) {
            ESP_LOGE(TAG, "Validate streams failed: video uplink format is not supported");
            return ESP_ERR_NOT_SUPPORTED;
        }
    }
    const esp_media_track_info_t *v_dn = esp_llm_stream_info(&cfg->service, ESP_LLM_MEDIA_STREAM_VIDEO_DN);
    if (v_dn != NULL) {
        if (cfg->mode == ESP_LLM_BAIDU_MODE_AGENT &&
            (scene == NULL || !scene->enable_image_generate)) {
            ESP_LOGE(TAG, "Validate streams failed: video downlink is not enabled for this scene");
            return ESP_ERR_NOT_SUPPORTED;
        }
        if (baidu_validate_video(&v_dn->info.video) != ESP_OK) {
            ESP_LOGE(TAG, "Validate streams failed: video downlink format is not supported");
            return ESP_ERR_NOT_SUPPORTED;
        }
    }
    return ESP_OK;
}

void baidu_resolve_scene(esp_llm_baidu_scene_type_t scene_type,
                         esp_llm_baidu_resolved_scene_t *out)
{
    static const esp_llm_baidu_resolved_scene_t s_scenes[] = {
        [ESP_LLM_BAIDU_SCENE_VOICE_CHAT]          = {ESP_LLM_BAIDU_DEFAULT_WORKFLOW, false, false},
        [ESP_LLM_BAIDU_SCENE_IMAGE_UNDERSTANDING] = {"ImageUnderstanding", true,  false},
        [ESP_LLM_BAIDU_SCENE_IMAGE_GENERATION]    = {"ImageGeneration",    false, true},
        [ESP_LLM_BAIDU_SCENE_MULTI_MODAL]         = {"MultiModalAgent",    true,  true},
    };
    unsigned idx = (unsigned)scene_type < sizeof(s_scenes) / sizeof(s_scenes[0]) ?
                   (unsigned)scene_type : (unsigned)ESP_LLM_BAIDU_SCENE_VOICE_CHAT;
    *out = s_scenes[idx];
}

const char *baidu_agent_sdk_uplink_codec(const esp_llm_baidu_cfg_t *cfg)
{
    /* Bytes passed to send_audio: OPUS frames, or PCM (SDK then encodes G.722). */
    return baidu_audio_is_opus(cfg) ? ESP_LLM_BAIDU_CODEC_OPUS : ESP_LLM_BAIDU_CODEC_PCM;
}

const char *baidu_agent_sdk_rtc_ac(const esp_llm_baidu_cfg_t *cfg)
{
    /* Wire codec: OPUS passthrough, or G.722 inside the Baidu lib. */
    return baidu_audio_is_opus(cfg) ? ESP_LLM_BAIDU_CODEC_OPUS : ESP_LLM_BAIDU_CODEC_G722;
}

const char *baidu_sdk_video_codec(const esp_llm_baidu_cfg_t *cfg)
{
    const esp_media_track_info_t *info = esp_llm_stream_info(&cfg->service, ESP_LLM_MEDIA_STREAM_VIDEO_UP);
    if (info == NULL) {
        info = esp_llm_stream_info(&cfg->service, ESP_LLM_MEDIA_STREAM_VIDEO_DN);
    }
    esp_media_codec_fourcc_t codec = info != NULL ? info->info.video.codec : ESP_FOURCC_MJPG;
    return codec == ESP_FOURCC_H264 ? ESP_LLM_BAIDU_CODEC_H264 : ESP_LLM_BAIDU_CODEC_JPEG;
}

void baidu_apply_downlink_audio_profile(esp_llm_baidu_ctx_t *ctx)
{
    const esp_media_track_info_t *a_dn = esp_llm_stream_info(&ctx->cfg.service, ESP_LLM_MEDIA_STREAM_AUDIO_DN);
    if (a_dn != NULL) {
        const esp_media_audio_info_t *audio = &a_dn->info.audio;
        ctx->downlink_codec = audio->codec;
        ctx->downlink_rate = audio->sample_rate;
        ctx->downlink_channel = audio->channel;
        ctx->downlink_bits = (uint8_t)audio->bits_per_sample;
    }
    const esp_media_track_info_t *v_dn = esp_llm_stream_info(&ctx->cfg.service, ESP_LLM_MEDIA_STREAM_VIDEO_DN);
    if (v_dn != NULL) {
        ctx->downlink_fps = v_dn->info.video.fps;
    }
}
