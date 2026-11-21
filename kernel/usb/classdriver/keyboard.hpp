/**
 * @file usb/classdriver/keyboard.hpp
 *
 * HID keyboard class driver.
 */

#pragma once

#include <functional>
#include "usb/classdriver/hid.hpp"

namespace usb {
  class HIDKeyboardDriver : public HIDBaseDriver {
   public:
    HIDKeyboardDriver(Device* dev, int interface_index);

    void* operator new(size_t size);
    void operator delete(void* ptr) noexcept;

    Error OnDataReceived() override;

    using ObserverType = void (uint8_t modifier, uint8_t keycode, bool press);
    void SubscribeKeyPush(std::function<ObserverType> observer);
    static std::function<ObserverType> default_observer;

   private:
    std::array<std::function<ObserverType>, 4> observers_;
    int num_observers_ = 0;

    void NotifyKeyPush(uint8_t modifier, uint8_t keycode, bool press);
  };

  /** @brief 最後に受信したキーボードレポートの修飾キー状態(bit0 LCtrl, bit1 LShift, bit4 RCtrl, bit5 RShift ...) */
  extern volatile uint8_t g_keyboard_modifier;
}
