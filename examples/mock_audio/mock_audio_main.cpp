#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <iostream>
#include <memory>
#include <sstream>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN // 阻止 windows.h 拉入 winsock.h（项目用 winsock2，顺序冲突）
#define NOMINMAX // 阻止 windows.h 定义 min/max 宏（项目用 std::min/std::max）
#include <windows.h>
#include <mmsystem.h>
// MSVC/clang-cl 链接 winmm（timeBeginPeriod）
#pragma comment(lib, "winmm.lib")
#endif

#include "../example_utils.h"
#include "usbipdcpp/core/Device.h"
#include "usbipdcpp/transport/usbip/Server.h"
#include "usbipdcpp/device/VirtualDeviceBuilder.h"
#include "usbipdcpp/device/functions/UacFunction.h"
#include "usbipdcpp/device/devices/UacHandler.h"
#include "usbipdcpp/device/audio_sources/FourierSource.h"
#include "usbipdcpp/device/audio_sources/SineWaveSource.h"
#ifdef USBIPDCPP_USE_MINIAUDIO
#include "AudioFileSource.h"
#endif

using namespace usbipdcpp;
using namespace usbipdcpp::device;
using namespace usbipdcpp::device;
using namespace usbipdcpp::usbip;

/// 解析逗号分隔的采样率列表，如 "48000,16000,8000"
static std::vector<std::uint32_t> parse_sample_rates(const std::string &str) {
    std::vector<std::uint32_t> rates;
    std::stringstream ss(str);
    std::string item;
    while (std::getline(ss, item, ',')) {
        auto rate = std::stoul(item);
        if (rate > 0) {
            rates.push_back(static_cast<std::uint32_t>(rate));
        }
    }
    return rates;
}

/// 解析谐波列表，如 "440:50,880:25:1.5708"（频率Hz:幅度百分比[:相位弧度]，相位可省略
/// 默认 0；幅度可为负值表示反相，即相位翻转 π）。
/// 合成公式：y(t) = Σ A_k·sin(2π·f_k·t + φ_k)
/// 方波前 3 谐波示例（440Hz，原始傅里叶系数 4/(kπ)，k 为奇数）：
/// "440:127.324,1320:42.441,2200:25.465"——叠加峰值超满幅时默认整体除以峰值
/// 不削波（波形形状不变），--clamp 改为直接削波
static std::vector<FourierHarmonic> parse_harmonics(const std::string &str) {
    std::vector<FourierHarmonic> result;
    std::stringstream ss(str);
    std::string item;
    while (std::getline(ss, item, ',')) {
        std::stringstream is(item);
        std::string freq_str, amp_str, phase_str;
        if (!std::getline(is, freq_str, ':') || !std::getline(is, amp_str, ':')) {
            continue;
        }
        FourierHarmonic h;
        h.frequency = static_cast<std::uint32_t>(std::stoul(freq_str));
        h.amplitude = std::stod(amp_str) / 100.0;
        if (std::getline(is, phase_str)) {
            h.phase = std::stod(phase_str);
        }
        result.push_back(h);
    }
    return result;
}

/// 创建音频源：--audio 文件源（文件打不开时软失败输出静音，同 FfmpegSource 做法）、
/// --harmonics 傅里叶级数合成、否则正弦波
static std::unique_ptr<AudioSource> create_source(const cxxopts::ParseResult &result,
                                                  const std::vector<std::uint32_t> &rates,
                                                  const std::vector<FourierHarmonic> &harmonics,
                                                  int channels, int freq, int amp, bool normalize) {
#ifdef USBIPDCPP_USE_MINIAUDIO
    if (result.count("audio") > 0) {
        return std::make_unique<AudioFileSource>(result["audio"].as<std::string>(), rates);
    }
#endif
    if (!harmonics.empty()) {
        return std::make_unique<FourierSource>(harmonics, rates, static_cast<std::uint16_t>(channels), normalize);
    }
    return std::make_unique<SineWaveSource>(static_cast<std::uint32_t>(freq), rates,
                                            static_cast<std::uint16_t>(channels), amp / 100.0);
}

int main(int argc, char **argv) {
    auto opts = make_example_options("mock_audio", "USB/IP virtual UAC microphone");
    auto options_group = opts.add_options();
    options_group
        ("freq", "Sine frequency in Hz (integer)", cxxopts::value<int>()->default_value("440"))
        ("rates", "Comma-separated sample rate list in Hz (first is initial)",
         cxxopts::value<std::string>()->default_value("48000"))
        ("channels", "Channel count (1 or 2)", cxxopts::value<int>()->default_value("1"))
        ("amp", "Amplitude 0-100 (percent of full scale)", cxxopts::value<int>()->default_value("50"))
        ("harmonics",
         "Fourier series synthesis: y(t)=sum(A_k*sin(2*pi*f_k*t+phi_k)); harmonics "
         "\"freq:amp[:phase],...\" (freq integer Hz, amp percent of full scale, may be "
         "negative for phase inversion, phase radians default 0; overrides sine). "
         "Square wave example at 440Hz, first 3 harmonics (raw coeffs 4/(k*pi)): "
         "\"440:127.324,1320:42.441,2200:25.465\"",
         cxxopts::value<std::string>())
        ("clamp", "Clip over-limit samples to full scale instead of scaling the whole "
         "wave down by the peak (default: scale only when peak exceeds full scale)",
         cxxopts::value<bool>()->default_value("false")->implicit_value("true"));
#ifdef USBIPDCPP_USE_MINIAUDIO
    // 仅 miniaudio 可用时注册 --audio：不可用的构建里 -h 不显示该选项，
    // 直接传也会被 cxxopts 按未知选项拒绝（parse_example_args 打印 help 退出）
    options_group("audio", "Audio file to play instead of sine (WAV/MP3/FLAC/OGG)", cxxopts::value<std::string>());
#endif
    auto result = parse_example_args(opts, argc, argv);
    auto port = result["port"].as<std::uint16_t>();
    auto busid = result["busid"].as<std::string>();
    auto freq = result["freq"].as<int>();
    auto channels = result["channels"].as<int>();
    auto amp = result["amp"].as<int>();
    auto clamp = result["clamp"].as<bool>();
#ifdef USBIPDCPP_USE_MINIAUDIO
    auto has_audio = result.count("audio") > 0;
#else
    auto has_audio = false; // --audio 未注册（无 miniaudio 构建）
#endif
    auto has_harmonics = result.count("harmonics") > 0;

    // 列表参数解析（stoul/stod 对非法输入抛异常，转成友好报错退出）
    std::vector<std::uint32_t> rates;
    std::vector<FourierHarmonic> harmonics;
    try {
        rates = parse_sample_rates(result["rates"].as<std::string>());
        if (has_harmonics) {
            harmonics = parse_harmonics(result["harmonics"].as<std::string>());
        }
    } catch (const std::exception &e) {
        std::cerr << "Failed to parse rates/harmonics: " << e.what() << std::endl;
        return 1;
    }

    if (rates.empty()) {
        std::cerr << "Sample rate list must contain at least one positive rate" << std::endl;
        return 1;
    }
    if (channels != 1 && channels != 2) {
        std::cerr << "Channel count must be 1 or 2" << std::endl;
        return 1;
    }
    if (has_harmonics && harmonics.empty()) {
        std::cerr << "Harmonics list is empty or malformed, use \"freq:amp[:phase],...\"" << std::endl;
        return 1;
    }

    spdlog::set_level(spdlog::level::trace);

    // 音频源：--audio 提供时用文件音源（声道数由文件决定，--channels 忽略）；
    // --harmonics 提供时用傅里叶级数合成；否则正弦波。
    // 文件打不开时 AudioFileSource 软失败（日志报错 + 输出静音），设备仍可枚举（同 FfmpegSource 做法）
    auto source = create_source(result, rates, harmonics, channels, freq, amp, !clamp);
    // 声道数以音源实际为准
    channels = source->current_format().channels;

    auto build = VirtualDeviceBuilder(busid, 0x1234, 0x5682)
                         .set_path("/usbipdcpp/mock_audio")
                         .set_speed(UsbSpeed::High)
                         .set_device_bcd(Version{1, 0, 0})
                         .add(make_uac_microphone_function(
                                 std::move(source),
                                 UacDeviceConfig{.channels = static_cast<std::uint8_t>(channels)}))
                         .build();
    if (!build) {
        SPDLOG_ERROR("虚拟设备构建失败：{}", build.error.message());
        return 1;
    }
    auto device = std::move(build.device);

    Server server;
    server.add_device(device);

    asio::ip::tcp::endpoint endpoint{asio::ip::tcp::v4(), port};

    if (auto ec = server.start(endpoint); ec) {
        SPDLOG_ERROR("服务器启动失败：{}", ec.message());
        return 1;
    }

    std::string rates_str;
    for (auto r: rates)
        rates_str += std::to_string(r) + " ";
    auto mode_str = has_audio ? std::string("audio file")
                              : (has_harmonics ? std::string("fourier harmonics")
                                               : std::to_string(freq) + "Hz sine");
    SPDLOG_INFO("Mock UAC microphone started on port {}, busid {}, {}, {}ch, rates [{}]", port, busid, mode_str,
                channels, rates_str);
    SPDLOG_INFO("Connect: usbip attach -r <host> -b {}", busid);
    SPDLOG_INFO("Running... (Ctrl+C / SIGTERM / Enter to stop)");

    wait_for_exit();

    server.stop();
    return 0;
}
