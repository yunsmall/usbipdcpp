// 具体定义可查看 https://www.kernel.org/doc/html/latest/usb/usbip_protocol.html

#pragma once

#include <array>
#include <concepts>
#include <cstdint>
#include <system_error>
#include <variant>
#include <vector>

#include <asio.hpp>

#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/core/error.h"
#include "usbipdcpp/transport/network.h"
#include "usbipdcpp/core/transfer/TransferHandle.h"
#include "usbipdcpp/core/transfer/TransferTypes.h"

// 最大传输缓冲区大小（用于防止恶意大内存分配）
#ifndef USBIPDCPP_MAX_TRANSFER_BUFFER_SIZE
#define USBIPDCPP_MAX_TRANSFER_BUFFER_SIZE (16 * 1024 * 1024) // 16MB
#endif

// 最大等时传输包数量（用于防止恶意大内存分配）
// 现实设备的单个 URB 等时包数量最多几十到几百，1024 上限足够宽裕
#ifndef USBIPDCPP_MAX_ISO_PACKETS
#define USBIPDCPP_MAX_ISO_PACKETS 1024
#endif

namespace usbipdcpp::usbip {
constexpr std::uint16_t USBIP_VERSION = 0x0111;


constexpr std::uint16_t OP_REQ_DEVLIST = 0x8005;
constexpr std::uint16_t OP_REP_DEVLIST = 0x0005;
constexpr std::uint16_t OP_REQ_IMPORT = 0x8003;
constexpr std::uint16_t OP_REP_IMPORT = 0x0003;


constexpr std::uint32_t USBIP_CMD_SUBMIT = 0x0001;
constexpr std::uint32_t USBIP_CMD_UNLINK = 0x0002;
constexpr std::uint32_t USBIP_RET_SUBMIT = 0x0003;
constexpr std::uint32_t USBIP_RET_UNLINK = 0x0004;

enum UsbIpDirection {
    Out = 0,
    In = 1,
};

// tools/usbip_common.h
enum class OperationStatuType {
    // Request Completed Successfully
    OK = 0,
    // Request Failed
    NA,
    // Device busy (exported)
    DevBusy,
    // Device in error state
    DevError,
    // Device not found
    NoDev,
    // Unexpected response
    Error
};

struct USBIPDCPP_USBIP_API UsbIpHeaderBasic {
    /**
     * 这个字段并不需要从socket里面读，由子命令设置。
     * 根据先读的字段判断应该创建哪个包
     */
    std::uint32_t command;
    std::uint32_t seqnum;
    std::uint32_t devid;
    std::uint32_t direction;
    /// USB/IP 线格式端点号，不带方向位：方向由 direction 字段给出，
    /// 发送端（Linux vhci / usbip-win2）均用 usb_endpoint_num（低 4 位）。
    /// 服务端还原真实端点地址时按 direction 补方向位（In 时 |0x80）。
    /// 解析时校验 ep <= 0x7F，超范围按协议错误拒绝（见 UsbIpCmdSubmit::from_socket）
    std::uint32_t ep;

    [[nodiscard]] array_data_type<calculate_total_size_with_array<decltype(command), decltype(seqnum), decltype(devid),
                                                                  decltype(direction), decltype(ep)>()>
    to_bytes() const;
    void from_socket(asio::ip::tcp::socket &sock, usbipdcpp::error_code &ec);

    void set_as_server() {
        devid = 0;
        direction = 0;
        ep = 0;
    }

    static UsbIpHeaderBasic get_server_header(std::uint32_t command, std::uint32_t seqnum) {
        return UsbIpHeaderBasic{.command = command, .seqnum = seqnum, .devid = 0, .direction = 0, .ep = 0};
    }
};

static_assert(Serializable<UsbIpHeaderBasic>);


struct USBIPDCPP_USBIP_API UsbIpIsoPacketDescriptor {
    std::uint32_t offset; ///< 本包数据在 USB 请求 buffer 中的起始位置（按 length 步进，非线上紧凑偏移）
    std::uint32_t length; ///< 本包在 buffer 中分配的槽位大小（由客户端决定，可大于 actual_length，包间可有间隙）
    std::uint32_t actual_length; ///< 包内有效数据的字节数（≤ length），线路上只传这部分的紧凑数据
    std::uint32_t status; ///< 本包的传输状态（URB 状态码）

    [[nodiscard]] array_data_type<calculate_total_size_with_array<decltype(offset), decltype(length),
                                                                  decltype(actual_length), decltype(status)>()>
    to_bytes() const;
    void from_socket(asio::ip::tcp::socket &sock, usbipdcpp::error_code &ec);
};

static_assert(Serializable<UsbIpIsoPacketDescriptor>);

namespace UsbIpCommand {
    struct USBIPDCPP_USBIP_API OpReqDevlist {
        std::uint32_t status;

        [[nodiscard]] array_data_type<
                calculate_total_size_with_array<decltype(USBIP_VERSION), decltype(OP_REQ_DEVLIST), decltype(status)>()>
        to_bytes() const;
        void from_socket(asio::ip::tcp::socket &sock, usbipdcpp::error_code &ec);
    };

    static_assert(Serializable<OpReqDevlist>);

    struct USBIPDCPP_USBIP_API OpReqImport {
        std::uint32_t status;
        array_data_type<32> busid;

        [[nodiscard]] array_data_type<calculate_total_size_with_array<decltype(USBIP_VERSION), decltype(OP_REQ_IMPORT),
                                                                      decltype(status), decltype(busid)>()>
        to_bytes() const;
        void to_socket(asio::ip::tcp::socket &sock, error_code &ec) const;
        void from_socket(asio::ip::tcp::socket &sock, usbipdcpp::error_code &ec);
    };

    static_assert(SerializableFromSocket<OpReqImport>);

    struct USBIPDCPP_USBIP_API UsbIpCmdSubmit {
        UsbIpHeaderBasic header;
        std::uint32_t transfer_flags;
        // 表明了传输数据的最大值
        std::uint32_t transfer_buffer_length;
        std::uint32_t start_frame;
        // 等时传输包数量
        std::uint32_t number_of_packets;
        std::uint32_t interval;
        SetupPacket setup;

        // 客户端发送用：payload（OUT 方向）与等时描述符。服务端解析时
        // get_cmd_from_socket 会把它们读进 transfer，data/iso_descriptors
        // 不再使用
        data_type data;
        std::vector<UsbIpIsoPacketDescriptor> iso_descriptors;

        /// 服务端解析出的传输：get_cmd_from_socket 用设备 operator 分配并
        /// 把 OUT payload/等时描述符填好后放在这里，Session 直接分发
        TransferHandle transfer;

        /// 发送完整命令：固定部分 + payload（OUT 方向）+ 等时描述符
        void to_socket(asio::ip::tcp::socket &sock, error_code &ec) const;
        // 只读取固定部分（header + 参数 + setup）；submit 的 payload 与
        // 等时描述符由 get_cmd_from_socket 读进 transfer。一个对象只能调用一次。
        void from_socket(asio::ip::tcp::socket &sock, usbipdcpp::error_code &ec);
    };

    static_assert(SerializableFromSocket<UsbIpCmdSubmit>);

    struct USBIPDCPP_USBIP_API UsbIpCmdUnlink {
        UsbIpHeaderBasic header;
        std::uint32_t unlink_seqnum;

        [[nodiscard]] array_data_type<
                calculate_total_size_with_array<decltype(UsbIpHeaderBasic{}.to_bytes()), decltype(unlink_seqnum)>() +
                24>
        to_bytes() const;
        void to_socket(asio::ip::tcp::socket &sock, error_code &ec) const;
        // 一个对象只能调用一次
        void from_socket(asio::ip::tcp::socket &sock, usbipdcpp::error_code &ec);
    };

    static_assert(SerializableFromSocket<UsbIpCmdUnlink>);

    using OpCmdVariant = std::variant<OpReqDevlist, OpReqImport>;
    using CmdVariant = std::variant<UsbIpCmdSubmit, UsbIpCmdUnlink>;


    /**
     * @brief 该函数只有ec有值则返回值为空，无ec则一定有值，无需二次判断
     * @param sock
     * @param ec
     * @return 获取到的命令
     */
    USBIPDCPP_USBIP_API usbipdcpp::usbip::UsbIpCommand::OpCmdVariant get_op_from_socket(asio::ip::tcp::socket &sock,
                                                                           usbipdcpp::error_code &ec);


    /**
     * @brief 该函数只有ec有值则返回值为空，无ec则一定有值，无需二次判断
     * @param sock
     * @param handler 当前导入设备的 handler；USB/IP 用它分配 transfer 并把
     *                CMD_SUBMIT 的 payload/等时描述符填进去
     * @param ec
     * @return 获取到的命令
     */
    USBIPDCPP_USBIP_API usbipdcpp::usbip::UsbIpCommand::CmdVariant
    get_cmd_from_socket(asio::ip::tcp::socket &sock, AbstDeviceHandler *handler,
                        usbipdcpp::error_code &ec);
} // namespace UsbIpCommand

namespace UsbIpResponse {
    struct USBIPDCPP_USBIP_API OpRepDevlist {
        std::uint32_t status;
        std::uint32_t device_count;
        std::vector<UsbDevice> devices;

        [[nodiscard]] std::vector<std::uint8_t> to_bytes() const;
        void to_socket(asio::ip::tcp::socket &sock, error_code &ec) const;
        void from_socket(asio::ip::tcp::socket &sock, usbipdcpp::error_code &ec);

        static OpRepDevlist create_from_devices(const std::vector<std::shared_ptr<UsbDevice>> &devices);
    };

    static_assert(SerializableFromSocket<OpRepDevlist>);

    struct USBIPDCPP_USBIP_API OpRepImport {
        std::uint32_t status;
        std::shared_ptr<UsbDevice> device;

        [[nodiscard]] std::vector<std::uint8_t> to_bytes() const;
        void to_socket(asio::ip::tcp::socket &sock, error_code &ec) const;
        void from_socket(asio::ip::tcp::socket &sock, usbipdcpp::error_code &ec);

        static OpRepImport create_on_failure_with_status(std::uint32_t status);
        static OpRepImport create_on_failure();
        /**
         * @brief A shared pointer copy construct that shares the same pointed object
         * @param device
         * @return
         */
        static OpRepImport create_on_success(std::shared_ptr<UsbDevice> device);
    };

    static_assert(SerializableFromSocket<OpRepImport>);

    struct USBIPDCPP_USBIP_API UsbIpRetSubmit {
        UsbIpHeaderBasic header;
        std::uint32_t status;
        std::uint32_t actual_length;
        std::uint32_t start_frame;
        std::uint32_t number_of_packets;
        std::uint32_t error_count;

        // RAII 包装的 transfer_handle
        // 如果没有数据阶段（actual_length == 0），请勿赋值
        mutable TransferHandle transfer;

        void to_socket(asio::ip::tcp::socket &sock, error_code &ec) const;
        void from_socket(asio::ip::tcp::socket &sock, usbipdcpp::error_code &ec);

        /**
         * @brief 创建 RET_SUBMIT 响应（接管 transfer 所有权）
         */
        static UsbIpRetSubmit create_ret_submit(std::uint32_t seqnum, std::uint32_t status, std::uint32_t actual_length,
                                                std::uint32_t start_frame, std::uint32_t number_of_packets,
                                                TransferHandle transfer);
        /**
         * @brief 创建成功的 RET_SUBMIT 响应（无数据，不接管 transfer）
         */
        static UsbIpRetSubmit create_ret_submit_ok_without_data(std::uint32_t seqnum, std::uint32_t actual_length);

        /**
         * @brief 创建带状态的 RET_SUBMIT 响应（无数据，不接管 transfer）
         */
        static UsbIpRetSubmit create_ret_submit_with_status_and_no_data(std::uint32_t seqnum, std::uint32_t status,
                                                                        std::uint32_t actual_length);
        /**
         * @brief 创建带状态的 RET_SUBMIT 响应（无等时包，接管 transfer 所有权）
         */
        static UsbIpRetSubmit create_ret_submit_with_status_and_no_iso(std::uint32_t seqnum, std::uint32_t status,
                                                                       std::uint32_t actual_length,
                                                                       TransferHandle transfer);
        /**
         * @brief 创建 EPIPE 状态的 RET_SUBMIT 响应（接管 transfer 所有权）
         */
        static UsbIpRetSubmit create_ret_submit_epipe_no_iso(std::uint32_t seqnum, std::uint32_t actual_length,
                                                             TransferHandle transfer);
        /**
         * @brief 创建 EPIPE 状态的 RET_SUBMIT 响应（无数据，不接管 transfer）
         */
        static UsbIpRetSubmit create_ret_submit_epipe_without_data(std::uint32_t seqnum, std::uint32_t actual_length);
        /**
         * @brief 创建成功的 RET_SUBMIT 响应（无等时包，接管 transfer 所有权）
         */
        static UsbIpRetSubmit create_ret_submit_ok_with_no_iso(std::uint32_t seqnum, std::uint32_t actual_length,
                                                               TransferHandle transfer);
    };

    static_assert(SerializableFromSocket<UsbIpRetSubmit>);

    struct USBIPDCPP_USBIP_API UsbIpRetUnlink {
        UsbIpHeaderBasic header;
        std::uint32_t status;

        [[nodiscard]] array_data_type<
                calculate_total_size_with_array<decltype(UsbIpHeaderBasic{}.to_bytes()), decltype(status)>() + 24>
        to_bytes() const;
        void to_socket(asio::ip::tcp::socket &sock, error_code &ec) const;
        void from_socket(asio::ip::tcp::socket &sock, usbipdcpp::error_code &ec);

        static UsbIpRetUnlink create_ret_unlink(std::uint32_t seqnum, std::uint32_t status);
        static UsbIpRetUnlink create_ret_unlink_success(std::uint32_t seqnum);
    };

    static_assert(SerializableFromSocket<UsbIpRetUnlink>);

    using OpRepVariant = std::variant<OpRepDevlist, OpRepImport>;
    using RetVariant = std::variant<UsbIpRetSubmit, UsbIpRetUnlink>;
    using AllRepVariant = std::variant<OpRepDevlist, OpRepImport, UsbIpRetSubmit, UsbIpRetUnlink>;
} // namespace UsbIpResponse


} // namespace usbipdcpp
