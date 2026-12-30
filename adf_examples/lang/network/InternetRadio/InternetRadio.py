# P4 Function EV / S3 Korvo-2 V3 with ADF. Run via Thonny or mpremote. See README.md.
# Wi-Fi and speaker. Enter a direct LAN HTTP MP3 URL. Expect 30 s of progress. Check for redirects.
import time
import adf

adf.set_verbose(False)


def listen_once(ssid, password, url):
    if not ssid or not url.startswith('http://') or not url[7:].split('/')[0] or '@' in url:
        raise ValueError('Set the Wi-Fi name and direct HTTP MP3 stream URL')
    with adf.Wifi() as wifi:
        wifi.connect(ssid, password, 25)
        print('Wi-Fi connected')
        with adf.Player(sdcard=False) as radio:
            radio.play(url)
            start = time.ticks_ms()
            playing = last = None
            report = start
            while time.ticks_diff(time.ticks_ms(), start) < 50000:
                adf.poll()
                state = radio.state()
                if state == adf.PLAYER_STATE_PLAYING and playing is None:
                    print('Radio playing')
                    playing = time.ticks_ms()
                if state in (adf.PLAYER_STATE_ERROR, adf.PLAYER_STATE_STOPPED):
                    raise OSError('Radio stopped unexpectedly')
                now = time.ticks_ms()
                if state == adf.PLAYER_STATE_PLAYING and time.ticks_diff(now, report) >= 5000:
                    pos = radio.position_ms()
                    print('Radio progress', pos, 'ms')
                    if pos is None or (last is not None and pos <= last):
                        raise OSError('Radio stalled. Check Wi-Fi and direct MP3 source')
                    last, report = pos, now
                if playing is not None and (state == adf.PLAYER_STATE_FINISHED or
                                             time.ticks_diff(time.ticks_ms(), playing) >= 30000):
                    if state != adf.PLAYER_STATE_FINISHED:
                        pos = radio.position_ms()
                        if state != adf.PLAYER_STATE_PLAYING or pos is None or pos < 22500:
                            raise OSError('Radio stalled. Check Wi-Fi and direct MP3 source')
                    print('Radio file ended' if state == adf.PLAYER_STATE_FINISHED else 'Radio 30 s elapsed')
                    print('Radio position', radio.position_ms(), 'ms')
                    return
                time.sleep_ms(100)
            raise OSError('Radio timed out')


def listen(ssid, password, url):
    try:
        listen_once(ssid, password, url)
    except OSError:
        print('Radio failed. Retrying once in 2 s')
        time.sleep_ms(2000)
        listen_once(ssid, password, url)


# Run the local settings and this example in one mpremote session.
if __name__ == '__main__':
    listen(globals().pop('SSID', ''), globals().pop('PASSWORD', ''), globals().pop('URL', ''))
    print('Radio finished')
