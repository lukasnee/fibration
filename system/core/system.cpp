// Copyright (c)  2026 Lukas Neverauskis <lukas.neverauskis@gmail.com>
// SPDX-License-Identifier: GPL-2.0-only

#include "system.hpp"
#include "logger.hpp"
#include "StdStream.hpp"
#include "adc2.hpp"
#include "i2s2.hpp"
#include "uart2.hpp"

#include "ln/ln.h"
#include "ln/sysinit.hpp"
#include "ln/log.h"
#include "ln/shell/CLId.hpp"
#include "ln/prof/prof.h"

extern "C"
{
#include "stm32f3xx_hal.h"
}

LN_LOG_MODULE(system, ln::logger::Level::notset);

extern "C" void vApplicationStackOverflowHook(
    [[maybe_unused]] TaskHandle_t xTask, char *pcTaskName) {
    LN_LOG_CRT("Stack overflow in task {}!", pcTaskName);
    while (true) {
    }
}

static void SystemClock_Config(void) {
    RCC_OscInitTypeDef RCC_OscInitStruct = {};
    RCC_ClkInitTypeDef RCC_ClkInitStruct = {};
    RCC_PeriphCLKInitTypeDef PeriphClkInit = {};

    // NUCLEO-F303RE HSE crystal not present
    RCC_OscInitStruct.OscillatorType = RCC_OSCILLATORTYPE_HSI;
    RCC_OscInitStruct.HSIState = RCC_HSI_ON;
    RCC_OscInitStruct.HSICalibrationValue = RCC_HSICALIBRATION_DEFAULT;
    RCC_OscInitStruct.PLL.PLLState = RCC_PLL_ON;
    RCC_OscInitStruct.PLL.PLLSource = RCC_PLLSOURCE_HSI;
    RCC_OscInitStruct.PLL.PLLMUL = RCC_PLL_MUL9;
    RCC_OscInitStruct.PLL.PREDIV = RCC_PREDIV_DIV1;
    if (HAL_RCC_OscConfig(&RCC_OscInitStruct) != HAL_OK) {
        LN_PANIC();
    }
    /* Initializes the CPU, AHB and APB buses clocks */
    RCC_ClkInitStruct.ClockType = RCC_CLOCKTYPE_HCLK | RCC_CLOCKTYPE_SYSCLK |
                                  RCC_CLOCKTYPE_PCLK1 | RCC_CLOCKTYPE_PCLK2;

    RCC_ClkInitStruct.SYSCLKSource = RCC_SYSCLKSOURCE_PLLCLK;
    RCC_ClkInitStruct.AHBCLKDivider = RCC_SYSCLK_DIV1;
    RCC_ClkInitStruct.APB1CLKDivider = RCC_HCLK_DIV2;
    RCC_ClkInitStruct.APB2CLKDivider = RCC_HCLK_DIV1;

    if (HAL_RCC_ClockConfig(&RCC_ClkInitStruct, FLASH_LATENCY_2) != HAL_OK) {
        LN_PANIC();
    }

    PeriphClkInit.PeriphClockSelection =
        RCC_PERIPHCLK_I2S | RCC_PERIPHCLK_USART3 | RCC_PERIPHCLK_USART2 |
        RCC_PERIPHCLK_ADC12;
    PeriphClkInit.Usart2ClockSelection = RCC_USART2CLKSOURCE_PCLK1;
    PeriphClkInit.Usart3ClockSelection =
        RCC_USART3CLKSOURCE_PCLK1; // TODO not sure what the clk NUMBA
    PeriphClkInit.Adc12ClockSelection = RCC_ADC12PLLCLK_DIV1;
    PeriphClkInit.I2sClockSelection = RCC_I2SCLKSOURCE_SYSCLK;
    if (HAL_RCCEx_PeriphCLKConfig(&PeriphClkInit) != HAL_OK) {
        LN_PANIC();
    }
}

void low_level_init() {
    HAL_Init();
    SystemClock_Config();
}

void FibSys::launch() {
    low_level_init();
    ln_prof_config_t prof_cfg = {};
    prof_cfg.profile_interrupts = true;
    LN_PROF_START(prof_cfg);
    get_instance(); // construct the singleton, create init_items...
    vTaskStartScheduler();
}

bool uart2_init() {
    alignas(4) static std::array<std::uint8_t, 1024> uart2_rx_circular_dma_buf;
    auto &uart2 = Uart2::get_instance();
    if (!uart2.init(DmaUart::Cfg{
            .baudrate = 921600,
            .rx_circular_dma_buf = uart2_rx_circular_dma_buf,
        })) {
        return false;
    }
    if (!uart2.start_rx()) {
        return false;
    }
    return true;
}

bool std_stream_init() {
    StdStream::Cfg cfg{};
    cfg.out.mode = _IOFBF;
    alignas(4) static std::array<char, 256> std_stream_out_buf;
    cfg.out.buf = std_stream_out_buf;
    return StdStream::get_instance().init(cfg);
}

ln::shell::CLId &get_clid_instance() {
    alignas(size_t) static std::array<uint8_t, 7 * 1024> clid_thread_stack;
    static ln::Thread::Cfg thread_cfg{
        .prio = ln::Thread::Prio::medium,
        .name = "clid",
        .static_stack = clid_thread_stack,
    };
    static ln::shell::CLId instance{FibSys::get_cli_instance(), thread_cfg};
    return instance;
}

bool cli_service_init() {
    get_clid_instance().start();
    return true;
}

bool adc2_init() {
    if (!Adc2::getInstance().init()) {
        return false;
    }
    if (!Adc2::getInstance().start()) {
        return false;
    }
    return true;
}

bool i2s_streamer_init() {
    static I2sStreamer::Buffer dma_buffer;
    I2sStreamer::Config config{
        .i2s = &I2s2::getInstance(),
        .i2s_config =
            I2sIF::Config{
                .sample_rate_Hz = 44100,
                .sample_bit_depth = 24,
                .sample_frame_size = sizeof(uint32_t),
            },
        .dma_buffer = &dma_buffer,
    };
    return FibSys::get_i2s2_streamer().init(config);
}

bool app_init(void); // project-specific entry point

#define FIBSYSINIT_UNITS(X)                                                    \
    X(logger, logger::init)                                                    \
    X(uart2, uart2_init)                                                       \
    X(std_stream, std_stream_init)                                             \
    X(cli_service, cli_service_init)                                           \
    X(adc2, adc2_init)                                                         \
    X(i2s_streamer, i2s_streamer_init)                                         \
    X(services_target, nullptr)                                                \
    X(app_main, app_init)

/* X(std_stream, logger) - logger does depend on std_stream but not crucial in
 the beginning, since logger buffers output. std_stream is necessary once the
 buffers is full and needs to flushed.
*/
#define FIBSYSINIT_DEPS(X)                                                     \
    X(uart2, std_stream)                                                       \
    X(uart2, cli_service)                                                      \
    X(std_stream, cli_service)                                                 \
    X(adc2, app_main)                                                          \
    X(i2s_streamer, app_main)                                                  \
    X(i2s_streamer, services_target)                                           \
    X(cli_service, services_target)                                            \
    X(services_target, app_main)

LN_SYSINIT_DECLARE(fibsysinit, FIBSYSINIT_UNITS, FIBSYSINIT_DEPS)

void FibSys::startup() { LN_SYSINIT_INIT(fibsysinit); }

void FibSys::Task::taskFunction() {
    this->owner.startup();
    while (true) {
        Task::delay(std::chrono::milliseconds(1000));
        ln::logger::get_instance().flush_buffer();
    }
}
