#pragma once

#include <cstdint>

#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/core/constant.h"
#include "usbipdcpp/core/transfer/TransferResponder.h"
#include "usbipdcpp/transport/dcd/DcdGadget.h"

namespace usbipdcpp::test {

/**
 * @brief 只接收完成、不关心内容的会话桩
 *
 * 部分设备只在“有会话”时才启动调度器等逻辑，测试只需要一个合法的
 * TransferResponder 把 on_new_connection 走通。
 */
class StubResponder final : public TransferResponder {
public:
    void submit(TransferCompletion &&) override {
    }

    void stop_transfer() override {
    }
};

/**
 * @brief 向 DCD 投递一个控制请求并让 USB 任务处理完
 * @param gadget DCD 设备
 * @param request_type bmRequestType
 * @param request bRequest
 * @param value wValue
 * @param index wIndex
 * @param length wLength
 */
inline void post_standard_setup(dcd::DcdGadget &gadget, std::uint8_t request_type, std::uint8_t request,
                                std::uint16_t value, std::uint16_t index, std::uint16_t length = 0) {
    SetupPacket setup{
            .request_type = request_type,
            .request = request,
            .value = value,
            .index = index,
            .length = length,
    };
    const auto bytes = setup.to_bytes();
    gadget.post_setup(bytes.data());
    gadget.poll();
}

/**
 * @brief 完成 SET_CONFIGURATION(1)
 * @param gadget DCD 设备
 */
inline void configure(dcd::DcdGadget &gadget) {
    post_standard_setup(gadget, 0x00, static_cast<std::uint8_t>(StandardRequest::SetConfiguration), 1, 0);
}

/**
 * @brief 完成 SET_INTERFACE 切换 alt setting
 * @param gadget DCD 设备
 * @param index 接口号
 * @param alt 备用设置号
 */
inline void select_alt(dcd::DcdGadget &gadget, std::uint16_t index, std::uint16_t alt) {
    post_standard_setup(gadget, 0x01, static_cast<std::uint8_t>(StandardRequest::SetInterface), alt, index);
}

} // namespace usbipdcpp::test
