# P4 Function EV / S3 Korvo-2 V3 with ADF. Run via Thonny or mpremote. See README.md.
# Mic, speaker and FAT card. Back up adf_demo.wav (overwritten). Speak for 3 s. Check playback.
import os
import adf

adf.set_verbose(False)

path = '/sdcard/adf_demo.wav'
print('Speak for three seconds')
result = adf.record(path, seconds=3, timeout_ms=10000)
with adf.SDCard():
    with open(path, 'rb') as wav:
        header = wav.read(12)
    size = os.stat(path)[6]
    if header[:4] != b'RIFF' or header[8:] != b'WAVE' or size != result.bytes or size <= 44:
        raise OSError('Incomplete WAV recording')
print('Saved', path, size, 'bytes')
if globals().get('PLAY_BACK', True):
    adf.play(path, timeout_ms=10000)
    print('Playback finished')
