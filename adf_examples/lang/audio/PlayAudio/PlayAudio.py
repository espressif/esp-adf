# P4 Function EV / S3 Korvo-2 V3 with ADF. Run via Thonny or mpremote. See README.md.
# Speaker + FAT card with tone.wav at root. Use a short PCM WAV. Check filename and volume.
import adf

adf.set_verbose(False)

path = '/sdcard/tone.wav'  # Or '/sdcard/vad_trigger.mp3'.
adf.play(path, timeout_ms=15000)
print(path, 'finished')
