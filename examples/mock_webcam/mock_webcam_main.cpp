#include <spdlog/spdlog.h>

#include <algorithm>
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
#include "usbipdcpp/device/functions/UvcCameraFunction.h"
#include "usbipdcpp/device/devices/UacHandler.h"
#include "usbipdcpp/device/devices/UvcHandler.h"
#include "usbipdcpp/device/audio_sources/FourierSource.h"
#include "usbipdcpp/device/audio_sources/SineWaveSource.h"
#include "usbipdcpp/device/video_sources/ColorBarSource.h"
#ifdef USBIPDCPP_USE_FFMPEG
#include "AudioVideoFileSource.h"
#endif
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
    auto opts = make_example_options("mock_webcam", "USB/IP composite device: UVC camera + UAC microphone");
    auto options_group = opts.add_options();
    options_group
        ("width", "Video width", cxxopts::value<int>()->default_value("320"))
        ("height", "Video height", cxxopts::value<int>()->default_value("240"))
        ("fps", "Frame rate", cxxopts::value<int>()->default_value("15"))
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
#ifdef USBIPDCPP_USE_FFMPEG
    // 仅 FFmpeg 可用时注册 --video：音画同步模式（视频轨 → UVC、音轨 → UAC，
    // 同一文件同一时间轴）。不可用的构建里 -h 不显示该选项，直接传也会被
    // cxxopts 按未知选项拒绝
    options_group("video", "Audio+video file for A/V-synchronized output (requires FFmpeg)",
                  cxxopts::value<std::string>());
#endif
#ifdef USBIPDCPP_USE_MINIAUDIO
    // 仅 miniaudio 可用时注册 --audio：不可用的构建里 -h 不显示该选项，
    // 直接传也会被 cxxopts 按未知选项拒绝（parse_example_args 打印 help 退出）
    options_group("audio", "Audio file to play instead of sine (WAV/MP3/FLAC/OGG)", cxxopts::value<std::string>());
#endif
    auto result = parse_example_args(opts, argc, argv);
    auto port = result["port"].as<std::uint16_t>();
    auto busid = result["busid"].as<std::string>();
    auto width = result["width"].as<int>();
    auto height = result["height"].as<int>();
    auto fps = result["fps"].as<int>();
    auto freq = result["freq"].as<int>();
    auto channels = result["channels"].as<int>();
    auto amp = result["amp"].as<int>();
    auto clamp = result["clamp"].as<bool>();
#ifdef USBIPDCPP_USE_MINIAUDIO
    auto has_audio = result.count("audio") > 0;
#else
    auto has_audio = false; // --audio 未注册（无 miniaudio 构建）
#endif
#ifdef USBIPDCPP_USE_FFMPEG
    auto has_video = result.count("video") > 0;
#else
    auto has_video = false; // --video 未注册（无 FFmpeg 构建）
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

    // 视频源 + 音频源：--video 提供时用音画同步文件源（FFmpeg 同时解视频轨和
    // 音轨，音频消费推进主时钟、视频帧按主时钟对齐取帧）；否则彩条视频 +
    // 合成音频（sine/fourier/--audio 文件）
    std::unique_ptr<VideoSource> video_source;
    std::unique_ptr<AudioSource> source;
    bool av_file_mode = false;
#ifdef USBIPDCPP_USE_FFMPEG
    if (has_video) {
        auto av_state = std::make_shared<AudioVideoFileState>(result["video"].as<std::string>(), rates);
        if (!av_state->ok()) {
            SPDLOG_ERROR("FFmpeg 音视频源初始化失败，退出");
            return 1;
        }
        video_source = std::make_unique<FfmpegVideoSourceView>(av_state);
        source = std::make_unique<FfmpegAudioSourceView>(av_state);
        av_file_mode = true;
    } else
#endif
    {
        video_source = std::make_unique<ColorBarSource>(width, height, fps);
        source = create_source(result, rates, harmonics, channels, freq, amp, !clamp);
    }
    // 声道数以音源实际为准
    channels = source->current_format().channels;

    // 接口 0-1：UVC（VC + VS），接口 2-3：UAC 麦克风（AC + AS）。
    // UAC AS 的 ISO IN 用 0x83 不用 0x81：端点号设备内唯一，0x81 已被 UVC VS 占用
    // （对齐内核 g_webcam：uvc 用 ep1、uac 用 ep2/3）；builder 会校验端点冲突
    auto build = VirtualDeviceBuilder(busid, 0x1234, 0x5685)
                         .set_path("/usbipdcpp/mock_webcam")
                         .set_speed(UsbSpeed::High)
                         .set_device_bcd(Version{1, 0, 0})
                         .add(make_uvc_camera_function(std::move(video_source)))
                         .add(make_uac_microphone_function(
                                 std::move(source),
                                 UacDeviceConfig{.channels = static_cast<std::uint8_t>(channels)},
                                 UacFunctionEndpointConfig{.as_iso = 0x83}))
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
    auto mode_str = av_file_mode ? std::string("AV file (A/V synchronized)")
                                 : (has_audio ? std::string("audio file")
                                              : (has_harmonics ? std::string("fourier harmonics")
                                                               : std::to_string(freq) + "Hz sine"));
    if (av_file_mode) {
        SPDLOG_INFO("Mock webcam started on port {}, busid {}, video from {}, mic {}, {}ch, rates [{}]", port, busid,
                    result["video"].as<std::string>(), mode_str, channels, rates_str);
    } else {
        SPDLOG_INFO("Mock webcam started on port {}, busid {}, {}x{}@{}fps + mic {}, {}ch, rates [{}]", port, busid,
                    width, height, fps, mode_str, channels, rates_str);
    }
    SPDLOG_INFO("Connect: usbip attach -r <host> -b {}", busid);
    SPDLOG_INFO("Running... (Ctrl+C / SIGTERM / Enter to stop)");

    wait_for_exit();

    server.stop();
    return 0;
}
