#pragma once

#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>

namespace usbipdcpp {
struct UsbDevice;
class UrbExecutor;
}

namespace usbipdcpp::usbip::detail {

/**
 * @brief 当前会话导入的设备与 handler
 *
 * 导入阶段用 with_unique/with_shared 保护跨线程可见的状态；传输阶段按
 * 原 Session 的单线程约定直接通过引用读取，避免每包加锁。
 */
class ImportedDeviceState {
public:
    /**
     * @brief 登记导入设备（导入阶段持锁写入）
     */
    void assign(const std::string &id, std::shared_ptr<UsbDevice> device,
                std::shared_ptr<UrbExecutor> handler);

    /**
     * @brief 持读锁访问导入状态
     * @param fn 回调参数为 id、device、handler 引用
     */
    template<typename Fn>
    void with_shared(Fn &&fn) const {
        std::shared_lock lock(mutex_);
        fn(id_, device_, handler_);
    }

    [[nodiscard]] const std::optional<std::string> &id() const noexcept {
        return id_;
    }

    [[nodiscard]] const std::shared_ptr<UsbDevice> &device() const noexcept {
        return device_;
    }

    [[nodiscard]] const std::shared_ptr<UrbExecutor> &handler() const noexcept {
        return handler_;
    }

    /// 打开失败：清空 id/device/handler
    void reset_all();

    /// 连接结束：清空 id/device，保留 handler 供收尾/生命周期顺序
    void reset_connection();

private:
    mutable std::shared_mutex mutex_;
    std::optional<std::string> id_;
    std::shared_ptr<UsbDevice> device_;
    std::shared_ptr<UrbExecutor> handler_;
};

} // namespace usbipdcpp::usbip::detail
