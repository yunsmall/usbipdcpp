#pragma once

#include <cstdint>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/Endpoint.h"
#include "usbipdcpp/core/constant.h"

namespace usbipdcpp::dcd {

/**
 * @brief MCU USB 设备控制器（DCD）需要实现的最小硬件接口
 *
 * DcdGadget 负责 USB 协议状态机（setup 解析、控制传输的数据/状态阶段、
 * 端点重建、ZLP、halt），实现方只需要把下面这些函数映射到厂商 SDK。
 *
 * 线程约定：
 * - init/deinit 与所有 ep0、ep 开头的函数都在调用 DcdGadget::poll() 的
 *   USB 任务里执行，可以阻塞到本次传输真正完成；
 * - 硬件事件通过 DcdGadget::post_* 投递，post_* 可在中断里调用，
 *   这里的所有函数都不允许在中断里调用。
 *
 * 端点参数使用设备模型里的 UsbEndpoint，address 已带方向位。
 */
class USBIPDCPP_DCD_API DcdOps {
public:
    virtual ~DcdOps() = default;

    /**
     * @brief 初始化控制器并设置设备速度
     * @param speed 设备声明的速度
     * @return 成功返回 true；false 会让 DcdGadget::start 失败
     */
    virtual bool init(UsbSpeed speed) = 0;

    /** @brief 反初始化控制器（停止时调用） */
    virtual void deinit() = 0;

    /**
     * @brief 软连接/软断开（可选，SDK 自动管理时保持默认空实现）
     * @param connected true 表示让主机看到设备（如使能 D+ 上拉）
     */
    virtual void connect(bool connected) {
        (void) connected;
    }

    /**
     * @brief 读取 EP0 OUT 数据阶段
     * @param data 目标缓冲
     * @param length 主机声明的 wLength
     * @return 实际读取的字节数；负数表示失败
     *
     * 只读数据阶段，不要在这里完成状态阶段——状态阶段由 DcdGadget 根据设备
     * 应答结果调用 ep0_status() 或 ep0_stall()。硬件无法拆分时（读取数据即
     * 自动完成状态）可以让 ep0_status() 空实现，代价是设备拒绝该请求时无法
     * 再向主机回 STALL。
     */
    virtual int ep0_read(std::uint8_t *data, std::uint16_t length) = 0;

    /**
     * @brief 发送 EP0 IN 数据阶段并完成状态阶段
     * @param data 数据；length 为 0 时表示零长度包
     * @param length 字节数
     * @return 成功返回发送的字节数；负数表示失败
     */
    virtual int ep0_write(const std::uint8_t *data, std::uint16_t length) = 0;

    /**
     * @brief 完成无数据控制请求的状态阶段
     * @return 成功返回 0；负数表示失败
     */
    virtual int ep0_status() = 0;

    /** @brief 让 EP0 返回 STALL */
    virtual void ep0_stall() = 0;

    /**
     * @brief 按端点描述符启用数据端点
     * @param endpoint 设备模型里的端点（address/attributes/max_packet_size/interval）
     * @return 成功返回 true
     */
    virtual bool ep_open(const UsbEndpoint &endpoint) = 0;

    /** @brief 禁用数据端点，并中止该端点上所有在途传输 */
    virtual void ep_close(std::uint8_t address) = 0;

    /**
     * @brief 启动一次 IN 传输
     * @param address 端点地址（带方向位）
     * @param data 数据缓冲；必须保持有效直到对应的完成事件被投递
     * @param length 字节数
     * @param zero_length_packet 数据长度为包长整数倍时是否补零长包
     * @return 成功启动返回 true
     */
    virtual bool ep_queue_in(std::uint8_t address, const std::uint8_t *data, std::uint16_t length,
                             bool zero_length_packet) = 0;

    /**
     * @brief 启动一次 OUT 接收
     * @param address 端点地址（带方向位）
     * @param buffer 接收缓冲；DcdGadget 会保留到对应的完成事件被处理
     * @param length 缓冲长度（包长整数倍）
     * @return 成功启动返回 true
     */
    virtual bool ep_queue_out(std::uint8_t address, std::uint8_t *buffer, std::uint16_t length) = 0;

    /**
     * @brief 设置/清除数据端点的 STALL（HALT）
     * @param address 端点地址
     * @param halt true 置位，false 清除
     */
    virtual void ep_set_halt(std::uint8_t address, bool halt) = 0;

    /**
     * @brief SET_ADDRESS 状态阶段完成后切换设备地址（可选）
     * @param address 新地址（不含方向位）
     *
     * 控制器硬件自动处理时保持默认空实现。
     */
    virtual void set_address(std::uint8_t address) {
        (void) address;
    }
};

} // namespace usbipdcpp::dcd
