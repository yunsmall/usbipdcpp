#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "usbipdcpp/core/Device.h"

namespace usbipdcpp::raw_gadget::detail {

/**
 * @brief raw-gadget 数据端点的运行时状态表
 *
 * 每个已启用的 UDC 端点一条记录及其 worker 线程；数据面 worker 与
 * 配置变更（SET_CONFIGURATION/SET_INTERFACE）都只通过本表查找和管理端点。
 */
class GadgetEndpointTable {
public:
    /// 一个已启用的 UDC 数据端点及其 worker
    struct EndpointRuntime {
        UsbEndpoint endpoint;
        std::uint8_t interface_number = 0;
        int handle = -1;
        std::atomic<bool> stop{false};
        std::mutex halt_mutex;
        std::condition_variable halt_cv;
        bool halted = false;
        std::thread worker;
    };

    using List = std::vector<std::unique_ptr<EndpointRuntime>>;

    [[nodiscard]] List &all() noexcept {
        return endpoints_;
    }

    [[nodiscard]] const List &all() const noexcept {
        return endpoints_;
    }

    void push_back(std::unique_ptr<EndpointRuntime> runtime) {
        endpoints_.push_back(std::move(runtime));
    }

    [[nodiscard]] EndpointRuntime *find_by_address(std::uint8_t address) noexcept {
        for (auto &runtime: endpoints_) {
            if (runtime->endpoint.address == address) {
                return runtime.get();
            }
        }
        return nullptr;
    }

private:
    List endpoints_;
};

} // namespace usbipdcpp::raw_gadget::detail
