#pragma once

// HID 设备的公共基类：报告描述符、HID 控制请求、连接等待和 dirty 通知。
// 具体的报告布局由派生类实现 fill_report()。

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <span>
#include <vector>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/device/DeviceQueues.h"
#include "usbipdcpp/device/VirtualInterfaceHandler.h"

namespace usbipdcpp::device {

/**
 * @brief HID 设备基类
 *
 * 负责：
 * - 把报告描述符包装成 HID 描述符（HID 1.11 §6.2.1）和 Report Descriptor
 *   （§6.2.2）；
 * - 处理 GET_DESCRIPTOR(HID/Report)、SET_IDLE、SET_PROTOCOL、GET_REPORT、
 *   SET_REPORT（请求码与语义见 HID 1.11 §7.2）；
 * - IN 端点只在 dirty 时返回报告；
 * - 会话连接状态和 wait_for_client。
 *
 * 标准请求行为：端点 feature/status 交给 DeviceHandler 的 ENDPOINT_HALT 状态机
 * （USB 2.0 §9.4.5 要求中断/批量端点实现 Halt）；接口级 feature 默认
 * STALL；SET/GET_INTERFACE 只接受接口定义里存在的 alt（USB 2.0 §9.4.10：
 * 不存在的 alternate setting 回 Request Error）。
 *
 * 派生类的状态修改应持有 state_mutex_，修改后调用 mark_dirty()（会释放锁后
 * 再 notify_in_ready，避免和桥/DCD 的锁互锁）。
 */
class USBIPDCPP_DEVICE_API HidVirtualInterfaceHandler : public VirtualInterfaceHandler {
public:
    /**
     * @brief 从接口对象构造
     * @param interface 中断 IN 端点在第一个 alt setting 的接口
     * @param report_descriptor 报告描述符
     */
    HidVirtualInterfaceHandler(UsbInterface &interface, std::span<const std::uint8_t> report_descriptor);

    /**
     * @brief 从接口对象构造并接管报告描述符所有权
     *
     * 给语言绑定等无法保证静态描述符生命周期的地方使用：handler 内部保存
     * 一份拷贝，调用方的缓冲可以立即释放。
     * @param interface 中断 IN 端点在第一个 alt setting 的接口
     * @param report_descriptor 报告描述符（移动进 handler）
     */
    HidVirtualInterfaceHandler(UsbInterface &interface, std::vector<std::uint8_t> report_descriptor);

    void on_connection() override;
    void on_disconnection() override;

    [[nodiscard]] InResult on_in(std::uint8_t address, std::span<std::uint8_t> buffer) override;
    [[nodiscard]] ControlResult on_control(const SetupPacket &setup, std::span<const std::uint8_t> out_data,
                                           std::span<std::uint8_t> in_buffer) override;
    [[nodiscard]] std::size_t copy_class_specific_descriptor(std::span<std::uint8_t> out) const override;

    /**
     * @brief GET_DESCRIPTOR(HID/Report) 分发
     *
     * 标准请求由 DeviceHandler 处理，类描述符请求通过这里取 HID 描述符（0x21）
     * 或报告描述符（0x22）。HID 1.11 §7.1.1 要求主机能用
     * GET_DESCRIPTOR(HID, 0x21) 单独读取类描述符（bNumDescriptors /
     * wDescriptorLength），不能只依赖配置描述符里内嵌的那一份；缺少它时
     * HID 驱动枚举阶段就会失败。
     */
    std::size_t class_specific_descriptor_data(std::uint8_t type, std::uint8_t index,
                                               std::span<std::uint8_t> out) override;

    /**
     * @brief 当前是否有会话连接
     * @return 是否已连接
     */
    [[nodiscard]] bool is_connected() const;

    /**
     * @brief 等待客户端连接
     * @param timeout_ms 超时毫秒，负值表示无限等待
     * @return 连接返回 true，超时或断开返回 false
     */
    bool wait_for_client(int timeout_ms = -1);

    /**
     * @brief 设置待发输入报告上限（默认 1024 条；MCU 上建议调小）
     *
     * 主机长期不读时超上限丢最旧，防止内存无限增长。必须早于产生报告。
     * @param max_pending 最大条数
     */
    void set_max_pending_input_reports(std::size_t max_pending);

    /**
     * @brief 当前是否有待发输入报告
     * @return 有排队报告返回 true
     */
    [[nodiscard]] bool has_pending_input_reports() const;

protected:
    /**
     * @brief 生成当前报告
     *
     * 调用时 state_mutex_ 已持有。返回 0 表示没有报告。
     * @param buffer 输出缓冲
     * @return 报告字节数
     */
    virtual std::size_t fill_report(std::span<std::uint8_t> buffer) = 0;

    /**
     * @brief 主机通过 SET_REPORT 下发输出报告
     * @param data 输出报告
     */
    virtual void on_output_report(std::span<const std::uint8_t> data) {
        (void) data;
    }

    /**
     * @brief 主机通过 GET_REPORT 读取报告
     *
     * 默认是形式响应（对齐内核 f_hid.c hidg_setup）：返回 wLength 长度的全 0
     * 报告。真实报告数据走中断 IN 端点，控制传输 GET_REPORT 只是兜底；
     * 定义了 Output/Feature 报告的子类（如键盘 LED）必须按类型重写。
     *
     * HID 1.11 §7.2.1：wValue 高字节是报告类型（1=Input、2=Output、
     * 3=Feature），低字节是 Report ID。
     * @param report_type 报告类型（wValue 高字节）
     * @param report_id 报告 ID（wValue 低字节）
     * @param buffer 输出缓冲
     * @return 报告字节数
     */
    virtual std::size_t on_get_report(std::uint8_t report_type, std::uint8_t report_id,
                                      std::span<std::uint8_t> buffer) {
        (void) report_type;
        (void) report_id;
        std::fill(buffer.begin(), buffer.end(), std::uint8_t{0});
        return buffer.size();
    }

    /**
     * @brief 标记报告状态已变化
     *
     * 可在任意线程调用。调用时立即把当前报告快照入队（不是只置标志）：
     * 连按多个键时每次按键都会生成独立的报告，主机轮询间隔内的中间状态
     * 不会被后来的状态覆盖。队列满时丢最旧。
     */
    void mark_dirty();

    /**
     * @brief 在已经持有 state_mutex_ 时标记状态变化
     *
     * 只做快照入队，不调用 notify，供派生类的持锁路径使用。
     */
    void mark_dirty_locked();

    /**
     * @brief 一次 mark 是否还能再生成一份报告
     *
     * 键盘同时有标准键和 Consumer 键待发时，一次状态变化产生两份报告。
     * 派生类在 fill_report 生成一份后若仍有待发内容，返回 true，基类会
     * 继续生成下一份并入队。默认 false（一次 mark 一份报告）。
     * @return 还有待发报告返回 true
     */
    [[nodiscard]] virtual bool has_pending_report() const {
        return false;
    }

    std::uint8_t in_ep_;
    mutable std::mutex state_mutex_;
    /// 待发输入报告快照（mark 时刻生成，主机逐条取走）；零堆构建固定容量
    using ReportQueue = MessageQueue<config::in_message_slots, config::in_message_bytes>;
    using ReportBuffer = typename ReportQueue::Message;
    ReportQueue pending_reports_;
    /// 主机最后一次取走的报告，连接时用来判断当前状态是否需要补发
    ReportBuffer last_delivered_report_;
    bool have_delivered_report_ = false;
    /// 本次会话连接后是否发生过状态变化（连接时决定是否需要补发）
    bool had_state_change_ = false;
    /// 队列上限；超限丢最旧
    std::size_t max_pending_reports_ = 1024;
    /// 单份报告的最大长度（中断 IN 端点的 wMaxPacketSize）
    std::size_t max_report_size_ = 64;
    std::atomic<std::uint8_t> led_status_{0};
    /// HID 1.11 §7.2.3：空闲速率默认 0（不确定报告间隔）
    std::atomic<std::int16_t> idle_speed_{0};
    std::atomic_bool boot_protocol_{false};

private:
    /// 持有 std::vector 构造传入的描述符；span 只在静态描述符构造时为空
    std::vector<std::uint8_t> report_descriptor_storage_;
    std::span<const std::uint8_t> report_descriptor_;
    std::vector<std::uint8_t> class_descriptor_;
    std::mutex connect_mutex_;
    std::condition_variable connect_cv_;
    std::atomic_bool connected_{false};
    std::atomic_bool shutting_down_{false};
};

} // namespace usbipdcpp::device
