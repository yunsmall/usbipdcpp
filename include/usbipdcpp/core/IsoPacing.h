#pragma once

namespace usbipdcpp {

/**
 * @brief 等时传输的节拍来源
 *
 * 等时传输必须按固定帧节奏收发，但节拍从哪来取决于传输后端：
 * - Software：后端没有总线帧时钟（USB/IP、loopback、usbredir），由设备栈
 *   按数据时长延迟应答来模拟帧节奏；
 * - Hardware：控制器按 SOF/微帧给节拍（DCD、raw-gadget），设备栈只负责
 *   准备/消费一帧的数据，完成事件由硬件驱动。
 */
enum class IsoPacing {
    Software,
    Hardware
};

} // namespace usbipdcpp
