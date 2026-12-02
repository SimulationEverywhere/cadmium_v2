/**
 * Interrupt Component Handler for the real time clock.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2025-present Sasisekhar Mangalam Govind
 * ARSLab - Carleton University
 */

#ifndef INTERRUPT_HANDLER_HPP
#define INTERRUPT_HANDLER_HPP

#include <string>
#include <utility>

namespace cadmium {

    /**
     * The interrupt handler abstract class. Override this class to enable
     * asynchronous inputs in your model.
     *
     * Two modes are supported:
     *
     *  - Polling (default, original behaviour): the clock repeatedly calls
     *    ISRcb() while waiting. Override ISRcb() and decodeISR() only.
     *
     *  - Notification (opt-in): override usesNotifications() to return true,
     *    and call notifyClock() from your ISR (or from any task) whenever an
     *    input arrives. The clock then blocks instead of polling, wakes as soon
     *    as notifyClock() is called, and only then calls ISRcb() / decodeISR()
     *    from the simulation task. ISRcb() and decodeISR() keep exactly the
     *    same meaning in both modes.
     *
     * This class has no platform dependencies; how the clock wakes up is
     * entirely the clock's business.
     */
    template<typename variantType>
    class InterruptHandler {
     public:
        //! Signature of the wake-up function a clock installs via attachNotifier().
        using NotifyFn = void (*)(void* context);

        InterruptHandler() {}

        virtual ~InterruptHandler() = default;

        /**
         * This function must be overriden to return true when an input arrives.
         * This function is called within the clock to check for the arrival of an input.
         *
         * @return true if an input has arrived
         */
        virtual bool ISRcb() = 0;

        /**
         * This method must be overriden to obtain the value of the input, and convert it
         * to a format understandable by your model.
         *
         * @return std::pair<data to be injected(must be std::variant<>), string id of the input port>
         */
        virtual std::pair<variantType, std::string> decodeISR() = 0;

        /**
         * Override to return true if this handler calls notifyClock() whenever an
         * input arrives. Clocks that support notifications will then stop polling.
         * Defaults to false so existing handlers keep working unchanged.
         */
        virtual bool usesNotifications() const { return false; }

        /**
         * Called by the clock to install its wake-up function. Users normally
         * never call this. Passing nullptr detaches the clock.
         */
        void attachNotifier(NotifyFn fn, void* context) {
            // Order the writes so an ISR running concurrently never sees a
            // valid function paired with a null context.
            if (fn == nullptr) {
                notifyFn = nullptr;
                notifyContext = nullptr;
            } else {
                notifyContext = context;
                notifyFn = fn;
            }
        }

     protected:
        /**
         * Call this from your ISR (or a task) when an input arrives, after you have
         * stored whatever ISRcb()/decodeISR() need. Safe to call before a clock is
         * attached (it does nothing then). Keep the ISR itself short: the clock
         * calls ISRcb() and decodeISR() later, from the simulation task.
         */
        void notifyClock() {
            NotifyFn fn = notifyFn;
            void* context = notifyContext;
            if (fn != nullptr && context != nullptr) {
                fn(context);
            }
        }

     private:
        NotifyFn volatile notifyFn = nullptr;
        void* volatile notifyContext = nullptr;
    };
}

#endif
