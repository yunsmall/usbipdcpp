#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

#include "usbipdcpp/utils/BuildConfig.h"
#include "usbipdcpp/utils/FixedVector.h"
#include "usbipdcpp/utils/RingBuffer.h"
#include "usbipdcpp/utils/utils.h"

namespace usbipdcpp::device {

/**
 * @brief 设备模型内部队列的存储选择
 *
 * 零堆构建用 FixedVector（容量编译期固定，运行期不分配）；普通构建用
 * std::vector（容量按需增长）。设备类只通过本别名选择存储，不重复写
 * std::conditional_t。
 */
template<typename T, std::size_t FixedCapacity>
using RuntimeQueue = std::conditional_t<config::device_runtime_no_heap,
                                        FixedVector<T, FixedCapacity>,
                                        std::vector<T>>;

/**
 * @brief 固定容量环形队列（FIFO，出队 O(1)）
 *
 * FixedVector 的 erase(begin) 会搬移后面的元素；消息/传输槽都是几 KB，
 * 每取一笔都 memmove 整个队列会把吞吐压到几十 MB/s。本类用 head/count
 * 索引 + optional 槽位，push/pop 都不搬移数据。
 */
template<typename T, std::size_t N>
class FixedRingQueue {
    static_assert(N > 0, "FixedRingQueue capacity must be greater than 0");

public:
    /**
     * @brief 队列是否为空
     * @return 没有元素返回 true
     */
    [[nodiscard]] bool empty() const noexcept {
        return count_ == 0;
    }

    /**
     * @brief 当前元素个数
     * @return 已入队元素数
     */
    [[nodiscard]] std::size_t size() const noexcept {
        return count_;
    }

    /**
     * @brief 队列是否已满
     * @return 元素数达到编译期容量返回 true
     */
    [[nodiscard]] bool full() const noexcept {
        return count_ == N;
    }

    /**
     * @brief 访问队头元素（调用方保证非空）
     * @return 队头元素引用
     */
    [[nodiscard]] T &front() noexcept {
        return *slots_[head_];
    }

    /**
     * @brief 访问队头元素（调用方保证非空）
     * @return 队头元素常量引用
     */
    [[nodiscard]] const T &front() const noexcept {
        return *slots_[head_];
    }

    /**
     * @brief 访问队尾元素（调用方保证非空）
     * @return 队尾元素引用
     */
    [[nodiscard]] T &back() noexcept {
        return *slots_[(head_ + count_ - 1) % N];
    }

    /**
     * @brief 访问队尾元素（调用方保证非空）
     * @return 队尾元素常量引用
     */
    [[nodiscard]] const T &back() const noexcept {
        return *slots_[(head_ + count_ - 1) % N];
    }

    /**
     * @brief 弹出队头元素；空队列调用是安全的空操作
     */
    void pop_front() noexcept {
        if (count_ == 0) {
            return;
        }
        slots_[head_].reset();
        head_ = (head_ + 1) % N;
        --count_;
    }

    /**
     * @brief 弹出队尾元素；空队列调用是安全的空操作
     */
    void pop_back() noexcept {
        if (count_ == 0) {
            return;
        }
        slots_[(head_ + count_ - 1) % N].reset();
        --count_;
    }

    /**
     * @brief 清空所有元素并复位索引
     */
    void clear() noexcept {
        for (auto &slot: slots_) {
            slot.reset();
        }
        head_ = 0;
        count_ = 0;
    }

    /**
     * @brief 在队尾原地构造一个元素
     * @param args 元素构造函数参数
     * @return 新元素的指针；队列已满返回 nullptr
     */
    template<typename... Args>
    T *try_emplace_back(Args &&...args) {
        if (full()) {
            return nullptr;
        }
        auto &slot = slots_[(head_ + count_) % N];
        slot.emplace(std::forward<Args>(args)...);
        ++count_;
        return &*slot;
    }

    /**
     * @brief 把一个元素移动到队尾
     * @param value 要入队的元素
     * @return 入队成功返回 true；队列已满返回 false
     */
    bool try_push_back(T &&value) {
        return try_emplace_back(std::move(value)) != nullptr;
    }

    /**
     * @brief 按队列顺序访问元素（仅测试/调试使用）
     * @param index 0 表示队头
     * @return 对应位置的元素引用；越界是未定义行为
     */
    [[nodiscard]] T &operator[](std::size_t index) noexcept {
        return *slots_[(head_ + index) % N];
    }

    /**
     * @brief 按队列顺序访问元素（仅测试/调试使用）
     * @param index 0 表示队头
     * @return 对应位置的元素常量引用；越界是未定义行为
     */
    [[nodiscard]] const T &operator[](std::size_t index) const noexcept {
        return *slots_[(head_ + index) % N];
    }

private:
    std::array<std::optional<T>, N> slots_{};
    std::size_t head_ = 0;
    std::size_t count_ = 0;
};

/**
 * @brief 零堆用固定环形队列，普通构建用 std::deque
 *
 * 两端插入/删除都是 O(1)，适合每端点的小容量传输队列。
 */
template<typename T, std::size_t FixedCapacity>
using RuntimeRingQueue = std::conditional_t<config::device_runtime_no_heap,
                                             FixedRingQueue<T, FixedCapacity>,
                                             std::deque<T>>;

/**
 * @brief 向队列尾部追加一个元素
 * @param queue 目标队列
 * @param value 要追加的元素
 * @return false 表示固定容量已满（普通构建总是成功）
 */
template<typename Queue>
bool try_push_runtime(Queue &queue, auto &&value) {
    if constexpr (requires { queue.try_push_back(std::forward<decltype(value)>(value)); }) {
        return queue.try_push_back(std::forward<decltype(value)>(value));
    }
    else {
        queue.push_back(std::forward<decltype(value)>(value));
        return true;
    }
}

/**
 * @brief 从队头删除一个元素（FixedVector 没有 pop_front）
 * @param queue 目标队列；空队列调用是安全的空操作
 */
template<typename Queue>
void pop_front_runtime(Queue &queue) {
    if constexpr (requires { queue.pop_front(); }) {
        // deque 等动态容器的 pop_front 对空队列是未定义行为
        if (!queue.empty()) {
            queue.pop_front();
        }
    }
    else if (!queue.empty()) {
        queue.erase(queue.begin());
    }
}

/**
 * @brief 从队尾删除一个元素
 * @param queue 目标队列；空队列调用是安全的空操作
 */
template<typename Queue>
void pop_back_runtime(Queue &queue) {
    if constexpr (requires { queue.pop_back(); }) {
        // deque 等动态容器的 pop_back 对空队列是未定义行为
        if (!queue.empty()) {
            queue.pop_back();
        }
    }
}

/**
 * @brief 原地构造队尾元素并返回指针
 * @param queue 目标队列
 * @param args 元素构造函数参数
 * @return 新元素指针；固定环队列满时返回 nullptr
 */
template<typename Queue, typename... Args>
auto *try_emplace_runtime(Queue &queue, Args &&...args) {
    if constexpr (requires { queue.try_emplace_back(std::forward<Args>(args)...); }) {
        return queue.try_emplace_back(std::forward<Args>(args)...);
    }
    else {
        queue.emplace_back(std::forward<Args>(args)...);
        return &queue.back();
    }
}

/**
 * @brief 把元素插到队头（固定/动态连续容器统一实现）
 * @param queue 目标队列（需要支持 begin()/end()）
 * @param value 要插入的元素
 * @return false 表示固定容量已满
 */
template<typename Queue>
bool push_front_runtime(Queue &queue, auto &&value) {
    if (!try_push_runtime(queue, std::forward<decltype(value)>(value))) {
        return false;
    }
    if (queue.size() > 1) {
        std::rotate(queue.begin(), queue.end() - 1, queue.end());
    }
    return true;
}

/**
 * @brief 用区间内容替换容器内容
 *
 * 零堆的 FixedVector 用 try_assign（超容量返回 false 且不改内容），普通
 * 容器用 assign。设备类统一调用本函数，不需要各自写条件编译。
 * @param container 目标容器
 * @param first 区间起始
 * @param last 区间结束
 * @return false 表示固定容量放不下（内容保持不变）
 */
template<typename Container, typename InputIt>
bool try_assign_bytes(Container &container, InputIt first, InputIt last) {
    if constexpr (requires { container.try_assign(first, last); }) {
        return container.try_assign(first, last);
    }
    else {
        container.assign(first, last);
        return true;
    }
}

/**
 * @brief 设备类内部的消息队列：零堆构建用固定槽位，普通构建用动态容器
 *
 * 消息队列只保存设备类自己的数据缓冲；“请求排队”由桥/传输层负责，
 * 设备类不需要把挂起请求和缓冲绑在一起。本类只提供数据缓冲：
 * - 零堆构建（config::device_runtime_no_heap）：FixedVector 嵌套，槽数和单条消息
 *   上限来自 config::in_message_slots / in_message_bytes，运行期不分配；
 * - 普通构建：std::deque<std::vector>，容量可运行时限制。
 *
 * 两种形态接口一致，设备类不需要写条件编译。
 *
 * @tparam Slots 固定构建的消息槽数
 * @tparam SlotBytes 固定构建的单条消息字节上限
 */
template<std::size_t Slots, std::size_t SlotBytes, bool Fixed = config::device_runtime_no_heap>
class MessageQueue;

template<std::size_t Slots, std::size_t SlotBytes>
class MessageQueue<Slots, SlotBytes, true> {
public:
    using Message = FixedVector<std::uint8_t, SlotBytes>;

    /**
     * @brief 队列是否为空
     * @return 没有消息返回 true
     */
    [[nodiscard]] bool empty() const noexcept {
        return queue_.empty();
    }

    /**
     * @brief 当前消息条数
     * @return 已入队消息数
     */
    [[nodiscard]] std::size_t size() const noexcept {
        return queue_.size();
    }

    /**
     * @brief 队列是否达到有效上限
     * @return 消息数不小于运行时/编译期上限返回 true
     */
    [[nodiscard]] bool full() const noexcept {
        return queue_.size() >= limit_;
    }

    /**
     * @brief 清空所有消息
     */
    void clear() noexcept {
        queue_.clear();
    }

    /**
     * @brief 访问队头消息（调用方保证非空）
     * @return 队头消息引用
     */
    [[nodiscard]] Message &front() noexcept {
        return queue_.front();
    }

    /**
     * @brief 访问队头消息（调用方保证非空）
     * @return 队头消息常量引用
     */
    [[nodiscard]] const Message &front() const noexcept {
        return queue_.front();
    }

    /**
     * @brief 弹出队头消息；空队列调用是安全的空操作
     */
    void pop_front() noexcept {
        queue_.pop_front();
    }

    /**
     * @brief 入队一条已构造好的消息
     *
     * 队列满时丢最旧的一条（设备类按“最新状态优先”使用）。
     * @param message 要入队的消息
     */
    void push_back(Message &&message) {
        if (full()) {
            pop_front();
        }
        if (queue_.size() < Slots) {
            queue_.try_push_back(std::move(message));
        }
    }

    /**
     * @brief 从区间构造一条消息并入队
     * @param first 区间起始
     * @param last 区间结束
     * @return 入队成功返回 true；超过单条上限时整条丢弃并返回 false
     */
    template<typename InputIt>
    bool emplace_back(InputIt first, InputIt last) {
        if (full()) {
            pop_front();
        }
        if (queue_.size() >= Slots) {
            return false;
        }
        auto *slot = queue_.try_emplace_back();
        if (slot == nullptr) {
            return false;
        }
        // try_assign 对连续可平凡复制的区间走 memcpy，避免逐字节构造
        if (!slot->try_assign(first, last)) {
            // 超长消息整条丢弃：截断的帧在链路上是坏数据，调用方需要知道
            queue_.pop_back();
            return false;
        }
        return true;
    }

    /**
     * @brief 直接在队列槽位里构造一条消息，省掉临时容器和一次整帧拷贝
     *
     * 回调拿到长度恰为 size 的 span，必须整段填满；返回 false 表示放弃入队。
     * @param size 消息字节数
     * @param fill 填充回调
     * @return 入队成功返回 true；超过单条上限或回调放弃时返回 false
     */
    template<typename Filler>
    bool emplace_back_with(std::size_t size, Filler &&fill) {
        if (full()) {
            pop_front();
        }
        if (queue_.size() >= Slots) {
            return false;
        }
        auto *slot = queue_.try_emplace_back();
        if (slot == nullptr || size > slot->capacity_limit()) {
            if (slot != nullptr) {
                queue_.pop_back();
            }
            return false;
        }
        resize_for_overwrite(*slot, size);
        if (!fill(std::span<std::uint8_t>(slot->data(), size))) {
            queue_.pop_back();
            return false;
        }
        return true;
    }

    /**
     * @brief 运行时限制消息条数
     *
     * 零堆构建的容量由编译期 Slots 决定，这里只能把有效上限改小；
     * 0 表示恢复为编译期容量。
     * @param capacity 新的条数上限；超过 Slots 时按 Slots 截断
     */
    void set_capacity(std::size_t capacity) {
        limit_ = capacity == 0 ? Slots : std::min<std::size_t>(capacity, Slots);
        while (queue_.size() > limit_) {
            pop_front();
        }
    }

private:
    FixedRingQueue<Message, Slots> queue_;
    std::size_t limit_ = Slots;
};

template<std::size_t Slots, std::size_t SlotBytes>
class MessageQueue<Slots, SlotBytes, false> {
public:
    using Message = std::vector<std::uint8_t>;

    /**
     * @brief 队列是否为空
     * @return 没有消息返回 true
     */
    [[nodiscard]] bool empty() const noexcept {
        return queue_.empty();
    }

    /**
     * @brief 当前消息条数
     * @return 已入队消息数
     */
    [[nodiscard]] std::size_t size() const noexcept {
        return queue_.size();
    }

    /**
     * @brief 队列是否达到运行时上限
     * @return 设置了上限且消息数达到上限时返回 true
     */
    [[nodiscard]] bool full() const noexcept {
        return capacity_ != 0 && queue_.size() >= capacity_;
    }

    /**
     * @brief 清空所有消息
     */
    void clear() noexcept {
        while (!queue_.empty()) {
            recycle(std::move(queue_.front()));
            queue_.pop_front();
        }
    }

    /**
     * @brief 访问队头消息（调用方保证非空）
     * @return 队头消息引用
     */
    [[nodiscard]] Message &front() noexcept {
        return queue_.front();
    }

    /**
     * @brief 访问队头消息（调用方保证非空）
     * @return 队头消息常量引用
     */
    [[nodiscard]] const Message &front() const noexcept {
        return queue_.front();
    }

    /**
     * @brief 弹出队头消息；空队列调用是安全的空操作
     */
    void pop_front() noexcept {
        if (!queue_.empty()) {
            recycle(std::move(queue_.front()));
            queue_.pop_front();
        }
    }

    /**
     * @brief 入队一条已构造好的消息
     *
     * 队列达到运行时上限时丢最旧的一条。
     * @param message 要入队的消息
     */
    void push_back(Message &&message) {
        if (full()) {
            pop_front();
        }
        queue_.push_back(std::move(message));
    }

    /**
     * @brief 从区间构造一条消息并入队
     * @param first 区间起始
     * @param last 区间结束
     * @return 普通构建不限制单条大小，总是返回 true
     */
    template<typename InputIt>
    bool emplace_back(InputIt first, InputIt last) {
        if (full()) {
            pop_front();
        }
        // 普通构建不强制单条上限；SlotBytes 只用于零堆形态
        (void) sizeof(SlotBytes);
        auto slot = take_slot();
        slot.assign(first, last);
        queue_.push_back(std::move(slot));
        return true;
    }

    /**
     * @brief 直接在队列槽位里构造一条消息
     * @param size 消息字节数
     * @param fill 填充回调，必须填满长度恰为 size 的 span
     * @return 回调返回值；false 表示放弃入队
     */
    template<typename Filler>
    bool emplace_back_with(std::size_t size, Filler &&fill) {
        if (full()) {
            pop_front();
        }
        auto slot = take_slot();
        slot.resize(size);
        if (!fill(std::span<std::uint8_t>(slot.data(), size))) {
            recycle(std::move(slot));
            return false;
        }
        queue_.push_back(std::move(slot));
        return true;
    }

    /**
     * @brief 运行时限制消息条数
     * @param capacity 新的条数上限；0 表示不限制
     */
    void set_capacity(std::size_t capacity) {
        capacity_ = capacity;
        // 0 = 不限制；否则只丢到刚好保留 capacity 条
        while (capacity_ != 0 && queue_.size() > capacity_) {
            pop_front();
        }
    }

private:
    /// 取一个可复用的消息缓冲；没有空闲时新建
    [[nodiscard]] Message take_slot() {
        if (spare_.empty()) {
            return {};
        }
        auto message = std::move(spare_.back());
        spare_.pop_back();
        return message;
    }

    /// 回收消息缓冲，保留已分配的容量，避免每帧 malloc/free
    void recycle(Message &&message) {
        spare_.push_back(std::move(message));
    }

    std::deque<Message> queue_;
    /// 已弹出的消息缓冲池；容量保留给下一条消息复用
    std::vector<Message> spare_;
    std::size_t capacity_ = 0;
};

/**
 * @brief 设备类内部的字节流缓冲
 *
 * 零堆构建：成员 std::array 提供存储，容量由 config::in_stream_scratch_bytes
 * 固定；普通构建：初始化/连接建立阶段分配 std::vector，set_capacity 调整。
 * 两种形态共用 RingBuffer 的环形算法，运行期读写不分配。
 *
 * @tparam Capacity 固定构建的字节容量
 */
template<std::size_t Capacity, bool Fixed = config::device_runtime_no_heap>
class ByteQueue;

template<std::size_t Capacity>
class ByteQueue<Capacity, true> {
    static_assert(Capacity > 0, "ByteQueue fixed capacity must be greater than 0");

public:
    ByteQueue() : ring_(storage_) {
    }

    /**
     * @brief 缓冲区是否为空
     * @return 没有可读字节返回 true
     */
    [[nodiscard]] bool empty() const noexcept {
        return ring_.empty();
    }

    /**
     * @brief 当前可读字节数
     * @return 缓冲区中已写入的字节数
     */
    [[nodiscard]] std::size_t size() const noexcept {
        return ring_.size();
    }

    /**
     * @brief 缓冲区是否已满
     * @return 剩余空间为 0 返回 true
     */
    [[nodiscard]] bool full() const noexcept {
        return ring_.full();
    }

    /**
     * @brief 当前容量
     * @return 编译期容量 Capacity
     */
    [[nodiscard]] std::size_t capacity() const noexcept {
        return ring_.capacity();
    }

    /**
     * @brief 还能写入的字节数
     * @return 剩余空间
     */
    [[nodiscard]] std::size_t available() const noexcept {
        return ring_.available();
    }

    /**
     * @brief 清空所有可读数据
     */
    void clear() noexcept {
        ring_.clear();
    }

    /**
     * @brief 查看队头字节（不移除）
     * @return 队头字节；空队列返回 0
     */
    [[nodiscard]] std::uint8_t front() const {
        std::uint8_t value = 0;
        ring_.peek(&value, 1);
        return value;
    }

    /**
     * @brief 移除队头一个字节；空队列调用是安全的空操作
     */
    void pop_front() {
        std::uint8_t value = 0;
        ring_.read(&value, 1);
    }

    /**
     * @brief 追加数据
     * @param data 要追加的数据
     * @return 实际写入量；容量不足时截断
     */
    std::size_t append(std::span<const std::uint8_t> data) {
        return ring_.write(data.data(), data.size());
    }

    /**
     * @brief 前置插入数据（pull 模型生成的数据优先发送）
     * @param data 要插入的数据；容量不足时保留头部
     */
    void prepend(std::span<const std::uint8_t> data) {
        ring_.prepend(data.data(), data.size());
    }

    /**
     * @brief 读取数据
     * @param out 输出缓冲
     * @return 实际读出量
     */
    std::size_t read(std::span<std::uint8_t> out) {
        return ring_.read(out.data(), out.size());
    }

    /**
     * @brief 调整容量（零堆构建忽略，容量由编译期 Capacity 决定）
     * @param capacity 目标容量
     */
    void set_capacity(std::size_t capacity) {
        (void) capacity; // 零堆构建容量由编译期 Capacity 决定
    }

private:
    std::array<std::uint8_t, Capacity> storage_{};
    RingBuffer ring_;
};

template<std::size_t Capacity>
class ByteQueue<Capacity, false> {
public:
    ByteQueue() : ring_(storage_) {
    }

    /**
     * @brief 缓冲区是否为空
     * @return 没有可读字节返回 true
     */
    [[nodiscard]] bool empty() const noexcept {
        return ring_.empty();
    }

    /**
     * @brief 当前可读字节数
     * @return 缓冲区中已写入的字节数
     */
    [[nodiscard]] std::size_t size() const noexcept {
        return ring_.size();
    }

    /**
     * @brief 缓冲区是否已满
     *
     * 动态构建按需扩容，永远不会因为容量拒绝写入；与 available() 的
     * “无上限”语义保持一致。
     * @return 恒为 false
     */
    [[nodiscard]] bool full() const noexcept {
        return false;
    }

    /**
     * @brief 当前存储容量
     * @return 已分配的字节数
     */
    [[nodiscard]] std::size_t capacity() const noexcept {
        return ring_.capacity();
    }

    /**
     * @brief 还能写入的字节数
     * @return 动态构建按需扩容，返回 SIZE_MAX
     */
    [[nodiscard]] std::size_t available() const noexcept {
        return static_cast<std::size_t>(-1);
    }

    /**
     * @brief 清空所有可读数据
     */
    void clear() noexcept {
        ring_.clear();
    }

    /**
     * @brief 查看队头字节（不移除）
     * @return 队头字节；空队列返回 0
     */
    [[nodiscard]] std::uint8_t front() const {
        std::uint8_t value = 0;
        ring_.peek(&value, 1);
        return value;
    }

    /**
     * @brief 移除队头一个字节；空队列调用是安全的空操作
     */
    void pop_front() {
        std::uint8_t value = 0;
        ring_.read(&value, 1);
    }

    /**
     * @brief 追加数据
     * @param data 要追加的数据
     * @return 实际写入量（动态构建总是全部写入）
     */
    std::size_t append(std::span<const std::uint8_t> data) {
        grow_for(ring_.size() + data.size());
        return ring_.write(data.data(), data.size());
    }

    /**
     * @brief 前置插入数据（pull 模型生成的数据优先发送）
     * @param data 要插入的数据
     */
    void prepend(std::span<const std::uint8_t> data) {
        grow_for(ring_.size() + data.size());
        ring_.prepend(data.data(), data.size());
    }

    /**
     * @brief 读取数据
     * @param out 输出缓冲
     * @return 实际读出量
     */
    std::size_t read(std::span<std::uint8_t> out) {
        return ring_.read(out.data(), out.size());
    }

    /**
     * @brief 调整容量（只在设备装配/连接建立阶段调用）
     *
     * 会在初始化阶段分配存储；运行期不要调用。调整会丢弃未读数据。
     * @param capacity 目标容量
     */
    void set_capacity(std::size_t capacity) {
        if (capacity == storage_.size()) {
            return;
        }
        storage_.assign(capacity, 0);
        ring_.rebind(storage_);
    }

private:
    /**
     * @brief 扩容到至少 needed 字节；几何增长，避免每笔传输都重新分配
     * @param needed 需要容纳的总字节数
     */
    void grow_for(std::size_t needed) {
        if (needed <= storage_.size()) {
            return;
        }
        const auto grown_size = std::max(needed, storage_.size() * 2);
        std::vector<std::uint8_t> grown(grown_size);
        const auto count = ring_.size();
        ring_.peek(grown.data(), count);
        storage_.swap(grown);
        ring_.rebind(storage_, count);
    }

    std::vector<std::uint8_t> storage_;
    RingBuffer ring_;
};

/**
 * @brief 设备类内部的跨包重组缓冲（ECM/RNDIS 的 OUT 帧、UAC 的处理副本）
 *
 * 零堆构建用 std::array 固定容量，append 超过容量时整段拒绝并返回 false；
 * 普通构建用 std::vector，容量按需增长，append 总是成功。两种形态都提供
 * 连续视图 data()，调用方不需要关心存储来源。
 *
 * @tparam Capacity 固定构建的字节容量
 */
template<std::size_t Capacity, bool Fixed = config::device_runtime_no_heap>
class ByteAccumulator;

template<std::size_t Capacity>
class ByteAccumulator<Capacity, true> {
    static_assert(Capacity > 0, "ByteAccumulator fixed capacity must be greater than 0");

public:
    /**
     * @brief 缓冲区是否为空
     * @return 有效长度为 0 返回 true
     */
    [[nodiscard]] bool empty() const noexcept {
        return size_ == 0;
    }

    /**
     * @brief 当前有效字节数
     * @return 有效长度
     */
    [[nodiscard]] std::size_t size() const noexcept {
        return size_;
    }

    /**
     * @brief 当前容量
     * @return 编译期容量 Capacity
     */
    [[nodiscard]] std::size_t capacity() const noexcept {
        return Capacity;
    }

    /**
     * @brief 可容纳的最大字节数
     * @return 编译期容量 Capacity
     */
    [[nodiscard]] static constexpr std::size_t capacity_limit() noexcept {
        return Capacity;
    }

    /**
     * @brief 还能追加的字节数
     * @return 剩余空间
     */
    [[nodiscard]] std::size_t available() const noexcept {
        return Capacity - size_;
    }

    /**
     * @brief 清空有效长度
     */
    void clear() noexcept {
        size_ = 0;
    }

    /**
     * @brief 追加一段数据
     * @param data 要追加的数据
     * @return false 表示放不下，缓冲保持原样
     */
    bool append(std::span<const std::uint8_t> data) {
        if (data.size() > available()) {
            return false;
        }
        std::copy(data.begin(), data.end(), storage_.begin() + static_cast<std::ptrdiff_t>(size_));
        size_ += data.size();
        return true;
    }

    /**
     * @brief 追加一个字节
     * @param byte 要追加的字节
     * @return false 表示容量已满
     */
    bool append_byte(std::uint8_t byte) {
        if (size_ >= Capacity) {
            return false;
        }
        storage_[size_++] = byte;
        return true;
    }

    /**
     * @brief 调整有效长度
     * @param size 新的有效长度
     * @return false 表示超过容量，内容不变
     */
    bool try_resize(std::size_t size) {
        if (size > Capacity) {
            return false;
        }
        size_ = size;
        return true;
    }

    /**
     * @brief 替换全部内容
     * @param data 新内容
     * @return false 表示超过容量，内容不变
     */
    bool try_assign(std::span<const std::uint8_t> data) {
        if (data.size() > Capacity) {
            return false;
        }
        std::copy(data.begin(), data.end(), storage_.begin());
        size_ = data.size();
        return true;
    }

    /**
     * @brief 返回有效数据之后的可写视图
     * @param min_size 需要写入的最小字节数
     * @return 可写视图；剩余空间不足时返回空 span
     */
    [[nodiscard]] std::span<std::uint8_t> writable_span(std::size_t min_size) noexcept {
        if (min_size > available()) {
            return {};
        }
        return {storage_.data() + size_, Capacity - size_};
    }

    /**
     * @brief 提交已写入可写视图的字节（只调整有效长度，不拷贝）
     * @param count 提交的字节数
     * @return false 表示超过剩余容量，内容不变
     */
    bool commit_uninitialized(std::size_t count) noexcept {
        if (count > available()) {
            return false;
        }
        size_ += count;
        return true;
    }

    /**
     * @brief 预留容量（固定容量构建无需预留，空操作）
     * @param capacity 预留字节数
     */
    void reserve(std::size_t) noexcept {
    }

    /**
     * @brief 可写视图
     * @return 指向有效数据的 span
     */
    [[nodiscard]] std::span<std::uint8_t> data() noexcept {
        return {storage_.data(), size_};
    }

    /**
     * @brief 只读视图
     * @return 指向有效数据的常量 span
     */
    [[nodiscard]] std::span<const std::uint8_t> data() const noexcept {
        return {storage_.data(), size_};
    }

    /**
     * @brief 截掉末尾若干字节（RNDIS 拆出消息后回收剩余数据用）
     * @param count 截掉的字节数；超过有效长度时清空
     */
    void shrink(std::size_t count) noexcept {
        size_ = count >= size_ ? 0 : size_ - count;
    }

    /**
     * @brief 丢掉开头若干字节（流式解析已消费的前缀）
     * @param count 丢掉的字节数；不小于有效长度时清空
     */
    void consume_prefix(std::size_t count) noexcept {
        if (count >= size_) {
            size_ = 0;
            return;
        }
        std::memmove(storage_.data(), storage_.data() + count, size_ - count);
        size_ -= count;
    }

private:
    std::array<std::uint8_t, Capacity> storage_{};
    std::size_t size_ = 0;
};

template<std::size_t Capacity>
class ByteAccumulator<Capacity, false> {
public:
    /**
     * @brief 缓冲区是否为空
     * @return 有效长度为 0 返回 true
     */
    [[nodiscard]] bool empty() const noexcept {
        return size_ == 0;
    }

    /**
     * @brief 当前有效字节数
     * @return 有效长度
     */
    [[nodiscard]] std::size_t size() const noexcept {
        return size_;
    }

    /**
     * @brief 当前存储容量
     * @return 已分配的字节数
     */
    [[nodiscard]] std::size_t capacity() const noexcept {
        return storage_.size();
    }

    /**
     * @brief 可容纳的最大字节数
     * @return 动态构建无上限，返回 SIZE_MAX
     */
    [[nodiscard]] static constexpr std::size_t capacity_limit() noexcept {
        return static_cast<std::size_t>(-1);
    }

    /**
     * @brief 还能追加的字节数
     * @return 动态构建无上限，返回 SIZE_MAX
     */
    [[nodiscard]] std::size_t available() const noexcept {
        return static_cast<std::size_t>(-1);
    }

    /**
     * @brief 清空有效长度（保留已分配容量）
     */
    void clear() noexcept {
        size_ = 0;
    }

    /**
     * @brief 追加一段数据
     * @param data 要追加的数据
     * @return 动态构建总是返回 true
     */
    bool append(std::span<const std::uint8_t> data) {
        return append_uninitialized(data.data(), data.size());
    }

    /**
     * @brief 追加一个字节
     * @param byte 要追加的字节
     * @return 动态构建总是返回 true
     */
    bool append_byte(std::uint8_t byte) {
        return append_uninitialized(&byte, 1);
    }

    /**
     * @brief 调整有效长度
     * @param size 新的有效长度
     * @return 动态构建总是返回 true
     */
    bool try_resize(std::size_t size) {
        ensure_room(size);
        size_ = size;
        return true;
    }

    /**
     * @brief 替换全部内容
     * @param data 新内容
     * @return 动态构建总是返回 true
     */
    bool try_assign(std::span<const std::uint8_t> data) {
        size_ = 0;
        return append_uninitialized(data.data(), data.size());
    }

    /**
     * @brief 预留容量
     * @param capacity 预留字节数
     */
    void reserve(std::size_t capacity) {
        if (capacity > storage_.size()) {
            grow_to(capacity);
        }
    }

    /**
     * @brief 返回有效数据之后的可写视图
     * @param min_size 需要写入的最小字节数
     * @return 可写视图；动态构建保证视图内 min_size 字节不会因扩容失效
     */
    [[nodiscard]] std::span<std::uint8_t> writable_span(std::size_t min_size) {
        ensure_room(min_size);
        return {storage_.data() + size_, storage_.size() - size_};
    }

    /**
     * @brief 提交已写入可写视图的字节（只调整有效长度，不拷贝）
     * @param count 提交的字节数
     * @return false 表示超过已预留空间，内容不变
     */
    bool commit_uninitialized(std::size_t count) noexcept {
        if (count > storage_.size() - size_) {
            return false;
        }
        size_ += count;
        return true;
    }

    /**
     * @brief 可写视图
     * @return 指向有效数据的 span
     */
    [[nodiscard]] std::span<std::uint8_t> data() noexcept {
        return {storage_.data(), size_};
    }

    /**
     * @brief 只读视图
     * @return 指向有效数据的常量 span
     */
    [[nodiscard]] std::span<const std::uint8_t> data() const noexcept {
        return {storage_.data(), size_};
    }

    /**
     * @brief 截掉末尾若干字节
     * @param count 截掉的字节数；不小于有效长度时清空
     */
    void shrink(std::size_t count) noexcept {
        size_ = count >= size_ ? 0 : size_ - count;
    }

    /**
     * @brief 丢掉开头若干字节
     * @param count 丢掉的字节数；不小于有效长度时清空
     */
    void consume_prefix(std::size_t count) noexcept {
        if (count >= size_) {
            size_ = 0;
            return;
        }
        std::memmove(storage_.data(), storage_.data() + count, size_ - count);
        size_ -= count;
    }

private:
    /**
     * @brief 在有效数据后追加一段已初始化的数据
     * @param data 数据来源
     * @param size 字节数
     * @return 动态构建总是返回 true
     */
    bool append_uninitialized(const std::uint8_t *data, std::size_t size) {
        ensure_room(size);
        if (size != 0) {
            std::memcpy(storage_.data() + size_, data, size);
        }
        size_ += size;
        return true;
    }

    /**
     * @brief 保证有效长度之后至少有 extra 字节可写
     * @param extra 需要的字节数
     */
    void ensure_room(std::size_t extra) {
        if (extra <= storage_.size() - size_) {
            return;
        }
        grow_to(size_ + extra);
    }

    /**
     * @brief 扩容到至少 capacity，按倍增减少堆分配次数
     * @param capacity 目标容量
     */
    void grow_to(std::size_t capacity) {
        if (capacity <= storage_.size()) {
            return;
        }
        auto new_capacity = std::max(capacity, storage_.size() * 2);
        if (new_capacity < 64) {
            new_capacity = 64;
        }
        storage_.resize(new_capacity);
    }

    /// 已分配容量与有效长度分离：直连写入时只改 size_，不做零初始化
    std::vector<std::uint8_t> storage_;
    std::size_t size_ = 0;
};

} // namespace usbipdcpp::device
