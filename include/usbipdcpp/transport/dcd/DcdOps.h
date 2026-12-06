#pragma once

#include <cstdint>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/Endpoint.h"
#include "usbipdcpp/core/constant.h"

namespace usbipdcpp::dcd {

/**
 * @brief 一次 EP0 传输的阶段
 *
 * 只调用控制器统一传输接口（如 TinyUSB 的 dcd_edpt_xfer）的后端可以忽略
 * kind，把三种值映射到同一个调用；需要区分阶段的后端（例如状态阶段完成
 * 事件会被硬件过滤、必须按阶段识别的控制器）再按 kind 分别处理。
 */
enum class XferKind : std::uint8_t {
    Data,   ///< 数据阶段（数据端点也用它）
    Status, ///< 控制传输的状态阶段
    Zlp     ///< 零长度数据包（控制 IN 的空数据，或数据后的补零）
};

/**
 * @brief 后端控制器能力
 */
struct DcdCapabilities {
    /// 支持 ep_close(address) 逐端点关闭；false 时只用 ep_close_all
    bool per_endpoint_close = false;
    /**
     * SET_ADDRESS 是否必须先应用地址再发状态阶段。
     *
     * false 表示必须等状态阶段完成后再调用 set_address；此时后端必须上报
     * SET_ADDRESS 的状态阶段完成事件（EP0 IN，地址 0x80），否则地址不会生效。
     */
    bool address_before_status = true;
};

/**
 * @brief 一次传输请求
 */
struct DcdXfer {
    std::uint8_t address = 0;
    /// 数据缓冲；IN 由 DCD 读取，OUT 由 DCD 写入。必须保持有效到完成事件
    std::uint8_t *buffer = nullptr;
    std::uint16_t length = 0;
    XferKind kind = XferKind::Data;
};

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

    /// 控制器能力；DcdGadget 按它选择关闭端点和 SET_ADDRESS 的时序
    virtual DcdCapabilities capabilities() const {
        return {};
    }

    /**
     * @brief 初始化控制器并设置设备速度
     * @param speed 设备声明的速度
     * @return 成功返回 true；false 会让 DcdGadget::start 失败
     *
     * 这里不得让主机看到设备（不要使能 D+ 上拉或调用软连接）。DcdGadget
     * 还要先绑定设备 handler 才能处理枚举，软连接统一由 connect(true) 控制。
     * 若厂商 SDK 的初始化内部会自动连接（如 TinyUSB 的 dcd_init），适配层
     * 必须在 init 末尾主动断开，否则主机可能在 handler 就绪前开始枚举。
     */
    virtual bool init(UsbSpeed speed) = 0;

    /** @brief 反初始化控制器（停止时调用） */
    virtual void deinit() = 0;

    /**
     * @brief 软连接/软断开（可选，SDK 自动管理时保持默认空实现）
     * @param connected true 表示让主机看到设备（如使能 D+ 上拉）
     *
     * 调用时机固定在 init() 和设备 handler 绑定之后；注意与 init 的配合：
     * init 只负责硬件初始化，主机可见性由本函数控制。
     */
    virtual void connect(bool connected) {
        (void) connected;
    }

    /**
     * @brief 切换设备地址（只改地址，不发送状态阶段）
     * @param address 新地址（不含方向位）
     *
     * 状态阶段由 DcdGadget 统一发送；调用时机由
     * DcdCapabilities::address_before_status 决定。
     */
    virtual void set_address(std::uint8_t address) = 0;

    /**
     * @brief 按端点描述符启用数据端点
     * @param endpoint 设备模型里的端点（address/attributes/max_packet_size/interval）
     * @return 成功返回 true
     *
     * 等时端点由这里按 attributes 配置（部分控制器需要单独分配等时包缓冲，
     * 也在这里一并完成）。等时传输的节拍由驱动器的 SOF 决定：DcdGadget 每次
     * 只提交一帧的包，后端必须在下一次 SOF/微帧把它发出去。
     */
    virtual bool ep_open(const UsbEndpoint &endpoint) = 0;

    /**
     * @brief 关闭单个数据端点并中止其传输
     * @param address 端点地址
     *
     * 只在 capabilities().per_endpoint_close 为 true 时调用。
     */
    virtual void ep_close(std::uint8_t address) {
        (void) address;
    }

    /**
     * @brief 关闭所有非控制端点，并中止它们的在途传输
     *
     * 对应 TinyUSB 的 dcd_edpt_close_all；只支持逐端点关闭的后端在这里
     * 遍历自己打开过的端点即可。
     */
    virtual void ep_close_all() = 0;

    /**
     * @brief 启动一次传输（EP0 和数据端点共用）
     * @param xfer 传输请求；kind 区分数据/状态/ZLP，buffer 必须保持有效到完成事件
     * @return 成功启动返回 true
     *
     * 等时端点每次调用对应一帧：length 是一帧内实际要发的字节数（可以小于
     * max_packet_size，空包也合法），后端不要补 ZLP、不要等主机凑满整包。
     */
    virtual bool ep_xfer(const DcdXfer &xfer) = 0;

    /**
     * @brief 设置/清除端点的 STALL
     * @param address 端点地址；EP0 的 0x00/0x80 用于控制传输 STALL
     * @param halt true 置位，false 清除
     */
    virtual void ep_set_halt(std::uint8_t address, bool halt) = 0;
};

} // namespace usbipdcpp::dcd
