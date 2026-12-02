/**
 * Real-time clock for the ESP32.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2023-present Sasisekhar Mangalam Govind
 * ARSLab - Carleton University
 */

#ifndef CADMIUM_SIMULATION_RT_CLOCK_ESP_HPP
#define CADMIUM_SIMULATION_RT_CLOCK_ESP_HPP

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "driver/gptimer.h"
#include "esp_log.h"
#include "rt_clock.hpp"
#include "../../exception.hpp"
#include "interrupt_handler.hpp"
#include <algorithm>
#include <cstdint>
#include <iostream>
#include <memory>
#include <variant>

namespace cadmium {
    /**
     * Real-time clock based on the ESP32 general-purpose timer (GPTimer).
     *
     * Waiting strategy:
     *  - No interrupt handler, or a handler whose usesNotifications() returns
     *    true: event-driven. The calling task blocks on a queue and is woken
     *    by a GPTimer alarm (deadline) or by the handler's notifyClock()
     *    (external input). No polling, no CPU use while waiting. The alarm is
     *    set slightly early (see setSpinMargin) and the last few microseconds
     *    are busy-waited for precision.
     *  - Handler whose usesNotifications() returns false (original handlers):
     *    polling, as before, but the task blocks one FreeRTOS tick at a time
     *    while the deadline is far away so the task watchdog is fed. Interrupt
     *    latency is then up to one tick; set configTICK_RATE_HZ to 1000 for
     *    1 ms.
     *
     * Copies of a clock share the same hardware timer; it is released when the
     * last copy is destroyed.
     *
     * Note: the GPTimer callback is not placed in IRAM, so keep
     * CONFIG_GPTIMER_ISR_IRAM_SAFE disabled (the default), and do not register
     * handler ISRs that call notifyClock() with ESP_INTR_FLAG_IRAM.
     *
     * @tparam T Kept for interface compatibility.
     * @tparam variantType Variant of value types the interrupt handler can deliver.
     */
    template<typename T = double, typename variantType = std::variant<int64_t>>
    class ESPclock : RealTimeClock {
    private:
        enum class WakeReason : uint8_t { Alarm, Interrupt };

        struct WakeEvent {
            WakeReason reason;
            uint32_t generation;  //!< Alarm generation; lets stale alarms be ignored.
        };

        //! State shared by all copies of the clock (and referenced from ISRs).
        struct SharedState {
            gptimer_handle_t timer = nullptr;
            uint32_t res = 0;
            QueueHandle_t wakeQueue = nullptr;
            volatile uint32_t alarmGeneration = 0;
            std::shared_ptr<InterruptHandler<variantType>> handler;  //!< Set only in notification mode.

            ~SharedState() {
                if (handler) {
                    handler->attachNotifier(nullptr, nullptr);
                }
                if (timer) {
                    gptimer_set_alarm_action(timer, nullptr);
                    gptimer_stop(timer);
                    gptimer_disable(timer);
                    gptimer_del_timer(timer);
                }
                if (wakeQueue) {
                    vQueueDelete(wakeQueue);
                }
            }
        };

        std::shared_ptr<SharedState> st;
        uint64_t sleepThreshold;    //!< Polling mode: remaining counts above which the task blocks for a tick.
        uint64_t spinMargin;        //!< Event mode: counts before the deadline at which the alarm fires.
        double rTimeLast;
        std::shared_ptr<Coupled> top_model;
        std::shared_ptr<InterruptHandler<variantType>> ISR_handle;
        bool IE;                    //!< Interrupts enabled (a handler was provided).
        bool eventDriven;           //!< Handler supports notifications.

        //! GPTimer alarm callback (ISR context).
        static bool onAlarm(gptimer_handle_t, const gptimer_alarm_event_data_t*, void* ctx) {
            auto* s = static_cast<SharedState*>(ctx);
            WakeEvent e{WakeReason::Alarm, s->alarmGeneration};
            BaseType_t woken = pdFALSE;
            xQueueSendFromISR(s->wakeQueue, &e, &woken);
            return woken == pdTRUE;  // ask the driver to yield to the woken task
        }

        //! Installed in the handler; called by its notifyClock() from an ISR or a task.
        static void onExternalEvent(void* ctx) {
            auto* s = static_cast<SharedState*>(ctx);
            WakeEvent e{WakeReason::Interrupt, 0};
            if (xPortInIsrContext()) {
                BaseType_t woken = pdFALSE;
                xQueueSendFromISR(s->wakeQueue, &e, &woken);
                if (woken == pdTRUE) {
                    portYIELD_FROM_ISR();
                }
            } else {
                xQueueSend(s->wakeQueue, &e, 0);
            }
            // If the queue is full the event is dropped, which is harmless: the
            // handler's ISRcb() still reports the pending input on the next wake.
        }

        void initTimer() {
            st = std::make_shared<SharedState>();

            st->wakeQueue = xQueueCreate(16, sizeof(WakeEvent));
            configASSERT(st->wakeQueue != nullptr);

            // Zero-initialize and assign fields individually, so the code keeps
            // compiling when ESP-IDF adds, removes or reorders config members.
            gptimer_config_t timer_config = {};
            timer_config.clk_src = GPTIMER_CLK_SRC_DEFAULT;
            timer_config.direction = GPTIMER_COUNT_UP;
            timer_config.resolution_hz = 40 * 1000 * 1000;  // 40 MHz, 1 tick = 25 ns
            timer_config.intr_priority = 0;
            timer_config.flags.intr_shared = true;

            ESP_ERROR_CHECK(gptimer_new_timer(&timer_config, &st->timer));

            // Callbacks must be registered before the timer is enabled.
            gptimer_event_callbacks_t cbs = {};
            cbs.on_alarm = &ESPclock::onAlarm;
            ESP_ERROR_CHECK(gptimer_register_event_callbacks(st->timer, &cbs, st.get()));

            ESP_ERROR_CHECK(gptimer_enable(st->timer));
            ESP_ERROR_CHECK(gptimer_set_raw_count(st->timer, 0));
            ESP_ERROR_CHECK(gptimer_start(st->timer));

            ESP_ERROR_CHECK(gptimer_get_resolution(st->timer, &st->res));

            sleepThreshold = 2ULL * st->res / configTICK_RATE_HZ;
            spinMargin = 20ULL * st->res / 1000000ULL;  // 20 us default
        }

        void setupHandler(std::shared_ptr<InterruptHandler<variantType>> handler) {
            ISR_handle = handler;
            IE = (handler != nullptr);
            eventDriven = IE && handler->usesNotifications();
            if (eventDriven) {
                st->handler = handler;
                handler->attachNotifier(&ESPclock::onExternalEvent, st.get());
            }
        }

        uint64_t readCount() const {
            uint64_t count = 0;
            gptimer_get_raw_count(st->timer, &count);
            return count;
        }

        //! Injects the pending interrupt into the top model's input port.
        void handleInterrupt() {
            auto data = ISR_handle->decodeISR();
            std::visit([&](auto&& value) {
                using ActualType = std::decay_t<decltype(value)>;

                bool isBigPort = std::dynamic_pointer_cast<_BigPort<ActualType>>(top_model->getInPort(data.second)) != nullptr;

                if (isBigPort) {
                    cadmium::BigPort<ActualType> out;
                    cadmium::Component IC("Interrupt Component");
                    out = IC.addOutBigPort<ActualType>("out");
                    out->addMessage(value);

                    if (top_model->getInPort(data.second)->compatible(out)) {
                        top_model->getInPort(data.second)->propagate(out);
                    } else {
                        std::cerr << "[Interrupt Component] Incompatible ports!!" << std::endl;
                    }
                } else {
                    cadmium::Port<ActualType> out;
                    cadmium::Component IC("Interrupt Component");
                    out = IC.addOutPort<ActualType>("out");
                    out->addMessage(value);

                    if (top_model->getInPort(data.second)->compatible(out)) {
                        top_model->getInPort(data.second)->propagate(out);
                    } else {
                        std::cerr << "[Interrupt Component] Incompatible ports!!" << std::endl;
                    }
                }
            }, data.first);
        }

        /**
         * Original polling wait, with tick-sized sleeps when the deadline is far.
         * @return true if an interrupt ended the wait early.
         */
        bool waitPolling(uint64_t targetCount, uint64_t& count) {
            count = readCount();
            while (count < targetCount) {
                if (targetCount - count > sleepThreshold) {
                    vTaskDelay(1);  // block for one tick so the idle task can run
                }

                count = readCount();

                if (ISR_handle->ISRcb()) {
                    handleInterrupt();
                    return true;
                }
            }
            return false;
        }

        /**
         * Blocking wait: woken by the GPTimer alarm or by the handler's notifyClock().
         * @return true if an interrupt ended the wait early.
         */
        bool waitEventDriven(uint64_t targetCount, uint64_t& count) {
            // An input may have arrived while the model was busy between waits.
            if (IE && ISR_handle->ISRcb()) {
                handleInterrupt();
                count = readCount();
                return true;
            }

            const uint64_t wakeCount = (targetCount > spinMargin) ? targetCount - spinMargin : 0;

            count = readCount();
            if (count < wakeCount) {
                // New generation so alarm events left over from earlier waits are ignored.
                const uint32_t generation = st->alarmGeneration + 1;
                st->alarmGeneration = generation;

                gptimer_alarm_config_t alarm = {};
                alarm.alarm_count = wakeCount;
                ESP_ERROR_CHECK(gptimer_set_alarm_action(st->timer, &alarm));

                bool interrupted = false;

                // Re-check after arming: if the count passed wakeCount before the
                // alarm was armed, the alarm would not fire for this deadline.
                if (readCount() < wakeCount) {
                    for (;;) {
                        WakeEvent e;
                        if (xQueueReceive(st->wakeQueue, &e, portMAX_DELAY) != pdTRUE) {
                            continue;
                        }
                        if (e.reason == WakeReason::Alarm) {
                            if (e.generation == generation) {
                                break;  // our deadline
                            }
                            continue;   // stale alarm from an earlier wait
                        }
                        // External notification
                        if (IE && ISR_handle->ISRcb()) {
                            handleInterrupt();
                            interrupted = true;
                            break;
                        }
                        // Spurious or already-consumed notification: keep waiting.
                    }
                }

                gptimer_set_alarm_action(st->timer, nullptr);  // disarm

                if (interrupted) {
                    count = readCount();
                    return true;
                }
            }

            // Final short busy-wait for precise timing.
            do {
                count = readCount();
            } while (count < targetCount);

            return false;
        }

     public:

        //! The empty constructor does not check the accumulated delay jitter.
        ESPclock() : RealTimeClock() {
            initTimer();
            this->top_model = nullptr;
            setupHandler(nullptr);
        }

        [[maybe_unused]] ESPclock(std::shared_ptr<Coupled> model, std::shared_ptr<InterruptHandler<variantType>> handler = nullptr) : RealTimeClock() {
            initTimer();
            this->top_model = model;
            setupHandler(handler);
        }

        /**
         * Sets how long before each deadline the alarm wakes the task; the rest is
         * busy-waited. Larger values improve precision at the cost of CPU time.
         * Only used in event-driven mode. Default: 20 us.
         * @param seconds margin in seconds.
         */
        void setSpinMargin(double seconds) {
            spinMargin = (uint64_t)(seconds * (double)st->res);
        }

        /**
         * Starts the real-time clock.
         * @param timeLast initial simulation time.
         */
        void start(double timeLast) override {
            RealTimeClock::start(timeLast);
            rTimeLast = (double)readCount() / (double)st->res;
        }

        /**
         * Stops the real-time clock.
         * @param timeLast last simulation time.
         */
        void stop(double timeLast) override {
            rTimeLast = (double)readCount() / (double)st->res;
            RealTimeClock::stop(timeLast);
        }

        /**
         * Waits until the next simulation time or until an external event happens.
         *
         * @param timeNext next simulation time (in seconds) for an internal transition.
         * @return next simulation time (in seconds). Return value must be less than or equal to timeNext.
         * */
        double waitUntil(double timeNext) override {
            auto duration = timeNext - vTimeLast;
            rTimeLast += duration;

            // Convert the deadline to raw timer counts once, so waiting only does
            // integer comparisons (the ESP32-S3 has no double-precision FPU).
            const uint64_t targetCount = (uint64_t)(rTimeLast * (double)st->res);

            uint64_t count = 0;
            bool interrupted = (IE && !eventDriven)
                ? waitPolling(targetCount, count)
                : waitEventDriven(targetCount, count);

            double timeNow = (double)count / (double)st->res;

            if (interrupted) {
                rTimeLast = timeNow;
            }

#ifdef DEBUG_DELAY
            ESP_LOGI("ESPclock", "[DELAY] %f us", (timeNow - rTimeLast) * 1000 * 1000);
#endif
            return RealTimeClock::waitUntil(std::min(timeNext, timeNow));
        }
    };
}

#endif // CADMIUM_SIMULATION_RT_CLOCK_ESP_HPP
