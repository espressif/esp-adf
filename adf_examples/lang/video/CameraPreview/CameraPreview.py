# P4 Function EV / S3 Korvo-2 V3 with ADF. Run via Thonny or mpremote. See README.md.
# Camera + powered LCD. Move a color card for 100 frames. Check orientation, HMI power and ribbon.
import adf

adf.set_verbose(False)

if not hasattr(adf, 'camera_preview'):
    raise NotImplementedError('camera preview requires video capture and playback')
print('Camera preview starting. Move a color card and check the LCD')
adf.camera_preview(frames=100)
print('Camera preview finished (100 frames)')
