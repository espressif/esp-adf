# P4 Function EV / S3 Korvo-2 V3 with ADF. Run via Thonny or mpremote. See README.md.
# Wi-Fi, LCD and speaker. Use a LAN H.264 feed. Check tracks and advancing position for 15 s.
import time
import adf

adf.set_verbose(False)


class StreamStalled(OSError):
    pass


def play_stream(url, video_only=False, tcp=False, retry_udp=False):
    try:
        _play_once(url, video_only, tcp)
    except StreamStalled:
        if not (retry_udp and tcp and url.startswith('rtsp://')):
            raise
        # Only switch transport after both the player and the source closed.
        print('Live RTSP/TCP stalled. Retrying once over UDP')
        _play_once(url, video_only, False)


def _source(url, video_only, tcp):
    if url.startswith('rtsp://'):
        return adf.Rtsp(role=adf.RTSP_ROLE_SRC, tcp=tcp, video_only=video_only)
    if url.startswith('rtmp://') and not video_only:
        return adf.Rtmp(role=adf.RTMP_ROLE_SRC)
    raise ValueError('Use RTMP or RTSP. VIDEO_ONLY requires RTSP')


def _play_once(url, video_only, tcp):
    with adf.Player(video=True, sdcard=False) as player, _source(url, video_only, tcp) as source:
        ended = failed = False

        def on_source(ev):
            nonlocal ended
            closing = adf.RTSP_EVT_TEARDOWN if url.startswith('rtsp://') else adf.RTMP_EVT_PEER_CLOSED
            if ev[1] == closing:
                ended = True
                print('Live source ended, error', ev[3])

        def on_player(ev):
            nonlocal failed
            if ev[1] == adf.PLAYER_EVT_ERROR:
                failed = True
                print('Live player error, stage', ev[3], ev[4])

        source.on_event(on_source)
        player.on_event(on_player)
        source.set_url(url)
        adf.link(source, player)
        try:
            source.start()
            start = last_move = time.ticks_ms()
            first = last = None
            ready = 0
            for _ in range(15):
                for _ in range(20):
                    adf.poll()
                    time.sleep_ms(50)
                state = player.state()
                if failed or state == adf.PLAYER_STATE_ERROR:
                    raise OSError('Live playback failed. Check codec and stream')
                if ended:
                    raise StreamStalled('Live source ended early')
                if state == adf.PLAYER_STATE_IDLE:
                    if ready:
                        raise StreamStalled('Live stalled or lost tracks')
                    continue
                info = player.info()
                state, pos = info['state'], info['position_ms']
                tracks = info['audio_tracks'], info['video_tracks']
                now = time.ticks_ms()
                print('Live t=%d state=%d ms=%d audio=%d video=%d' %
                      (time.ticks_diff(now, start), state, 0xffffffff if pos is None else pos, tracks[0], tracks[1]))
                if state == adf.PLAYER_STATE_ERROR:
                    raise OSError('Live playback failed. Check codec and stream')
                if state != adf.PLAYER_STATE_PLAYING or tracks != (int(not video_only), 1):
                    if ready:
                        raise StreamStalled('Live stalled or lost tracks')
                    continue
                ready += 1
                if pos is not None:
                    if first is None:
                        first = pos
                    elif pos < last:
                        raise StreamStalled('Live stalled. Playback clock regressed')
                    if last is None or pos > last:
                        last_move = now
                    last = pos
                if (not video_only or first != last) and time.ticks_diff(now, last_move) >= 5000:
                    raise StreamStalled('Live stalled. Check the network and stream')
            if video_only and ready >= 10 and first == last:
                print('Live video only. Position unavailable. Verify motion on the LCD')
                return
            if ready < 10 or first is None or (last - first) * 4 < time.ticks_diff(now, start) * 3:
                raise StreamStalled('Live stalled or unexpected tracks. Try RTMP with H.264 and MP3')
        finally:
            try:
                source.stop()
            finally:
                adf.unlink(source, player)
    print('Live playback and close completed')


def watch(ssid, password, url):
    if not ssid or not url.startswith(('rtsp://', 'rtmp://')) or not url[7:].split('/')[0] or '@' in url:
        raise ValueError('Set the Wi-Fi name and an RTSP or RTMP URL without credentials')
    with adf.Wifi() as wifi:
        wifi.connect(ssid, password, 25)
        play_stream(url, globals().get('VIDEO_ONLY', False), globals().get('TCP', False),
                    globals().get('RETRY_UDP', False))


if __name__ == '__main__':
    watch(globals().pop('SSID', ''), globals().pop('PASSWORD', ''), globals().pop('URL', ''))
