#pragma once

#include <cstdint>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/Endpoint.h"
#include "usbipdcpp/core/constant.h"

namespace usbipdcpp::dcd {

/**
 * @brief MCU USB 设备控制器（DCD）需要实现的最小硬件接口
 *
 * 语义对齐 TinyUSB 的 DCD：传输统一用 ep_xfer 启动，完成通过
 * DcdGadget::post_xfer_complete 投递；EP0 和数据端点没有区别，也没有阻塞
 * 等待完成的函数。
 *
 * 线程约定：
 * - init/deinit/ep_* 都在调用 DcdGadget::poll() 的 USB 任务里执行；
 * - 硬件事件通过 DcdGadget::post_* 投递，post_* 可在中断里调用，
 *   这里的函数都不允许在中断里调用。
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
     * @brief 切换设备地址，并由 DCD 自己完成 SET_ADDRESS 的状态阶段
     * @param address 新地址（不含方向位）
     *
     * 与 TinyUSB 的 dcd_set_address 语义一致：DCD 负责改地址并发送状态 ZLP；
     * DcdGadget 不会在这之后再发一次状态阶段。
     */
    virtual void set_address(std::uint8_t address) = 0;

    /**
     * @brief 按端点描述符启用数据端点
     * @param endpoint 设备模型里的端点（address/attributes/max_packet_size/interval）
     * @return 成功返回 true
     */
    virtual bool ep_open(const UsbEndpoint &endpoint) = 0;

    /**
     * @brief 关闭所有非控制端点，并中止它们的在途传输
     *
     * 对应 TinyUSB 的 dcd_edpt_close_all。部分移植（如 DWC2）只有这个接口，
     * 没有按端点单独关闭的版本，DcdGadget 在重建端点时统一走这里。
     */
    virtual void ep_close_all() = 0;

    /**
     * @brief 启动一次传输（EP0 和数据端点共用）
     * @param address 端点地址（含方向位）
     * @param buffer 数据缓冲；IN 方向由 DCD 读取，OUT 方向由 DCD 写入。
     *               buffer 必须保持有效、内容不变，直到对应的完成事件被投递；
     *               length 为 0 时表示零长度包（ZLP）
     * @param length 字节数
     * @return 成功启动返回 true
     */
    virtual bool ep_xfer(std::uint8_t address, std::uint8_t *buffer, std::uint16_t length) = 0;

    /**
     * @brief 设置/清除端点的 STALL
     * @param address 端点地址；EP0 的 0x00/0x80 用于控制传输 STALL
     * @param halt true 置位，false 清除
     */
    virtual void ep_set_halt(std::uint8_t address, bool halt) = 0;
};

} // namespace usbipdcpp::dcd
