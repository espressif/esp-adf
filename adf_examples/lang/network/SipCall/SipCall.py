# P4 Function EV / S3 Korvo-2 V3 with ADF. Run via Thonny or mpremote. See README.md.
# Mic, speaker and Wi-Fi. Use two trusted SIP peers. Check both audio directions. Video needs camera and LCD.
import time
import adf

adf.set_verbose(False)

def call(sip, peer, direct, video_enabled):
    registered = direct
    incoming = finished = answered = audio = video = False

    def event(ev):
        nonlocal registered, incoming, finished, answered, audio, video
        kind = ev[1]
        print('SIP event', kind)
        if kind == adf.SIP_EVT_REGISTERED:
            registered = True
        elif kind == adf.SIP_EVT_INCOMING:
            incoming = True
        elif kind == adf.SIP_EVT_ANSWERED:
            answered = True
        elif kind == adf.SIP_EVT_AUDIO_BEGIN:
            audio = True
            print('SIP audio ready. Speak now')
        elif kind == adf.SIP_EVT_VIDEO_BEGIN:
            video = True
        elif kind in (adf.SIP_EVT_HANGUP, adf.SIP_EVT_ERROR, adf.SIP_EVT_UNREGISTERED):
            finished = True

    sip.on_event(event)
    sip.start_audio(video=video_enabled)
    sent = False
    start = time.ticks_ms()
    while not finished and time.ticks_diff(time.ticks_ms(), start) < 45000:
        adf.poll()
        if not sent and not finished:
            if peer and registered:
                sip.call(peer)
                sent = True
            elif not peer and incoming:
                sip.answer()
                sent = True
        time.sleep_ms(20)
    if sent and not finished:
        sip.hangup()
    print('SIP answered, audio, video', answered, audio, video)
    if not audio:
        raise OSError('No audio session. Check account, peer and network')
    return video

def session(uri, peer, direct=False, video=False):
    with adf.Sip(uri, p2p=direct) as sip:
        try:
            if not call(sip, peer, direct, video) and video:
                raise OSError('No video session. Check peer and codec')
        finally:
            sip.stop()
    print('SIP closed')

if __name__ == '__main__':
    peer = globals().get('PEER', '')
    if not globals().get('SSID') or not globals().get('URI') or (not peer and not globals().get('ACCEPT')):
        raise ValueError('Set SSID, PASSWORD, URI and PEER or ACCEPT=True to answer the next caller')
    with adf.Wifi() as wifi:
        wifi.connect(SSID, globals().get('PASSWORD', ''), 25)
        session(URI, peer, globals().get('P2P', False), globals().get('VIDEO', False))
