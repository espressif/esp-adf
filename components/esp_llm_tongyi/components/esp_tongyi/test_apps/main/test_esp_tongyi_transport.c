/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include "unity.h"
#include "unity_test_utils.h"

#include "esp_tongyi_transport.h"

static void init_rx(esp_tongyi_rx_assembler_t *rx)
{
    memset(rx, 0, sizeof(*rx));
    rx->max_json_bytes = 64;
    rx->max_binary_bytes = 64;
}

TEST_CASE("assembler rejects negative fragment fields", "[esp_tongyi]")
{
    esp_tongyi_rx_assembler_t rx;
    init_rx(&rx);
    bool complete = false;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_SIZE,
                      esp_tongyi_rx_feed(&rx, ESP_TONGYI_WS_OPCODE_TEXT, true, -1, 0, "x", 1, &complete));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_SIZE,
                      esp_tongyi_rx_feed(&rx, ESP_TONGYI_WS_OPCODE_TEXT, true, 1, -1, "x", 1, &complete));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_SIZE,
                      esp_tongyi_rx_feed(&rx, ESP_TONGYI_WS_OPCODE_TEXT, true, 1, 0, "x", -3, &complete));
    esp_tongyi_rx_deinit(&rx);
}

TEST_CASE("assembler rejects out of order and length change", "[esp_tongyi]")
{
    esp_tongyi_rx_assembler_t rx;
    init_rx(&rx);
    bool complete = false;
    TEST_ESP_OK(esp_tongyi_rx_feed(&rx, ESP_TONGYI_WS_OPCODE_TEXT, true, 4, 0, "ab", 2, &complete));
    TEST_ASSERT_FALSE(complete);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE,
                      esp_tongyi_rx_feed(&rx, ESP_TONGYI_WS_OPCODE_TEXT, true, 4, 3, "c", 1, &complete));
    esp_tongyi_rx_deinit(&rx);

    init_rx(&rx);
    TEST_ESP_OK(esp_tongyi_rx_feed(&rx, ESP_TONGYI_WS_OPCODE_TEXT, true, 4, 0, "ab", 2, &complete));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_SIZE,
                      esp_tongyi_rx_feed(&rx, ESP_TONGYI_WS_OPCODE_TEXT, true, 8, 2, "cd", 2, &complete));
    esp_tongyi_rx_deinit(&rx);
}

TEST_CASE("assembler rejects oversized and overflowing fragments", "[esp_tongyi]")
{
    esp_tongyi_rx_assembler_t rx;
    init_rx(&rx);
    bool complete = false;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_SIZE,
                      esp_tongyi_rx_feed(&rx, ESP_TONGYI_WS_OPCODE_TEXT, true, 128, 0, "x", 1, &complete));
    esp_tongyi_rx_deinit(&rx);

    init_rx(&rx);
    TEST_ESP_OK(esp_tongyi_rx_feed(&rx, ESP_TONGYI_WS_OPCODE_BIN, true, 4, 0, "ab", 2, &complete));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_SIZE,
                      esp_tongyi_rx_feed(&rx, ESP_TONGYI_WS_OPCODE_BIN, true, 4, 2, "cdef", 4, &complete));
    esp_tongyi_rx_deinit(&rx);
}

TEST_CASE("assembler reassembles ordered fragments", "[esp_tongyi]")
{
    esp_tongyi_rx_assembler_t rx;
    init_rx(&rx);
    bool complete = false;
    TEST_ESP_OK(esp_tongyi_rx_feed(&rx, ESP_TONGYI_WS_OPCODE_TEXT, true, 4, 0, "he", 2, &complete));
    TEST_ASSERT_FALSE(complete);
    TEST_ESP_OK(esp_tongyi_rx_feed(&rx, ESP_TONGYI_WS_OPCODE_TEXT, true, 4, 2, "lo", 2, &complete));
    TEST_ASSERT_TRUE(complete);
    TEST_ASSERT_EQUAL_STRING("helo", (const char *)rx.buf);
    TEST_ASSERT_EQUAL(4, rx.received);
    esp_tongyi_rx_deinit(&rx);
}

TEST_CASE("assembler supports RFC 6455 multi-frame fragmentation and control frames", "[esp_tongyi]")
{
    esp_tongyi_rx_assembler_t rx;
    init_rx(&rx);
    bool complete = false;

    /* Initial non-FIN TEXT frame */
    TEST_ESP_OK(esp_tongyi_rx_feed(&rx, ESP_TONGYI_WS_OPCODE_TEXT, false, 3, 0, "abc", 3, &complete));
    TEST_ASSERT_FALSE(complete);

    /* Interleaved PING (0x09) and PONG (0x0A) control frames must not disturb reassembly */
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED,
                      esp_tongyi_rx_feed(&rx, 0x09, true, 2, 0, "pi", 2, &complete));
    TEST_ASSERT_FALSE(complete);
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED,
                      esp_tongyi_rx_feed(&rx, 0x0A, true, 0, 0, NULL, 0, &complete));
    TEST_ASSERT_FALSE(complete);

    /* Continuation frame split across two transport chunks */
    TEST_ESP_OK(esp_tongyi_rx_feed(&rx, ESP_TONGYI_WS_OPCODE_CONT, false, 4, 0, "de", 2, &complete));
    TEST_ASSERT_FALSE(complete);
    TEST_ESP_OK(esp_tongyi_rx_feed(&rx, ESP_TONGYI_WS_OPCODE_CONT, false, 4, 2, "f ", 2, &complete));
    TEST_ASSERT_FALSE(complete);

    /* Final continuation frame with FIN=true */
    TEST_ESP_OK(esp_tongyi_rx_feed(&rx, ESP_TONGYI_WS_OPCODE_CONT, true, 4, 0, "ghij", 4, &complete));
    TEST_ASSERT_TRUE(complete);
    TEST_ASSERT_EQUAL(ESP_TONGYI_WS_OPCODE_TEXT, rx.opcode);
    TEST_ASSERT_EQUAL(11, rx.received);
    TEST_ASSERT_EQUAL_STRING("abcdef ghij", (const char *)rx.buf);

    /* Empty final FIN continuation frame */
    TEST_ESP_OK(esp_tongyi_rx_feed(&rx, ESP_TONGYI_WS_OPCODE_TEXT, false, 2, 0, "ok", 2, &complete));
    TEST_ASSERT_FALSE(complete);
    TEST_ESP_OK(esp_tongyi_rx_feed(&rx, ESP_TONGYI_WS_OPCODE_CONT, true, 0, 0, NULL, 0, &complete));
    TEST_ASSERT_TRUE(complete);
    TEST_ASSERT_EQUAL_STRING("ok", (const char *)rx.buf);

    /* Unexpected continuation frame without start */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE,
                      esp_tongyi_rx_feed(&rx, ESP_TONGYI_WS_OPCODE_CONT, true, 1, 0, "x", 1, &complete));

    /* Oversized continuation rejected */
    TEST_ESP_OK(esp_tongyi_rx_feed(&rx, ESP_TONGYI_WS_OPCODE_TEXT, false, 40, 0,
                                   "0123456789012345678901234567890123456789", 40, &complete));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_SIZE,
                      esp_tongyi_rx_feed(&rx, ESP_TONGYI_WS_OPCODE_CONT, true, 30, 0,
                                         "012345678901234567890123456789", 30, &complete));

    esp_tongyi_rx_deinit(&rx);
}

TEST_CASE("send length helper rejects partial writes", "[esp_tongyi]")
{
    TEST_ASSERT_TRUE(esp_tongyi_transport_len_ok(16));
    TEST_ASSERT_FALSE(esp_tongyi_transport_len_ok(0));
    TEST_ESP_OK(esp_tongyi_transport_check_sent(4, 4));
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_tongyi_transport_check_sent(8, 3));
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_tongyi_transport_check_sent(8, -1));
}
