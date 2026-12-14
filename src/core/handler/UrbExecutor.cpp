#include "usbipdcpp/core/handler/UrbExecutor.h"

#include <algorithm>
#include <cstring>

#include <spdlog/spdlog.h>

#include "usbipdcpp/core/Interface.h"
#include "usbipdcpp/core/constant.h"
#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/transfer/TransferResponder.h"
#include "usbipdcpp/core/type.h"
#include "usbipdcpp/core/handler/InterfaceHandler.h"

using namespace usbipdcpp;

void UrbExecutor::trigger_session_stop() {
    std::lock_guard lock(session_mutex_);
    if (responder)[[likely]] {
        responder->stop_transfer();
    }
}

void UrbExecutor::submit_urb(const TransferRequest &request, UsbEndpoint ep, std::span<std::byte> storage,
                                   std::span<const std::byte> payload, bool payload_preplaced,
                                   std::span<const IsoPacketDescriptor> iso_descriptors,
                                   usbipdcpp::error_code &ec) {
    // 必须用端点对应的 leaf operator 分配：路由层 op 只负责把请求转到 leaf，
    // 后续的 transfer_buffer / payload_offset 等数据接口也必须在同一个 leaf 上调用
    auto *routing_op = transfer_operator();
    auto *op = routing_op->get_operator_for_ep(request.endpoint);
    void *raw = op->alloc_transfer_handle(request, storage);
    if (!raw) {
        ec = std::make_error_code(std::errc::no_buffer_space);
        return;
    }
    TransferHandle transfer(raw, op);

    if (!payload.empty()) {
        auto buffer = op->transfer_buffer(raw);
        const auto offset = op->payload_offset(raw, payload.size());
        if (buffer.size() < offset + payload.size()) [[unlikely]] {
            ec = std::make_error_code(std::errc::no_buffer_space);
            return;
        }
        auto *dst = buffer.data() + offset;
        // 调用方（如 raw-gadget）可能已经把 payload 收进 storage 指向的端点缓冲，
        // 此时目标地址就是 payload 本身，跳过拷贝；其他传输走普通 memcpy
        const bool already_there = payload_preplaced && dst == payload.data();
        if (!already_there) {
            std::memcpy(dst, payload.data(), payload.size());
        }
        // 先记录实际长度（OUT 短包时 Generic 会收缩内部缓冲），再通知存储后端
        // 把数据交给 CBW/数据阶段状态机
        op->set_actual_length(raw, payload.size());
        op->payload_received(raw, payload.size());
    }

    // 描述符非法时整笔请求拒绝，避免传输层按错误的 offset/length 越界读写
    for (std::size_t i = 0; i < iso_descriptors.size(); ++i) {
        if (!op->set_iso_descriptor(raw, static_cast<int>(i), iso_descriptors[i])) {
            ec = std::make_error_code(std::errc::invalid_argument);
            return;
        }
    }

    // 记录“描述符是否由传输层提供”：空 span 与“合法的全零长度包”必须区分，
    // 桥要据此决定是否按端点最大包长推导包布局
    TransferRequest effective_request = request;
    effective_request.iso_descriptors_provided = !iso_descriptors.empty();
    receive_urb(effective_request, std::move(transfer), ep, ec);
}
