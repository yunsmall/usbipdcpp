// QEMU usb-redir 等时传输 e2e 用的虚拟设备（设备栈）。
//
// 三个厂商类接口共享同一份状态：接口 0 是 ISO IN/OUT，接口 1 是 bulk 回显，
// 接口 2 是 interrupt IN。guest 通过厂商请求 0xF1 读回 OUT 包统计，确认
// 双向等时流都真正到达设备。
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/transport/usbredir/Server.h"

using namespace usbipdcpp;
using namespace usbipdcpp::device;

namespace {

constexpr std::uint16_t vendor_id = 0x1209;
constexpr std::uint16_t product_id = 0x0001;
constexpr std::uint8_t ep_in = 0x81;
constexpr std::uint8_t ep_out = 0x02;
constexpr std::uint8_t bulk_in = 0x82;
constexpr std::uint8_t bulk_out = 0x03;
constexpr std::uint8_t int_in = 0x84;
constexpr std::uint32_t packet_magic = 0x5a5a5a5a;
constexpr std::uint8_t vendor_get_out_stats = 0xF1;

void fill_packet(std::uint8_t *data, std::size_t length, std::uint32_t index) {
    for (std::size_t i = 0; i < length; ++i) {
        data[i] = static_cast<std::uint8_t>(index * 31 + i);
    }
    if (length >= 8) {
        const std::uint32_t seq = index;
        const std::uint32_t check = index ^ packet_magic;
        std::memcpy(data, &seq, sizeof(seq));
        std::memcpy(data + 4, &check, sizeof(check));
    }
}

bool packet_is_valid(const std::uint8_t *data, std::size_t length) {
    if (length < 8) {
        return false;
    }
    std::uint32_t seq = 0;
    std::uint32_t check = 0;
    std::memcpy(&seq, data, sizeof(seq));
    std::memcpy(&check, data + 4, sizeof(check));
    if (check != (seq ^ packet_magic)) {
        return false;
    }
    for (std::size_t i = 8; i < length; ++i) {
        if (data[i] != static_cast<std::uint8_t>(seq * 31 + i)) {
            return false;
        }
    }
    return true;
}

struct IsoE2eState {
    std::mutex mutex;
    std::uint32_t in_seq = 0;
    std::uint64_t out_packets = 0;
    std::uint64_t out_errors = 0;
    std::vector<std::uint8_t> last_bulk;
    std::uint32_t interrupt_counter = 0;
};

class IsoE2eHandler final : public VirtualInterfaceHandler {
public:
    explicit IsoE2eHandler(UsbInterface &interface, std::shared_ptr<IsoE2eState> state) :
        VirtualInterfaceHandler(interface), state_(std::move(state)) {
    }

    IsoInResult on_iso_in(std::uint8_t address, std::span<std::uint8_t> buffer,
                          const IsoFrameInfo &frame) override {
        if (address != ep_in || buffer.empty()) {
            return {};
        }
        (void) frame;
        std::uint32_t seq = 0;
        {
            std::lock_guard lock(state_->mutex);
            seq = state_->in_seq++;
        }
        fill_packet(buffer.data(), buffer.size(), seq);
        return {buffer.size(), 0};
    }

    std::uint32_t on_iso_out(std::uint8_t address, std::span<const std::uint8_t> data,
                             const IsoFrameInfo &frame) override {
        if (address != ep_out) {
            return 0;
        }
        (void) frame;
        std::lock_guard lock(state_->mutex);
        ++state_->out_packets;
        if (!packet_is_valid(data.data(), data.size())) {
            ++state_->out_errors;
        }
        return 0;
    }

    void on_out(std::uint8_t address, std::span<const std::uint8_t> data) override {
        if (address == bulk_out) {
            std::lock_guard lock(state_->mutex);
            state_->last_bulk.assign(data.begin(), data.end());
        }
    }

    InResult on_in(std::uint8_t address, std::span<std::uint8_t> buffer) override {
        if (address == bulk_in) {
            std::lock_guard lock(state_->mutex);
            const auto length = std::min(buffer.size(), state_->last_bulk.size());
            std::copy_n(state_->last_bulk.begin(), length, buffer.begin());
            return InResult::data(length);
        }
        if (address == int_in) {
            std::lock_guard lock(state_->mutex);
            std::uint32_t payload[2] = {state_->interrupt_counter, ~state_->interrupt_counter};
            ++state_->interrupt_counter;
            const auto length = std::min(buffer.size(), sizeof(payload));
            std::memcpy(buffer.data(), payload, length);
            return InResult::data(length);
        }
        return InResult::no_data();
    }

    ControlResult on_control(const SetupPacket &setup, std::span<const std::uint8_t> out_data,
                             std::span<std::uint8_t> in_buffer) override {
        (void) out_data;
        if (setup.request != vendor_get_out_stats) {
            return ControlResult::stall();
        }
        std::uint32_t packets = 0;
        std::uint32_t errors = 0;
        {
            std::lock_guard lock(state_->mutex);
            packets = static_cast<std::uint32_t>(std::min<std::uint64_t>(state_->out_packets, 0xFFFFFFFFu));
            errors = static_cast<std::uint32_t>(std::min<std::uint64_t>(state_->out_errors, 0xFFFFFFFFu));
        }
        const std::uint32_t values[2] = {packets, errors};
        const auto length = std::min(in_buffer.size(), sizeof(values));
        std::memcpy(in_buffer.data(), values, length);
        return ControlResult::data_in(length);
    }

private:
    std::shared_ptr<IsoE2eState> state_;
};

} // namespace

int main(int argc, char **argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s <tcp-port>\n", argv[0]);
        return 2;
    }
    const auto port = static_cast<std::uint16_t>(std::strtoul(argv[1], nullptr, 10));

    const std::vector<UsbInterface> interfaces = {
            UsbInterface{.interface_class = 0xFF,
                         .interface_subclass = 0,
                         .interface_protocol = 0,
                         .interface_number = 0,
                         .endpoints = {{
                                 UsbEndpoint{.address = ep_in,
                                             .attributes = static_cast<std::uint8_t>(
                                                     EndpointAttributes::Isochronous),
                                             .max_packet_size = 64,
                                             .interval = 1},
                                 UsbEndpoint{.address = ep_out,
                                             .attributes = static_cast<std::uint8_t>(
                                                     EndpointAttributes::Isochronous),
                                             .max_packet_size = 64,
                                             .interval = 1},
                         }}},
            UsbInterface{.interface_class = 0xFF,
                         .interface_subclass = 0,
                         .interface_protocol = 0,
                         .interface_number = 1,
                         .endpoints = {{
                                 UsbEndpoint{.address = bulk_in,
                                             .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                             .max_packet_size = 64,
                                             .interval = 0},
                                 UsbEndpoint{.address = bulk_out,
                                             .attributes = static_cast<std::uint8_t>(EndpointAttributes::Bulk),
                                             .max_packet_size = 64,
                                             .interval = 0},
                         }}},
            UsbInterface{.interface_class = 0xFF,
                         .interface_subclass = 0,
                         .interface_protocol = 0,
                         .interface_number = 2,
                         .endpoints = {{
                                 UsbEndpoint{.address = int_in,
                                             .attributes = static_cast<std::uint8_t>(EndpointAttributes::Interrupt),
                                             .max_packet_size = 64,
                                             .interval = 1},
                         }}},
    };

    auto state = std::make_shared<IsoE2eState>();
    auto device = UsbDevice::make("1-1", vendor_id, product_id, interfaces, 1, 1, 0, {}, UsbSpeed::Full);
    device->assign_interface_numbers();
    IsoE2eHandler handler0(device->interfaces[0], state);
    IsoE2eHandler handler1(device->interfaces[1], state);
    IsoE2eHandler handler2(device->interfaces[2], state);
    auto device_handler = device->with_device_handler<DeviceHandler>();
    auto borrow = [](VirtualInterfaceHandler &handler) {
        return std::shared_ptr<VirtualInterfaceHandler>(&handler, [](VirtualInterfaceHandler *) {});
    };
    device_handler->bind_interface(0, borrow(handler0));
    device_handler->bind_interface(1, borrow(handler1));
    device_handler->bind_interface(2, borrow(handler2));
    if (device_handler->setup_interface_handlers()) {
        std::fprintf(stderr, "failed to create virtual device\n");
        return 1;
    }

    usbredir::Server server;
    server.set_device(device);
    const auto ec = server.start(asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), port));
    if (ec) {
        std::fprintf(stderr, "server start failed: %s\n", ec.message().c_str());
        return 1;
    }
    std::printf("LISTENING %u\n", static_cast<unsigned>(server.endpoint().port()));
    std::fflush(stdout);

    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
}
