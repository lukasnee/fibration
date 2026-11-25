// Copyright (c) 2026 Lukas Neverauskis <lukas.neverauskis@gmail.com>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "ln/algo/CircularDmaReader.hpp"
#include "ln/ln.h"
#include "ln/log.h"
#include "ln/Mutex.hpp"
#include "ln/ReadStream.hpp"
#include "ln/Semaphore.hpp"
#include "ln/Timeout.hpp"
#include "ln/WriteStream.hpp"

#include "ln/logger/logger.h"

#include "stm32f3xx_hal.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <span>
#include <system_error>
#include <tuple>

class DmaUart : public ln::ReadStream, public ln::WriteStream {
public:
    struct Cfg {
        const char *name = nullptr;

        std::uint32_t baudrate = 115200;
        /**
         * @brief Circular RX DMA buffer. Size must be 2^n, up to the 16-bit DMA
         * counter range, and the memory must stay valid while initialized.
         */
        std::span<std::uint8_t> rx_circular_dma_buf;
    };

    bool init(const Cfg &cfg) {
        if (this->is_initialized()) {
            return true;
        }
        LN_ASSERT(!this->rx_cdma_reader.is_initialized());
        if (cfg.rx_circular_dma_buf.size() >
            std::numeric_limits<std::uint16_t>::max()) {
            return false;
        }
        if (!this->rx_cdma_reader.init(cfg.rx_circular_dma_buf)) {
            return false;
        }
        this->cfg = cfg;
        if (!this->ll_init()) {
            return false;
        }
        this->initialized.store(true);
        return true;
    }

    bool is_initialized() const { return this->initialized.load(); }

    bool start_rx() { return this->restart_rx(); }

    void stop_rx() { HAL_UART_AbortReceive(&this->handle); }

    std::expected<std::size_t, std::errc> read(
        std::span<std::uint8_t> buf) final {
        return this->read(buf, ln::Timeout{});
    }

    /**
     * @brief Same as read(buf), but gives up after the timeout.
     * A zero timeout does not block.
     *
     * @return 0 if the timeout expired with no data.
     */
    [[nodiscard]] std::expected<std::size_t, std::errc> read(
        std::span<std::uint8_t> buf, const ln::Timeout &timeout) {
        if (!this->is_initialized()) {
            return std::unexpected(std::errc::no_such_device);
        }
        ln::LockGuard lock_guard(this->rx_mutex);
        if (buf.empty()) {
            return 0;
        }
        while (true) {
            const std::size_t bytes_read = this->rx_cdma_reader.read(buf);
            if (bytes_read != 0) {
                return bytes_read;
            }
            if (!this->rx_sem.take(timeout.left())) {
                return 0;
            }
        }
    }

    std::expected<std::size_t, std::errc> write(
        std::span<const std::uint8_t> buf) final {
        return this->write(buf, ln::Timeout{});
    }

    /**
     * @brief Same as write(buf), but gives up after the timeout and aborts the
     * transfer.
     *
     * @return number of bytes written, at most the 16-bit DMA counter range.
     * @return std::errc::timed_out on timeout.
     */
    [[nodiscard]] std::expected<std::size_t, std::errc> write(
        std::span<const std::uint8_t> buf, const ln::Timeout &timeout) {
        if (!this->is_initialized()) {
            return std::unexpected(std::errc::no_such_device);
        }
        ln::LockGuard lock_guard(this->tx_mutex);
        if (buf.empty()) {
            return 0;
        }
        const auto chunk = buf.first(std::min<std::size_t>(
            buf.size(), std::numeric_limits<std::uint16_t>::max()));
        this->tx_failed.store(false);
        if (HAL_OK !=
            HAL_UART_Transmit_DMA(&this->handle,
                                  const_cast<std::uint8_t *>(chunk.data()),
                                  static_cast<std::uint16_t>(chunk.size()))) {
            return std::unexpected(std::errc::io_error);
        }
        if (!this->tx_sem.take(timeout.left())) {
            this->tx_abort();
            static_cast<void>(this->tx_sem.take(
                ln::Clock::duration::
                    zero())); /* insurance against a race condition where the
                                 write completes just as we abort it. */
            return std::unexpected(std::errc::timed_out);
        }
        if (this->tx_failed.load()) {
            return std::unexpected(std::errc::io_error);
        }
        return chunk.size();
    }

protected:
    explicit DmaUart(UART_HandleTypeDef &handle)
        : handle{handle}, rx_cdma_reader{RxDmaCounter{handle}} {}
    virtual ~DmaUart() = default;

    virtual bool ll_init() = 0;

    template <auto get_instance> bool register_callbacks() {
        if (HAL_OK != HAL_UART_RegisterCallback(&this->handle,
                                                HAL_UART_TX_COMPLETE_CB_ID,
                                                on_tx_complete<get_instance>)) {
            return false;
        }
        if (HAL_OK != HAL_UART_RegisterRxEventCallback(
                          &this->handle, on_rx_event<get_instance>)) {
            return false;
        }
        if (HAL_OK != HAL_UART_RegisterCallback(&this->handle,
                                                HAL_UART_ERROR_CB_ID,
                                                on_error<get_instance>)) {
            return false;
        }
        return true;
    }

    Cfg cfg;
    UART_HandleTypeDef &handle;

private:
    void operator=(DmaUart const &) = delete;
    DmaUart(DmaUart const &) = delete;

    static void finish_isr(std::tuple<bool, bool> result) {
        const auto [ok, higher_priority_thread_woken] = result;
        if (ok) {
            ln::yield_from_isr(higher_priority_thread_woken);
        }
    }

    template <auto get_instance>
    static void on_tx_complete(UART_HandleTypeDef * /*huart*/) {
        finish_isr(get_instance().tx_sem.give_from_isr());
    }

    template <auto get_instance>
    static void on_rx_event(UART_HandleTypeDef * /*huart*/,
                            std::uint16_t /*size*/) {
        finish_isr(get_instance().rx_event_from_isr());
    }

    template <auto get_instance>
    static void on_error(UART_HandleTypeDef * /*huart*/) {
        finish_isr(get_instance().error_from_isr());
    }

    std::tuple<bool, bool> rx_event_from_isr() {
        // UART and its DMA IRQs share one priority, so they never nest.
        this->rx_cdma_reader.producer_update_head();
        return this->rx_sem.give_from_isr();
    }

    std::tuple<bool, bool> error_from_isr() {
        LN_LOG_ERR("error_from_isr");
        if (this->handle.hdmatx->ErrorCode != HAL_DMA_ERROR_NONE) {
            // Else a later RX error would be mistaken for this TX one.
            this->handle.hdmatx->ErrorCode = HAL_DMA_ERROR_NONE;
            this->tx_failed.store(true);
            return this->tx_sem.give_from_isr();
        }
        /// @note HAL aborts the RX DMA on any reception error
        static_cast<void>(this->restart_rx());
        return this->rx_sem.give_from_isr();
    }

    bool restart_rx() {
        if (this->handle.RxState != HAL_UART_STATE_READY) {
            return false;
        }
        /* RX DMA is stopped here (not HAL_UART_STATE_READY), so no producer
        event can race with reset. */
        this->rx_cdma_reader.producer_reset();
        if (HAL_OK != HAL_UARTEx_ReceiveToIdle_DMA(
                          &this->handle, this->rx_cdma_reader.get_buf().data(),
                          static_cast<std::uint16_t>(
                              this->rx_cdma_reader.get_buf().size()))) {
            return false;
        }
        return true;
    }

    void tx_abort() {
        if (HAL_OK != HAL_UART_AbortTransmit(&this->handle)) {
            LN_LOG_ERR("tx_abort");
        }
    }

    struct RxDmaCounter {
        std::size_t get_remaining() const {
            return __HAL_DMA_GET_COUNTER(this->handle.hdmarx);
        }

        UART_HandleTypeDef &handle;
    };

    ln::Mutex rx_mutex;
    ln::Mutex tx_mutex;
    ln::BinarySemaphore rx_sem;
    ln::BinarySemaphore tx_sem;
    ln::algo::CircularDmaReader<RxDmaCounter> rx_cdma_reader;
    std::atomic<bool> tx_failed = false;
    std::atomic<bool> initialized = false;

    LN_LOG_MODULE_CLASS_MEMBER(uart, ln::logger::Level::notset);
};
