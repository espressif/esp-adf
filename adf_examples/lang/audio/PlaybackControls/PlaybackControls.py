# P4 Function EV / S3 Korvo-2 V3 with ADF. Run via Thonny or mpremote. See README.md.
# Speaker + FAT card with vad_trigger.mp3. Click a board key to stop/replay. Check key support.
import time
import adf

adf.set_verbose(False)


def controls():
    toggle = False

    def button(event):
        nonlocal toggle
        if event[1] == adf.BUTTON_EVT_SINGLE_CLICK:
            toggle = True

    path = '/sdcard/vad_trigger.mp3'
    with adf.Player() as player:
        keys = False
        try:
            if hasattr(adf, 'on_button'):
                try:
                    adf.on_button(button)
                    keys = True
                except (OSError, NotImplementedError):
                    pass
            if keys:
                print('Click a key to stop/replay. Demo ends in 20 s')
            else:
                print('No keys. Toggling every two seconds')
            player.play(path)
            start = last = time.ticks_ms()
            while time.ticks_diff(time.ticks_ms(), start) < 20000:
                adf.poll()
                if toggle or (not keys and time.ticks_diff(time.ticks_ms(), last) >= 2000):
                    toggle = False
                    last = time.ticks_ms()
                    if player.state() == adf.PLAYER_STATE_PLAYING:
                        player.stop()
                        print('Stop requested')
                    else:
                        player.play(path)
                        print('Replay requested')
                time.sleep_ms(20)
        finally:
            if keys:
                adf.on_button(None)


controls()
