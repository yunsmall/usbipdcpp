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
 * 导入阶段写由 assign/reset_* 持有独占锁、读用 with_shared 持读锁保护跨线程
 * 可见的状态；传输阶段按原 Session 的单线程约定直接通过引用/无锁 getter 读取，
 * 避免每包加锁——因此这些无锁 getter 不能在导入阶段并发调用。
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

    /**
     * @brief 无锁读取 busid（仅传输阶段单线程使用）
     * @return busid 可选值引用
     */
    [[nodiscard]] const std::optional<std::string> &id() const noexcept {
        return id_;
    }

    /**
     * @brief 无锁读取导入设备（仅传输阶段单线程使用）
     * @return 设备 shared_ptr 引用
     */
    [[nodiscard]] const std::shared_ptr<UsbDevice> &device() const noexcept {
        return device_;
    }

    /**
     * @brief 无锁读取执行器（仅传输阶段单线程使用）
     * @return 执行器 shared_ptr 引用
     */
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
