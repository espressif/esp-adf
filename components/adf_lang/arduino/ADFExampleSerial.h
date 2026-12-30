/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

#include <Arduino.h>

namespace adf_example {

/**
 * @brief  Prompt on the serial monitor until a line is available
 *
 * @param[in]  prompt  Message to repeat every ten seconds
 *
 * @return
 *       - String  Input without the CR/LF terminator
 */
inline String readLine(const char *prompt)
{
    Serial.println(prompt);
    uint32_t reminder = millis();
    while (!Serial.available()) {
        if (millis() - reminder >= 10000) {
            Serial.println(prompt);
            reminder = millis();
        }
        delay(20);
    }
    String line = Serial.readStringUntil('\n');
    if (line.endsWith("\r")) {
        line.remove(line.length() - 1);
    }
    return line;
}

}  // namespace adf_example
