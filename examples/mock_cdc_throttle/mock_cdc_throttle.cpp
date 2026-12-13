#include "mock_cdc_throttle.h"

#include <chrono>
#include <string>
#include <thread>

#include <spdlog/spdlog.h>

using namespace usbipdcpp;
using namespace usbipdcpp::device;

ThrottleCdcAcmDataInterfaceHandler::ThrottleCdcAcmDataInterfaceHandler(
        usbipdcpp::UsbInterface &interface, std::uint32_t limit_bytes,
        std::uint32_t window_ms) :
    CdcAcmDataInterfaceHandler(interface), limit_bytes(limit_bytes), window_ms(window_ms),
    out_ep_(interface.endpoints.front()[1].address) {
    if (this->limit_bytes == 0) {
        this->limit_bytes = 1;
    }
}

void ThrottleCdcAcmDataInterfaceHandler::on_connection() {
    {
        std::lock_guard lock(state_mutex);
        received_in_window = 0;
        ones_count = 0;
        throttling = false;
    }

    // 周期上报线程：每 window_ms/2 毫秒把累计 '1' 计数以「数字\n」发回主机
    report_timer = std::jthread([this](std::stop_token st) {
        const auto report_interval = std::chrono::milliseconds(this->window_ms / 2);
        while (!st.stop_requested()) {
            auto deadline = std::chrono::steady_clock::now() + report_interval;
            while (!st.stop_requested() && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            if (st.stop_requested()) {
                break;
            }
            std::size_t count;
            {
                std::lock_guard lock(state_mutex);
                count = ones_count;
            }
            std::string msg = std::to_string(count) + "\n";
            send_data(std::string_view(msg));
            SPDLOG_INFO("上报 '1' 计数：{}", msg);
        }
    });
}

bool ThrottleCdcAcmDataInterfaceHandler::on_data_received(std::span<const std::uint8_t> data) {
    bool start_throttle = false;
    {
        std::lock_guard lock(state_mutex);
        if (throttling) {
            // can_receive 应该已经拦住了；这里兜底，不计入统计
            return true;
        }
        for (std::uint8_t b: data) {
            if (b == static_cast<std::uint8_t>('1')) {
                ++ones_count;
            }
        }
        received_in_window += data.size();
        if (received_in_window >= limit_bytes) {
            received_in_window = 0;
            throttling = true;
            start_throttle = true;
        }
    }
    if (start_throttle) {
        SPDLOG_INFO("窗口已收满 {} 字节，暂停接收 {} ms（OUT NAK）", limit_bytes, window_ms);
        arm_throttle_timer();
    }
    return true;
}

bool ThrottleCdcAcmDataInterfaceHandler::can_receive(std::uint8_t address, std::size_t length) const {
    if (address != out_ep_) {
        return true;
    }
    std::lock_guard lock(state_mutex);
    // 限流窗口没打开时还要看基类的接收环形缓冲：零堆构建下缓冲放不下
    // 整笔时同样要 NAK（USB 2.0 §8.5.1），否则数据会被截断
    return !throttling && CdcAcmDataInterfaceHandler::can_receive(address, length);
}

void ThrottleCdcAcmDataInterfaceHandler::arm_throttle_timer() {
    throttle_timer = std::jthread([this](std::stop_token st) {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(window_ms);
        while (!st.stop_requested() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (st.stop_requested()) {
            return;
        }
        {
            std::lock_guard lock(state_mutex);
            throttling = false;
        }
        SPDLOG_INFO("限流结束，恢复接收");
        // 唤醒适配器，把 NAK 期间挂起的 OUT 请求投递进来
        notify_out_ready(out_ep_);
    });
}

void ThrottleCdcAcmDataInterfaceHandler::on_disconnection() {
    if (throttle_timer.joinable()) {
        throttle_timer.request_stop();
        throttle_timer.join();
    }
    if (report_timer.joinable()) {
        report_timer.request_stop();
        report_timer.join();
    }
    {
        std::lock_guard lock(state_mutex);
        throttling = false;
        received_in_window = 0;
    }
}

bool ThrottleCdcAcmDataInterfaceHandler::is_throttling() const {
    std::lock_guard lock(state_mutex);
    return throttling;
}
