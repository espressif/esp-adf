# Plays vad_trigger.mp3 and 5s of tianlu_1m_48000_24bit_2.wav, then records 3s WAV and plays it back.
import time
import adf

MP3_URL = 'file:///sdcard/vad_trigger.mp3'
WAV24_URL = 'file:///sdcard/tianlu_1m_48000_24bit_2.wav'
PATH = '/sdcard/adf_lang_rec.wav'
URL = 'file:///sdcard/adf_lang_rec.wav'

adf.init()

with adf.Player() as player:
    player.set_volume(85)
    mp3_op = player.play_async(MP3_URL)
    mp3_res = player.wait_finished(mp3_op, timeout_ms=15000)
    if mp3_res.state != adf.OP_STATE_COMPLETED:
        raise RuntimeError('MP3 playback failed: state=%d err=%d' % (mp3_res.state, mp3_res.err))
    print('ADF_MP_MP3', mp3_res.state)

    wav_op = player.play_async(WAV24_URL)
    time.sleep_ms(5000)
    player.stop()
    wav_res = player.wait_finished(wav_op, timeout_ms=3000)
    if wav_res.state not in (adf.OP_STATE_CANCELLED, adf.OP_STATE_COMPLETED):
        raise RuntimeError('WAV playback failed: state=%d err=%d' % (wav_res.state, wav_res.err))
    print('ADF_MP_WAV24', wav_res.state)

with adf.Recorder() as rec:
    rec_op = rec.record_async(PATH, duration_ms=3000)
    res = rec.wait_finished(rec_op, timeout_ms=15000)
    if res.state != adf.OP_STATE_COMPLETED:
        raise RuntimeError('Recording failed: state=%d err=%d' % (res.state, res.err))
    print('ADF_MP_RECORDED', res.bytes)

with adf.Player() as player:
    player.set_volume(85)
    play_op = player.play_async(URL)
    res = player.wait_finished(play_op, timeout_ms=15000)
    if res.state == adf.OP_STATE_COMPLETED:
        print('ADF_MP_OK')
    else:
        print('ADF_MP_FAIL', res.state, res.err)
