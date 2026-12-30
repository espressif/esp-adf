# P4 Function EV / S3 Korvo-2 V3 with ADF. Run via Thonny or mpremote. See README.md.
# No accessories. Check board, build and configured devices. Wrong name? Select the matching profile.
import adf

adf.set_verbose(False)

build = adf.board_info()
print('Board', build['board'])
print('Build adf_lang', build['version'], build['revision'], 'IDF', build['idf'])
print('Runtime', build['runtime'])
for name in ('audio_dac', 'audio_adc', 'fs_sdcard', 'display_lcd', 'camera'):
    print('Configured', name, adf.has_device(name))
for name in ('Player', 'Recorder', 'Voice', 'Wifi', 'Rtmp', 'Rtsp', 'Sip', 'Agent', 'Ota'):
    print('Compiled', name, hasattr(adf, name))
if hasattr(adf, 'Ota'):
    print('Available OTA', adf.Ota.available())
print('Probe: not run. Check the board name and cables before continuing.')
if hasattr(adf, 'Player') and adf.has_device('audio_dac'):
    print('Speaker connected? Run FirstTone.py without SD or Wi-Fi.')
if hasattr(adf, 'camera_preview') and adf.has_device('camera') and adf.has_device('display_lcd'):
    print('Camera and powered LCD connected? Run CameraPreview.py and check motion.')
if hasattr(adf, 'Player') and hasattr(adf.Player, 'scan_folder') and adf.has_device('fs_sdcard'):
    print('FAT card inserted? Copy a WAV or MP3 to the card root and run Playlist.py.')
print("REPL help: adf.quick_help('topics')")
