# P4 Function EV / S3 Korvo-2 V3 with ADF. Run via Thonny or mpremote. See README.md.
# Mic, speaker, model and FAT card. Back up adf_wake.wav. Say Hi Lexin, then speak for 3 s. Check model if silent.
import time
import adf

adf.set_verbose(False)


def listen():
    detected = False

    def on_voice(event):
        nonlocal detected
        if event[1] == adf.CAPTURE_EVT_WAKEUP:
            detected = True

    pcm = bytearray(1024)
    with adf.Voice(link_output=True) as voice:
        voice.on_event(on_voice)
        print('Say Hi, Lexin (嗨，乐鑫) within 60 seconds')
        start = report = time.ticks_ms()
        received = peak = 0
        while time.ticks_diff(time.ticks_ms(), start) < 60000:
            n = voice.readinto(pcm, 3000)
            if not n:
                raise OSError('No microphone data')
            received += n
            peak = max(peak, voice.level()['peak'])
            if time.ticks_diff(time.ticks_ms(), report) >= 10000:
                print('WakeNet waiting, microphone bytes', received, 'peak', peak, '/32767')
                if not peak:
                    print('No PCM signal. Check microphone and board profile.')
                peak = 0
                report = time.ticks_ms()
            adf.poll()
            if detected:
                return True
    return False


if listen():
    print('Wake word detected')
    print('Speak for three seconds')
    path = '/sdcard/adf_wake.wav'
    adf.record(path, seconds=3, timeout_ms=10000)
    adf.play(path, timeout_ms=10000)
    print('WakeWord playback finished')
else:
    print('WakeWord timeout')
