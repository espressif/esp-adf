#!/usr/bin/env python3
#
# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
# SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT

import pathlib
import re
import subprocess
import tempfile
import textwrap
import unittest

ADF_LANG = pathlib.Path(__file__).parents[2]
MICROPYTHON = ADF_LANG / 'micropython'
MOD_ADF = MICROPYTHON / 'mod_adf.c'
ADF_INIT = MICROPYTHON / 'adf' / '__init__.py'

class ModAdfContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source = MOD_ADF.read_text(encoding='utf-8')

    def section(self, first, after):
        start = self.source.index(first)
        return self.source[start:self.source.index(after, start)]

    def run_native_harness(self, harness):
        headers = ('assert', 'stdbool', 'stdint', 'stddef', 'string')
        harness = ''.join(f'#include <{name}.h>\n' for name in headers) + harness
        with tempfile.TemporaryDirectory(prefix='adf-mp-close-') as temp:
            source = pathlib.Path(temp) / 'close_retry.c'
            binary = pathlib.Path(temp) / 'close_retry'
            source.write_text(harness, encoding='utf-8')
            subprocess.run(
                ['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', str(source), '-o', str(binary)],
                check=True, text=True, timeout=30,
            )
            subprocess.run([str(binary)], check=True, timeout=10)

    def test_p4_connection_policy_does_not_modify_the_port(self):
        board = MICROPYTHON / 'board'
        manifest = textwrap.dedent('''\
            dependencies:
              espressif/esp_hosted:
                rules:
                  - if: "target == esp32p4"
                version: "2.7.0"
              espressif/other:
                version: "2.7.0"
        ''')
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            original = root / 'main/idf_component.yml'
            original.parent.mkdir()
            original.write_text(manifest)
            (root / 'CMakeLists.txt').write_text(
                'cmake_minimum_required(VERSION 3.16)\nproject(port NONE)\n'
                f'include("{board.as_posix()}/p4_main.cmake")\n')
            cmd = ['cmake', '-S', str(root), '-B', str(root / 'build')]
            subprocess.run(cmd, check=True, capture_output=True, timeout=30)
            self.assertEqual(original.read_text(), manifest)
            generated = root / 'build/adf_port/main/idf_component.yml'
            self.assertEqual(generated.read_text(), manifest.replace('2.7.0', '2.13.1', 1))
            original.write_text(manifest.replace('2.7.0', '3.0.0', 1))
            failed = subprocess.run(cmd, text=True, capture_output=True, timeout=30)
            self.assertNotEqual(failed.returncode, 0)
            self.assertIn('Recheck the pinned MicroPython esp_hosted version', failed.stderr)
        self.assertIn('CONFIG_ESP_HOSTED_WIFI_AUTO_CONNECT_ON_STA_START=n',
                      (board / 'sdkconfig.adf_p4').read_text().splitlines())

    def test_full_voice_uses_opus_stack_only_on_matching_encoder_paths(self):
        src = (ADF_LANG.parent / 'esp_capture_service/src/esp_capture_service.c').read_text()
        selector = src[src.index('static _Thread_local const esp_capture_service_t'):
                       src.index('static void capture_service_scheduler(')]
        self.run_native_harness(textwrap.dedent(r"""
            #define SW_ENCODER_STACK_SIZE (40 * 1024)
            #define CONFIG_IDF_TARGET_ESP32S3 1
            typedef uint32_t esp_media_codec_fourcc_t;
            typedef enum { ESP_CAPTURE_STREAM_TYPE_AUDIO = 1, ESP_CAPTURE_STREAM_TYPE_VIDEO = 2 } esp_capture_stream_type_t;
            enum { ESP_CAPTURE_FMT_ID_NONE, ESP_CAPTURE_FMT_ID_PCM, ESP_CAPTURE_FMT_ID_OPUS,
                   ESP_MUXER_ADEC_ADPCM, ESP_CAPTURE_FMT_ID_H264, ESP_CAPTURE_FMT_ID_MJPEG };
            typedef struct { union { struct { uint32_t codec; } audio; struct { uint32_t codec; } video; } info; } track_t;
            typedef struct { bool configured; int audio; int video; track_t tracks[2]; } capture_stream_t;
            typedef struct { unsigned stream_num; capture_stream_t streams[3]; } esp_capture_service_t;
            static int find_track_index_by_stream(const capture_stream_t *stream, esp_capture_stream_type_t type) {
                return type == ESP_CAPTURE_STREAM_TYPE_AUDIO ? stream->audio : stream->video;
            }
        """) + selector + textwrap.dedent(r"""
            int main(void) {
                esp_capture_service_t service = {.stream_num = 3};
                assert(get_encoder_default_stack("aenc_0") == 0);
                starting_service = &service;
                service.streams[0].configured = true;
                service.streams[0].audio = -1;
                service.streams[0].video = -1;
                assert(get_encoder_default_stack("aenc_0") == 0);
                service.streams[0].tracks[1].info.audio.codec = ESP_CAPTURE_FMT_ID_OPUS;
                service.streams[0].audio = 1;
                assert(get_encoder_default_stack("aenc_0") == SW_ENCODER_STACK_SIZE);
                assert(get_encoder_default_stack("aenc_1") == 0);
                service.streams[0].tracks[1].info.audio.codec = ESP_MUXER_ADEC_ADPCM;
                assert(get_encoder_default_stack("aenc_0") == SW_ENCODER_STACK_SIZE);
                service.streams[0].tracks[1].info.audio.codec = ESP_CAPTURE_FMT_ID_PCM;
                assert(get_encoder_default_stack("aenc_0") == 0);
                service.streams[1].configured = true;
                service.streams[1].audio = -1;
                service.streams[1].video = 0;
                service.streams[1].tracks[0].info.video.codec = ESP_CAPTURE_FMT_ID_H264;
                service.streams[2] = service.streams[0];
                service.streams[2].tracks[1].info.audio.codec = ESP_CAPTURE_FMT_ID_OPUS;
                assert(get_encoder_default_stack("aenc_1") == SW_ENCODER_STACK_SIZE);
                assert(get_encoder_default_stack("venc_1") == SW_ENCODER_STACK_SIZE);
                assert(get_encoder_default_stack("venc_0") == 0);
                assert(get_encoder_default_stack("aud_src") == 0 && get_encoder_default_stack(NULL) == 0);
            }
        """))

    def test_activation_releases_info_on_challenge_failure_and_short_buffers(self):
        src = (ADF_LANG / 'src/adf_lang_agent.c').read_text()
        start = src.index('esp_err_t adf_lang_agent_activate(')
        check = src[start:src.index('\n}', start) + 2]
        self.run_native_harness(textwrap.dedent('''
            #include <stdio.h>
            typedef int esp_err_t;
            enum {
                ESP_OK, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_SIZE, ESP_ERR_INVALID_STATE,
                ESP_ERR_TIMEOUT, ESP_ERR_NOT_FINISHED,
                ADF_LANG_AGENT_XIAOZHI = 1, ADF_LANG_AGENT_IDLE = 0,
            };
            typedef struct { int backend, state; } agent_t, *adf_lang_agent_handle_t;
            #define adf_lang_agent_state(h) ((h)->state)
            typedef struct {
                int has_activation_code, has_activation_challenge;
                const char *activation_code;
            } esp_xiaozhi_chat_info_t;
            static int released, requests, result, fetch;
            static esp_xiaozhi_chat_info_t data;
            #define esp_xiaozhi_chat_get_info(out) (*(out) = data, fetch)
            #define esp_xiaozhi_chat_free_info(out) (++released)
            #define esp_xiaozhi_chat_activate(info, cfg) (++requests, result)
            #define strlcpy(out, text, size) ((size_t)snprintf(out, size, "%s", text))
        ''') + check + textwrap.dedent('''
            int main(void) {
                char code[7];
                agent_t agent = {ADF_LANG_AGENT_XIAOZHI, ADF_LANG_AGENT_IDLE};
                assert(adf_lang_agent_activate(&agent, code, 0) == ESP_ERR_INVALID_ARG);
                assert(adf_lang_agent_activate(NULL, code, sizeof(code)) == ESP_ERR_INVALID_STATE);
                assert(!released);
                assert(!adf_lang_agent_activate(&agent, code, sizeof(code)) && !code[0]);
                data = (esp_xiaozhi_chat_info_t){1, 1, "123456"};
                assert(adf_lang_agent_activate(&agent, code, 6) == ESP_ERR_INVALID_SIZE && !requests);
                result = ESP_ERR_TIMEOUT;
                assert(adf_lang_agent_activate(&agent, code, 7) == ESP_ERR_NOT_FINISHED && requests == 1);
                result = ESP_OK;
                assert(!adf_lang_agent_activate(&agent, code, 7) && requests == 2);
                fetch = ESP_ERR_TIMEOUT;
                assert(adf_lang_agent_activate(&agent, code, 7) == ESP_ERR_TIMEOUT && !code[0]);
                assert(released == 5 && requests == 2);
            }
        '''))

    def test_xiaozhi_mcp_reports_only_accepted_volume(self):
        src = (ADF_LANG / 'src/adf_lang_agent.c').read_text()
        callback = src[src.index('static esp_err_t set_volume('):src.index('static esp_err_t create_volume_tool(')]
        self.run_native_harness(textwrap.dedent(r"""
            #pragma GCC diagnostic ignored "-Wunused-parameter"
            #include <stdio.h>
            typedef int esp_err_t, esp_mcp_property_list_t, esp_mcp_request_context_t;
            typedef char esp_mcp_tool_result_t;
            typedef struct { int lite, player; } agent_t, *adf_lang_agent_handle_t;
            enum { ESP_OK, ESP_ERR_INVALID_ARG, ADF_LANG_AGENT_EVT_VOLUME };
            static int fail, applied, emitted;
            #define esp_mcp_property_list_get_property_int(p, name) (*(p))
            #define esp_lite_audio_service_set_volume(h, v) (assert((h) == 1), applied = (v), fail)
            #define adf_lang_player_set_output_volume(h, v) (assert((h) == 2), applied = (v), fail)
            #define esp_mcp_tool_result_add_text(dst, s) (strcpy(dst, s), ESP_OK)
            #define adf_lang_core_emit_op(s,h,g,op,id,i,e,v,t,c) \
                (assert((id) == ADF_LANG_AGENT_EVT_VOLUME), emitted = (v))
        """) + callback + textwrap.dedent(r"""
            int main(void) {
                agent_t a = {.player = 2};
                char reply[32] = {0};
                for (a.lite = 0; a.lite <= 1; ++a.lite) {
                    int v = 68;
                    fail = 0;
                    emitted = applied = -1;
                    assert(set_volume(&v, NULL, reply, &a) == ESP_OK);
                    assert(applied == v && emitted == v && strstr(reply, "68"));
                    fail = -1;
                    v = 75;
                    assert(set_volume(&v, NULL, reply, &a) == fail && emitted == 68);
                    v = 101;
                    assert(set_volume(&v, NULL, reply, &a) == ESP_ERR_INVALID_ARG && applied == 75);
                }
            }
        """))

    def test_xiaozhi_rejects_stale_micropython_config(self):
        guard = self.source[self.source.index('#if CONFIG_ADF_LANG_AGENT && (CONFIG_APP_EXCLUDE'):
                            self.source.index('#define MP_ADF_MAX_LIVE_OBJS')]
        for setting in ('APP_EXCLUDE_PROJECT_NAME_VAR', 'APP_EXCLUDE_PROJECT_VER_VAR',
                        'XIAOZHI_SYNC_SYSTEM_TIME_FROM_SERVER'):
            for enabled in (0, 1):
                args = ['cc', '-x', 'c', '-E', '-DCONFIG_ADF_LANG_AGENT=1', f'-DCONFIG_{setting}={enabled}', '-']
                result = subprocess.run(args, input=guard, text=True, capture_output=True, timeout=10)
                self.assertEqual(bool(result.returncode), bool(enabled), setting)

    def test_xiaozhi_resumes_once_after_local_playback(self):
        src = (ADF_LANG / 'src/adf_lang_agent.c').read_text()
        turns = src[src.index('enum {\n    TURN_PAUSED'):src.index('struct adf_lang_agent {')]
        playback = src[src.index('static adf_lang_agent_handle_t *active_agent'):src.index('static void agent_event(')]
        poll = src[src.index('void adf_lang_agent_poll('):src.index('esp_err_t adf_lang_agent_command(')]
        self.run_native_harness(textwrap.dedent(r'''
            #include <stdatomic.h>
            typedef int esp_err_t;
            typedef struct { int event_id; } adf_event_t;
            typedef struct { atomic_int turn, state; int backend; void *player; } agent_t, *adf_lang_agent_handle_t;
            typedef struct { int src, type, instance_gen; void *handle; } adf_lang_event_t;
            enum { ADF_LANG_AGENT_XIAOZHI, ADF_LANG_EVENT_SRC_PLAYER, ADF_LANG_PLAYER_EVT_FINISHED };
            #define adf_lang_player_get_instance_gen(player) 42
            enum { ESP_OK, ADF_LANG_AGENT_READY, ADF_LANG_AGENT_ERROR, ESP_LITE_AUDIO_EVENT_STREAM_FINISHED };
            static int listens, ungates, events, fail;
            #define adf_lang_agent_state(h) atomic_load(&(h)->state)
            #define esp_llm_xiaozhi_start_listening(llm) (++listens, fail)
            #define esp_llm_service_enable_uplink_track(llm, type, on) (ungates += (on))
            #define adf_lang_core_emit_op(...) (++events)
        ''') + turns + playback + poll + textwrap.dedent(r'''
            int main(void) {
                agent_t a = {.turn = TURN_SPEAKING, .state = ADF_LANG_AGENT_READY};
                adf_event_t eos = {ESP_LITE_AUDIO_EVENT_STREAM_FINISHED};
                adf_lang_event_t event = {0};
                *active_agent() = &a;
                adf_lang_agent_poll(&event);
                assert(!listens);
                playback_event(&eos, &a);
                playback_event(&eos, &a);
                assert(events == 1 && !listens);
                adf_lang_agent_poll(&event);
                adf_lang_agent_poll(&event);
                assert(listens == 1 && ungates == 1 && a.turn == TURN_LISTENING);
                a.turn = TURN_SPEAKING;
                playback_event(&eos, &a);
                a.turn = TURN_PAUSED;
                adf_lang_agent_poll(&event);
                playback_event(&eos, &a);
                assert(listens == 1 && events == 2);
                a.turn = TURN_PLAYED;
                a.state = ADF_LANG_AGENT_ERROR;
                adf_lang_agent_poll(&event);
                assert(listens == 1);
                a.state = ADF_LANG_AGENT_READY;
                fail = 1;
                adf_lang_agent_poll(&event);
                assert(listens == 2 && events == 3 && ungates == 1);
                assert(a.state == ADF_LANG_AGENT_ERROR && a.turn == TURN_PAUSED);

                fail = 0;
                a.state = ADF_LANG_AGENT_READY;
                a.turn = TURN_SPEAKING;
                a.player = &a;
                event = (adf_lang_event_t){ADF_LANG_EVENT_SRC_PLAYER, ADF_LANG_PLAYER_EVT_FINISHED, 41, &a};
                adf_lang_agent_poll(&event);
                assert(a.turn == TURN_SPEAKING && listens == 2);
                event.instance_gen = 42;
                adf_lang_agent_poll(&event);
                adf_lang_agent_poll(&event);
                assert(a.turn == TURN_LISTENING && listens == 3 && ungates == 2 && events == 4);
            }
        '''))

    def test_agent_start_rolls_back_failed_stages_and_retries_cleanup(self):
        source = (ADF_LANG / 'src/adf_lang_agent.c').read_text()
        start = source.index('static esp_err_t rollback_start(')
        end = source.index('uint32_t adf_lang_agent_get_instance_gen(', start)
        self.run_native_harness(textwrap.dedent(r'''
            #include <stdatomic.h>
            typedef int esp_err_t;
            typedef int esp_service_t;
            enum { ESP_OK, ESP_ERR_INVALID_STATE, START_FAILED, STOP_FAILED };
            enum { ADF_LANG_AGENT_IDLE, ADF_LANG_AGENT_CONNECTING, ADF_LANG_AGENT_ERROR };
            #define ESP_LOGE(...)
            #define ESP_LOGW(...)
            #define ESP_SERVICE_BASE(x) (x)
            #define ESP_RETURN_ON_ERROR(expr, ...) do { int r = (expr); if (r) return r; } while (0)
            typedef struct {
                int *llm, *player, *sink, *source, *capture;
                int gen, subscription;
                struct { int source; } downlink; bool lite, audio_started, started, rollback_pending;
                atomic_int state;
            } agent_t, *adf_lang_agent_handle_t;
            #define adf_lang_agent_state(h) atomic_load(&(h)->state)
            static int fail_start, fail_stop, live, order;
            static int esp_service_start(int *id) {
                live |= 1 << *id;
                return *id == fail_start ? START_FAILED : ESP_OK;
            }
            static int esp_service_stop(int *id) {
                if (!(live & (1 << *id))) return ESP_OK;
                if (*id == fail_stop) return STOP_FAILED;
                live &= ~(1 << *id);
                order = order * 10 + *id;
                return ESP_OK;
            }
            #define adf_lang_player_start esp_service_start
            #define adf_lang_capture_start esp_service_start
            #define adf_lang_player_stop esp_service_stop
            #define adf_lang_core_teardown_subscription(s, token, h, gen) (*(token) = 0, ESP_OK)
            #define ADF_LANG_DEFINE_DEFERRED_DESTROY(name)
        ''') + source[start:end] + textwrap.dedent(r'''
            int main(void) {
                int speaker = 1, llm = 2, mic = 3;
                for (int lite = 0; lite <= 1; ++lite) {
                    for (fail_start = 1; fail_start <= 3 - lite; ++fail_start) {
                        for (fail_stop = 0; fail_stop <= fail_start; ++fail_stop) {
                            agent_t a = {.downlink = {.source = 1}, .subscription = 1, .llm = &llm, .lite = lite,
                                         .source = lite ? &speaker : &mic, .sink = &speaker,
                                         .capture = lite ? 0 : &mic, .player = lite ? 0 : &speaker};
                            order = 0;
                            assert(adf_lang_agent_start(&a) == START_FAILED);
                            assert(a.state == ADF_LANG_AGENT_ERROR && !a.subscription);
                            assert(adf_lang_agent_start(&a) == ESP_ERR_INVALID_STATE);
                            assert(a.rollback_pending == (fail_stop != 0));
                            if (a.rollback_pending) {
                                int retry = fail_stop;
                                fail_stop = 0;
                                assert(rollback_start(&a) == ESP_OK);
                                fail_stop = retry;
                            }
                            assert(!live && !a.audio_started && !a.started);
                            assert(order == (fail_start == 3 ? 321 : fail_start == 2 ? 21 : 1));
                        }
                    }
                }
            }
        '''))

    def wifi_selector_functions(self, *names):
        source = (ADF_LANG.resolve().parent / 'esp_wifi_service/src/selector/esp_wifi_service_selector.c').read_text()
        functions = []
        for name in names:
            match = re.search(r'^static \w+ ' + name + r'\([^;{}]+\)\n\{.*?^\}', source, re.M | re.S)
            self.assertIsNotNone(match, name)
            functions.append(match[0])
        return '\n'.join(functions)

    def test_wifi_wait_rejects_events_from_other_associations_and_interfaces(self):
        handlers = self.wifi_selector_functions('wifi_direct_event_targets', 'wifi_direct_final_reason',
                                                'wifi_selector_ip_event_handler')
        self.run_native_harness(textwrap.dedent(r'''
            typedef int esp_event_base_t, esp_err_t, esp_wifi_service_sel_direct_result_t;
            typedef struct { uint8_t ssid[32]; size_t ssid_len; int reason; } wifi_event_sta_disconnected_t;
            typedef struct { int esp_netif; } ip_event_got_ip_t;
            typedef struct { char ssid[33]; } wifi_ap_record_t;
            typedef struct { int state, drain; char ssid[33]; } wifi_direct_connect_t;
            typedef struct { int started, sta_netif; wifi_direct_connect_t direct; } wifi_selector_ctx_t;
            enum {
                ESP_OK, ESP_ERR_TIMEOUT, ESP_ERR_WIFI_PASSWORD, ESP_ERR_INVALID_STATE,
                WIFI_REASON_AUTH_FAIL, WIFI_REASON_ASSOC_LEAVE, IP_EVENT, IP_EVENT_STA_GOT_IP, IP_EVENT_STA_LOST_IP,
                WIFI_DIRECT_IDLE, WIFI_DIRECT_CONNECTING, WIFI_DIRECT_DRAIN_NONE, WIFI_DIRECT_DRAIN_LATE,
                WIFI_DIRECT_DRAIN_BLOCKING
            };
            static int locked, completed, result;
            static wifi_ap_record_t associated = {"old"};
            #define xSemaphoreTake(lock, wait) assert(!locked++)
            #define xSemaphoreGive(lock) assert(locked-- == 1)
            #define ESP_LOGI(...)
            #define esp_wifi_sta_get_ap_info(ap) (*(ap) = associated, ESP_OK)
            #define wifi_direct_expired(direct) false
            #define wifi_direct_finish_locked(direct, rc) (result = (rc), ++completed)
            #define wifi_direct_take_report_locked(direct, report) ((void)(report), false)
            #define wifi_selector_fire(...) assert(!locked)
            #define wifi_selector_reset_connect_retry(selector)
            #define wifi_selector_mark_current_profile_working(selector)
            #define wifi_selector_start_health_monitors(selector)
            #define wifi_selector_stop_health_monitors(selector)
        ''') + handlers + textwrap.dedent(r'''
            int main(void) {
                wifi_selector_ctx_t s = {.started = 1, .sta_netif = 1,
                                         .direct = {.state = WIFI_DIRECT_CONNECTING, .ssid = "new"}};
                ip_event_got_ip_t sta = {1}, other = {2};
                wifi_event_sta_disconnected_t event = {"old", 3, WIFI_REASON_AUTH_FAIL};
                assert(!wifi_direct_event_targets(&event, s.direct.ssid));
                wifi_selector_ip_event_handler(&s, IP_EVENT, IP_EVENT_STA_GOT_IP, &sta);
                assert(!completed && !locked);
                strcpy(associated.ssid, "new");
                wifi_selector_ip_event_handler(&s, IP_EVENT, IP_EVENT_STA_GOT_IP, &other);
                assert(!completed && !locked);
                wifi_selector_ip_event_handler(&s, IP_EVENT, IP_EVENT_STA_GOT_IP, &sta);
                assert(completed == 1 && result == ESP_OK && !locked);
                memcpy(event.ssid, "new", 3);
                assert(wifi_direct_event_targets(&event, s.direct.ssid));
                assert(wifi_direct_final_reason(&event) == ESP_ERR_WIFI_PASSWORD);
                event.reason = WIFI_REASON_ASSOC_LEAVE;
                assert(wifi_direct_final_reason(&event) == ESP_ERR_INVALID_STATE);
                event.reason = 0;
                assert(wifi_direct_final_reason(&event) == ESP_OK);
            }
        '''))

    def test_wifi_request_uses_one_deadline_across_disconnect_and_driver_retries(self):
        source = (ADF_LANG / 'src/adf_lang_wifi.c').read_text()
        start = source.index('esp_err_t adf_lang_wifi_connect(')
        connect = source[start:source.index('\n}', start) + 2]
        service = (ADF_LANG.resolve().parent / 'esp_wifi_service/src/esp_wifi_service.c').read_text()
        start = service.index('esp_wifi_service_sel_connect_t request = {')
        request = service[start:service.index('};', start) + 2]
        attempts = self.wifi_selector_functions('wifi_direct_expired', 'wifi_direct_attempt_locked')
        self.run_native_harness(textwrap.dedent(r'''
            typedef int esp_err_t;
            enum { ESP_OK, ESP_FAIL, ESP_ERR_TIMEOUT, ESP_ERR_WIFI_CONN, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE,
                   WIFI_PROFILE_PRIO, WIFI_IF_STA, WIFI_DIRECT_CONNECTING, WIFI_DIRECT_DRAIN_NONE };
            typedef struct {
                const char *ssid, *password;
                int prio, max_attempts;
                uint32_t wait_sec;
            } esp_wifi_service_connect_cfg_t;
            typedef struct { bool extended; int max_attempts; int64_t deadline_us; } esp_wifi_service_sel_connect_t;
            typedef struct {
                esp_wifi_service_sel_connect_t request;
                int remaining, state, drain;
                bool busy_retried;
            } wifi_direct_connect_t;
            typedef struct { wifi_direct_connect_t direct; } wifi_selector_ctx_t;
            typedef struct wifi_handle { wifi_selector_ctx_t *svc; bool connecting; } *adf_lang_wifi_handle_t;
            static int calls, driver, leaves;
            static int64_t now;
            #define WIFI_SEL_US_PER_SECOND 1000000LL
            #define esp_timer_get_time() now
            #define esp_wifi_set_config(...) ESP_OK
            #define esp_wifi_connect() (++calls, driver)
            #define esp_wifi_disconnect() ESP_OK
            #define wifi_direct_leave_locked(s) (++leaves, ESP_OK)
            #define ESP_RETURN_ON_FALSE(cond, err, ...) if (!(cond)) return (err)
            #define ESP_RETURN_ON_ERROR(err, ...) if ((err) != ESP_OK) return (err)
            static int esp_wifi_service_request_connect_ex(wifi_selector_ctx_t *s, const esp_wifi_service_connect_cfg_t *cfg) {
                assert(!strcmp(cfg->ssid, "new") && !cfg->password && cfg->prio == WIFI_PROFILE_PRIO);
                const bool extended = true;
        ''') + request + textwrap.dedent(r'''
                s->direct = (wifi_direct_connect_t){.request = request, .remaining = request.max_attempts};
                return driver;
            }
        ''') + connect + '\n' + attempts + textwrap.dedent(r'''
            int main(void) {
                wifi_selector_ctx_t s = {0};
                struct wifi_handle handle = {&s, false};
                assert(adf_lang_wifi_connect(&handle, "new", NULL, 0) == ESP_OK);
                assert(s.direct.remaining == 1 && !s.direct.request.deadline_us);
                assert(adf_lang_wifi_connect(&handle, "new", NULL, 2) == ESP_OK);
                assert(s.direct.remaining == 3 && s.direct.request.deadline_us == 2000000);
                driver = ESP_ERR_WIFI_CONN;
                assert(wifi_direct_attempt_locked(&s) == ESP_OK && leaves == 1 && s.direct.remaining == 3);
                assert(wifi_direct_attempt_locked(&s) == ESP_ERR_WIFI_CONN && leaves == 1);
                driver = ESP_OK;
                for (int i = 2; i >= 0; --i) {
                    now += 400000;
                    assert(wifi_direct_attempt_locked(&s) == ESP_OK && s.direct.remaining == i);
                }
                assert(wifi_direct_attempt_locked(&s) == ESP_FAIL && calls == 5);
                assert(adf_lang_wifi_connect(&handle, "new", NULL, 2) == ESP_OK);
                assert(s.direct.request.deadline_us == 3200000);
                assert(wifi_direct_attempt_locked(&s) == ESP_OK);
                driver = ESP_ERR_WIFI_CONN;
                assert(wifi_direct_attempt_locked(&s) == ESP_OK && leaves == 2);
                now = 3200000;
                assert(wifi_direct_attempt_locked(&s) == ESP_ERR_TIMEOUT && calls == 7);
                assert(adf_lang_wifi_connect(&handle, "new", NULL, 2) == ESP_ERR_WIFI_CONN && !handle.connecting);
            }
        '''))

    def test_ota_requires_metadata_and_a_distinct_partition(self):
        source = (ADF_LANG / 'src' / 'adf_lang_ota.c').read_text(encoding='utf-8')
        guard = source[source.index('bool adf_lang_ota_has_update_slot('):
                       source.index('esp_err_t adf_lang_ota_start(')]
        self.run_native_harness(textwrap.dedent(r'''
            typedef struct { unsigned address; } esp_partition_t;
            static esp_partition_t current = {0x10000}, update = {0x20000};
            static const esp_partition_t *mock_running = &current, *mock_next, *metadata;
            #define esp_ota_get_running_partition() mock_running
            #define esp_ota_get_next_update_partition(start) mock_next
            #define esp_partition_find_first(type, subtype, label) metadata
        ''') + guard + textwrap.dedent(r'''
            int main(void) {
                assert(!adf_lang_ota_has_update_slot());
                mock_next = &update;
                assert(!adf_lang_ota_has_update_slot());
                metadata = &current;
                assert(adf_lang_ota_has_update_slot());
                update.address = current.address;
                assert(!adf_lang_ota_has_update_slot());
                mock_running = NULL;
                assert(!adf_lang_ota_has_update_slot());
            }
        '''))

    def cleanup_helpers(self):
        start = self.source.index('#define ADF_MP_DESTROY(')
        end = self.source.index('\n}', self.source.index('static void destroy_or_retain(', start))
        return self.source[start:end + 2]

    def test_native_object_close_retains_failed_handle_and_finalizer_retains_orphan(self):
        for kind in ('player', 'recorder', 'rtsp', 'rtmp', 'agent', 'sip', 'button', 'ota'):
            with self.subTest(kind=kind):
                service = 'capture' if kind == 'recorder' else kind
                functions = self.cleanup_helpers() + f'ADF_MP_DESTROY({service})\n'
                if kind == 'recorder':
                    functions += ''.join(
                        self.section(f'static mp_obj_t adf_{kind}_{op}(',
                                     f'static MP_DEFINE_CONST_FUN_OBJ_1(adf_{kind}_{op}_obj')
                        for op in ('end', 'del')
                    )
                else:
                    functions += ('#define MP_DEFINE_CONST_FUN_OBJ_1(obj, fn) '
                                  'inline mp_obj_t obj(mp_obj_t o) { return fn(o); }\n')
                    functions += self.section(f'ADF_MP_CLOSE({kind},', f'ADF_MP_UINT_METHOD({kind},')
                is_recorder = int(kind == 'recorder')
                harness = textwrap.dedent(r'''
                    #include <setjmp.h>
                    typedef int esp_err_t;
                    enum { ESP_OK, ESP_ERR_INVALID_STATE, ESP_ERR_TIMEOUT, ESP_ERR_NO_MEM };
                    typedef void *mp_obj_t;
                    #define MP_OBJ_TO_PTR(obj) (obj)
                    #define mp_const_none NULL
                    #define CONFIG_ADF_LANG_PLAYLIST 1
                    #define ADF_LANG_PLAYER_MAX_STREAMS 2
                    typedef struct {
                        void *handle;
                        int in_flight;
                    } test_obj_t;
                    typedef esp_err_t (*adf_destroy_fn_t)(void *);
                    static jmp_buf error_jump;
                    static int last_error, destroy_calls, failures_left, orphan_count;
                    static int backend_handle;
                    static bool retained_ready;
                    static void *retained_handle;
                    static adf_destroy_fn_t retained_destroy;
                    static void adf_raise(int error, const char *op) {
                        (void)op;
                        if (error != ESP_OK) {
                            last_error = error;
                            longjmp(error_jump, 1);
                        }
                    }
                    static esp_err_t destroy(void *handle) {
                        assert(handle == &backend_handle);
                        destroy_calls++;
                        if (failures_left > 0) {
                            failures_left--;
                            return ESP_ERR_TIMEOUT;
                        }
                        return ESP_OK;
                    }
                    static void orphan_handles_reap(void) {}
                    static void orphan_handle_add(void *handle, adf_destroy_fn_t fn, bool ready) {
                        orphan_count++;
                        retained_ready = ready;
                        retained_handle = handle;
                        retained_destroy = fn;
                    }
                    static bool track_ptr_add(void **entries, void *obj) {
                        assert(entries[0] != obj);
                        return false;
                    }
                    static void track_ptr_remove(void **entries, void *obj) {
                        if (entries[0] == obj) { entries[0] = NULL; }
                    }
                ''') + (
                    f'typedef test_obj_t adf_{kind}_obj_t;\n'
                    f'typedef void *adf_lang_{kind}_handle_t;\n'
                    f'static struct {{ void *{kind}s[1]; }} objects;\n'
                    '#define registry() (&objects)\n'
                    f'#define live objects.{kind}s\n'
                    f'#define TRACK(obj) ADF_MP_TRACK(obj, {kind}s, destroy_{service}, "{kind}")\n'
                    f'#define adf_lang_{service}_destroy destroy\n'
                    f'#define IS_RECORDER {is_recorder}\n'
                ) + functions + textwrap.dedent(r'''
                    int main(void) {
                        test_obj_t obj = {.handle = &backend_handle};
                        live[0] = &obj;
                        failures_left = 2;
                        for (int i = 0; i < 2; i++) {
                            if (setjmp(error_jump) == 0) {
                                CLOSE(&obj);
                                assert(false);
                            }
                            assert(last_error == ESP_ERR_TIMEOUT);
                            assert(obj.handle == &backend_handle && live[0] == &obj);
                            assert(destroy_calls == i + 1 && orphan_count == 0);
                        }
                        CLOSE(&obj);
                        assert(obj.handle == NULL && live[0] == NULL);
                        assert(destroy_calls == 3);
                        CLOSE(&obj);
                        assert(destroy_calls == 3);
                        obj.handle = &backend_handle;
                        live[0] = &obj;
                        failures_left = 1;
                        FINALIZE(&obj);
                        assert(obj.handle == NULL && live[0] == NULL);
                        assert(orphan_count == 1 && retained_ready && destroy_calls == 4);
                        assert(retained_handle == &backend_handle);
                        assert(retained_destroy(retained_handle) == ESP_OK);
                        assert(destroy_calls == 5);
                        if (IS_RECORDER) {
                            obj.handle = &backend_handle;
                            obj.in_flight = 1;
                            live[0] = &obj;
                            if (setjmp(error_jump) == 0) {
                                CLOSE(&obj);
                                assert(false);
                            }
                            assert(last_error == ESP_ERR_INVALID_STATE && obj.handle == &backend_handle);
                            FINALIZE(&obj);
                            assert(obj.handle == NULL && live[0] == NULL);
                            assert(orphan_count == 2 && !retained_ready && destroy_calls == 5);
                            obj.in_flight = 0;
                        }
                        static test_obj_t extra;
                        extra.handle = &backend_handle;
                        failures_left = 1;
                        int prev_orphans = orphan_count;
                        int prev_destroys = destroy_calls;
                        if (setjmp(error_jump) == 0) {
                            TRACK(&extra);
                            assert(false);
                        }
                        assert(last_error == ESP_ERR_NO_MEM && extra.handle == NULL && live[0] == NULL);
                        assert(destroy_calls == prev_destroys + 1 && orphan_count == prev_orphans + 1 && retained_ready);
                        assert(retained_destroy(retained_handle) == ESP_OK && destroy_calls == prev_destroys + 2);
                        return 0;
                    }
                ''').replace('CLOSE', f'adf_{kind}_end').replace('FINALIZE', f'adf_{kind}_del')
                self.run_native_harness(harness)

    def test_native_device_close_and_soft_reset_retry_backend_failures(self):
        limits = ''.join(line + '\n' for line in self.source.splitlines() if line.startswith('#define MP_ADF_'))
        types = self.source[
            self.source.index('typedef esp_err_t (*adf_destroy_fn_t)'):
            self.source.index('} adf_mp_registry_t;') + len('} adf_mp_registry_t;')
        ]
        start = self.source.index('static adf_mp_registry_t *registry(void)')
        end = self.source.index('\n}', self.source.index('static esp_err_t open_device_track_close(', start))
        tracking = types + '\n' + self.source[start:end + 2] + '\n'
        cleanup = self.section('#define RESET_TRACKED(', '#undef RESET_TRACKED')
        cleanup = self.cleanup_helpers() + 'ADF_MP_DESTROY(rtsp)\n' + cleanup
        idle = self.section(
            'static mp_obj_t adf_mod_check_idle(', 'static MP_DEFINE_CONST_FUN_OBJ_0(adf_mod_check_idle_obj')
        close = self.section(
            'static mp_obj_t adf_close_device(', 'static MP_DEFINE_CONST_FUN_OBJ_1(adf_close_device_obj')
        harness = textwrap.dedent(r'''
            #include <setjmp.h>
            typedef int esp_err_t;
            enum { ESP_OK, ESP_ERR_INVALID_STATE, ESP_ERR_TIMEOUT };
            typedef struct { char dev_name[24]; } adf_lang_board_lease_t;
            typedef const char *mp_obj_t;
            #define mp_const_none NULL
            static jmp_buf error_jump;
            static int last_error, close_calls, failures_left, hardware_refs;
            static const char *mp_obj_str_get_str(mp_obj_t name) { return name; }
            static void adf_raise(int error, const char *op) {
                (void)op;
                if (error != ESP_OK) {
                    last_error = error;
                    longjmp(error_jump, 1);
                }
            }
            static esp_err_t adf_lang_board_close(const char *name) {
                assert(strcmp(name, "fs_sdcard") == 0 || strcmp(name, "audio_dac") == 0);
                close_calls++;
                if (failures_left > 0) {
                    failures_left--;
                    return ESP_ERR_TIMEOUT;
                }
                assert(hardware_refs > 0);
                hardware_refs--;
                return ESP_OK;
            }
            #define CONFIG_ADF_LANG_RTSP 1
            typedef struct { void *handle; } adf_rtsp_obj_t;
            static int destroyed;
            static adf_rtsp_obj_t rtsp;
            static esp_err_t adf_lang_rtsp_destroy(void *handle) {
                assert(handle == &rtsp && rtsp.handle == NULL);
                return ++destroyed == 1 ? ESP_ERR_TIMEOUT : ESP_OK;
            }
            static void adf_mp_sd_close_all(void) {}
            static esp_err_t adf_lang_event_deinit(void) { return ESP_OK; }
        ''') + limits + tracking + cleanup + idle + close + textwrap.dedent(r'''
            int main(void) {
                adf_mp_registry_t *live = registry();
                rtsp.handle = &rtsp;
                assert(track_ptr_add(live->rtsps, &rtsp));
                assert(track_ptr_add(live->rtsps, &rtsp));
                track_ptr_remove(live->rtsps, &rtsp);
                assert(live->rtsps[0] == NULL && live->rtsps[1] == NULL);
                assert(track_ptr_add(live->rtsps, &rtsp));
                live->active_calls = 1;
                if (setjmp(error_jump) == 0) {
                    adf_mod_check_idle();
                    assert(false);
                }
                assert(last_error == ESP_ERR_INVALID_STATE && destroyed == 0 && rtsp.handle == &rtsp);
                adf_mp_soft_reset_cleanup();
                assert(live->active_calls == 0);
                adf_mod_check_idle();
                assert(destroyed == 2 && live->rtsps[0] == NULL);
                assert(live->orphans[0].handle == NULL);
                orphan_handle_add(&rtsp, adf_lang_rtsp_destroy, false);
                orphan_handles_reap();
                assert(destroyed == 2);
                orphan_handle_mark_ready(&rtsp);
                orphan_handles_reap();
                assert(destroyed == 3 && live->orphans[0].handle == NULL);
                assert(!open_device_track_add("012345678901234567890123"));
                assert(open_device_track_close(find_open_device("other", false)) == ESP_ERR_INVALID_STATE);
                assert(open_device_track_add("fs_sdcard"));
                assert(open_device_track_add("fs_sdcard"));
                hardware_refs = 2;
                failures_left = 2;
                for (int i = 0; i < 2; i++) {
                    if (setjmp(error_jump) == 0) {
                        adf_close_device("fs_sdcard");
                        assert(false);
                    }
                    assert(last_error == ESP_ERR_TIMEOUT);
                    assert(live->devices[0].refs == 2);
                    assert(hardware_refs == 2);
                }
                adf_close_device("fs_sdcard");
                assert(live->devices[0].refs == 1 && hardware_refs == 1);
                assert(close_calls == 3);
                assert(open_device_track_add("audio_dac"));
                hardware_refs++;
                failures_left = 1;
                assert(cleanup_bindings(false) == ESP_ERR_TIMEOUT);
                assert(live->devices[0].refs == 1);
                assert(strcmp(live->devices[0].name, "fs_sdcard") == 0);
                assert(live->devices[1].refs == 0 && hardware_refs == 1);
                assert(close_calls == 5);
                adf_mp_soft_reset_cleanup();
                assert(live->devices[0].refs == 0 && hardware_refs == 0);
                assert(live->devices[0].name[0] == '\0');
                adf_mp_soft_reset_cleanup();
                assert(close_calls == 6);
                if (setjmp(error_jump) == 0) {
                    adf_close_device("fs_sdcard");
                    assert(false);
                }
                assert(last_error == ESP_ERR_INVALID_STATE);
                assert(close_calls == 6);
                return 0;
            }
        ''')
        self.run_native_harness(harness)

    def test_no_unchecked_narrow_integer_casts(self):
        unsafe_casts = re.findall(
            r'\((?:u?int(?:8|16|32)_t|adf_lang_[a-z0-9_]+_t)\)'
            r'\s*mp_obj_get_(?:int|ll)\(',
            self.source,
        )
        self.assertEqual([], unsafe_casts)
        # The actual integer, enum and wraparound boundaries run on MicroPython
        # in test_mp_boundaries.py. Keep this check independent of helper names.

    def test_playlist_item_uses_native_configured_limits(self):
        self.assertIn('char url[ADF_LANG_PLAYLIST_URL_MAX]', self.source)
        self.assertIn('char name[ADF_LANG_PLAYLIST_MEDIA_NAME_MAX]', self.source)
        self.assertNotIn('char url[160]', self.source)
        self.assertNotIn('char name[64]', self.source)

    def test_event_identity_exposes_generation(self):
        poll_body = self.section('static mp_obj_t adf_poll(', 'static mp_obj_t adf_wait_finished(')
        self.assertIn('ev.instance_gen', poll_body)
        self.assertIn('mp_obj_new_tuple(9', poll_body)

    def test_default_operations_do_not_retain_native_slots(self):
        self.assertIn('adf_lang_player_play_url(self->handle', self.source)
        self.assertIn('MP_QSTR_play_async', self.source)
        self.assertIn(
            'adf_lang_capture_record_start_op(self->handle, path, duration_ms, NULL)',
            self.source,
        )
        self.assertIn('MP_QSTR_start_async', self.source)
        facade = ADF_INIT.read_text(encoding='utf-8')
        self.assertIn('def play_async(', facade)
        self.assertIn('def record_async(', facade)

    def test_native_objects_are_type_and_liveness_checked(self):
        nodes = self.section('static adf_lang_node_handle_t adf_get_live_node(', 'static mp_obj_t adf_change_link(')
        for service in ('player', 'recorder', 'rtsp', 'rtmp', 'sip'):
            self.assertIn(f'mp_obj_is_type(obj, &adf_{service}_type)', nodes)
            self.assertIn(f'{service}->handle == NULL', nodes)
        self.assertNotIn('mp_obj_get_int', nodes)
        self.assertNotIn('MP_QSTR_Playlist)', self.source)
        self.assertIn('player_playlist(self, stream)', self.source)

    def test_timer_race_only_accepts_an_already_finishing_recording(self):
        source = (ADF_LANG / 'src/adf_lang_capture.c').read_text(encoding='utf-8')
        start = source.index('esp_err_t adf_lang_capture_stop_active(')
        stop = source[start:source.index('\n}', start) + 2]
        self.run_native_harness(textwrap.dedent(r"""
            typedef int esp_err_t, adf_lang_recorder_state_t;
            typedef void *adf_lang_capture_handle_t;
            enum { ESP_OK, ESP_ERR_INVALID_STATE, ESP_ERR_TIMEOUT };
            enum { ADF_LANG_RECORDER_STATE_IDLE, ADF_LANG_RECORDER_STATE_RECORDING, ADF_LANG_RECORDER_STATE_PAUSED,
                   ADF_LANG_RECORDER_STATE_FINALIZING, ADF_LANG_RECORDER_STATE_COMPLETED };
            static int state, next, failure, reads, stops;
            static int adf_lang_capture_get_state(void *h, int *out) {
                (void)h;
                ++reads;
                *out = state;
                return ESP_OK;
            }
            static int adf_lang_capture_record_stop(void *h) {
                (void)h;
                ++stops;
                state = next;
                return failure;
            }
            static int adf_lang_capture_stop(void *h) { (void)h; return ESP_ERR_TIMEOUT; }
        """) + stop + textwrap.dedent(r"""
            int main(void) {
                bool recording = true;
                assert(adf_lang_capture_stop_active(NULL, &recording) == ESP_ERR_TIMEOUT);
                assert(!recording && !stops);
                failure = ESP_ERR_INVALID_STATE;
                for (next = ADF_LANG_RECORDER_STATE_IDLE; next <= ADF_LANG_RECORDER_STATE_COMPLETED; ++next) {
                    reads = stops = 0;
                    state = ADF_LANG_RECORDER_STATE_PAUSED;
                    int ret = adf_lang_capture_stop_active(NULL, &recording);
                    assert(ret == (next >= ADF_LANG_RECORDER_STATE_FINALIZING ? ESP_OK : ESP_ERR_INVALID_STATE));
                    assert(recording && reads == 2 && stops == 1);
                }
                reads = 0;
                state = ADF_LANG_RECORDER_STATE_RECORDING;
                failure = ESP_ERR_TIMEOUT;
                assert(adf_lang_capture_stop_active(NULL, NULL) == ESP_ERR_TIMEOUT && reads == 1);
            }
        """))

    def test_interruptible_reads_balance_gil_and_release_failed_reads(self):
        read = self.section('static esp_err_t adf_read_frame(', 'static mp_obj_t adf_recorder_state(')
        self.run_native_harness(textwrap.dedent(r'''
            typedef int esp_err_t;
            typedef void *adf_lang_recorder_handle_t;
            typedef struct { void *handle; int in_flight; } adf_recorder_obj_t;
            enum { ESP_OK, ESP_ERR_TIMEOUT, ESP_ERR_INVALID_STATE, ESP_FAIL };
            #define ADF_LANG_WAIT_FOREVER UINT32_MAX
            #define MP_ADF_WAIT_SLICE_MS 20U
            #define MIN(x, y) ((x) < (y) ? (x) : (y))
            static struct { int active_calls; } state;
            static int calls, pending, detached, reclaimed, unlocked;
            static adf_recorder_obj_t object;
            #define registry() (&state)
            #define MP_THREAD_GIL_EXIT() do { assert(!unlocked); unlocked = 1; } while (0)
            #define MP_THREAD_GIL_ENTER() do { assert(unlocked); unlocked = 0; } while (0)
            #define mp_handle_pending(mode) do { assert(!unlocked); pending++; } while (0)
            static void orphan_handle_mark_ready(void *h) {
                assert(h == &object && !unlocked && !object.in_flight && !state.active_calls);
                detached++;
            }
            static void orphan_handles_reap(void) { assert(detached == 1); reclaimed++; }
            static int adf_lang_capture_read_pcm(void *h, void *buf, size_t size, size_t *n, uint32_t ms) {
                assert(h == &object && buf == &object && size == 1);
                assert(unlocked == (ms > 0) && object.in_flight == unlocked && state.active_calls == unlocked);
                *n = 0;
                calls++;
                if (ms) assert(ms == (calls == 3 ? 1 : 20));
                return ESP_ERR_TIMEOUT;
            }
            static int adf_lang_capture_read_video(void *h, void *buf, size_t size, size_t *n,
                                                   uint32_t *pts, uint32_t ms) {
                assert(pts && ms == 20);
                (void)adf_lang_capture_read_pcm(h, buf, size, n, ms);
                if (calls == 1) return ESP_ERR_TIMEOUT;
                object.handle = NULL;
                return ESP_FAIL;
            }
        ''') + read + textwrap.dedent(r'''
            int main(void) {
                size_t n = 1;
                uint32_t pts = 0;
                object.handle = &object;
                assert(adf_read_interruptible(&object, &object, 1, &n, NULL, 0) == ESP_ERR_TIMEOUT);
                assert(!pending && calls == 1 && !n);
                calls = 0;
                assert(adf_read_interruptible(&object, &object, 1, &n, NULL, 41) == ESP_ERR_TIMEOUT);
                assert(calls == 3 && pending == 3 && !object.in_flight && !reclaimed);
                calls = 0;
                assert(adf_read_interruptible(&object, &object, 1, &n, &pts, UINT32_MAX) == ESP_FAIL);
                assert(calls == 2 && pending == 5 && detached == 1 && reclaimed == 1);
                assert(adf_read_interruptible(&object, &object, 1, &n, NULL, 20) == ESP_ERR_INVALID_STATE);
                assert(!unlocked && !state.active_calls && !object.in_flight && calls == 2);
            }
        '''))

    def test_cleanup_force_destroys_abandoned_recorder_and_wifi_handles(self):
        cleanup = self.section('#define RESET_TRACKED(', '#undef RESET_TRACKED')
        for service in ('capture', 'wifi'):
            self.assertIn(f'destroy_{service}_abandoned', cleanup)
            self.assertIn(f'adf_lang_{service}_destroy_abandoned(handle)', self.source)
        self.assertIn('mp_obj_new_str(res.text, utf8_valid_len(res.text))', self.source)
        self.assertIn('mp_obj_new_str(info.path, utf8_valid_len(info.path))', self.source)
        for svc in ('rtsp', 'rtmp', 'sip', 'wifi', 'button', 'ota'):
            body = self.section(f'static mp_obj_t adf_{svc}_begin(',
                                f'static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_{svc}_begin_obj')
            self.assertIn('orphan_handles_reap();', body)

    def test_poll_trims_partial_utf8_event_text(self):
        helper_pos = self.source.index('static size_t utf8_valid_len(')
        helper_end = self.source.index('\n}', helper_pos) + 2
        poll_body = self.section('static mp_obj_t adf_poll(', 'static mp_obj_t adf_wait_finished(')
        helper = self.source[helper_pos:helper_end]
        self.run_native_harness(textwrap.dedent(r'''
        ''') + helper + textwrap.dedent(r'''
            int main(void) {
                assert(utf8_valid_len("abc") == 3);
                assert(utf8_valid_len("a\xE4\xB8\xAD") == 4);
                assert(utf8_valid_len("a\xE4\xB8") == 1);
                assert(utf8_valid_len("a\xF0\x9F\x98") == 1);
                assert(utf8_valid_len("\x05\n\x01\xAA") == 3);
                assert(utf8_valid_len("\x05\x8A\x05") == 1);
                assert(utf8_valid_len("ok\xC0\xAF") == 2);
                assert(utf8_valid_len("ok\xED\xA0\x80") == 2);
                return 0;
            }
        '''))
        self.assertIn('mp_obj_new_str(ev.text, utf8_valid_len(ev.text))', poll_body)

    def test_player_and_capture_exports_are_config_gated(self):
        for feature in ('PLAYER', 'CAPTURE'):
            self.assertRegex(self.source, rf'#if CONFIG_ADF_LANG_{feature}\s+ADF_MP_DESTROY\({feature.lower()}\)')

        table = self.section('adf_module_globals_table[]', 'static MP_DEFINE_CONST_DICT(adf_module_globals')
        # A missing guard must not match a symbol in a later, unrelated block.
        for name in ('Player', 'Recorder', 'Rtsp', 'Rtmp', 'Sip',
                     'Wifi', 'Buttons', 'Agent', 'Ota', 'ota_available', 'PLAYER_EVT_PLAYED', 'CAPTURE_EVT_VAD'):
            feature = {'Recorder': 'CAPTURE', 'Buttons': 'BUTTON'}.get(name, name.split('_')[0].upper())
            self.assertRegex(table, rf'#if CONFIG_ADF_LANG_{feature}\s+(?:(?!#endif)[\s\S])*?MP_QSTR_{name}\)')

    def test_soft_reset_cleanup_runs_once_before_gc(self):
        check = MICROPYTHON / 'port' / 'check_soft_reset_hook.cmake'
        with tempfile.TemporaryDirectory() as tmp:
            source = pathlib.Path(tmp) / 'main.c'
            output = pathlib.Path(tmp) / 'generated.c'
            source.write_text('#include "py/mphal.h"\n    gc_sweep_all();\n', encoding='utf-8')
            for _ in range(2):
                subprocess.run(['cmake', f'-DPORT_MAIN={source}', f'-DOUTPUT_MAIN={output}', '-P', check], check=True)
                generated = output.read_text(encoding='utf-8')
                self.assertEqual(generated.count('#include "adf_mp_port.h"'), 1)
                self.assertEqual(generated.count('adf_mp_soft_reset_cleanup();'), 1)
                self.assertLess(generated.index('adf_mp_soft_reset_cleanup();'), generated.index('gc_sweep_all();'))
                source.write_text(generated, encoding='utf-8')

    def test_board_enables_weakrefs_used_by_callback_registry(self):
        board_header = (MICROPYTHON / 'board' / 'mpconfigboard.h').read_text(
            encoding='utf-8'
        )
        self.assertRegex(board_header, r'#define\s+MICROPY_PY_WEAKREF\s+\(1\)')

    def test_fallible_service_finalizers_untrack_before_destroy_and_use_real_generations(self):
        for svc in ('player', 'rtsp', 'rtmp', 'sip', 'wifi', 'button', 'ota'):
            self.assertIn(f'{{MP_ROM_QSTR(MP_QSTR___del__), MP_ROM_PTR(&adf_{svc}_del_obj)}}', self.source)
        for svc in ('rtsp', 'rtmp', 'sip', 'wifi', 'button', 'ota'):
            self.assertIn(f'adf_lang_{svc}_get_instance_gen(', self.source)
        self.assertNotIn('return mp_obj_new_int_from_uint(0U);', self.source)
        self.assertNotIn('%lld', self.source)
        self.assertIn('orphan_handle_add(', self.source)
        self.assertIn('orphan_handles_reap(', self.source)
        self.assertIn('open_device_track_close(', self.source)

if __name__ == '__main__':
    unittest.main()
