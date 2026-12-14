#include "usbipdcpp/utils/RingBuffer.h"

#include <algorithm>
#include <cstring>

namespace usbipdcpp {

namespace {

/**
 * @brief 把一段数据写进环形存储，必要时在尾部绕回
 * @param storage 环形存储
 * @param offset 起始下标（0..capacity-1）
 * @param data 源数据
 * @param length 字节数
 */
void copy_into_ring(std::span<std::uint8_t> storage, std::size_t offset, const std::uint8_t *data,
                    std::size_t length) {
    if (length == 0) {
        return;
    }
    const auto capacity = storage.size();
    const auto first = std::min(length, capacity - offset);
    // ring 的数据可能和源/目标重叠（rebind 前用户直接操作存储），用 memmove
    std::memmove(storage.data() + offset, data, first);
    if (length > first) {
        std::memmove(storage.data(), data + first, length - first);
    }
}

/**
 * @brief 从环形存储取一段数据，必要时在尾部绕回
 * @param out 目标缓冲
 * @param storage 环形存储
 * @param offset 起始下标（0..capacity-1）
 * @param length 字节数
 */
void copy_out_of_ring(std::uint8_t *out, std::span<const std::uint8_t> storage, std::size_t offset,
                      std::size_t length) {
    if (length == 0) {
        return;
    }
    const auto capacity = storage.size();
    const auto first = std::min(length, capacity - offset);
    std::memmove(out, storage.data() + offset, first);
    if (length > first) {
        std::memmove(out + first, storage.data(), length - first);
    }
}

} // namespace

RingBuffer::RingBuffer(std::span<std::uint8_t> storage) : storage_(storage) {
}

void RingBuffer::rebind(std::span<std::uint8_t> storage) {
    storage_ = storage;
    head_ = 0;
    tail_ = 0;
    count_ = 0;
}

void RingBuffer::rebind(std::span<std::uint8_t> storage, std::size_t initial_size) {
    storage_ = storage;
    head_ = 0;
    count_ = std::min(initial_size, storage_.size());
    tail_ = storage_.empty() ? 0 : count_ % storage_.size();
}

std::size_t RingBuffer::write(const std::uint8_t *data, std::size_t size) {
    if (storage_.empty()) {
        return 0;
    }

    const auto capacity = storage_.size();
    const auto to_write = std::min(size, capacity - count_);
    // 按连续段整块拷贝，避免逐字节取模；MCU 上逐字节循环的开销很高
    copy_into_ring(storage_, tail_, data, to_write);
    tail_ = (tail_ + to_write) % capacity;
    count_ += to_write;
    return to_write;
}

std::size_t RingBuffer::prepend(const std::uint8_t *data, std::size_t size) {
    const auto capacity = storage_.size();
    if (capacity == 0 || size == 0) {
        return 0;
    }

    // 新数据只需写进 head 前面的空闲区；已有数据在环上的位置不变，
    // 只是逻辑头指针向前移动
    const auto keep = std::min(size, capacity - count_);
    if (keep == 0) {
        return 0;
    }
    const auto new_head = (head_ + capacity - keep) % capacity;
    copy_into_ring(storage_, new_head, data, keep);
    head_ = new_head;
    count_ += keep;
    tail_ = (head_ + count_) % capacity;
    return keep;
}

std::size_t RingBuffer::read(std::uint8_t *data, std::size_t max_size) {
    const auto capacity = storage_.size();
    const auto to_read = std::min(max_size, count_);
    if (capacity == 0 || to_read == 0) {
        return 0;
    }
    copy_out_of_ring(data, storage_, head_, to_read);
    head_ = (head_ + to_read) % capacity;
    count_ -= to_read;
    return to_read;
}

std::size_t RingBuffer::peek(std::uint8_t *data, std::size_t max_size) const {
    const auto capacity = storage_.size();
    const auto to_peek = std::min(max_size, count_);
    if (capacity == 0 || to_peek == 0) {
        return 0;
    }
    copy_out_of_ring(data, storage_, head_, to_peek);
    return to_peek;
}

std::size_t RingBuffer::size() const {
    return count_;
}

std::size_t RingBuffer::capacity() const {
    return storage_.size();
}

std::size_t RingBuffer::available() const {
    return storage_.size() - count_;
}

bool RingBuffer::empty() const {
    return count_ == 0;
}

bool RingBuffer::full() const {
    return count_ == storage_.size();
}

void RingBuffer::clear() {
    head_ = 0;
    tail_ = 0;
    count_ = 0;
}

} // namespace usbipdcpp
