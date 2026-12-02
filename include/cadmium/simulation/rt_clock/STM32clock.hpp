/**
 * Bare-metal real-time clock for STM32L4 microcontrollers (e.g. STM32L4S5).
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2023-present Sasisekhar Mangalam Govind
 * ARSLab - Carleton University
 *
 * No RTOS required: only the CMSIS device header.
 *
 * How it works
 *  - A 32-bit general-purpose timer (TIM2 by default) free-runs at the timer
 *    input clock. Its overflow interrupt extends the count to 64 bits.
 *  - To wait, the clock arms the timer's compare channel 1 for the deadline
 *    and puts the core to sleep with WFI. Any interrupt wakes it: the compare
 *    match (deadline), a timer overflow, an input reported by the interrupt
 *    handler's notifyClock(), or anything else in your system (e.g. SysTick).
 *    After every wake-up the clock re-checks its conditions and goes back to
 *    sleep if nothing relevant happened.
 *  - The alarm fires slightly early (see setSpinMargin) and the last
 *    microseconds are busy-waited for precision. setSpinMargin(0) removes
 *    the busy wait completely.
 *
 * Required setup (once per program)
 *  1. Configure the system clock as usual (CubeMX/HAL does this). If you change
 *     clocks without HAL, call SystemCoreClockUpdate() before creating a clock.
 *  2. In exactly ONE .cpp file, at namespace scope, add:
 *         CADMIUM_STM32CLOCK_IRQ_HANDLER()
 *     This defines TIM2_IRQHandler (or TIM5_IRQHandler, see below). Make sure
 *     nothing else in the project (e.g. CubeMX's stm32l4xx_it.c or the HAL
 *     timebase) uses the same timer or defines the same handler.
 *
 * Using TIM5 instead of TIM2: before including this header, define
 *     #define CADMIUM_STM32CLOCK_USE_TIM5
 *
 * Interrupt handlers
 *  - Handlers with usesNotifications() == true must call notifyClock() from
 *    their ISR; the clock then sleeps until woken.
 *  - Handlers with usesNotifications() == false (original behaviour) are
 *    polled continuously while waiting, exactly as before.
 */

#ifndef CADMIUM_SIMULATION_RT_CLOCK_STM32_HPP
#define CADMIUM_SIMULATION_RT_CLOCK_STM32_HPP

#include "stm32l4xx.h"
#include "rt_clock.hpp"
#include "../../exception.hpp"
#include "interrupt_handler.hpp"
#include <algorithm>
#include <cstdint>
#include <iostream>
#include <memory>
#include <variant>
#ifdef DEBUG_DELAY
#include <cstdio>
#endif

#ifdef CADMIUM_STM32CLOCK_USE_TIM5
    #define CADMIUM_STM32CLOCK_TIM          TIM5
    #define CADMIUM_STM32CLOCK_IRQn         TIM5_IRQn
    #define CADMIUM_STM32CLOCK_RCC_EN       RCC_APB1ENR1_TIM5EN
    #define CADMIUM_STM32CLOCK_IRQ_NAME     TIM5_IRQHandler
#else
    #define CADMIUM_STM32CLOCK_TIM          TIM2
    #define CADMIUM_STM32CLOCK_IRQn         TIM2_IRQn
    #define CADMIUM_STM32CLOCK_RCC_EN       RCC_APB1ENR1_TIM2EN
    #define CADMIUM_STM32CLOCK_IRQ_NAME     TIM2_IRQHandler
#endif

#ifndef CADMIUM_STM32CLOCK_IRQ_PRIORITY
    #define CADMIUM_STM32CLOCK_IRQ_PRIORITY 0  //!< NVIC priority of the timer interrupt (0 = highest).
#endif

namespace cadmium {
    namespace stm32clock_detail {
        // State shared by every STM32clock object and the timer ISR. There is one
        // hardware timer, so there is one copy of this state (C++17 inline variables).
        inline volatile uint32_t overflowCount = 0;  //!< Upper 32 bits of the 64-bit count.
        inline volatile bool externalPending = false; //!< Set by notifyClock().
        inline bool initialized = false;
        inline uint32_t resolution = 0;              //!< Timer counts per second.
        inline int notifyContext = 0;                //!< Non-null dummy context for the notifier.

        //! Timer interrupt body. Called from the handler defined by CADMIUM_STM32CLOCK_IRQ_HANDLER().
        inline void timerIrq() {
            TIM_TypeDef* tim = CADMIUM_STM32CLOCK_TIM;
            const uint32_t sr = tim->SR;
            if (sr & TIM_SR_UIF) {
                tim->SR = ~TIM_SR_UIF;               // flags are cleared by writing 0
                overflowCount = overflowCount + 1;
            }
            if (sr & TIM_SR_CC1IF) {
                tim->SR = ~TIM_SR_CC1IF;
                tim->DIER &= ~TIM_DIER_CC1IE;        // one-shot alarm: waking the core is all it does
            }
        }

        //! Installed in notification-mode handlers; runs inside their ISR.
        inline void notify(void*) {
            externalPending = true;
        }

        //! 64-bit timer count. Interrupts must be disabled by the caller.
        inline uint64_t readCountLocked() {
            TIM_TypeDef* tim = CADMIUM_STM32CLOCK_TIM;
            uint32_t hi = overflowCount;
            const uint32_t lo = tim->CNT;
            // An overflow may have happened that the ISR hasn't counted yet.
            if ((tim->SR & TIM_SR_UIF) && lo < 0x80000000u) {
                hi++;
            }
            return ((uint64_t)hi << 32) | lo;
        }

        //! 64-bit timer count, safe to call with interrupts enabled.
        inline uint64_t readCount() {
            const uint32_t primask = __get_PRIMASK();
            __disable_irq();
            const uint64_t count = readCountLocked();
            __set_PRIMASK(primask);
            return count;
        }

        //! Disarms the compare alarm. Interrupts must be disabled by the caller.
        inline void disarmLocked() {
            TIM_TypeDef* tim = CADMIUM_STM32CLOCK_TIM;
            tim->DIER &= ~TIM_DIER_CC1IE;
            tim->SR = ~TIM_SR_CC1IF;
        }

        //! Input clock of the timer, from SystemCoreClock (HCLK) and the APB1 prescaler.
        inline uint32_t timerInputClock() {
            const uint32_t ppre1 = (RCC->CFGR & RCC_CFGR_PPRE1) >> RCC_CFGR_PPRE1_Pos;
            const uint32_t pclk1 = SystemCoreClock >> APBPrescTable[ppre1];
            // Timer clocks run at 2x PCLK1 whenever the APB1 prescaler is not 1.
            return (ppre1 < 4) ? pclk1 : pclk1 * 2;
        }

        inline void initTimer() {
            if (initialized) {
                return;  // shared by all clocks; configure once
            }
            TIM_TypeDef* tim = CADMIUM_STM32CLOCK_TIM;

            RCC->APB1ENR1 |= CADMIUM_STM32CLOCK_RCC_EN;
            (void)RCC->APB1ENR1;                     // read back: wait for the clock to be enabled

            tim->CR1 = 0;
            tim->DIER = 0;
            tim->PSC = 0;                            // count at the full timer clock
            tim->ARR = 0xFFFFFFFFu;
            tim->CCMR1 = 0;                          // channel 1: output compare, frozen (no pin)
            tim->CCER = 0;
            tim->CNT = 0;
            tim->EGR = TIM_EGR_UG;                   // load PSC/ARR now
            tim->SR = 0;                             // UG set UIF; clear everything

            overflowCount = 0;
            externalPending = false;
            resolution = timerInputClock();

            tim->DIER = TIM_DIER_UIE;
            NVIC_SetPriority(CADMIUM_STM32CLOCK_IRQn, CADMIUM_STM32CLOCK_IRQ_PRIORITY);
            NVIC_ClearPendingIRQ(CADMIUM_STM32CLOCK_IRQn);
            NVIC_EnableIRQ(CADMIUM_STM32CLOCK_IRQn);

            tim->CR1 = TIM_CR1_CEN;
            initialized = true;
        }
    }

    /**
     * Bare-metal real-time clock for STM32L4, event-driven via timer compare + WFI.
     * @tparam T Kept for interface compatibility with the other clocks.
     * @tparam variantType Variant of value types the interrupt handler can deliver.
     */
    template<typename T = double, typename variantType = std::variant<int64_t>>
    class STM32clock : RealTimeClock {
    private:
        uint64_t spinMargin;        //!< Counts before the deadline at which the alarm fires.
        double rTimeLast;
        std::shared_ptr<Coupled> top_model;
        std::shared_ptr<InterruptHandler<variantType>> ISR_handle;
        bool IE;                    //!< Interrupts enabled (a handler was provided).
        bool eventDriven;           //!< Handler supports notifications.

        void init() {
            stm32clock_detail::initTimer();
            // Wake-up from WFI in Sleep mode takes well under a microsecond on a
            // Cortex-M4, so a small default margin is enough.
            spinMargin = 2ULL * stm32clock_detail::resolution / 1000000ULL;  // 2 us
            rTimeLast = 0;
        }

        void setupHandler(std::shared_ptr<InterruptHandler<variantType>> handler) {
            ISR_handle = handler;
            IE = (handler != nullptr);
            eventDriven = IE && handler->usesNotifications();
            if (eventDriven) {
                handler->attachNotifier(&stm32clock_detail::notify, &stm32clock_detail::notifyContext);
            }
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
         * Original polling wait for handlers that don't use notifications.
         * @return true if an interrupt ended the wait early.
         */
        bool waitPolling(uint64_t targetCount, uint64_t& count) {
            count = stm32clock_detail::readCount();
            while (count < targetCount) {
                count = stm32clock_detail::readCount();
                if (ISR_handle->ISRcb()) {
                    handleInterrupt();
                    return true;
                }
            }
            return false;
        }

        /**
         * Sleeps with WFI until the deadline or a notification from the handler.
         * @return true if an interrupt ended the wait early.
         */
        bool waitEventDriven(uint64_t targetCount, uint64_t& count) {
            using namespace stm32clock_detail;
            TIM_TypeDef* tim = CADMIUM_STM32CLOCK_TIM;

            const uint64_t wakeCount = (targetCount > spinMargin) ? targetCount - spinMargin : 0;

            for (;;) {
                const uint32_t primask = __get_PRIMASK();
                __disable_irq();

                // Input reported (possibly while the model was busy between waits).
                if (IE && externalPending) {
                    externalPending = false;
                    disarmLocked();
                    __set_PRIMASK(primask);
                    if (ISR_handle->ISRcb()) {
                        handleInterrupt();
                        count = readCount();
                        return true;
                    }
                    continue;  // already consumed or spurious: keep waiting
                }

                count = readCountLocked();
                if (count >= wakeCount) {
                    disarmLocked();
                    __set_PRIMASK(primask);
                    break;
                }

                // The compare channel only sees the low 32 bits, so arm it only once
                // the deadline is in the current overflow period. Until then, the
                // overflow interrupt wakes the loop to re-check.
                if ((uint32_t)(wakeCount >> 32) == (uint32_t)(count >> 32)) {
                    tim->CCR1 = (uint32_t)wakeCount;
                    tim->SR = ~TIM_SR_CC1IF;
                    tim->DIER |= TIM_DIER_CC1IE;

                    // If the counter passed the compare value while arming, the
                    // match would never fire, so check again.
                    count = readCountLocked();
                    if (count >= wakeCount) {
                        disarmLocked();
                        __set_PRIMASK(primask);
                        break;
                    }
                }

                // With interrupts masked, WFI still wakes on a pending interrupt, so
                // nothing that happened after the checks above can be missed.
                __DSB();
                __WFI();
                __set_PRIMASK(primask);  // pending ISRs run here
            }

            // Final short busy-wait for precise timing.
            do {
                count = readCount();
            } while (count < targetCount);

            return false;
        }

     public:

        //! The empty constructor does not check the accumulated delay jitter.
        STM32clock() : RealTimeClock() {
            init();
            this->top_model = nullptr;
            setupHandler(nullptr);
        }

        [[maybe_unused]] STM32clock(std::shared_ptr<Coupled> model, std::shared_ptr<InterruptHandler<variantType>> handler = nullptr) : RealTimeClock() {
            init();
            this->top_model = model;
            setupHandler(handler);
        }

        /**
         * Sets how long before each deadline the core wakes up; the rest is
         * busy-waited. 0 disables busy-waiting (slightly later, less precise wake-ups).
         * Only used in event-driven mode. Default: 2 us.
         * @param seconds margin in seconds.
         */
        void setSpinMargin(double seconds) {
            spinMargin = (uint64_t)(seconds * (double)stm32clock_detail::resolution);
        }

        /**
         * Starts the real-time clock.
         * @param timeLast initial simulation time.
         */
        void start(double timeLast) override {
            RealTimeClock::start(timeLast);
            rTimeLast = (double)stm32clock_detail::readCount() / (double)stm32clock_detail::resolution;
        }

        /**
         * Stops the real-time clock.
         * @param timeLast last simulation time.
         */
        void stop(double timeLast) override {
            rTimeLast = (double)stm32clock_detail::readCount() / (double)stm32clock_detail::resolution;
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
            // integer comparisons (the Cortex-M4 FPU is single-precision only).
            const uint64_t targetCount = (uint64_t)(rTimeLast * (double)stm32clock_detail::resolution);

            uint64_t count = 0;
            bool interrupted = (IE && !eventDriven)
                ? waitPolling(targetCount, count)
                : waitEventDriven(targetCount, count);

            double timeNow = (double)count / (double)stm32clock_detail::resolution;

            if (interrupted) {
                rTimeLast = timeNow;
            }

#ifdef DEBUG_DELAY
            std::printf("[STM32clock] [DELAY] %f us\n", (timeNow - rTimeLast) * 1000 * 1000);
#endif
            return RealTimeClock::waitUntil(std::min(timeNext, timeNow));
        }
    };
}

//! Place once, at namespace scope, in exactly one .cpp file.
#define CADMIUM_STM32CLOCK_IRQ_HANDLER() \
    extern "C" void CADMIUM_STM32CLOCK_IRQ_NAME(void) { cadmium::stm32clock_detail::timerIrq(); }

#endif // CADMIUM_SIMULATION_RT_CLOCK_STM32_HPP
