#include "GadgetPendingTable.h"

#include <algorithm>

#include <spdlog/spdlog.h>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/handler/UrbExecutor.h"

namespace usbipdcpp::raw_gadget::detail {

GadgetPendingTable::PendingCompletion *GadgetPendingTable::register_pending(
        std::uint32_t id, std::uint8_t endpoint, const std::atomic<bool> &stopping,
        const std::atomic<bool> *runtime_stop) {
    std::lock_guard lock(pending_mutex_);
    if (stopping.load(std::memory_order_acquire) ||
        (runtime_stop && runtime_stop->load(std::memory_order_acquire))) {
        return nullptr;
    }
    auto *slot = pending_slots_.at(endpoint);
    if (slot == nullptr) {
        SPDLOG_ERROR("raw-gadget: 非法端点地址 0x{:02x}", endpoint);
        return nullptr;
    }
    auto &pending = *slot;
    if (pending.active) {
        // 每个端点同时只允许一笔在途；出现重叠说明 worker 状态机写错了
        SPDLOG_ERROR("raw-gadget: 端点 0x{:02x} 已有在途请求", endpoint);
        return nullptr;
    }
    pending.id = id;
    pending.endpoint = endpoint;
    pending.done = false;
    pending.aborted = false;
    pending.active = true;
    return &pending;
}

void GadgetPendingTable::remove_pending(PendingCompletion &pending) {
    std::lock_guard lock(pending_mutex_);
    pending.active = false;
}

bool GadgetPendingTable::wait_completion(PendingCompletion &pending, TransferCompletion &completion) {
    std::unique_lock lock(pending_mutex_);
    pending.cv.wait(lock, [&pending] { return pending.done || pending.aborted; });
    pending.active = false;
    if (!pending.done) {
        return false;
    }
    completion = std::move(pending.completion);
    return true;
}

void GadgetPendingTable::abort_pending(const std::vector<std::uint8_t> &endpoints, UsbDevice *device) {
    std::vector<std::uint32_t> ids;
    {
        std::lock_guard lock(pending_mutex_);
        for (auto &pending: pending_slots_.slots()) {
            if (!pending.active) {
                continue;
            }
            const bool match = endpoints.empty() ||
                               std::find(endpoints.begin(), endpoints.end(), pending.endpoint) !=
                                       endpoints.end();
            if (!match) {
                continue;
            }
            ids.push_back(pending.id);
            pending.aborted = true;
            pending.active = false;
            pending.cv.notify_all();
        }
    }
    // 让设备侧把还挂在通道里的合成 IN 请求撤掉（同步取消，不会再产生完成）。
    // 必须在释放 pending_mutex_ 后调用：取消可能同步回到 on_completion。
    if (!ids.empty() && device && device->handler) {
        for (auto id: ids) {
            device->handler->cancel_transfer(id, 0);
        }
    }
}

void GadgetPendingTable::on_completion(TransferCompletion &&completion) {
    std::lock_guard lock(pending_mutex_);
    for (auto &pending: pending_slots_.slots()) {
        if (!pending.active || pending.id != completion.id) {
            continue;
        }
        pending.completion = std::move(completion);
        pending.done = true;
        pending.active = false;
        pending.cv.notify_one();
        return;
    }
    // OUT 端点没有等待者：数据阶段主机已经 ACK，状态无法再回报；
    // 控制/IN 的完成在等待方取消后到达也走这里
    if (completion.status != 0) {
        SPDLOG_TRACE("丢弃无人等待的完成 id={} status={}", completion.id,
                     static_cast<std::int32_t>(completion.status));
    }
}

} // namespace usbipdcpp::raw_gadget::detail
