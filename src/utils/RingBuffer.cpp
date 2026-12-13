#include "usbipdcpp/utils/RingBuffer.h"

#include <algorithm>

namespace usbipdcpp {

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
    for (std::size_t i = 0; i < to_write; ++i) {
        storage_[tail_] = data[i];
        tail_ = (tail_ + 1) % capacity;
        ++count_;
    }
    return to_write;
}

std::size_t RingBuffer::prepend(const std::uint8_t *data, std::size_t size) {
    const auto capacity = storage_.size();
    if (capacity == 0 || size == 0) {
        return 0;
    }

    // 只保留放得下的头部；旧数据整体后移，倒序写避免覆盖
    const auto keep = std::min(size, capacity - count_);
    if (keep == 0) {
        return 0;
    }
    const auto new_head = (head_ + capacity - keep) % capacity;
    for (std::size_t i = count_; i > 0; --i) {
        const auto src = (head_ + i - 1) % capacity;
        const auto dst = (new_head + keep + i - 1) % capacity;
        storage_[dst] = storage_[src];
    }
    for (std::size_t i = 0; i < keep; ++i) {
        storage_[(new_head + i) % capacity] = data[i];
    }
    head_ = new_head;
    count_ += keep;
    tail_ = (head_ + count_) % capacity;
    return keep;
}

std::size_t RingBuffer::read(std::uint8_t *data, std::size_t max_size) {
    const auto capacity = storage_.size();
    const auto to_read = std::min(max_size, count_);
    for (std::size_t i = 0; i < to_read; ++i) {
        data[i] = storage_[head_];
        head_ = (head_ + 1) % capacity;
        --count_;
    }
    return to_read;
}

std::size_t RingBuffer::peek(std::uint8_t *data, std::size_t max_size) const {
    const auto capacity = storage_.size();
    const auto to_peek = std::min(max_size, count_);
    std::size_t pos = head_;
    for (std::size_t i = 0; i < to_peek; ++i) {
        data[i] = storage_[pos];
        pos = (pos + 1) % capacity;
    }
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
