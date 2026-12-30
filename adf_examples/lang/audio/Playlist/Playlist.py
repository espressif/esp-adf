# P4 Function EV / S3 Korvo-2 V3. Copy tone.wav and vad_trigger.mp3 to the card root.
# Set LIST_ONLY=True to scan without a speaker.
import time
import adf

adf.set_verbose(False)

with adf.SDCard() as root:
    player = adf.Player(sdcard=False)
    try:
        player.scan_folder(root, 'mp3,wav', 0)
        count = player.playlist_size()
        print('Audio files:', count)
        for index in range(count):
            print(player.track(index)[0])
        if count and not globals().get('LIST_ONLY', False):
            player.begin()
            player.set_repeat(adf.REPEAT_ALL)
            player.play_index(0)
            print('Playing in order for 20 s')
            start = time.ticks_ms()
            while time.ticks_diff(time.ticks_ms(), start) < 20000:
                adf.poll()
                if player.state() == adf.PLAYER_STATE_ERROR:
                    raise OSError('Playlist playback failed')
                time.sleep_ms(20)
            player.stop()
            print('Playlist finished')
    finally:
        player.close()
