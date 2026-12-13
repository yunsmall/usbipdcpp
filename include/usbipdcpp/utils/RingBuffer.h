#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#include "usbipdcpp/Export.h"

namespace usbipdcpp {

/**
 * @brief 环形缓冲区算法：只引用外部存储，不拥有内存
 *
 * 内存由调用方持有：
 * - 零堆构建：设备类成员 `std::array<std::uint8_t, N>`，运行期不分配；
 * - 普通构建：初始化/连接建立阶段分配的 `std::vector`。
 *
 * 本类只维护 head/tail/count 和读写算法。`rebind()` 用于换一块存储
 * （容量调整），会丢弃旧数据，必须只在初始化或断连时调用。
 */
class USBIPDCPP_CORE_API RingBuffer {
public:
    /**
     * @brief 绑定外部存储
     * @param storage 缓冲区内存，生命周期必须覆盖本对象
     */
    explicit RingBuffer(std::span<std::uint8_t> storage);

    /**
     * @brief 换一块存储并清空（容量调整/重新连接时使用）
     * @param storage 新的缓冲区内存
     */
    void rebind(std::span<std::uint8_t> storage);

    /**
     * @brief 换一块已包含数据的存储（动态扩容时使用）
     *
     * 新存储的前 initial_size 字节必须已经是按逻辑顺序排列的数据。
     * @param storage 新的缓冲区内存
     * @param initial_size 有效字节数
     */
    void rebind(std::span<std::uint8_t> storage, std::size_t initial_size);

    /**
     * @brief 写入数据
     * @param data 数据指针
     * @param size 数据大小
     * @return 实际写入的字节数
     */
    std::size_t write(const std::uint8_t *data, std::size_t size);

    /**
     * @brief 从头部插入数据（pull 模型生成的快照优先发送）
     * @param data 数据指针
     * @param size 数据大小
     * @return 实际插入的字节数；容量不足时保留 data 的头部
     */
    std::size_t prepend(const std::uint8_t *data, std::size_t size);

    /**
     * @brief 读取数据
     * @param data 数据缓冲区
     * @param max_size 最大读取字节数
     * @return 实际读取的字节数
     */
    std::size_t read(std::uint8_t *data, std::size_t max_size);

    /**
     * @brief 查看数据（不移除）
     * @param data 数据缓冲区
     * @param max_size 最大查看字节数
     * @return 实际查看的字节数
     */
    std::size_t peek(std::uint8_t *data, std::size_t max_size) const;

    /**
     * @brief 获取当前数据量
     * @return 缓冲区中已使用字节数
     */
    [[nodiscard]] std::size_t size() const;

    /**
     * @brief 获取缓冲区容量
     * @return 缓冲区总容量
     */
    [[nodiscard]] std::size_t capacity() const;

    /**
     * @brief 获取缓冲区剩余空间
     * @return 缓冲区可用字节数
     */
    [[nodiscard]] std::size_t available() const;

    /**
     * @brief 检查缓冲区是否为空
     * @return true 表示为空
     */
    [[nodiscard]] bool empty() const;

    /**
     * @brief 检查缓冲区是否已满
     * @return true 表示已满
     */
    [[nodiscard]] bool full() const;

    /**
     * @brief 清空缓冲区（不释放存储）
     */
    void clear();

private:
    std::span<std::uint8_t> storage_;
    std::size_t head_ = 0;
    std::size_t tail_ = 0;
    std::size_t count_ = 0;
};

} // namespace usbipdcpp
