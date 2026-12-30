# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
# SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
#
# MicroPython API lifecycle, device lookup, playlist, pause/resume, PCM read/write,
# MediaLink stop isolation, Voice, async helpers, GC, and callback exception test script.

import asyncio
import gc
import time
import weakref
import adf

TEST_MP3 = 'file:///sdcard/test.mp3'


async def _run_async_check():
    poll_task = asyncio.create_task(adf.poll_loop_async(10))
    with adf.Player() as ap:
        op = ap.play_async(TEST_MP3)
        res = await op.wait_async(timeout_ms=30000)
        assert res[1] == adf.OP_STATE_COMPLETED
    poll_task.cancel()
    try:
        await poll_task
    except asyncio.CancelledError:
        pass


def test_lifecycle():
    # Exercise a new GC split with the frame buffer used for QVGA capture.
    for size in (320 * 240 * 2, 512 * 1024 + 1):
        gc.collect()
        buf = bytearray(size)
        buf[-1] = 42
        assert len(buf) == size and buf[-1] == 42
        del buf
    gc.collect()
    adf.init()

    def assert_raises(exc_type, fn):
        try:
            fn()
        except exc_type:
            return
        raise AssertionError('expected {}'.format(exc_type.__name__))

    # 1. Configured devices, master volume, device open/close/borrow
    assert adf.has_device('audio_dac') and adf.has_device('audio_adc')
    assert not adf.has_device('missing_device') and not adf.has_device('')
    assert not adf.has_device('audio_dac\x00extra')
    assert_raises(TypeError, lambda: adf.has_device(None))
    assert hasattr(adf, 'Player') and hasattr(adf, 'Recorder')
    assert hasattr(adf.Player, 'scan_folder')

    adf.set_master_volume(80)
    assert adf.master_volume() == 80
    adf.mark_borrowed('fs_sdcard', False)
    adf.open_device('fs_sdcard')
    assert adf.sdcard_path() == '/sdcard'
    adf.close_device('fs_sdcard')

    # 2. Playlist & Player full API coverage
    p_mix = adf.Player(sdcard=False, auto_begin=False)
    p_mix.begin(start=False)
    p_mix.set_mix(0, adf.PRIO_BACKGROUND, False, False, 100, 30, 200)
    p_mix.start()
    p_mix.end()
    p_mix.close()

    p = adf.Player()
    p.add_track(TEST_MP3, 'test')
    assert p.playlist_size() == 1 and not p._raw._handle_id()
    assert p.track(0)[0] == TEST_MP3
    with p:
        p.save_playlist('/sdcard/mp_pl.json')
        p.clear_playlist()
        assert p.playlist_size() == 0
        p.load_playlist('/sdcard/mp_pl.json')
        assert p.playlist_size() == 1
        # Board Manager mounts IDF VFS, independently of Python's VFS.
        # Create a valid fixture using the public recorder API.
        with adf.Recorder() as fixture:
            fixture_op = fixture.record_async('/sdcard/adf_mp_fixture.wav', duration_ms=200)
            fixture_res = fixture.wait_finished(fixture_op, timeout_ms=10000)
            assert fixture_res[1] == adf.OP_STATE_COMPLETED
        p.scan_folder('/sdcard', 'wav', 0)
        assert any(p.track(i)[0].endswith('/adf_mp_fixture.wav') for i in range(p.playlist_size()))
        p.clear_playlist()
        p.add_track('file:///sdcard/adf_mp_fixture.wav', 'fixture')
        p.add_track(TEST_MP3, 'test')

        p.on_event(lambda _ev: None)
        p.set_volume(55)
        assert p.volume() == 55
        p.set_mute(True)
        assert p.is_muted() and p.volume() == 55
        p.set_mute(False)
        assert not p.is_muted() and p.volume() == 55

        p.set_repeat(adf.REPEAT_ALL)
        p.play_index(0)
        p.next()
        p.prev()
        p.stop()
        p.clear_playlist()

        p.enable_id3(True)
        p.set_sync_mode(adf.SYNC_AUDIO)
        pcm = bytearray(640)
        assert p.write_pcm(pcm, 16000, 1, 16) == 640
        assert p.write_frame(adf.CODEC_PCM, pcm, 0, 16000, 1, 16) == 640
        assert_raises(OSError, lambda: p.write_video_frame(adf.VCODEC_MJPEG, pcm, 0, 320, 240, 25))
        inf = p.info()
        assert inf['input_type'] == adf.INPUT_FEED
        assert not inf['seekable']
        assert 'video_width' in inf and 'audio_tracks' in inf
    p.close()  # Idempotent second close

    with adf.Player() as p_url:
        mp3_op = p_url.play_async(TEST_MP3)
        time.sleep_ms(600)
        # Metadata collection is off for this player.
        assert_raises(OSError, p_url.id3)
        p_url.pause()
        p_url.resume()
        p_url.seek(500)
        p_url.set_speed(1.0)
        _ = p_url.position_ms()
        _ = p_url.duration_ms()
        _ = p_url.state()
        _ = p_url.is_seekable()
        _ = p_url.is_preempted()
        assert_raises(OSError, lambda: p_url.enable_track(adf.TRACK_AUDIO, 0, False))
        p_url.stop()
        w_res = adf.wait_finished(mp3_op, 3000)
        assert w_res[1] in (adf.OP_STATE_CANCELLED, adf.OP_STATE_COMPLETED)

    # 3. Recorder full API coverage + callback exception isolation
    callback_calls = []

    def bad_cb(_ev):
        callback_calls.append(True)
        raise ValueError('simulated callback error')

    with adf.Recorder() as r:
        r.on_event(bad_cb)
        assert_raises(
            ValueError,
            lambda: adf.Recorder(auto_begin=False)._raw.begin(adf.FMT_PCM, 16000, 256),
        )
        r.set_gain(30)
        assert_raises(OSError, lambda: r.one_shot(0))
        assert_raises(OSError, lambda: r.read_video_into(bytearray(64), 10))
        op = r.record_async('/sdcard/adf_mp_lt.wav')
        for _ in range(20):
            adf.poll()
            if callback_calls:
                break
            time.sleep_ms(10)
        assert callback_calls
        time.sleep_ms(400)
        r.pause()
        assert r.state() == adf.RECORDER_STATE_PAUSED
        time.sleep_ms(200)
        r.resume()
        assert r.state() == adf.RECORDER_STATE_RECORDING
        time.sleep_ms(400)
        r.record_stop()
        res = r.wait_finished(op, timeout_ms=10000)
        assert res[1] == adf.OP_STATE_COMPLETED and res[3] > 8000
        assert r.record_size() == res[3]
        finfo = r.last_file_info()
        assert finfo['size'] == res[3]
    r.end()
    adf.poll()

    # Native object entry points reject foreign objects and wrapped integers.
    with adf.Player(sdcard=False) as checked_player:
        assert_raises(TypeError, lambda: checked_player.add_track(object()))
        assert_raises(ValueError, lambda: checked_player.set_volume(256))
        assert_raises(ValueError, lambda: checked_player.set_volume((1 << 64) + 50))
        assert_raises(ValueError, lambda: checked_player.play('file:///sdcard/missing.wav', -1))
        assert_raises(TypeError, lambda: adf.link(1234, checked_player))

    # 4. MediaLink link/unlink + stop isolation + shared capture readinto + level()
    with adf.Recorder(link_output=True, sdcard=False) as rec:
        with adf.Player(sdcard=False) as player:
            adf.link(rec, player)
            rec.start()
            time.sleep_ms(300)
            assert player.info()['input_type'] == adf.INPUT_LINK
            assert not player.is_seekable()
            # Stop while still linked so stop_stream_or_unlink clears the provider
            player.stop()
            assert player.info()['input_type'] != adf.INPUT_LINK
            buf = bytearray(640)
            got = rec.readinto(buf, 500)
            assert got > 0
            lvl = rec.level()
            assert 'peak' in lvl and 'rms' in lvl

    # 5. Voice AI controls
    with adf.Voice(features=adf.AI_VAD, link_output=True) as v:
        assert v.readinto(bytearray(1024), 5000) > 0
        v.trigger_wakeup()
        v.keep_awake(True)
        v.keep_awake(False)
        v.trigger_sleep()

    adf.on_button(lambda event: None)
    adf.on_button(None)
    adf.on_button(None)
    # 6. Async helpers (poll_loop_async + wait_finished_async)
    asyncio.run(_run_async_check())


def orphan_native_player():
    # A facade finalizer calls close() itself and would mask a broken native finalizer.
    import _adf
    player = _adf.Player()
    player.begin(1, 20, False, False, True, 0)
    return weakref.ref(player)


if __name__ == '__main__':
    test_lifecycle()
    assert adf.event_stats()['active_handles'] == 0
    raw_ref = orphan_native_player()
    assert adf.event_stats()['active_handles'] == 1
    gc.collect()
    gc.collect()
    assert raw_ref() is None
    assert adf.event_stats()['active_handles'] == 0
    with adf.Player(sdcard=False):
        pass
    adf.deinit()
    print('MP_LIFECYCLE_OK')
