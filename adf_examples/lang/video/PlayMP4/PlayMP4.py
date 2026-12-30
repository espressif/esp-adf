# P4 Function EV / S3 Korvo-2 V3 with ADF. Run via Thonny or mpremote. See README.md.
# Powered LCD + speaker + FAT card with clip.mp4 at root. Expect motion. Check HMI power and ribbon.
import adf

adf.set_verbose(False)

# Set LOOP=True for continuous playback. Press Ctrl+C to stop.
path = '/sdcard/clip.mp4'
while True:
    adf.play(path, timeout_ms=15000)
    print(path, 'finished')
    if not globals().get('LOOP', False):
        break
