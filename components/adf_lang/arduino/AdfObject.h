/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

#ifndef __cplusplus
#error "AdfObject.h is a C++ header"
#endif  /* __cplusplus */

#include <utility>

#include "adf_lang_event.h"
#include "adf_lang_types.h"

namespace adf_lang_arduino_detail {

/**
 * @brief  Wait for successful media completion and release the retained operation on every path
 *
 * @param[in]   op          Retained ID
 * @param[in]   timeout_ms  Wait in milliseconds
 * @param[out]  stage       Optional error source written for a failed player operation
 *
 * @return
 *       - esp_err_t  Wait error, media error or release status in order of precedence
 */
inline esp_err_t wait_media(adf_lang_op_id_t op, uint32_t timeout_ms, uint32_t *stage = nullptr)
{
    adf_lang_op_result_t result = {};
    esp_err_t err = adf_lang_op_wait(op, timeout_ms, &result);
    esp_err_t release_err = adf_lang_op_release(op);
    if (err != ESP_OK) {
        return err;
    }
    if (result.state != ADF_LANG_OP_STATE_COMPLETED || result.err != ESP_OK) {
        if (stage && result.state == ADF_LANG_OP_STATE_FAILED) {
            *stage = result.bytes;  // Player errors carry the native error source here.
        }
        return result.err != ESP_OK ? result.err : ESP_FAIL;
    }
    return release_err;
}

}  // namespace adf_lang_arduino_detail

/**
 * @brief  Base class for owning ADF language objects (non-copyable, movable, constructor does not touch hardware)
 */
class AdfObject {
public:
    AdfObject()                             = default;
    AdfObject(const AdfObject &)            = delete;
    AdfObject &operator=(const AdfObject &) = delete;

    /**
     * @brief  Read the most recently stored status
     *
     * @return
     *       - esp_err_t  Stored ESP-IDF error code, initially ESP_OK
     */
    esp_err_t  lastError() const
    {
        return last_;
    }

protected:
    /**
     * @brief  Store the native status for lastError()
     *
     * @param[in]  err  Native return code
     *
     * @return
     *       - true  For ESP_OK
     */
    bool check(esp_err_t err)
    {
        last_ = err;
        return err == ESP_OK;
    }

    /** Preserve the setup error unless cleanup itself failed and needs a retry. */
    template <class Owner>
    bool rollbackBegin(Owner &owner)
    {
        const esp_err_t error = last_;
        if (owner.end()) {
            last_ = error;
        }
        return false;
    }

    esp_err_t last_ = ESP_OK;
};

/**
 * @brief  Own one service and retain its handle until teardown succeeds
 */
template <class Handle, esp_err_t (*Destroy)(Handle), void (*Defer)(Handle), uint32_t (*Generation)(Handle)>
class AdfService : public AdfObject {
public:
    AdfService() = default;

    ~AdfService()  {  dispose();  }

    AdfService(AdfService &&other) noexcept
        : handle_(std::exchange(other.handle_, nullptr))
    {
        last_ = other.last_;
    }

    AdfService &operator=(AdfService &&other) noexcept
    {
        if (this != &other) {
            dispose();
            handle_ = std::exchange(other.handle_, nullptr);
            last_ = other.last_;
        }
        return *this;
    }

    /**
     * @brief  Release the service
     *
     * @return
     *       - true   If closed or already inactive
     *       - false  If the handle must be retained for a retry
     */
    bool end()
    {
        if (handle_ && !check(Destroy(handle_))) {
            return false;
        }
        handle_ = nullptr;
        return true;
    }

    /**
     * @brief  Replace or remove the callback delivered by ADF.poll()
     *
     * @param[in]  cb        Callback, or nullptr to unregister
     * @param[in]  user_ctx  Context that must outlive all in-flight callbacks
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool onEvent(adf_lang_event_cb_t cb, void *user_ctx = nullptr)
    {
        return check(handle_ ? adf_lang_event_set_callback(handle_, Generation(handle_), cb, user_ctx)
                             : ESP_ERR_INVALID_STATE);
    }

    /**
     * @brief  Borrow the service handle until end()
     *
     * @return
     *       - Handle  Current handle or nullptr
     */
    Handle handle() const  {  return handle_;  }

protected:
    Handle handle_ = nullptr;

private:
    void dispose()
    {
        if (!end()) {
            Defer(handle_);
        }
    }
};
