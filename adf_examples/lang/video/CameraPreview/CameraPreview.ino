// Select the (ADF) profile for your board. Upload, serial 115200. See ESPADF/extras/README.md.
// Camera + powered LCD. Move a color card for 100 frames. Check orientation, HMI power and ribbon.
#include <ESPADF.h>

void setup()
{
    Serial.begin(115200);
    ADF.setVerbose(false);
    delay(500);
    Serial.println("Camera preview starting. Move a color card and check the LCD");
    if (!ADF.cameraPreview(100)) {
        Serial.printf("Camera preview failed (%d) - check camera and LCD\n", ADF.lastError());
        return;
    }
    Serial.println("Camera preview finished (100 frames)");
}

void loop()
{
    delay(100);
}
