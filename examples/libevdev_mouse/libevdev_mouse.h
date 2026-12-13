#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <span>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/device/devices/HidVirtualInterfaceHandler.h"

namespace usbipdcpp {

/**
 * @brief libevdev 鼠标接口：把 libevdev 事件翻译成 5 按钮 + 滚轮报告
 */
class LibevdevMouseInterfaceHandler final : public device::HidVirtualInterfaceHandler {
public:
    explicit LibevdevMouseInterfaceHandler(UsbInterface &interface);

    static UsbInterface make_interface(std::uint8_t in_ep = 0x81);

    struct State {
        bool left_pressed = false;
        bool right_pressed = false;
        bool middle_pressed = false;
        bool side_pressed = false;
        bool extra_pressed = false;

        std::int8_t wheel_vertical = 0;
        std::int8_t move_horizontal = 0;
        std::int8_t move_vertical = 0;
    };

    /**
     * @brief 在状态锁内修改状态，然后通知主机可以取报告
     * @param update 修改 State 的回调
     */
    template<typename F>
    void update_state(F &&update) {
        {
            std::lock_guard lock(state_mutex_);
            update(current_state);
        }
        mark_dirty();
    }

    [[nodiscard]] State get_state() const {
        std::lock_guard lock(state_mutex_);
        return current_state;
    }

protected:
    std::size_t fill_report(std::span<std::uint8_t> buffer) override;

private:
    State current_state;
    static const std::array<std::uint8_t, 62> report_descriptor_;
};

} // namespace usbipdcpp
