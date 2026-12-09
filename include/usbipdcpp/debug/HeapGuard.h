#pragma once

#include <cstddef>

namespace usbipdcpp::debug {

/**
 * @brief 开始统计堆分配
 *
 * 配套的静态库（CMake 选项 USBIPDCPP_BUILD_HEAP_GUARD）替换全局
 * operator new/delete，只能在整个进程里出现一份。典型用法：设备初始化和
 * 连接建立完成后 arm，跑最坏情况用例，disarm 后断言 heap_allocation_count()
 * 为 0；固件构建可把 abort_on_allocation 设为 true，第一次分配直接停机。
 *
 * @param abort_on_allocation true = 武装期间发生分配立即 std::abort()
 */
void arm_heap_guard(bool abort_on_allocation = false);

/// 停止统计（之后再发生的分配不计数、不中止）
void disarm_heap_guard();

/// 上次 arm 以来发生的堆分配次数
std::size_t heap_allocation_count();

/// 当前是否处于武装状态
bool heap_guard_armed();

} // namespace usbipdcpp::debug
