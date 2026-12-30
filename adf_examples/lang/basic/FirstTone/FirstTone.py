# P4 Function EV / S3 Korvo-2 V3 with ADF. Run via Thonny or mpremote. See README.md.
# Connect speaker. Expect a short 500 Hz tone without SD. Check amplifier power if silent.
import time
import adf

adf.set_verbose(False)

# 16-bit little-endian PCM, 32 samples per cycle at 16 kHz.
pcm = (b'\xb8\x0b' * 16 + b'\x48\xf4' * 16) * 10
with adf.Player(sdcard=False) as player:
    for _ in range(50):
        player.write_pcm(pcm)
        time.sleep_ms(20)
    time.sleep_ms(250)
print('FirstTone sent. If silent, check speaker and volume')
