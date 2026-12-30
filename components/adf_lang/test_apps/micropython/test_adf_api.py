#!/usr/bin/env python3
#
# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
# SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT

from contextlib import contextmanager, nullcontext
import gc
import io
import importlib.util
import pathlib
import runpy
import sys
import types
import unittest
import weakref
from unittest.mock import mock_open, patch

ADF_INIT = pathlib.Path(__file__).resolve().parents[2] / 'micropython' / 'adf' / '__init__.py'

class FakeRawBase:
    next_handle = 100
    next_generation = 1

    def __init__(self):
        self.handle = 0
        self.generation = 0
        self.begin_calls = 0
        self.start_calls = 0

    def begin(self, *args):
        self.cfg = args
        self.begin_calls += 1
        if self.handle == 0:
            self.handle = FakeRawBase.next_handle
            self.generation = FakeRawBase.next_generation
            FakeRawBase.next_handle += 1
            FakeRawBase.next_generation += 1

    def _handle_id(self):
        return self.handle

    def _node_ptr(self):
        return self.handle

    def _generation(self):
        return self.generation

    def close(self):
        self.handle = 0
        self.generation = 0

class FakePlayer(FakeRawBase):
    next_op = 0x100000001

    def __init__(self):
        super().__init__()
        self.tracks = {}
        self.play_calls = 0

    def start(self):
        self.start_calls += 1

    def play(self, _uri, _stream):
        self.play_calls += 1

    def play_async(self, _uri, _stream):
        op = FakePlayer.next_op
        FakePlayer.next_op += 1
        return op

    def bluetooth(self, name):
        self.speaker = name

    def write_video_frame(self, *args):
        return len(args[1])

    def scan_folder(self, *args):
        pass

    def add_track(self, uri, name, stream):
        self.tracks.setdefault(stream, []).append((uri, name))

    def clear_playlist(self, stream):
        self.tracks.pop(stream, None)

    def playlist_size(self, stream):
        return len(self.tracks.get(stream, ()))

    def track(self, index, stream):
        return self.tracks[stream][index]

    def close(self):
        self.tracks = {}
        super().close()

class FakeRecorder(FakeRawBase):
    def camera_format(self):
        return (320, 240, 25)

    next_op = 0x200000001

    def start(self, uri=None, _duration_ms=0):
        self.start_calls += 1

    def start_async(self, uri, _duration_ms=0):
        self.duration = _duration_ms
        self.start_calls += 1
        if uri is None:
            raise ValueError('uri is required')
        op = FakeRecorder.next_op
        FakeRecorder.next_op += 1
        return op

class FakeService(FakeRawBase):
    def __init__(self):
        super().__init__()
        self.calls = []

    def begin(self, *args):
        self.calls.append(('begin', args))
        super().begin(*args)

    def start(self):
        self.start_calls += 1
        self.calls.append(('start', ()))

    def start_audio(self, volume, video):
        self.calls.append(('start_audio', (volume, video)))

    def stop(self):
        self.calls.append(('stop', ()))

    def abort(self):
        self.calls.append(('abort', ()))

    def set_url(self, *args):
        self.calls.append(('set_url', args))

    def set_uri(self, uri):
        self.calls.append(('set_uri', (uri,)))

    def call(self, user):
        self.calls.append(('call', (user,)))

    def answer(self):
        self.calls.append(('answer', ()))

    def hangup(self):
        self.calls.append(('hangup', ()))

    def send_dtmf(self, digit):
        self.calls.append(('send_dtmf', (digit,)))

    def send_message(self, text):
        self.calls.append(('send_message', (text,)))

    def connect(self, ssid, password, wait_s):
        self.calls.append(('connect', (ssid, password, wait_s)))

    def update(self, url, cert_pem):
        self.calls.append(('update', (url, cert_pem)))

def make_fake_adf():
    fake = types.ModuleType('_adf')
    fake.set_verbose = lambda enabled: None
    constant_names = (
        'PLAYER_EVT_PLAYED PLAYER_EVT_PAUSED PLAYER_EVT_SEEK_DONE '
        'PLAYER_EVT_STOPPED PLAYER_EVT_FINISHED PLAYER_EVT_BUFFERING '
        'PLAYER_EVT_BUFFERED PLAYER_EVT_TRACK_CHANGED PLAYER_EVT_ERROR '
        'PLAYER_STATE_IDLE PLAYER_STATE_PREPARING PLAYER_STATE_PLAYING '
        'PLAYER_STATE_PAUSED PLAYER_STATE_STOPPED PLAYER_STATE_FINISHED '
        'PLAYER_STATE_ERROR INPUT_NONE INPUT_LOCAL_FILE INPUT_HTTP_VOD '
        'INPUT_LIVE_STREAM INPUT_FEED INPUT_LINK CODEC_PCM CODEC_MP3 '
        'CODEC_AAC CODEC_OPUS CODEC_FLAC CODEC_G711A CODEC_G711U '
        'PRIO_BACKGROUND PRIO_NOTIFY PRIO_URGENT REPEAT_NONE REPEAT_ONE '
        'REPEAT_ALL REPEAT_SHUFFLE CAPTURE_EVT_VAD CAPTURE_EVT_WAKEUP '
        'CAPTURE_EVT_DOA CAPTURE_EVT_STARTED CAPTURE_EVT_FINALIZING '
        'CAPTURE_EVT_COMPLETED CAPTURE_EVT_ERROR RECORDER_STATE_IDLE '
        'RECORDER_STATE_RECORDING RECORDER_STATE_FINALIZING '
        'RECORDER_STATE_COMPLETED RECORDER_STATE_ERROR RECORDER_STATE_PAUSED '
        'FMT_AAC FMT_OPUS FMT_PCM FMT_G711A FMT_G711U AI_AEC AI_NS AI_VAD '
        'AI_WAKENET AI_DOA BUTTON_EVT_SINGLE_CLICK SIP_STREAM_UPLINK SIP_STREAM_DOWNLINK '
        'AGENT_IDLE AGENT_CONNECTING AGENT_READY AGENT_DISCONNECTED AGENT_ERROR AGENT_CONNECTED '
        'AGENT_EVT_FINISHED AGENT_EVT_SPEAKING AGENT_EVT_TEXT AGENT_EVT_VOLUME VIDEO_NONE '
        'RTSP_ROLE_SRC RTSP_EVT_TEARDOWN RTMP_ROLE_SINK RTMP_ROLE_SRC RTMP_EVT_PEER_CLOSED '
        'SIP_EVT_ANSWERED SIP_EVT_AUDIO_BEGIN SIP_EVT_ERROR SIP_EVT_HANGUP SIP_EVT_INCOMING '
        'SIP_EVT_REGISTERED SIP_EVT_UNREGISTERED SIP_EVT_VIDEO_BEGIN'
    ).split()
    for value, name in enumerate(constant_names):
        setattr(fake, name, value)
    fake.OP_STATE_COMPLETED, fake.OP_STATE_CANCELLED, fake.OP_STATE_FAILED = 3, 4, 5
    fake.Player = FakePlayer
    fake.Recorder = FakeRecorder
    for cls_name in ('Rtsp', 'Rtmp', 'Sip', 'Wifi',
                     'Buttons', 'Agent', 'Ota'):
        setattr(fake, cls_name, FakeService)
    fake.ota_confirm = lambda: None
    fake.ota_rollback = lambda: None
    fake.ota_is_pending = lambda: False
    fake.events = []
    fake.released = []
    fake.links = []
    fake.deinit_calls = 0

    fake.init = lambda: None

    def deinit():
        fake.deinit_calls += 1

    def poll(wait_ms=0):
        fake.last_poll_wait_ms = wait_ms
        return fake.events.pop(0) if fake.events else None

    def wait_finished(op, _timeout_ms=None):
        return (op, fake.OP_STATE_COMPLETED, 0, 0, 0, '')

    def link(src, src_stream, sink, sink_stream):
        fake.links.append(('link', src, src_stream, sink, sink_stream))

    def unlink(src, src_stream, sink, sink_stream):
        fake.links.append(('unlink', src, src_stream, sink, sink_stream))

    fake._check_idle = lambda: None
    fake.deinit = deinit
    fake.poll = poll
    fake.wait_finished = wait_finished
    fake.release_op = fake.released.append
    fake.link = link
    fake.unlink = unlink
    fake.board_info = lambda: ('demo', '0.1', 'test', 'IDF')
    fake.has_device = {'audio_dac', 'audio_adc', 'camera', 'display_lcd', 'fs_sdcard'}.__contains__
    fake.ota_available = lambda: False
    fake.camera_preview = lambda frames: None
    fake.set_master_volume = lambda _volume: None
    fake.master_volume = lambda: 80
    fake.open_device = lambda _name: None
    fake.close_device = lambda _name: None
    fake.mark_borrowed = lambda _name, _borrowed: None
    fake.sdcard_path = lambda: '/sdcard'
    return fake

def load_adf(fake):
    spec = importlib.util.spec_from_file_location('adf_under_test', ADF_INIT)
    module = importlib.util.module_from_spec(spec)
    with patch.dict(sys.modules, _adf=fake, adf_under_test=module):
        spec.loader.exec_module(module)
    return module

class AdfApiTests(unittest.TestCase):
    def setUp(self):
        FakeRawBase.next_handle = 100
        FakeRawBase.next_generation = 1
        self.fake = make_fake_adf()
        self.adf = load_adf(self.fake)

    def use_device(self, name):
        """Inspect the same native object across retries in a starter."""
        device = getattr(self.fake, name)()
        setattr(self.fake, name, lambda: device)
        return device

    def tearDown(self):
        self.adf.deinit()

    def test_poll_prints_callback_exception_and_continues(self):
        called = []
        printed = []
        first = self.adf.Player()
        second = self.adf.Player()
        first.begin()
        second.begin()

        def bad_callback(_event):
            called.append('bad')
            raise ValueError('callback failed')

        first.on_event(bad_callback)
        second.on_event(lambda _event: called.append('good'))
        for raw in (first._raw, second._raw):
            self.fake.events.append((1, 4, 0, 0, 0, '', 0, raw._handle_id(), raw._generation()))
        with patch.object(sys, 'print_exception', printed.append, create=True):
            self.adf.poll(2)

        self.assertEqual(['bad', 'good'], called)
        self.assertEqual(1, len(printed))
        self.assertIsInstance(printed[0], ValueError)
        self.assertEqual(0, self.fake.last_poll_wait_ms)

    def test_callback_key_includes_generation_and_is_cleared(self):
        stale_calls = []
        current_calls = []
        player = self.adf.Player()
        player.begin()
        old_handle = player._raw._handle_id()
        old_generation = player._raw._generation()
        player.on_event(lambda _event: stale_calls.append(True))
        player.close()

        replacement = self.adf.Player()
        replacement.begin()
        replacement._raw.handle = old_handle
        replacement.on_event(lambda _event: current_calls.append(True))
        self.fake.events.extend(
            [
                (1, 4, 0, 0, 0, '', 0, old_handle, old_generation),
                (1, 4, 0, 0, 0, '', 0, old_handle, replacement._raw._generation()),
            ]
        )
        self.adf.poll(2)
        self.assertEqual([], stale_calls)
        self.assertEqual([True], current_calls)

        replacement.close()
        self.assertEqual({}, self.adf._callbacks)

    def test_callback_registry_clears_on_finalizer_and_deinit(self):
        player = self.adf.Player()
        player.begin()
        player.on_event(lambda _event: None)
        self.assertTrue(self.adf._callbacks)
        player_ref = weakref.ref(player)
        del player
        gc.collect()
        self.assertIsNone(player_ref())
        self.assertEqual({}, self.adf._callbacks)

        recorder = self.adf.Recorder()
        recorder.begin()
        recorder.on_event(lambda _event: None)
        with patch.object(self.fake, 'deinit', side_effect=OSError('busy')):
            with self.assertRaisesRegex(OSError, 'busy'):
                self.adf.deinit()
            self.assertTrue(self.adf._callbacks)
        self.adf.deinit()
        self.assertEqual({}, self.adf._callbacks)

    def test_media_helpers_use_scoped_handles_and_named_results(self):
        import asyncio

        player = FakePlayer()
        recorder = FakeRecorder()
        self.fake.Player = lambda: player
        self.fake.Recorder = lambda: recorder
        result = self.adf.play('https://example.org/CLIP.Mp4?file=audio', volume=35)
        self.assertEqual((1, 35, False, True, True, 0), player.cfg)
        self.assertEqual(result.id, result[0])
        self.assertEqual(result.state, self.adf.OP_STATE_COMPLETED)
        self.assertEqual(0, player.handle)
        self.adf.play('file:///sdcard/audio.wav#video.mp4')
        self.assertEqual((1, 80, True, False, True, 0), player.cfg)
        self.adf.play('/sdcard/clip.mp4', video=False)
        self.assertFalse(player.cfg[3])
        recorded = self.adf.record('/sdcard/test.wav', seconds=0.5)
        self.assertEqual(500, recorder.duration)
        self.assertEqual(0, recorder.handle)
        self.assertEqual(recorded.bytes, recorded[3])
        self.assertEqual(recorded.err, 0)
        self.assertEqual(4, len(set(self.fake.released)))
        self.assertEqual(0, self.fake.deinit_calls)
        self.assertEqual(70, self.adf.wait_finished(70).id)
        self.assertEqual(71, asyncio.run(self.adf.wait_finished_async(71)).id)

    def test_invalid_media_arguments_do_not_open_hardware(self):
        for uri in ('', None, 'bad\x00name'):
            with self.assertRaises(ValueError):
                self.adf.play(uri)
        for seconds in (0, -1, True, 0.0001, 4294968):
            with self.assertRaises(ValueError):
                self.adf.record('/sdcard/test.wav', seconds=seconds)
        with self.assertRaises(ValueError):
            self.adf.record('/sdcard/test.mp3')
        with self.assertRaises(ValueError):
            self.adf.play('demo.mp3', timeout_ms=-1)
        with self.assertRaisesRegex(ValueError, 'link_output=True'):
            self.adf.Voice().readinto(bytearray(10))
        self.assertEqual(100, FakeRawBase.next_handle)

    def test_media_errors_release_once_and_redact_network_paths(self):
        self.fake.wait_finished = lambda *_: None
        with self.assertRaisesRegex(OSError, 'timed out after 10 ms.*263'):
            self.adf.record('/sdcard/test.wav', timeout_ms=10)
        self.fake.wait_finished = lambda op, _: (op, self.adf.OP_STATE_FAILED, 123, 0, 0, '')
        with self.assertRaisesRegex(OSError, 'err=123') as ctx:
            self.adf.play('https://example.org/data?secret')
        self.assertNotIn('secret', str(ctx.exception))
        self.assertEqual(2, len(self.fake.released))
        self.assertEqual(2, len(set(self.fake.released)))

    def test_sdcard_cleanup_retry_and_mount_failure(self):
        from unittest.mock import patch

        log = []
        vfs = types.SimpleNamespace(mount=lambda fs, path: fs.mount(False, False),
                                    umount=lambda fs: fs.umount())
        self.fake._sd_close_files = lambda: log.append('close files')
        self.fake._sd_list = lambda path: [('demo.wav', 0, 0)]
        ops = []
        self.fake._sd_rename = lambda old, new: ops.append((old, new))
        self.fake._sd_remove = lambda path: ops.append((path,))
        self.fake.open_device = lambda name: log.append('open ' + name)

        def close(name):
            log.append('close ' + name)
            if log.count('close fs_sdcard') == 1:
                raise OSError('injected close failure')

        self.fake.close_device = close
        with patch.dict(sys.modules, vfs=vfs):
            sd = self.adf.SDCard()
            with self.assertRaisesRegex(OSError, 'injected'):
                with sd as path:
                    self.assertEqual('/sdcard', path)
                    self.assertEqual('demo.wav', next(sd.ilistdir('/'))[0])
                    sd.rename('/demo.wav', '/copy.wav')
                    sd.remove('/copy.wav')
                    self.assertEqual([('/demo.wav', '/copy.wav'), ('/copy.wav',)], ops)
                    with self.assertRaisesRegex(OSError, 'already mounted'):
                        with self.adf.SDCard():
                            pass
            with self.assertRaisesRegex(OSError, 'not mounted'):
                sd.open('/test', 'rb')
            with self.assertRaisesRegex(OSError, 'not mounted'):
                sd.remove('/test')
            with self.assertRaisesRegex(OSError, 'not mounted'):
                sd.rename('/test', '/new')
            self.adf.deinit()
            self.assertEqual(['open fs_sdcard', 'close files', 'close fs_sdcard', 'close fs_sdcard'], log)

            def fail_mount(fs, path):
                raise OSError('busy')

            vfs.mount = fail_mount
            with self.assertRaisesRegex(OSError, 'busy'):
                with self.adf.SDCard():
                    pass
            self.assertIsNone(self.adf._sd_mount)
            self.assertEqual(['open fs_sdcard', 'close fs_sdcard'], log[-2:])

    def test_default_play_does_not_retain_operation_slots(self):
        player = self.adf.Player()
        for index in range(32):
            result = player.play('file:///{}.wav'.format(index))
            self.assertIsNone(result)

        self.assertEqual(32, player._raw.play_calls)
        self.assertEqual([], self.fake.released)

    def test_explicit_operation_releases_after_wait_or_context(self):
        player = self.adf.Player()
        op = player.play_async('file:///one.wav')
        self.assertIsInstance(op, self.adf.Operation)
        op_id = int(op)
        result = self.adf.wait_finished(op, 10)
        self.assertEqual(op_id, result[0])
        self.assertEqual([op_id], self.fake.released)
        op.release()
        self.assertEqual([op_id], self.fake.released)

        with player.play_async('file:///two.wav') as scoped:
            scoped_id = int(scoped)
        self.assertIn(scoped_id, self.fake.released)

        recorder = self.adf.Recorder()
        record_op = recorder.record_async('/tmp/record.wav', 10)
        self.assertIsInstance(record_op, self.adf.Operation)
        record_id = int(record_op)
        record_op.release()
        self.assertIn(record_id, self.fake.released)

    def test_player_owns_each_stream_list_before_and_after_begin(self):
        self.assertFalse(hasattr(self.adf, 'Playlist'))
        player = self.adf.Player(streams=2)
        player.add_track('first', 'a')
        player.add_track('second', 'b', stream=1)
        self.assertEqual(0, player._raw.begin_calls)
        player.begin()
        self.assertEqual(('first', 'a'), player.track(0))
        player.clear_playlist()
        self.assertEqual(0, player.playlist_size())
        self.assertEqual(('second', 'b'), player.track(0, 1))
        player.close()
        self.assertEqual(0, player.playlist_size(1))

    def test_link_only_accepts_live_binding_wrappers(self):
        player = self.adf.Player()
        recorder = self.adf.Recorder()
        player.begin()
        recorder.begin()
        self.adf.link(recorder, player, 1, 2)
        call = self.fake.links[-1]
        self.assertIs(call[1], recorder._raw)
        self.assertIs(call[3], player._raw)

        with self.assertRaises(TypeError):
            self.adf.link(1234, player)
        recorder.close()
        with self.assertRaises(ValueError):
            self.adf.link(recorder, player)

    def test_editor_stub_tracks_public_signatures_and_defaults(self):
        import ast
        import inspect

        stub = ADF_INIT.parent.parent / 'adf.pyi'
        tree = ast.parse(stub.read_text())
        classes = {node.name: node for node in tree.body if isinstance(node, ast.ClassDef)}
        functions = (ast.FunctionDef, ast.AsyncFunctionDef)
        public = {name for name, obj in vars(self.adf).items() if not name.startswith('_')
                  and getattr(obj, '__module__', None) == self.adf.__name__ and callable(obj)}
        declared = set(classes) | {node.name for node in tree.body if isinstance(node, functions)}
        declared.update(target.id for node in tree.body if isinstance(node, ast.Assign)
                        for target in node.targets if isinstance(target, ast.Name))
        self.assertFalse(public - declared, public - declared)

        def methods(node):
            names = {m.name for m in node.body if isinstance(m, functions)}
            for base in node.bases:
                if isinstance(base, ast.Name) and base.id in classes:
                    names.update(methods(classes[base.id]))
            return names

        for node in tree.body:
            if isinstance(node, ast.ClassDef):
                if node.name.startswith('_') or any(getattr(b, 'id', '') == 'NamedTuple' for b in node.bases):
                    continue
                members = node.body
                owner = getattr(self.adf, node.name)
                public = {name for name in dir(owner) if not name.startswith('_') and callable(getattr(owner, name))}
                missing = public - methods(node)
                self.assertFalse(missing, (node.name, missing))
                if hasattr(owner, 'begin') and len(inspect.signature(owner.begin).parameters) > 1:
                    self.assertIn('begin', [m.name for m in members if isinstance(m, ast.FunctionDef)], node.name)
            else:
                members, owner = (node,), self.adf
            for member in members:
                if not isinstance(member, functions) or member.name == '__getattr__':
                    continue
                method = getattr(owner, member.name)
                if isinstance(method, property):
                    method = method.fget
                self.assertEqual(isinstance(member, ast.AsyncFunctionDef), inspect.iscoroutinefunction(method))
                params = inspect.signature(method).parameters
                args = member.args
                self.assertEqual(list(params), [a.arg for a in args.args + args.kwonlyargs])
                for arg, val in zip(args.args[::-1], args.defaults[::-1]):
                    if isinstance(val, ast.Constant) and val.value is not Ellipsis:
                        self.assertEqual(params[arg.arg].default, val.value)
                for arg, val in zip(args.kwonlyargs, args.kw_defaults):
                    self.assertEqual(params[arg.arg].kind, inspect.Parameter.KEYWORD_ONLY)
                    if isinstance(val, ast.Constant):
                        self.assertEqual(params[arg.arg].default, val.value)

    def test_offline_help_and_agent_require_explicit_upload(self):
        with patch('builtins.print') as output:
            self.adf.quick_help('topics')
            self.assertIn('play', output.call_args.args[0])
        native = FakeService()
        native.state = lambda: 0
        self.fake.Agent = lambda: native
        self.run_starter('AgentChat')
        self.assertEqual((0, 0), (native.start_calls, native.handle))
        with self.assertRaises(ValueError):
            self.run_starter('AgentChat', UPLOAD='voice')
        with self.assertRaises(ValueError):
            self.adf.Agent('', 'workspace', 'app')
        with self.adf.Agent('test', 'workspace', 'app') as agent:
            with self.assertRaises(ValueError):
                agent.snap('test')
        self.assertEqual(0, native.start_calls)

    def test_event_stats_and_output_volume(self):
        self.fake.event_stats = lambda: (2, 8, 100, 3, 4, 123, 5, 6)
        resets = []
        self.fake.reset_event_stats = lambda: resets.append(True)
        self.assertEqual(self.adf.event_stats(), dict(queued=2, high_watermark=8, delivered_count=100,
                         dropped_count=3, coalesced_count=4, max_latency_us=123, active_handles=5, retained_ops=6))
        self.adf.reset_event_stats()
        self.assertEqual(resets, [True])
        with self.adf.Player() as player:
            player._raw.output_volume = lambda: 31
            self.assertEqual(player.output_volume(), 31)

    def test_agent_audio_config_and_stream_info(self):
        native = self.use_device('Agent')
        native.stream_info = lambda up: (123, 16000 if up else 24000, 32000, 1, 16)
        for agent in (self.adf.Agent('k', 'w', 'a', downlink_cache_size=8192),
                      self.adf.Agent.xiaozhi(downlink_cache_size=8192),
                      self.adf.Agent.coze('k', 'b', downlink_cache_size=8192)):
            with agent:
                self.assertEqual(native.calls[-1][1][10:], (8192,))
                self.assertEqual(agent.stream_info(), dict(codec=123, sample_rate=16000, bitrate=32000,
                                                           channels=1, bits_per_sample=16))
                self.assertEqual(agent.stream_info(False)['sample_rate'], 24000)
        for size in (-1, 1 << 32, True, 2.5, None):
            with self.assertRaises(ValueError):
                self.adf.Agent.xiaozhi(downlink_cache_size=size)

        with self.adf.Agent.xiaozhi(lite=True, volume=72, mic_gain_db=30):
            self.assertEqual(native.calls[-1][1][10:], (0, 72, 30))
        with self.adf.Agent.coze('k', 'b', downlink_cache_size=8192, volume=0, mic_gain_db=0):
            self.assertEqual(native.calls[-1][1][10:], (8192, 0, 0))
        for options in (dict(volume=-1), dict(volume=101), dict(volume=True),
                        dict(mic_gain_db=-2), dict(mic_gain_db=61), dict(mic_gain_db=0.5)):
            with self.assertRaises(ValueError):
                self.adf.Agent.xiaozhi(**options)

    def test_agent_backends_commands_and_events(self):
        native, calls = FakeService(), []
        self.fake.Agent = lambda: native
        self.fake._AGENT_TEXT, self.fake._AGENT_VOICE = 1, 2
        native.command = lambda op, data: calls.append((op, data))
        with self.adf.Agent.xiaozhi(lite=True, volume_tool=True) as agent:
            self.assertEqual(native.calls[-1][1][4:], (1, True, False, False, False, True))
            agent.begin_voice('hello')
        native = FakeService()
        native.command = lambda op, data: calls.append((op, data))
        with self.adf.Agent.coze('token', 'bot', subtitles=True) as agent:
            self.assertEqual(native.calls[-1][1][:5], ('token', '', 'bot', False, 2))
            self.assertTrue(native.calls[-1][1][8])
            agent.send_text('question')
            agent.on_event(lambda ev: calls.append(ev[5]))
            self.fake.events.append((0, 1, 0, 0, 0, 'reply', 0, native.handle, native.generation))
            self.adf.poll()
            for bad in ('', 'bad\x00input', None):
                with self.assertRaises(ValueError):
                    agent.send_text(bad)
        self.assertEqual(calls, [(2, 'hello'), (1, 'question'), 'reply'])
        self.assertFalse(self.adf._callbacks)
        self.assertEqual(native.start_calls, 0)
        for options in (dict(vision=True), dict(lite=True, vad=True), dict(lite=True, wakeword=True)):
            with self.assertRaises(ValueError):
                self.adf.Agent(backend='xiaozhi', **options)

    def test_wifi_provisioning_and_profile_selection(self):
        native, calls = FakeService(), []
        self.fake.Wifi = lambda: native
        native.provision = calls.append
        native.is_provisioning = lambda: calls[-1]
        native.request_reevaluation = lambda: calls.append('reeval')
        native.enable_profile = lambda ssid, enabled: calls.append((ssid, enabled))
        native.forget = calls.append
        native.profiles = lambda: [('demo', True, 1)]
        with self.adf.Wifi(provision_password='test-only') as wifi:
            self.assertEqual(native.calls, [('begin', (4, True, 'test-only'))])
            wifi.provision()
            self.assertTrue(wifi.is_provisioning())
            wifi.provision(False)
            self.assertFalse(wifi.is_provisioning())
            wifi.request_reevaluation()
            name, enabled, priority = wifi.profiles()[0]
            wifi.enable_profile(name, not enabled)
            wifi.forget(name)
        self.assertEqual(calls, [True, False, 'reeval', ('demo', False), 'demo'])
        self.assertFalse(native.handle)

    def test_agent_session_interrupt_image_and_close_retry(self):
        native = FakeService()
        actions = []
        native.cancel = lambda: actions.append('cancel')
        native.snap = actions.append
        self.fake.Agent = lambda: native
        session = self.adf.Agent('test', 'workspace', 'app', vision=True)
        session.start()
        self.assertEqual(1, native.start_calls)
        session.cancel()
        session.snap('color?')
        self.assertEqual(['cancel', 'color?'], actions)
        with patch.object(native, 'close', side_effect=OSError('busy')):
            with self.assertRaises(OSError):
                session.close()
        self.assertTrue(native.handle)
        session.close()
        self.assertFalse(native.handle)

    def test_stalled_radio_retries_once_and_closes(self):
        wifi = self.use_device('Wifi')
        player = self.use_device('Player')
        player.state = lambda stream: self.adf.PLAYER_STATE_PLAYING
        player.position_ms = lambda stream: 0
        with self.assertRaisesRegex(OSError, 'stalled'):
            self.run_starter('InternetRadio', SSID='test', URL='http://example.invalid/stream')
        self.assertEqual(2, player.play_calls)
        self.assertEqual((0, 0), (player.handle, wifi.handle))

    def test_agent_waits_for_network_and_time_sync(self):
        wifi = self.use_device('Wifi')
        with self.agent_input(''), patch.object(self.fake, 'Agent') as agent:
            for owner, method in ((wifi, 'connect'), (sys.modules['ntptime'], 'settime')):
                with patch.object(owner, method, side_effect=OSError('offline')):
                    with self.assertRaisesRegex(OSError, 'offline'):
                        self.run_starter('AgentChat', UPLOAD='xiaozhi', SSID='test')
                agent.assert_not_called()
                self.assertEqual(0, wifi.handle)

    def test_live_av_waits_for_player_before_creating_source(self):
        wifi = self.use_device('Wifi')
        player = self.use_device('Player')
        with patch.object(player, 'begin', side_effect=OSError('LCD')):
            for name in ('Rtsp', 'Rtmp'):
                with patch.object(self.fake, name) as source:
                    with self.assertRaisesRegex(OSError, 'LCD'):
                        self.run_starter('LiveAV', SSID='test', URL=name.lower() + '://example.invalid/live')
                    source.assert_not_called()
                    self.assertEqual(0, wifi.handle)

    def test_live_av_reports_stalls_and_closes_video_only(self):
        source = self.use_device('Rtsp')
        player = self.use_device('Player')
        args = dict(SSID='test', URL='rtsp://example.invalid/live')
        player.state = lambda stream: self.adf.PLAYER_STATE_IDLE
        with self.assertRaisesRegex(OSError, 'Try RTMP'):
            self.run_starter('LiveAV', **args)
        self.assertEqual((0, 0), (source.handle, player.handle))
        self.fake.links.clear()
        player.state = lambda stream: self.adf.PLAYER_STATE_PREPARING
        player.info = lambda stream: (self.adf.PLAYER_STATE_PREPARING,) + (0,) * 13
        with self.assertRaisesRegex(OSError, 'stalled'):
            self.run_starter('LiveAV', **args)
        self.assertEqual(['link', 'unlink'], [e[0] for e in self.fake.links])
        self.assertEqual((0, 0), (source.handle, player.handle))
        player.state = lambda stream: self.adf.PLAYER_STATE_PLAYING
        player.info = lambda stream: (self.adf.PLAYER_STATE_PLAYING,) + (0,) * 12 + (1,)
        self.run_starter('LiveAV', VIDEO_ONLY=True, **args)
        self.assertEqual(('begin', (self.adf.RTSP_ROLE_SRC, False, 0, True)), source.calls[-4])
        self.assertEqual((0, 0), (source.handle, player.handle))

        # A repeated final sample is normal. A five-second stall is not.
        def play_positions(positions):
            samples = iter(positions)
            player.info = lambda stream: (self.adf.PLAYER_STATE_PLAYING, 0, 0, 0, next(samples)) + (0,) * 7 + (1, 1)
            self.run_starter('LiveAV', **args)

        play_positions([i * 1000 for i in range(14)] + [13000])
        for bad in ([1000, 2000] + [2000] * 10 + [13000, 14000, 15000],
                    [0] * 14 + [1], list(range(15)), [1000, 2000, 0] + [i * 1000 for i in range(3, 15)],
                    [i * 1000 for i in range(10)] + [9000] * 5):
            with self.subTest(positions=bad), self.assertRaisesRegex(OSError, 'stalled'):
                play_positions(bad)
        self.assertEqual((0, 0), (source.handle, player.handle))

    def test_live_av_tcp_fallback_is_explicit_and_bounded(self):
        source = self.use_device('Rtsp')
        player = self.use_device('Player')
        args = dict(SSID='test', URL='rtsp://example.invalid/live', TCP=True)
        player.state = lambda stream: self.adf.PLAYER_STATE_PREPARING
        player.info = lambda stream: (self.adf.PLAYER_STATE_PREPARING,) + (0,) * 13
        for retry, expected in ((False, [True]), (True, [True, False])):
            source.calls.clear()
            self.fake.links.clear()
            with self.assertRaisesRegex(OSError, 'stalled'):
                self.run_starter('LiveAV', RETRY_UDP=retry, **args)
            self.assertEqual(expected, [cfg[1] for name, cfg in source.calls if name == 'begin'])
            self.assertEqual(['link', 'unlink'] * len(expected), [e[0] for e in self.fake.links])
            self.assertEqual((0, 0), (source.handle, player.handle))

    def test_sip_requires_peer_or_opt_in_and_stops_managed_audio_after_failure(self):
        sip = self.use_device('Sip')
        args = dict(SSID='test', URI='udp://demo@example.invalid:5060', P2P=True)
        with self.assertRaises(ValueError):
            self.run_starter('SipCall', **args)
        self.assertEqual([], sip.calls)
        with self.assertRaisesRegex(OSError, 'No audio'):
            self.run_starter('SipCall', PEER='1002', **args)
        self.assertIn(('call', ('1002',)), sip.calls)
        self.assertIn(('hangup', ()), sip.calls)
        self.assertIn(('start_audio', (80, False)), sip.calls)
        self.assertEqual(('stop', ()), sip.calls[-1])
        self.assertEqual(0, sip.handle)

    def test_missing_media_and_decoding_errors_are_actionable(self):
        with self.assertRaisesRegex(ValueError, 'absolute path'):
            self.adf.play('tone.wav')
        for code, stage, hint in ((261, 1, 'filename'), (-1, 2, 'audio codec'), (-1, 5, 'LCD')):
            self.fake.wait_finished = lambda op, _, code=code, stage=stage: (
                op, self.adf.OP_STATE_FAILED, code, stage, 0, '')
            with self.assertRaisesRegex(OSError, hint):
                self.adf.play('/sdcard/test.wav')
        self.assertEqual(3, len(self.fake.released))

    def test_stop_replay_and_operation_slots_after_timeout_and_cancel(self):
        player = FakePlayer()
        player.stop = lambda stream: None
        self.fake.Player = lambda: player
        path = '/sdcard/tone.wav'
        with self.adf.Player() as current:
            with patch.object(self.fake, 'wait_finished', return_value=None):
                with self.assertRaises(OSError):
                    with current.play_async(path) as op:
                        op.wait(1)
            self.assertTrue(player.handle)
            current.stop()
            with patch.object(self.fake, 'wait_finished',
                              return_value=(1, self.adf.OP_STATE_CANCELLED, 259, 0, 0, '')):
                with self.assertRaisesRegex(OSError, 'cancelled'):
                    self.adf._wait_media(current.play_async(path), path, 10)
            with current.play_async(path) as op:
                self.assertEqual(self.adf.OP_STATE_COMPLETED, op.wait(1000).state)
        self.assertEqual(3, len(set(self.fake.released)))
        self.assertEqual(0, player.handle)

    def test_controls_stop_and_replay_on_click(self):
        keys = self.use_device('Buttons')
        player = self.use_device('Player')
        player.state = lambda stream: self.adf.PLAYER_STATE_PLAYING if not stopped else self.adf.PLAYER_STATE_STOPPED
        stopped = []
        player.stop = stopped.append
        advance = self.advance

        def click(ms):
            advance(ms)
            if self.now in (100, 200):
                self.fake.events.append((0, self.adf.BUTTON_EVT_SINGLE_CLICK, 0, 0, 0, '', 0,
                                         keys.handle, keys.generation))

        self.advance = click
        self.run_starter('PlaybackControls')
        self.assertEqual([0], stopped)
        self.assertEqual(2, player.play_calls)
        self.assertEqual((0, 0), (keys.handle, player.handle))
        self.assertEqual({}, self.adf._callbacks)

    def test_controls_fall_back_to_timer_without_buttons(self):
        del self.fake.Buttons
        self.adf = load_adf(self.fake)
        player = FakePlayer()
        player.state = lambda stream: self.adf.PLAYER_STATE_STOPPED
        self.fake.Player = lambda: player
        self.run_starter('PlaybackControls')
        self.assertEqual(10, player.play_calls)
        self.assertEqual(0, player.handle)

    @contextmanager
    def agent_input(self, keys):
        commands = types.SimpleNamespace(register=lambda *args: None, poll=lambda ms: True)
        modules = dict(select=types.SimpleNamespace(poll=lambda: commands, POLLIN=1),
                       ntptime=types.SimpleNamespace(settime=lambda: None))
        with patch.dict(sys.modules, modules), patch.object(sys, 'stdin', io.StringIO(keys)):
            yield

    def test_xiaozhi_waits_for_activation_before_voice(self):
        native, calls = FakeService(), []
        self.fake.Agent = lambda: native
        self.fake._AGENT_VOICE = 2
        native.state = lambda: self.adf.AGENT_CONNECTED
        native.is_listening = lambda: bool(calls)
        native.command = lambda code, phrase: calls.append((code, phrase))
        options = dict(UPLOAD='xiaozhi', SSID='test')
        with self.agent_input('vq'):
            native.activate = lambda: ''
            with self.assertRaisesRegex(OSError, 'activation timed out'):
                self.run_starter('AgentChat', **options)
            self.assertEqual((native.start_calls, native.handle), (0, 0))
            responses = iter(['pending', None])
            native.activate = lambda: next(responses)
            with patch('builtins.print') as output:
                self.run_starter('AgentChat', print=output, **options)
                output.assert_any_call('Listening. Speak now')
        self.assertEqual((native.start_calls, native.handle), (1, 0))
        self.assertEqual(calls, [(2, '你好小智')])

        native.activate = lambda: None
        for mode, lite, tool in (('xiaozhi', True, False), ('xiaozhi-mcp', True, True),
                                 ('xiaozhi-full', False, False), ('xiaozhi-full-mcp', False, True)):
            native.calls.clear()
            with self.subTest(mode=mode), self.agent_input('q'):
                self.run_starter('AgentChat', UPLOAD=mode, SSID='test')
                self.assertEqual(native.calls[0][1][4:], (1, lite, False, False, False, tool))
        self.run_starter('AgentChat', UPLOAD='xiaozhi-typo')
        self.assertEqual(native.start_calls, 5)

    def test_agent_example_interrupt_snapshot_quit_and_disconnect(self):
        agent = FakeService()
        agent.state = lambda: self.adf.AGENT_READY
        actions = []
        agent.cancel = lambda: actions.append('cancel')
        agent.snap = lambda question: actions.append('snap')
        self.fake.Agent = lambda: agent
        options = dict(UPLOAD='vision', SSID='test', API_KEY='test', WORKSPACE_ID='test', APP_ID='test')
        with self.agent_input('csq'):
            self.run_starter('AgentChat', **options)
            self.assertEqual(['cancel', 'snap'], actions)
            self.assertEqual(0, agent.handle)
            agent.state = lambda: self.adf.AGENT_DISCONNECTED
            with self.assertRaisesRegex(OSError, 'disconnected'):
                self.run_starter('AgentChat', **options)
        self.assertEqual(0, agent.handle)
        self.assertEqual(2, agent.start_calls)

    def run_starter(self, name, **params):
        path, = (ADF_INIT.parents[4] / 'adf_examples/lang').glob(f'*/{name}/{name}.py')
        clock = types.SimpleNamespace(ticks_ms=lambda: self.now, ticks_diff=lambda a, b: a - b,
                                      sleep_ms=self.advance)
        self.now = 0
        with patch.dict(sys.modules, adf=self.adf, time=clock):
            runpy.run_path(str(path), init_globals={'print': lambda *args: None, **params}, run_name='__main__')

    def advance(self, ms):
        self.now += ms

    def test_play_mp4_once_or_repeat_until_error(self):
        with patch.object(self.adf, 'play') as play:
            self.run_starter('PlayMP4')
            play.assert_called_once_with('/sdcard/clip.mp4', timeout_ms=15000)
            play.reset_mock()
            play.side_effect = [None, OSError('card removed')]
            with self.assertRaisesRegex(OSError, 'card removed'):
                self.run_starter('PlayMP4', LOOP=True)
            self.assertEqual(play.call_count, 2)

    def test_playlist_scan_and_optional_playback(self):
        with patch.object(self.adf, 'SDCard', return_value=nullcontext('/sdcard')), \
                patch.object(self.adf, 'Player') as players:
            player = players.return_value
            player.playlist_size.return_value = 0
            self.run_starter('Playlist')
            player.playlist_size.return_value = 2
            self.run_starter('Playlist', LIST_ONLY=True)
            player.begin.assert_not_called()
            self.run_starter('Playlist')
            player.scan_folder.assert_called_with('/sdcard', 'mp3,wav', 0)
            player.begin.assert_called_once()
            self.assertEqual(3, player.close.call_count)
            player.set_repeat.assert_called_once_with(self.adf.REPEAT_ALL)
            player.play_index.assert_called_once_with(0)
            player.stop.assert_called_once()

    def test_record_and_play_validates_wav_even_without_playback(self):
        with patch.object(self.adf, 'SDCard', return_value=nullcontext()), \
                patch.object(self.adf, 'play') as play, patch.object(self.adf, 'record') as record, \
                patch('builtins.open', mock_open(read_data=b'RIFF1234WAVE')), \
                patch.dict(sys.modules, os=types.SimpleNamespace(stat=lambda path: (0,) * 6 + (2048,))):
            record.return_value.bytes = 2048
            self.run_starter('RecordAndPlay', PLAY_BACK=False)
            play.assert_not_called()
            self.run_starter('RecordAndPlay')
            play.assert_called_once_with('/sdcard/adf_demo.wav', timeout_ms=10000)
            record.return_value.bytes += 1
            with self.assertRaisesRegex(OSError, 'Incomplete WAV'):
                self.run_starter('RecordAndPlay', PLAY_BACK=False)

    def test_camera_preview_starter_requires_video_and_passes_frame_count(self):
        frames = []
        self.fake.camera_preview = frames.append
        self.run_starter('CameraPreview')
        self.assertEqual([100], frames)

    def test_wakeword_starter_only_records_after_detection_and_voice_close(self):
        voice = self.use_device('Recorder')
        actions = []

        def read(buf, timeout_ms):
            self.advance(1000)
            event = self.adf.CAPTURE_EVT_WAKEUP if trigger else self.adf.CAPTURE_EVT_VAD
            self.fake.events.append((0, event, 0, 0, 0, '', 0, voice.handle, voice.generation))
            return len(buf)

        voice.readinto = read
        voice.level = lambda: (0, 0, False)
        self.adf.record = lambda path, seconds, timeout_ms: actions.append(('record', path, seconds, voice.handle))
        self.adf.play = lambda path, timeout_ms: actions.append(('play', path))
        trigger = False
        self.run_starter('WakeWord')
        self.assertEqual(60000, self.now)
        self.assertEqual([], actions)
        self.assertEqual(0, voice.handle)
        trigger = True
        self.run_starter('WakeWord')
        path = '/sdcard/adf_wake.wav'
        self.assertEqual([('record', path, 3, 0), ('play', path)], actions)

    def test_radio_starter_handles_live_stream_and_releases_devices_on_error(self):
        wifi = self.use_device('Wifi')
        player = self.use_device('Player')
        player.state = lambda stream: self.adf.PLAYER_STATE_PLAYING
        player.position_ms = lambda stream: self.now
        args = dict(SSID='test', PASSWORD='', URL='http://example.invalid/live.mp3')
        self.run_starter('InternetRadio', **args)
        self.assertEqual(30000, self.now)
        self.assertFalse(player.cfg[2])  # Network playback needs no SD card.
        self.assertEqual((0, 0), (player.handle, wifi.handle))
        player.state = lambda stream: self.adf.PLAYER_STATE_ERROR
        with self.assertRaises(OSError):
            self.run_starter('InternetRadio', **args)
        self.assertEqual((0, 0), (player.handle, wifi.handle))
        with self.assertRaises(ValueError):
            self.run_starter('InternetRadio', SSID='test', URL='playlist.m3u')

    def test_voice_failed_recording_preserves_capture_state_for_retry(self):
        for method in ('start', 'start_async'):
            for running in (False, True):
                with self.subTest(method=method, running=running):
                    voice = self.adf.Voice().begin(start=running)
                    with patch.object(voice._raw, method, side_effect=OSError('storage full')):
                        with self.assertRaises(OSError):
                            getattr(voice, method)('/sdcard/failed.wav')
                    voice.start()
                    self.assertEqual(1, voice._raw.start_calls)
                    with patch.object(voice._raw, 'close', side_effect=OSError('busy')), self.assertRaises(OSError):
                        voice.close()
                    voice.start()
                    self.assertEqual(1, voice._raw.start_calls)
                    voice.close()
                    self.assertEqual(0, voice._raw.handle)

    def test_voice_begin_and_start_are_idempotent(self):
        voice = self.adf.Voice(auto_begin=False)
        voice.start()
        voice.start()
        voice.begin()
        self.assertEqual(1, voice._raw.begin_calls)
        self.assertEqual(1, voice._raw.start_calls)

        auto_voice = self.adf.Voice(auto_begin=True)
        self.assertEqual(1, auto_voice._raw.begin_calls)
        self.assertEqual(1, auto_voice._raw.start_calls)

    def test_protocol_and_platform_bindings(self):
        with self.adf.Rtsp(role=self.adf.RTSP_ROLE_SRC, tcp=True, local_port=8554) as rtsp:
            rtsp.set_url('rtsp://127.0.0.1/live')
            rtsp.start()
            rtsp.stop()

        with self.adf.Rtmp(role=self.adf.RTMP_ROLE_SINK) as rtmp:
            rtmp.set_url('rtmp://127.0.0.1/live/stream')
            rtmp.start()
            rtmp.stop()

        with self.adf.Sip(uri='udp://1001:pw@127.0.0.1:5060', p2p=True) as sip:
            sip.set_uri('udp://1001:pw@127.0.0.1:5060')
            sip.start()
            sip.call('1002')
            sip.answer()
            sip.send_dtmf('5')
            sip.send_message('hi')
            sip.hangup()
            sip.stop()

        with self.adf.Wifi(max_profiles=4) as wifi:
            wifi.connect('ssid', 'pass', 5)
            wifi._raw.info = lambda: ('', 'ESP_SVC_123456', '192.0.2.1')
            self.assertFalse(wifi.isconnected())
            self.assertEqual('192.0.2.1', wifi.info().ap_ip)
            wifi._raw.info = lambda: ('192.0.2.9', '', '')
            self.assertTrue(wifi.isconnected())
            wifi.stop()
            wifi.start()

        self.adf.on_button(lambda event: None, events=3)
        first = self.adf._buttons._raw
        self.assertEqual((3, True), first.cfg)
        with self.assertRaises(TypeError):
            self.adf.on_button(1)
        self.assertNotEqual(0, first.handle)
        self.adf.on_button(lambda event: None)
        self.assertEqual(0, first.handle)
        self.adf.on_button(None)
        self.assertIsNone(self.adf._buttons)

        with self.adf.Ota(check_version=False) as ota:
            ota.set_url('https://example.com/fw.bin', 'CERT')
            ota.start()
            ota.abort()
            with self.assertRaisesRegex(OSError, 'inactive app slot'):
                ota.update('https://example.com/fw2.bin')
            self.fake.ota_available = lambda: True
            ota.update('https://example.com/fw2.bin')
            ota.stop()
            ota._raw.progress = lambda: (123, 0, -1, True, False)
            self.assertEqual((-1, True, False), ota.progress()[2:])
            self.assertFalse(self.adf.Ota.is_pending())
            self.adf.Ota.confirm()
            self.adf.Ota.rollback()

    def test_board_info_uses_configured_names_and_independent_ota_state(self):
        self.assertEqual(set(self.adf.board_info()), {'board', 'version', 'revision', 'idf', 'runtime'})
        self.fake.has_device = {'audio_dac', 'custom_sensor'}.__contains__
        self.assertTrue(self.adf.has_device('custom_sensor'))
        self.assertFalse(self.adf.has_device('camera'))
        self.assertFalse(self.adf.Ota.available())
        self.fake.ota_available = lambda: True
        self.assertTrue(self.adf.Ota.available())
        lines = []
        self.run_starter('BoardInfo', print=lambda *args: lines.append(str(args)))
        output = '\n'.join(lines)
        self.assertIn('FirstTone.py', output)
        self.assertNotIn('CameraPreview.py', output)
        self.assertNotIn('Playlist.py', output)

    def test_audio_only_build_exports_only_compiled_services(self):
        for name in ('Rtsp', 'Rtmp', 'Sip', 'Wifi', 'Agent', 'Ota', 'Buttons', 'camera_preview'):
            delattr(self.fake, name)
        for name in tuple(vars(self.fake)):
            if name.startswith(('AGENT_', 'RTSP_', 'RTMP_', 'SIP_', 'BUTTON_', 'REPEAT_')):
                delattr(self.fake, name)
        self.fake.Player = self.fake.Recorder = FakeRawBase
        self.adf = load_adf(self.fake)
        for name in ('Rtsp', 'Rtmp', 'Sip', 'Wifi', 'Agent', 'Ota', 'on_button', 'camera_preview',
                     'AGENT_READY', 'RTSP_ROLE_SRC', 'BUTTON_EVT_SINGLE_CLICK', 'REPEAT_ALL'):
            self.assertFalse(hasattr(self.adf, name), name)
        for name in ('scan_folder', 'playlist_size', 'bluetooth', 'write_video_frame'):
            self.assertFalse(hasattr(self.adf.Player, name), name)
        self.assertFalse(hasattr(self.adf.Recorder, 'camera_format'))
        self.assertEqual(self.fake.PLAYER_EVT_PLAYED, self.adf.PLAYER_EVT_PLAYED)
        with patch('builtins.print') as output:
            self.adf.quick_help('topics')
            self.assertEqual({'board', 'play', 'player', 'record'},
                             set(output.call_args.args[0].split(': ')[1].split(', ')))
        lines = []
        self.run_starter('BoardInfo', print=lambda *args: lines.append(str(args)))
        self.assertNotIn('CameraPreview.py', '\n'.join(lines))
        self.assertNotIn('Playlist.py', '\n'.join(lines))
        with self.assertRaises(NotImplementedError):
            self.run_starter('CameraPreview')
        with self.adf.Player() as player, self.adf.Recorder() as recorder:
            self.adf.link(recorder, player)
            self.adf.unlink(recorder, player)
        self.assertEqual(['link', 'unlink'], [event[0] for event in self.fake.links])
        del self.fake.Player, self.fake.Recorder
        minimal = load_adf(self.fake)
        for name in ('Player', 'play', 'Recorder', 'Capture', 'Voice', 'record'):
            self.assertFalse(hasattr(minimal, name), name)
        self.assertTrue(minimal.has_device('audio_dac'))

    def test_stream_services_retry_begin_and_register_once(self):
        for service, config in (
            (self.adf.Rtsp(role=0, tcp=True, local_port=8554, video_only=True), (0, True, 8554, True)),
            (self.adf.Rtmp(role=0), (0,)),
        ):
            with self.subTest(kind=type(service).__name__):
                raw = service._raw
                service.on_event(lambda event: None)
                with patch.object(raw, 'begin', side_effect=OSError('busy')), self.assertRaises(OSError):
                    service.begin()
                self.assertEqual({}, self.adf._callbacks)
                self.assertIs(service, service.begin())
                self.assertIs(service, service.begin())
                self.assertEqual(config, raw.cfg)
                self.assertEqual(1, raw.begin_calls)
                self.assertEqual(1, len(self.adf._callbacks))
                with patch.object(raw, 'stop', side_effect=OSError('busy')), self.assertRaises(OSError):
                    service.stop()
                self.assertEqual(1, len(self.adf._callbacks))
                with patch.object(raw, 'start', return_value=42):
                    self.assertIsNone(service.start())
                service.stop()
                service.close()
                service.close()
                self.assertEqual({}, self.adf._callbacks)

    def test_service_close_failure_preserves_callback_until_retry_succeeds(self):
        ext = self.adf.Rtsp(auto_begin=True)
        received = []
        ext.on_event(received.append)
        self.assertEqual(1, len(self.adf._callbacks))

        with patch.object(ext._raw, 'close', side_effect=OSError('busy')), self.assertRaises(OSError):
            ext.close()
        self.assertIsNotNone(ext._cb)
        self.assertEqual(1, len(self.adf._callbacks))
        ext.close()
        self.assertIsNone(ext._cb)
        self.assertEqual({}, self.adf._callbacks)

    def test_timeout_retains_operation_for_sync_or_async_retry(self):
        import asyncio

        op = self.adf.Operation(42)
        with patch.object(self.fake, 'wait_finished', return_value=None):
            with self.assertRaises(OSError):
                op.wait(0)
            with self.assertRaises(OSError):
                asyncio.run(op.wait_async(0))
            self.assertEqual([], self.fake.released)
        self.assertEqual(42, asyncio.run(op.wait_async()).id)
        op.release()
        self.assertEqual([42], self.fake.released)

        async def cancel(_):
            raise asyncio.CancelledError()

        op = self.adf.Operation(43)
        with patch.object(self.adf.asyncio, 'sleep_ms', cancel, create=True), \
                patch.object(self.fake, 'wait_finished', return_value=None), self.assertRaises(asyncio.CancelledError):
            asyncio.run(op.wait_async())
        self.assertEqual(43, op.wait().id)
        self.assertEqual([42, 43], self.fake.released)

    def test_wait_finished_async_reraises_not_found_when_slot_is_reclaimed(self):
        import asyncio

        calls = []

        def fake_wait_not_found(_op, _timeout_ms=None):
            calls.append(1)
            if len(calls) == 1:
                return None
            raise OSError('wait_finished failed: 261')

        self.fake.wait_finished = fake_wait_not_found
        op = self.adf.Operation(0x100000099)

        async def sleep_ms(ms):
            self.assertEqual(10, ms)
            await asyncio.sleep(0)

        with patch.object(self.adf.asyncio, 'sleep_ms', sleep_ms, create=True), self.assertRaises(OSError) as ctx:
            asyncio.run(self.adf.wait_finished_async(op, timeout_ms=100, poll_interval_ms=10))
        self.assertIn('261', str(ctx.exception))
        self.assertEqual(2, len(calls))
        self.assertIn(0x100000099, self.fake.released)

if __name__ == '__main__':
    unittest.main()
