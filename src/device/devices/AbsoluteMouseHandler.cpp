#include "usbipdcpp/device/devices/AbsoluteMouseHandler.h"


#include <algorithm>
#include <chrono>
#include <cmath>
#include <random>
#include <thread>

#include "usbipdcpp/device/descriptors/AbsoluteMouseReportDescriptor.h"

namespace usbipdcpp::device {

AbsoluteMouseHandler::AbsoluteMouseHandler(UsbInterface &interface, int screen_width, int screen_height) :
    HidVirtualInterfaceHandler(interface, std::span<const std::uint8_t>(absolute_mouse_report_descriptor,
                                                            absolute_mouse_report_descriptor_size)),
    screen_x2_(screen_width), screen_y2_(screen_height), screen_width_(screen_width),
    screen_height_(screen_height) {
}

AbsoluteMouseHandler::~AbsoluteMouseHandler() = default;

UsbInterface AbsoluteMouseHandler::make_interface(std::uint8_t in_ep) {
    return UsbInterface{
            .interface_class = static_cast<std::uint8_t>(ClassCode::HID),
            .interface_subclass = 0x00,
            .interface_protocol = 0x00,
            .interface_number = 0,
            .endpoints = {{
                    UsbEndpoint{.address = in_ep,
                                .attributes = static_cast<std::uint8_t>(EndpointAttributes::Interrupt),
                                .max_packet_size = 8,
                                .interval = 1},
            }},
            .interface_string = L"Usbipdcpp Absolute Mouse",
    };
}

void AbsoluteMouseHandler::on_connection() {
    HidVirtualInterfaceHandler::on_connection();
    // 新连接重新放行用户线程的移动循环（move/humanized_move 在连接期间查
    // stop_motion_，断连时能及时退出）。断开后立刻重连时旧移动线程可能还没
    // 看到停止标志、继续操作新连接——这是可接受行为：绝对坐标与连接无关，
    // 旧循环写入的位置对新会话同样有效
    stop_motion_.store(false, std::memory_order_release);
}

void AbsoluteMouseHandler::on_disconnection() {
    // 通知移动循环退出，避免断连后线程还在 sleep 并写状态
    stop_motion_.store(true, std::memory_order_release);
    HidVirtualInterfaceHandler::on_disconnection();
}

void AbsoluteMouseHandler::set_screen_size(int width, int height) {
    std::lock_guard lock(state_mutex_);
    screen_x2_ = screen_x1_ + width;
    screen_y2_ = screen_y1_ + height;
    screen_width_ = width;
    screen_height_ = height;
}

void AbsoluteMouseHandler::set_screen_bounds(int x1, int y1, int x2, int y2) {
    std::lock_guard lock(state_mutex_);
    screen_x1_ = x1;
    screen_y1_ = y1;
    screen_x2_ = x2;
    screen_y2_ = y2;
    screen_width_ = x2 - x1;
    screen_height_ = y2 - y1;
}

int AbsoluteMouseHandler::get_screen_width() const {
    std::lock_guard lock(state_mutex_);
    return screen_width_;
}

int AbsoluteMouseHandler::get_screen_height() const {
    std::lock_guard lock(state_mutex_);
    return screen_height_;
}

int AbsoluteMouseHandler::get_screen_x1() const {
    std::lock_guard lock(state_mutex_);
    return screen_x1_;
}

int AbsoluteMouseHandler::get_screen_y1() const {
    std::lock_guard lock(state_mutex_);
    return screen_y1_;
}

int AbsoluteMouseHandler::get_screen_x2() const {
    std::lock_guard lock(state_mutex_);
    return screen_x2_;
}

int AbsoluteMouseHandler::get_screen_y2() const {
    std::lock_guard lock(state_mutex_);
    return screen_y2_;
}

std::pair<std::int16_t, std::int16_t> AbsoluteMouseHandler::screen_to_hid(int screen_x, int screen_y) const {
    std::lock_guard lock(state_mutex_);
    // 屏幕坐标先减去屏幕左上角，再线性缩放到 HID 的 0..32767（描述符的
    // Logical Maximum），四舍五入并钳位，避免越界值溢出 16 位有符号
    const double relative_x = static_cast<double>(screen_x - screen_x1_);
    const double relative_y = static_cast<double>(screen_y - screen_y1_);
    const double hid_x_double = relative_x * HID_MAX / screen_width_;
    const double hid_y_double = relative_y * HID_MAX / screen_height_;
    const int hid_x_int = std::clamp(static_cast<int>(std::round(hid_x_double)), 0, static_cast<int>(HID_MAX));
    const int hid_y_int = std::clamp(static_cast<int>(std::round(hid_y_double)), 0, static_cast<int>(HID_MAX));
    return {static_cast<std::int16_t>(hid_x_int), static_cast<std::int16_t>(hid_y_int)};
}

std::pair<int, int> AbsoluteMouseHandler::hid_to_screen(std::int16_t hid_x, std::int16_t hid_y) const {
    std::lock_guard lock(state_mutex_);
    const double screen_x_double = static_cast<double>(hid_x) * screen_width_ / HID_MAX;
    const double screen_y_double = static_cast<double>(hid_y) * screen_height_ / HID_MAX;
    return {static_cast<int>(std::round(screen_x_double)) + screen_x1_,
            static_cast<int>(std::round(screen_y_double)) + screen_y1_};
}

void AbsoluteMouseHandler::set_position(int x, int y) {
    const auto [hid_x, hid_y] = screen_to_hid(x, y);
    set_position_raw(hid_x, hid_y);
}

void AbsoluteMouseHandler::set_position_raw(std::int16_t x, std::int16_t y) {
    {
        std::lock_guard lock(state_mutex_);
        // HID 报告只有 16 位无符号逻辑范围 0..32767，超范围值钳位
        hid_x_ = static_cast<std::int16_t>(std::clamp(static_cast<int>(x), 0, static_cast<int>(HID_MAX)));
        hid_y_ = static_cast<std::int16_t>(std::clamp(static_cast<int>(y), 0, static_cast<int>(HID_MAX)));
    }
    mark_dirty();
}

void AbsoluteMouseHandler::move_raw(std::int16_t from_x, std::int16_t from_y, std::int16_t to_x,
                                    std::int16_t to_y, int duration_ms,
                                    std::function<void(std::int16_t, std::int16_t)> callback) {
    // 每 10ms 一步：主机按报告间隔采样，步数太密会产生大量无意义报告
    const int steps = std::max(1, duration_ms / 10);
    const double dx = static_cast<double>(to_x - from_x) / steps;
    const double dy = static_cast<double>(to_y - from_y) / steps;

    for (int i = 1; i <= steps && !stop_motion_.load(std::memory_order_acquire); ++i) {
        const auto x = static_cast<std::int16_t>(from_x + dx * i);
        const auto y = static_cast<std::int16_t>(from_y + dy * i);
        set_position_raw(x, y);
        if (callback) {
            callback(x, y);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

void AbsoluteMouseHandler::move(int from_x, int from_y, int to_x, int to_y, int duration_ms,
                                std::function<void(int, int)> callback) {
    const auto [from_hid_x, from_hid_y] = screen_to_hid(from_x, from_y);
    const auto [to_hid_x, to_hid_y] = screen_to_hid(to_x, to_y);
    move_raw(from_hid_x, from_hid_y, to_hid_x, to_hid_y, duration_ms,
             [this, callback](std::int16_t x, std::int16_t y) {
                 if (callback) {
                     const auto [sx, sy] = hid_to_screen(x, y);
                     callback(sx, sy);
                 }
             });
}

void AbsoluteMouseHandler::humanized_move(int from_x, int from_y, int to_x, int to_y, int duration_ms,
                                          std::function<void(int, int)> callback) {
    const auto [from_hid_x, from_hid_y] = screen_to_hid(from_x, from_y);
    const auto [to_hid_x, to_hid_y] = screen_to_hid(to_x, to_y);

    std::random_device rd;
    // 混合 random_device 和时间戳确保每次调用的随机序列不同
    const auto nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::high_resolution_clock::now().time_since_epoch())
                               .count();
    std::seed_seq seed{rd(), static_cast<std::uint32_t>(nanos), static_cast<std::uint32_t>(nanos >> 32)};
    std::mt19937 gen(seed);
    // 速度变化范围加大、约 5% 概率停顿，模拟真人节奏
    std::uniform_real_distribution<double> speed_dist(0.7, 1.3);
    std::uniform_int_distribution<int> pause_dist(0, 100);
    std::uniform_int_distribution<int> pause_len_dist(15, 80);
    // 抖动幅度：约 3-8 像素的随机偏移（HID 坐标）
    std::uniform_real_distribution<double> jitter_target(-200.0, 200.0);

    const double mid_x = (from_hid_x + to_hid_x) / 2.0;
    const double mid_y = (from_hid_y + to_hid_y) / 2.0;
    const double distance = std::sqrt(std::pow(to_hid_x - from_hid_x, 2) + std::pow(to_hid_y - from_hid_y, 2));
    // 贝塞尔控制点偏移：确保路径有明显弯曲而不是直线微调；控制点放在
    // 线段垂直方向，再叠加一点沿线方向的随机偏移
    const double offset_factor = std::min(distance * 0.25, 5000.0);
    const double dx = to_hid_x - from_hid_x;
    const double dy = to_hid_y - from_hid_y;
    const double len = std::sqrt(dx * dx + dy * dy);
    const double perp_x = len > 0 ? -dy / len : 0;
    const double perp_y = len > 0 ? dx / len : 0;
    std::uniform_real_distribution<double> perp_dist(-offset_factor, offset_factor);
    std::uniform_real_distribution<double> along_dist(-distance * 0.1, distance * 0.1);
    const double ctrl1_x = (from_hid_x + mid_x) / 2.0 + perp_dist(gen) * perp_x +
                           along_dist(gen) * dx / (len > 0 ? len : 1);
    const double ctrl1_y = (from_hid_y + mid_y) / 2.0 + perp_dist(gen) * perp_y +
                           along_dist(gen) * dy / (len > 0 ? len : 1);
    const double ctrl2_x = (mid_x + to_hid_x) / 2.0 + perp_dist(gen) * perp_x +
                           along_dist(gen) * dx / (len > 0 ? len : 1);
    const double ctrl2_y = (mid_y + to_hid_y) / 2.0 + perp_dist(gen) * perp_y +
                           along_dist(gen) * dy / (len > 0 ? len : 1);

    // 三次贝塞尔曲线：B(t) = (1-t)^3*P0 + 3*(1-t)^2*t*P1 +
    // 3*(1-t)*t^2*P2 + t^3*P3
    auto bezier = [&](double t) {
        const double u = 1.0 - t;
        return std::pair<double, double>{
                u * u * u * from_hid_x + 3 * u * u * t * ctrl1_x + 3 * u * t * t * ctrl2_x + t * t * t * to_hid_x,
                u * u * u * from_hid_y + 3 * u * u * t * ctrl1_y + 3 * u * t * t * ctrl2_y + t * t * t * to_hid_y,
        };
    };

    const int base_steps = std::max(1, duration_ms / 5);
    double t = 0.0;
    double current_speed = 1.0;
    // 抖动用连续随机游走，避免逐帧独立跳变产生明显锯齿；每 10-30 步
    // 重新生成目标偏移
    double jitter_x_current = 0.0;
    double jitter_y_current = 0.0;
    double jitter_x_target = jitter_target(gen);
    double jitter_y_target = jitter_target(gen);
    int jitter_retarget_counter = 0;

    while (t < 1.0 && !stop_motion_.load(std::memory_order_acquire)) {
        const double speed_target = speed_dist(gen);
        current_speed = current_speed * 0.7 + speed_target * 0.3;
        t = std::min(t + current_speed / base_steps, 1.0);

        jitter_x_current += (jitter_x_target - jitter_x_current) * 0.1;
        jitter_y_current += (jitter_y_target - jitter_y_current) * 0.1;
        if (++jitter_retarget_counter > 10 + static_cast<int>(gen() % 20)) {
            jitter_x_target = jitter_target(gen);
            jitter_y_target = jitter_target(gen);
            jitter_retarget_counter = 0;
        }

        const auto [bezier_x, bezier_y] = bezier(t);
        const auto x = static_cast<std::int16_t>(std::clamp(
                static_cast<int>(std::round(bezier_x + jitter_x_current)), 0, static_cast<int>(HID_MAX)));
        const auto y = static_cast<std::int16_t>(std::clamp(
                static_cast<int>(std::round(bezier_y + jitter_y_current)), 0, static_cast<int>(HID_MAX)));
        set_position_raw(x, y);
        if (callback) {
            const auto [sx, sy] = hid_to_screen(x, y);
            callback(sx, sy);
        }
        // 约 5% 概率随机停顿，模拟真人手部动作
        if (pause_dist(gen) < 5) {
            std::this_thread::sleep_for(std::chrono::milliseconds(pause_len_dist(gen)));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    set_position_raw(to_hid_x, to_hid_y);
    if (callback) {
        callback(to_x, to_y);
    }
}

void AbsoluteMouseHandler::set_button(bool &field, bool pressed) {
    {
        std::lock_guard lock(state_mutex_);
        field = pressed;
    }
    mark_dirty();
}

void AbsoluteMouseHandler::set_left_button(bool pressed) {
    set_button(left_button_, pressed);
}

void AbsoluteMouseHandler::set_right_button(bool pressed) {
    set_button(right_button_, pressed);
}

void AbsoluteMouseHandler::set_middle_button(bool pressed) {
    set_button(middle_button_, pressed);
}

void AbsoluteMouseHandler::set_wheel(std::int8_t delta) {
    {
        std::lock_guard lock(state_mutex_);
        wheel_ = delta;
    }
    mark_dirty();
}

void AbsoluteMouseHandler::left_click(int x, int y, int delay_ms) {
    set_position(x, y);
    set_left_button(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
    set_left_button(false);
}

void AbsoluteMouseHandler::right_click(int x, int y, int delay_ms) {
    set_position(x, y);
    set_right_button(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
    set_right_button(false);
}

void AbsoluteMouseHandler::middle_click(int x, int y, int delay_ms) {
    set_position(x, y);
    set_middle_button(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
    set_middle_button(false);
}

void AbsoluteMouseHandler::double_click(int x, int y, int delay_ms) {
    left_click(x, y, delay_ms / 2);
    std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
    left_click(x, y, delay_ms / 2);
}

void AbsoluteMouseHandler::drag(int from_x, int from_y, int to_x, int to_y, int duration_ms,
                                std::function<void(int, int)> callback) {
    set_position(from_x, from_y);
    set_left_button(true);
    move(from_x, from_y, to_x, to_y, duration_ms, callback);
    set_left_button(false);
}

void AbsoluteMouseHandler::humanized_drag(int from_x, int from_y, int to_x, int to_y, int duration_ms,
                                          std::function<void(int, int)> callback) {
    set_position(from_x, from_y);
    set_left_button(true);
    humanized_move(from_x, from_y, to_x, to_y, duration_ms, callback);
    set_left_button(false);
}

std::size_t AbsoluteMouseHandler::fill_report(std::span<std::uint8_t> buffer) {
    // 6 字节报告，布局见 AbsoluteMouseReportDescriptor.h：
    // [0] 按钮位图，[1-2] X 16 位小端，[3-4] Y 16 位小端，[5] 滚轮
    std::array<std::uint8_t, 6> report{};
    if (left_button_) {
        report[0] |= 0x01;
    }
    if (right_button_) {
        report[0] |= 0x02;
    }
    if (middle_button_) {
        report[0] |= 0x04;
    }
    const auto x = static_cast<std::uint16_t>(hid_x_);
    const auto y = static_cast<std::uint16_t>(hid_y_);
    report[1] = static_cast<std::uint8_t>(x & 0xFF);
    report[2] = static_cast<std::uint8_t>(x >> 8);
    report[3] = static_cast<std::uint8_t>(y & 0xFF);
    report[4] = static_cast<std::uint8_t>(y >> 8);
    report[5] = static_cast<std::uint8_t>(wheel_);
    wheel_ = 0;

    const auto length = std::min(buffer.size(), report.size());
    std::copy_n(report.begin(), length, buffer.begin());
    return length;
}

AbsoluteMouseHandler::ButtonState AbsoluteMouseHandler::get_button_state() const {
    std::lock_guard lock(state_mutex_);
    return ButtonState{
            .left_button = left_button_,
            .right_button = right_button_,
            .middle_button = middle_button_,
            .wheel = wheel_,
    };
}

} // namespace usbipdcpp::device
