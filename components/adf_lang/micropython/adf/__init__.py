# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
# SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT

import _adf
import sys
import weakref
from collections import namedtuple

try:
    import asyncio
except ImportError:
    asyncio = None

# Native feature guards decide which public constants exist in this firmware.
for _name in dir(_adf):
    if _name.isupper() and not _name.startswith('_'):
        globals()[_name] = getattr(_adf, _name)
del _name


_callbacks = {}
_buttons = None


def _binding_key(raw):
    handle_id = raw._handle_id()
    if handle_id == 0:
        return None
    return (handle_id, raw._generation())


def _remove_callback(raw):
    key = _binding_key(raw)
    if key is not None:
        _callbacks.pop(key, None)


def _register_callback(owner):
    key = _binding_key(owner._raw)
    if key is None:
        return

    def remove_dead_owner(_ref):
        _callbacks.pop(key, None)

    _callbacks[key] = weakref.ref(owner, remove_dead_owner)


def _print_callback_exception(exc):
    printer = getattr(sys, 'print_exception', None)
    if printer is not None:
        printer(exc)
    else:
        print('ADF callback exception:', exc, file=sys.stderr)


def init():
    _adf.init()


def deinit():
    """Close all bindings. If a native call is active, wait for it to finish and retry."""
    if _sd_mount is not None:
        _adf._check_idle()
        _sd_mount.close()
    global _buttons
    _adf.deinit()
    _buttons = None
    _callbacks.clear()


def event_stats():
    """Snapshot the event inbox and operation slots without draining them."""
    return dict(zip(('queued', 'high_watermark', 'delivered_count', 'dropped_count',
                     'coalesced_count', 'max_latency_us', 'active_handles', 'retained_ops'),
                    _adf.event_stats()))


def reset_event_stats():
    _adf.reset_event_stats()


def poll(max_events=8):
    last_ev = None
    for _ in range(max_events):
        ev = _adf.poll(0)
        if ev is None:
            break
        last_ev = ev
        generation = ev[8] if len(ev) > 8 else (ev[6] >> 32 if ev[6] else 0)
        key = (ev[7], generation)
        owner_ref = _callbacks.get(key)
        owner = owner_ref() if owner_ref is not None else None
        if owner_ref is not None and owner is None:
            _callbacks.pop(key, None)
        if owner is not None and owner._cb is not None:
            try:
                owner._cb(ev)
            except Exception as exc:
                _print_callback_exception(exc)
    return last_ev


# Preserve positional access for existing scripts and give the six native
# result fields names in both the synchronous and asyncio APIs.
OperationResult = namedtuple('OperationResult', ('id', 'state', 'err', 'bytes', 'duration_ms', 'text'))


class Operation:
    def __init__(self, op_id):
        self._op_id = op_id
        self._released = False

    @property
    def id(self):
        return self._op_id

    def wait(self, timeout_ms=None):
        return wait_finished(self, timeout_ms)

    async def wait_async(self, timeout_ms=None, poll_interval_ms=20):
        return await wait_finished_async(self, timeout_ms, poll_interval_ms)

    def release(self):
        if not self._released:
            _adf.release_op(self._op_id)
            self._released = True

    def __int__(self):
        return self._op_id

    def __index__(self):
        return self._op_id

    def __enter__(self):
        return self

    def __exit__(self, exc_type, exc_val, exc_tb):
        self.release()
        return False

    def __del__(self):
        try:
            self.release()
        except Exception:
            pass


def _operation_id(op):
    if isinstance(op, Operation):
        return op.id
    if not isinstance(op, int):
        raise TypeError('operation must be an Operation or integer id')
    return op


def _try_wait(op, timeout_ms):
    result = _adf.wait_finished(_operation_id(op), timeout_ms)
    if result is not None:
        release_op(op)
        return OperationResult(*result)


def wait_finished(op, timeout_ms=None):
    """On timeout the caller can wait again or release the operation."""
    result = _try_wait(op, timeout_ms)
    if result is None:
        raise OSError('wait_finished failed: 263')
    return result


def release_op(op):
    if isinstance(op, Operation):
        op.release()
    else:
        _adf.release_op(_operation_id(op))


def set_verbose(enabled=True):
    """Select INFO or WARN for ESP-IDF logs globally, subject to build limits."""
    _adf.set_verbose(enabled)


def board_info():
    """Return the selected build profile. This does not probe physical devices."""
    board, version, revision, idf = _adf.board_info()
    return dict(board=board, version=version, revision=revision, idf=idf, runtime=sys.version)


def has_device(name):
    """Check a configured Board Manager device or peripheral without opening it."""
    return _adf.has_device(name)


def set_master_volume(volume):
    _adf.set_master_volume(volume)


def master_volume():
    return _adf.master_volume()


def open_device(name):
    _adf.open_device(name)


def close_device(name):
    _adf.close_device(name)


def mark_borrowed(name, borrowed=True):
    _adf.mark_borrowed(name, borrowed)


def sdcard_path():
    return _adf.sdcard_path()


_sd_mount = None


class SDCard:
    """Use open(), os.stat(), os.listdir(), os.rename() and os.remove() inside a with block."""

    def __enter__(self):
        global _sd_mount
        import vfs
        if _sd_mount is not None:
            raise OSError('ADF SD card already mounted')
        open_device('fs_sdcard')
        _sd_mount = self
        self._mounted = False
        try:
            self.path = sdcard_path()
            if not self.path or self.path == '/':
                raise OSError('invalid ADF SD mount point')
            vfs.mount(self, self.path)
            self._mounted = True
            return self.path
        except BaseException:
            self.close()
            raise

    def mount(self, readonly, mkfs):
        if self is not _sd_mount or self._mounted or readonly or mkfs:
            raise OSError('use with adf.SDCard()')

    def umount(self):
        if self is _sd_mount:
            _adf._sd_close_files()
            self._mounted = False

    def close(self):
        global _sd_mount
        if self is _sd_mount:
            if self._mounted:
                import vfs
                vfs.umount(self)
            close_device('fs_sdcard')
            _sd_mount = None

    def __exit__(self, exc_type, exc_val, exc_tb):
        self.close()
        return False

    def _check_mounted(self):
        if self is not _sd_mount or not self._mounted:
            raise OSError('ADF SD card is not mounted')

    def open(self, path, mode):
        self._check_mounted()
        return _adf._sd_open(path, mode)

    def stat(self, path):
        self._check_mounted()
        return _adf._sd_stat(path)

    def ilistdir(self, path):
        self._check_mounted()
        return iter(_adf._sd_list(path))

    def remove(self, path):
        self._check_mounted()
        return _adf._sd_remove(path)

    def rename(self, old, new):
        self._check_mounted()
        return _adf._sd_rename(old, new)


def _resolve_node(obj, role):
    if not isinstance(obj, _EventServiceBase) or not hasattr(obj._raw, '_node_ptr'):
        raise TypeError('{} must be a linkable media service object'.format(role))
    if obj._raw._handle_id() == 0:
        raise ValueError('{} is closed'.format(role))
    return obj._raw


def link(src, sink, src_stream=0, sink_stream=0):
    _adf.link(_resolve_node(src, 'source'), src_stream,
              _resolve_node(sink, 'sink'), sink_stream)


def unlink(src, sink, src_stream=0, sink_stream=0):
    _adf.unlink(_resolve_node(src, 'source'), src_stream,
                _resolve_node(sink, 'sink'), sink_stream)


async def wait_finished_async(op, timeout_ms=None, poll_interval_ms=20):
    """Timeout and task cancellation leave the operation with its owner."""
    elapsed = 0
    while True:
        poll()
        try:
            result = _try_wait(op, 0)
        except OSError:
            release_op(op)
            raise
        if result is not None:
            return result
        if timeout_ms is not None and elapsed >= timeout_ms:
            raise OSError('wait_finished_async timeout')
        delay = poll_interval_ms if timeout_ms is None else min(poll_interval_ms, timeout_ms - elapsed)
        await asyncio.sleep_ms(delay)
        elapsed += delay


async def poll_loop_async(interval_ms=20):
    while True:
        poll()
        await asyncio.sleep_ms(interval_ms)


class _EventServiceBase:
    def __init__(self, raw, auto_begin=False):
        self._raw = raw
        self._cb = None
        if auto_begin:
            self.begin()

    def end(self):
        self.close()

    def __del__(self):
        try:
            self.close()
        except Exception:
            pass

    def __enter__(self):
        if self._raw._handle_id() == 0:
            self.begin()
        return self

    def __exit__(self, exc_type, exc_val, exc_tb):
        self.close()
        return False

    def _begin(self, *args):
        if self._raw._handle_id():
            return self
        self._raw.begin(*args)
        if self._cb is not None:
            _register_callback(self)
        return self

    def on_event(self, callback):
        if callback is not None and not callable(callback):
            raise TypeError('callback must be callable or None')
        _remove_callback(self._raw)
        self._cb = callback
        if callback is not None:
            _register_callback(self)

    def close(self):
        key = _binding_key(self._raw)
        self._raw.close()
        if key is not None:
            _callbacks.pop(key, None)
        self._cb = None


if hasattr(_adf, 'Player'):
    class Player(_EventServiceBase):
        def __init__(self, streams=1, volume=80, sdcard=True, video=False, auto_begin=False, *, out_sample_rate=0):
            super().__init__(_adf.Player())
            self._cfg = (streams, volume, sdcard, video, out_sample_rate)
            if auto_begin:
                self.begin()

        def begin(self, streams=None, volume=None, sdcard=None, video=None, start=True):
            s, v, sd, vid, rate = self._cfg
            return self._begin(
                s if streams is None else streams,
                v if volume is None else volume,
                sd if sdcard is None else sdcard,
                vid if video is None else video,
                start, rate,
            )

        def start(self):
            self._raw.start()

        if hasattr(_adf.Player, 'bluetooth'):
            def bluetooth(self, name):
                """Advertise an A2DP speaker on stream zero. Pass None to stop."""
                self._raw.bluetooth(name)

        def stop_all(self):
            self._raw.stop_all()

        def set_output_volume(self, volume):
            self._raw.set_output_volume(volume)

        def output_volume(self):
            return self._raw.output_volume()

        def set_buffer_config(self, stream=0, *, extractor_pool_size=0, http_read_buf_size=0,
                              prebuffer_resume_ms=0, rebuffer_enter_ms=0, rebuffer_resume_ms=0,
                              rebuffer_grace_ms=0, disable_network_buffering=False):
            self._raw.set_buffer_config(stream, extractor_pool_size, http_read_buf_size, prebuffer_resume_ms,
                                        rebuffer_enter_ms, rebuffer_resume_ms, rebuffer_grace_ms,
                                        disable_network_buffering)

        def set_mix(self, stream=0, priority=PRIO_BACKGROUND, exclusive=False,
                    drop_on_preempt=False, gain=100, duck_gain=30, transition_ms=200):
            self._raw.set_mix(stream, priority, exclusive, drop_on_preempt, gain, duck_gain, transition_ms)

        def play(self, uri, stream=0):
            if self._raw._handle_id() == 0:
                self.begin()
            return self._raw.play(uri, stream)

        def play_async(self, uri, stream=0):
            if self._raw._handle_id() == 0:
                self.begin()
            return Operation(self._raw.play_async(uri, stream))

        def pause(self, stream=0):
            self._raw.pause(stream)

        def resume(self, stream=0):
            self._raw.resume(stream)

        def stop(self, stream=0):
            self._raw.stop(stream)

        def seek(self, position_ms, stream=0):
            self._raw.seek(position_ms, stream)

        def set_speed(self, speed, stream=0):
            self._raw.set_speed(int(speed * 100), stream)

        def position_ms(self, stream=0):
            return self._raw.position_ms(stream)

        def duration_ms(self, stream=0):
            return self._raw.duration_ms(stream)

        def state(self, stream=0):
            return self._raw.state(stream)

        def info(self, stream=0):
            keys = ('state', 'input_type', 'seekable', 'preempted', 'position_ms', 'duration_ms',
                    'sample_rate', 'channels', 'bits', 'video_width', 'video_height', 'video_fps',
                    'audio_tracks', 'video_tracks')
            return dict(zip(keys, self._raw.info(stream)))

        def enable_track(self, track_type, track_idx=0, enable=True, stream=0):
            self._raw.enable_track(track_type, track_idx, enable, stream)

        def enable_id3(self, enable=True, stream=0):
            self._raw.enable_id3(enable, stream)

        def id3(self, stream=0):
            t = self._raw.id3(stream)
            return {'title': t[0], 'artist': t[1], 'album': t[2]}

        def set_sync_mode(self, mode, stream=0):
            self._raw.set_sync_mode(mode, stream)

        if hasattr(_adf.Player, 'write_video_frame'):
            def write_video_frame(self, codec, buf, pts_ms, width, height, fps=25, stream=0):
                return self._raw.write_video_frame(codec, buf, pts_ms, width, height, fps, stream)

        def is_seekable(self, stream=0):
            return self._raw.info(stream)[2]

        def is_preempted(self, stream=0):
            return self._raw.info(stream)[3]

        def set_volume(self, volume, stream=0):
            self._raw.set_volume(volume, stream)

        def volume(self, stream=0):
            return self._raw.volume(stream)

        def set_mute(self, mute, stream=0):
            self._raw.set_mute(mute, stream)

        def is_muted(self, stream=0):
            return self._raw.is_muted(stream)

        def write_pcm(self, buf, sample_rate=16000, channels=1, bits=16, stream=0):
            return self._raw.write_pcm(buf, sample_rate, channels, bits, stream)

        def write_frame(self, codec, buf, pts_ms=0, sample_rate=0, channels=0, bits=0, stream=0):
            return self._raw.write_frame(codec, buf, pts_ms, sample_rate, channels, bits, stream)

        if hasattr(_adf.Player, 'scan_folder'):
            def scan_folder(self, directory, extensions='mp3,wav,aac,m4a,flac,opus,ogg', depth=2, stream=0):
                self._raw.scan_folder(directory, extensions, depth, stream)

            def play_folder(self, directory, extensions='mp3,wav,aac,m4a,flac,opus,ogg', depth=2, stream=0):
                self.begin()
                self.scan_folder(directory, extensions, depth, stream)
                self.play_index(0, stream)

            def add_track(self, url, name=None, stream=0):
                self._raw.add_track(url, name, stream)

            def clear_playlist(self, stream=0):
                self._raw.clear_playlist(stream)

            def load_playlist(self, path, stream=0):
                self._raw.load_playlist(path, stream)

            def save_playlist(self, path, stream=0):
                self._raw.save_playlist(path, stream)

            def playlist_size(self, stream=0):
                return self._raw.playlist_size(stream)

            def track(self, index, stream=0):
                return self._raw.track(index, stream)

            def set_repeat(self, mode, stream=0):
                self._raw.set_repeat(mode, stream)

            def play_index(self, index, stream=0):
                self._raw.play_index(index, stream)

            def next(self, stream=0):
                self._raw.next(stream)

            def prev(self, stream=0):
                self._raw.prev(stream)

        def wait_finished(self, op, timeout_ms=None):
            return wait_finished(op, timeout_ms)


if hasattr(_adf, 'Recorder'):
    class Recorder(_EventServiceBase):
        def __init__(self, format=FMT_PCM, sample_rate=16000, channels=1, bits=16,
                     bitrate=64000, ai_features=0, link_output=False, sdcard=True,
                     mic_gain_db=36, slice_ms=0, video=VIDEO_NONE, width=None, height=None,
                     fps=None, stream_num=1, auto_begin=False, *, overlay_enable=False):
            super().__init__(_adf.Recorder())
            # None keeps the C defaults (320 / 240 / 10) when video is enabled.
            self._cfg = (format, sample_rate, channels, bits, bitrate,
                         ai_features, link_output, sdcard, mic_gain_db, slice_ms,
                         video, width, height, fps, stream_num, overlay_enable)
            if auto_begin:
                self.begin()

        def begin(self):
            return self._begin(*self._cfg)

        def enable_stream(self, stream, enable=True):
            self._raw.enable_stream(stream, enable)

        def start(self, uri=None, duration_ms=0):
            if self._raw._handle_id() == 0:
                Recorder.begin(self)
            if uri is None:
                return self._raw.start(None)
            return self._raw.start(uri, duration_ms)

        def start_async(self, uri, duration_ms=0):
            if uri is None:
                raise ValueError('uri is required for an asynchronous recording')
            if self._raw._handle_id() == 0:
                Recorder.begin(self)
            return Operation(self._raw.start_async(uri, duration_ms))

        def record(self, uri, duration_ms=0):
            return self.start(uri, duration_ms)

        def record_async(self, uri, duration_ms=0):
            return self.start_async(uri, duration_ms)

        def pause(self):
            self._raw.pause()

        def resume(self):
            self._raw.resume()

        def stop(self):
            self._raw.stop()

        def record_stop(self):
            self.stop()

        def record_size(self):
            return self._raw.record_size()

        def last_file_info(self):
            t = self._raw.last_file_info()
            return {'path': t[0], 'size': t[1], 'mtime': t[2]}

        def one_shot(self, stream=0):
            self._raw.one_shot(stream)

        if hasattr(_adf.Recorder, 'camera_format'):
            def camera_format(self):
                return self._raw.camera_format()

            def set_overlay_redraw(self, enable):
                self._raw.set_overlay_redraw(enable)

            def read_video_into(self, buf, timeout_ms=200):
                return self._raw.read_video_into(buf, timeout_ms)

        def state(self):
            return self._raw.state()

        def set_gain(self, gain_db):
            self._raw.set_gain(gain_db)

        def level(self):
            t = self._raw.level()
            return {'peak': t[0], 'rms': t[1], 'clipping': t[2]}

        def readinto(self, buf, timeout_ms=100):
            return self._raw.readinto(buf, timeout_ms)

        def wait_finished(self, op, timeout_ms=None):
            return wait_finished(op, timeout_ms)

    class Voice(Recorder):
        def __init__(self, features=AI_VAD | AI_WAKENET, sample_rate=16000,
                     link_output=False, mic_gain_db=36, auto_begin=False):
            self._capture_started = False
            self._link_output = link_output
            super().__init__(
                format=FMT_PCM,
                sample_rate=sample_rate,
                channels=1,
                bits=16,
                ai_features=features if features != 0 else AI_VAD,
                link_output=link_output,
                sdcard=False,
                mic_gain_db=mic_gain_db,
                auto_begin=auto_begin,
            )

        def begin(self, start=True):
            Recorder.begin(self)
            if start:
                self.start()
            return self

        def start(self, uri=None, duration_ms=0):
            if uri is not None or not self._capture_started:
                result = super().start(uri, duration_ms)
                self._capture_started = True
                return result

        def start_async(self, uri, duration_ms=0):
            op = super().start_async(uri, duration_ms)
            self._capture_started = True
            return op

        def stop(self):
            if self._raw._handle_id() != 0 and self._capture_started:
                self._raw.stop()
                self._capture_started = False

        def close(self):
            super().close()
            self._capture_started = False

        def readinto(self, buf, timeout_ms=100):
            if not self._link_output:
                raise ValueError('Voice.readinto requires Voice(link_output=True)')
            return super().readinto(buf, timeout_ms)

        def trigger_wakeup(self):
            self._raw.trigger_wakeup()

        def trigger_sleep(self):
            self._raw.trigger_sleep()

        def keep_awake(self, enable=True):
            self._raw.keep_awake(enable)

    Capture = Recorder


def _check_media_args(path, timeout_ms):
    if timeout_ms is not None and (type(timeout_ms) is not int or not 0 <= timeout_ms <= 0xffffffff):
        raise ValueError('timeout_ms must be a non-negative 32-bit integer')
    if not isinstance(path, str) or not path or '\x00' in path:
        raise ValueError('expected a non-empty path or URI')
    if not path.startswith('/') and '://' not in path:
        raise ValueError('Use an absolute path, e.g. /sdcard/tone.wav')


def quick_help(topic='play'):
    """Print an offline usage hint. Pass 'topics' for the list."""
    tips = {'board': "adf.board_info() identifies the build. adf.has_device('camera') checks the profile"}
    if hasattr(_adf, 'Player'):
        tips['play'] = "adf.play('/sdcard/tone.wav', timeout_ms=15000) waits and closes"
        tips['player'] = 'with adf.Player() as p: use p.play(path), adf.poll(), p.stop()'
    if hasattr(_adf, 'Recorder'):
        tips['record'] = "adf.record('/sdcard/demo.wav', seconds=3) overwrites the file"
    if hasattr(_adf, 'camera_preview'):
        tips['camera'] = 'adf.camera_preview(frames=100) requires a camera and powered LCD'
    if hasattr(_adf, 'Rtsp') or hasattr(_adf, 'Rtmp'):
        tips['live'] = 'See LiveAV for streaming. Stop, unlink and close.'
    if hasattr(_adf, 'Sip'):
        tips['sip'] = 'See SipCall for calls.'
    if hasattr(_adf, 'Agent'):
        tips['agent'] = 'with adf.Agent(key, workspace, app) as a: a.start() uploads microphone audio'
    print(tips.get(topic, 'Topics: ' + ', '.join(tips)))


def _wait_media(op, path, timeout_ms, op_kind='play'):
    # Keep network credentials and query parameters out of the message.
    source = 'network stream' if '://' in path and not path.startswith('file://') else path.split('?', 1)[0]
    with op:
        result = _try_wait(op, timeout_ms)
        if result is None:
            raise OSError('Media timed out after %d ms for %s (err=263)' % (timeout_ms, source))
    if result.state != OP_STATE_COMPLETED or result.err:
        reason = 'cancelled' if result.state == OP_STATE_CANCELLED else 'failed'
        hint = ''
        if reason == 'failed' and result.err == 0x105 and source.startswith('/'):
            hint = ' Check the card root and exact filename.'
        elif reason == 'failed' and result.err == 0x103:
            hint = ' Check for a busy device and close the previous operation.'
        elif reason == 'failed' and op_kind == 'play':
            # The native player reports its error stage in the operation value.
            hint = {1: ' Check the source and container format.', 2: ' Check the audio codec.',
                    3: ' Check the audio output.', 4: ' Check the video codec.',
                    5: ' Check LCD power and backlight.'}.get(result.bytes, ' Check source and format.')
        raise OSError('Media %s for %s (state=%d, err=%d).%s' % (reason, source, result.state, result.err, hint))
    return result


if hasattr(_adf, 'camera_preview'):
    def camera_preview(frames=100):
        """Show live camera frames on the LCD and release the devices before returning."""
        _adf.camera_preview(frames)


if hasattr(_adf, 'Player'):
    def play(uri, *, volume=80, video=None, timeout_ms=None):
        """Play once and wait. Use Player for controls, callbacks or live streams."""
        _check_media_args(uri, timeout_ms)
        if video is None:
            video = uri.split('?', 1)[0].split('#', 1)[0].lower().endswith('.mp4')
        local = '://' not in uri or uri.startswith('file://')
        with Player(volume=volume, sdcard=local, video=video) as player:
            return _wait_media(player.play_async(uri), uri, timeout_ms)


if hasattr(_adf, 'Recorder'):
    def record(path, *, seconds=5, timeout_ms=None):
        """Record a finite 16 kHz mono PCM WAV and return after the file is closed."""
        _check_media_args(path, timeout_ms)
        if not path.lower().endswith('.wav') or '://' in path:
            raise ValueError('record expects a local .wav path')
        if isinstance(seconds, bool) or not isinstance(seconds, (int, float)) or not 0.001 <= seconds <= 4294967:
            raise ValueError('seconds must be positive and fit in milliseconds')
        with Recorder() as recorder:
            return _wait_media(recorder.record_async(path, int(seconds * 1000)), path, timeout_ms, 'record')


class _StartStopService(_EventServiceBase):
    def start(self):
        self._raw.start()

    def stop(self):
        self._raw.stop()


class _StreamingService(_StartStopService):
    def set_url(self, url):
        self._raw.set_url(url)


if hasattr(_adf, 'Rtsp'):
    class Rtsp(_StreamingService):
        def __init__(self, role=RTSP_ROLE_SRC, tcp=False, local_port=0, auto_begin=False, *, video_only=False):
            self._cfg = (role, tcp, local_port, video_only)
            super().__init__(_adf.Rtsp(), auto_begin)

        def begin(self, role=None, tcp=None, local_port=None):
            r, t, lp, video_only = self._cfg
            return self._begin(
                r if role is None else role,
                t if tcp is None else tcp,
                lp if local_port is None else local_port, video_only,
            )


if hasattr(_adf, 'Rtmp'):
    class Rtmp(_StreamingService):
        def __init__(self, role=RTMP_ROLE_SINK, auto_begin=False):
            self._cfg = (role,)
            super().__init__(_adf.Rtmp(), auto_begin)

        def begin(self, role=None):
            (r,) = self._cfg
            return self._begin(r if role is None else role)


if hasattr(_adf, 'Agent'):
    class Agent(_EventServiceBase):
        """Prepare locally. Only start() connects and enables microphone streaming."""

        def __init__(self, api_key='', workspace_id='', app_id='', *, backend='tongyi',
                     vision=False, lite=False, vad=False, wakeword=False, subtitles=False, volume_tool=False,
                     downlink_cache_size=0, volume=None, mic_gain_db=None):
            providers = ('tongyi', 'xiaozhi', 'coze')
            if (backend not in providers or (vision and backend != 'tongyi') or (lite and (vad or wakeword))
                    or (volume_tool and backend != 'xiaozhi')):
                raise ValueError('unsupported agent options')
            credentials = (api_key, workspace_id, app_id)
            if not all(isinstance(x, str) and '\x00' not in x for x in credentials):
                raise ValueError('invalid credentials')
            if backend == 'tongyi' and not all(credentials):
                raise ValueError('set api_key, workspace_id and app_id locally')
            if backend == 'coze' and not (api_key and app_id):
                raise ValueError('set Coze access token and bot ID')
            self._cfg = credentials + (vision, providers.index(backend), lite, vad, wakeword, subtitles, volume_tool)
            if type(downlink_cache_size) is not int or not 0 <= downlink_cache_size <= 0xffffffff:
                raise ValueError('downlink_cache_size must be an unsigned 32-bit byte count')
            if volume is not None and (type(volume) is not int or not 0 <= volume <= 100):
                raise ValueError('volume must be 0..100')
            if mic_gain_db is not None and (type(mic_gain_db) is not int or not -1 <= mic_gain_db <= 60):
                raise ValueError('mic_gain_db must be -1..60')
            if volume is not None or mic_gain_db is not None:
                self._cfg += (downlink_cache_size, volume, mic_gain_db)
            elif downlink_cache_size:
                self._cfg += (downlink_cache_size,)
            super().__init__(_adf.Agent())

        @staticmethod
        def coze(access_token, bot_id, *, lite=False, vad=False, wakeword=False, subtitles=False,
                 downlink_cache_size=0, volume=None, mic_gain_db=None):
            return Agent(access_token, app_id=bot_id, backend='coze', lite=lite, vad=vad,
                         wakeword=wakeword, subtitles=subtitles, downlink_cache_size=downlink_cache_size,
                         volume=volume, mic_gain_db=mic_gain_db)

        @staticmethod
        def xiaozhi(*, lite=False, vad=False, wakeword=False, subtitles=False, volume_tool=False,
                    downlink_cache_size=0, volume=None, mic_gain_db=None):
            return Agent(backend='xiaozhi', lite=lite, vad=vad, wakeword=wakeword,
                         subtitles=subtitles, volume_tool=volume_tool, downlink_cache_size=downlink_cache_size,
                         volume=volume, mic_gain_db=mic_gain_db)

        def capabilities(self):
            return self._raw.capabilities()

        def stream_info(self, uplink=True):
            """Read the microphone (True) or playback (False) format after begin()."""
            return dict(zip(('codec', 'sample_rate', 'bitrate', 'channels', 'bits_per_sample'),
                            self._raw.stream_info(uplink)))

        def activate(self):
            """Check Xiaozhi once. None means ready, a string means retry later."""
            return self._raw.activate()

        def register_tools(self):
            self._raw.register_tools()

        def invoke_tool(self, name, args='{}'):
            return self._raw.invoke_tool(name, args)

        def begin(self):
            return self._begin(*self._cfg)

        def start(self):
            self.begin()
            self._raw.start()

        def state(self):
            return self._raw.state()

        def is_listening(self):
            return self._raw.is_listening()

        def cancel(self):
            self._raw.cancel()

        def _send(self, command, text):
            if not isinstance(text, str) or not text or '\x00' in text:
                raise ValueError('invalid agent input')
            self._raw.command(command, text)

        def send_text(self, text):
            self._send(_adf._AGENT_TEXT, text)

        def send_custom_data(self, text):
            self._send(_adf._AGENT_CUSTOM, text)

        def begin_voice(self, phrase):
            self._send(_adf._AGENT_VOICE, phrase)

        def listen(self, enable):
            self._raw.command(_adf._AGENT_LISTEN, enable)

        def hangup(self):
            self._raw.command(_adf._AGENT_HANGUP, None)

        def enable_uplink(self, enable):
            self._raw.command(_adf._AGENT_UPLINK, enable)

        def wake(self, enable):
            self._raw.command(_adf._AGENT_WAKE, enable)

        def keep_awake(self, enable):
            self._raw.command(_adf._AGENT_KEEP_AWAKE, enable)

        def play_tone(self, path):
            self._send(_adf._AGENT_TONE, path)

        def enable_playback(self, enable):
            self._raw.command(_adf._AGENT_PLAYBACK, enable)

        def snap(self, prompt):
            """Capture and upload exactly one JPEG, only in a vision session."""
            if not self._cfg[3] or not isinstance(prompt, str) or not prompt or '\x00' in prompt:
                raise ValueError('snap requires vision=True and a non-empty prompt')
            self._raw.snap(prompt)


if hasattr(_adf, 'Sip'):
    class Sip(_StartStopService):
        def __init__(self, uri=None, p2p=False, auto_begin=False):
            self._cfg = (uri, p2p)
            super().__init__(_adf.Sip(), auto_begin)

        def begin(self, uri=None, p2p=None):
            u, p = self._cfg
            return self._begin(
                u if uri is None else uri,
                p if p2p is None else p2p,
            )

        def set_uri(self, uri):
            self._raw.set_uri(uri)

        def start_audio(self, volume=80, video=False):
            """Open the microphone and speaker until stop or close."""
            self._raw.start_audio(volume, video)

        def call(self, user):
            self._raw.call(user)

        def answer(self):
            self._raw.answer()

        def hangup(self):
            self._raw.hangup()

        def send_dtmf(self, digit):
            self._raw.send_dtmf(digit)

        def send_message(self, text):
            self._raw.send_message(text)


if hasattr(_adf, 'Wifi'):
    WifiInfo = namedtuple('WifiInfo', ('ip', 'ap_ssid', 'ap_ip'))

    class Wifi(_StartStopService):
        def info(self):
            return WifiInfo(*self._raw.info())

        def isconnected(self):
            return bool(self.info().ip)

        def __init__(self, max_profiles=4, auto_begin=False, *, provision_password=None):
            self._cfg = (max_profiles, provision_password)
            super().__init__(_adf.Wifi(), auto_begin)

        def begin(self, max_profiles=None, start=True):
            count, password = self._cfg
            return self._begin(count if max_profiles is None else max_profiles, start, password)

        def connect(self, ssid, password=None, wait_s=15):
            self._raw.connect(ssid, password, wait_s)

        def scan(self):
            """Deliver scan results via poll. Fields 2, 4 and 5 hold channel, -RSSI and SSID."""
            self._raw.scan()

        def profiles(self):
            """Return (ssid, enabled, priority) tuples without passwords."""
            return self._raw.profiles()

        def enable_profile(self, ssid, enable):
            self._raw.enable_profile(ssid, enable)

        def forget(self, ssid):
            self._raw.forget(ssid)

        def provision(self, enable=True):
            self._raw.provision(enable)

        def is_provisioning(self):
            return self._raw.is_provisioning()

        def request_reevaluation(self):
            """Request network selection from saved profiles. May stop provisioning."""
            self._raw.request_reevaluation()


if hasattr(_adf, 'Buttons'):
    def on_button(callback, events=0):
        """Replace the board button listener, or pass None to release it."""
        global _buttons
        if callback is not None and not callable(callback):
            raise TypeError('callback must be callable or None')
        if _buttons is not None:
            _buttons.close()
            _buttons = None
        if callback is not None:
            buttons = _EventServiceBase(_adf.Buttons())
            buttons._raw.begin(events, True)
            buttons.on_event(callback)
            _buttons = buttons


if hasattr(_adf, 'Ota'):
    OtaProgress = namedtuple('OtaProgress', ('written', 'total', 'percent', 'done', 'ready'))

    class Ota(_StartStopService):
        def progress(self):
            return OtaProgress(*self._raw.progress())

        def __init__(self, check_version=True, auto_begin=False):
            self._cfg = (check_version,)
            super().__init__(_adf.Ota(), auto_begin)

        def begin(self, check_version=None):
            (cv,) = self._cfg
            return self._begin(cv if check_version is None else check_version)

        def set_url(self, url, cert_pem=None):
            self._raw.set_url(url, cert_pem)

        @staticmethod
        def available():
            return _adf.ota_available()

        def update(self, url, cert_pem=None):
            if not self.available():
                raise OSError('OTA requires an inactive app slot. Back up files before changing partitions')
            if self._raw._handle_id() == 0:
                self.begin()
            self._raw.update(url, cert_pem)

        def abort(self):
            self._raw.abort()

        @staticmethod
        def confirm():
            _adf.ota_confirm()

        @staticmethod
        def rollback():
            _adf.ota_rollback()

        @staticmethod
        def is_pending():
            return _adf.ota_is_pending()
