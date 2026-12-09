#pragma once

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <memory>
#include <mutex>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

namespace usbipdcpp {

namespace detail {
    template<typename T>
    struct DefaultLM {
        static T *create() {
            return new T{};
        }
        static void destroy(T *p) {
            delete p;
        }
    };

    template<typename T>
    struct DefaultReset {
        static void reset(T &) {
        }
    };

    /**
     * @brief 静态容量 + LifeManager 管理的存储策略
     *
     * 槽位数组内嵌在池对象里，容量编译期固定；T 对象在池构造时由
     * LifeManager::create() 创建（通常在堆上），alloc/free 本身不再分配。
     * 用于必须走特定分配器的类型（如 libusb_transfer）。
     *
     * @tparam T 对象类型
     * @tparam N 槽位数量
     */
    template<typename T, std::size_t N>
    class ManagedPoolStorage {
        static_assert(N > 0, "ManagedPoolStorage size must be greater than 0");

    public:
        using Slot = std::pair<T *, bool>;
        /// 对象由 LifeManager 创建（堆上），槽位只存指针
        static constexpr bool embedded_objects = false;

        /// @return 槽位数量（编译期常量）
        static constexpr std::size_t size() {
            return N;
        }

        Slot *begin() {
            return slots_;
        }

        Slot *end() {
            return slots_ + N;
        }

        Slot &slot(std::size_t i) {
            return slots_[i];
        }

        std::size_t &free_index(std::size_t i) {
            return free_[i];
        }

    private:
        Slot slots_[N] = {};
        std::size_t free_[N] = {};
    };

    /**
     * @brief 对象内嵌的静态存储策略
     *
     * 与 StaticPoolStorage 的区别：T 对象直接内嵌在池对象里（placement
     * new），构造池时不调用 LifeManager::create，也就不产生任何堆分配。
     * 适用于对象本身可以内嵌、且不需要自定义分配语义的类型（嵌入式路径）。
     * libusb_transfer 这类必须由 libusb_alloc_transfer 分配的类型用
     * ManagedObjectPool。
     *
     * @tparam T 对象类型
     * @tparam N 槽位数量
     */
    template<typename T, std::size_t N>
    class StaticPoolStorage {
        static_assert(N > 0, "StaticPoolStorage size must be greater than 0");

    public:
        using Slot = std::pair<T *, bool>;
        /// 对象在池内部就地构造
        static constexpr bool embedded_objects = true;

        static constexpr std::size_t size() {
            return N;
        }

        Slot *begin() {
            return slots_;
        }

        Slot *end() {
            return slots_ + N;
        }

        Slot &slot(std::size_t i) {
            return slots_[i];
        }

        std::size_t &free_index(std::size_t i) {
            return free_[i];
        }

        T *construct(std::size_t i) {
            return new (object_at(i)) T();
        }

        void destroy(std::size_t i) {
            object_at(i)->~T();
        }

    private:
        T *object_at(std::size_t i) {
            return std::launder(reinterpret_cast<T *>(objects_ + i * sizeof(T)));
        }

        alignas(T) std::byte objects_[sizeof(T) * N];
        Slot slots_[N] = {};
        std::size_t free_[N] = {};
    };

    /**
     * @brief 对象池的动态存储策略
     *
     * 容量在构造时决定、槽位在堆上，用于容量需要按运行时配置（并发数等）
     * 决定的桌面/服务器路径。池运行期间 alloc/free 不再分配内存。
     *
     * @tparam T 对象类型
     */
    template<typename T>
    class DynamicPoolStorage {
    public:
        using Slot = std::pair<T *, bool>;
        /// 对象由 LifeManager 创建（堆上），槽位只存指针
        static constexpr bool embedded_objects = false;

        /**
         * @brief 构造动态存储
         * @param capacity 槽位数量
         */
        explicit DynamicPoolStorage(std::size_t capacity) :
            slots_(capacity), free_(capacity) {
        }

        /// @return 槽位数量
        std::size_t size() const {
            return slots_.size();
        }

        Slot *begin() {
            return slots_.data();
        }

        Slot *end() {
            return slots_.data() + slots_.size();
        }

        Slot &slot(std::size_t i) {
            return slots_[i];
        }

        std::size_t &free_index(std::size_t i) {
            return free_[i];
        }

    private:
        std::vector<Slot> slots_;
        std::vector<std::size_t> free_;
    };

    /**
     * @brief 对象池存储策略概念：ObjectPool 只通过这套接口访问槽位
     *
     * 每个槽位是一个 pair<T*, bool>（对象指针 + 是否已分配），另有一份与
     * 槽位一一对应的空闲索引栈存储。静态和动态策略只在这两个数组的来源上
     * 不同，接口完全一致。
     *
     * @tparam S 存储策略类型
     * @tparam T 对象类型
     */
    template<typename S, typename T>
    concept PoolStorage = requires(S s, const S cs, std::size_t i) {
        typename S::Slot;
        requires std::same_as<typename S::Slot, std::pair<T *, bool>>;
        { cs.size() } -> std::convertible_to<std::size_t>;
        { s.begin() } -> std::same_as<typename S::Slot *>;
        { s.end() } -> std::same_as<typename S::Slot *>;
        { s.slot(i) } -> std::same_as<typename S::Slot &>;
        { s.free_index(i) } -> std::same_as<std::size_t &>;
    };
} // namespace detail

/**
 * @brief 对象池
 *
 * 特点：
 * - 预分配所有对象，运行期 alloc/free 不再分配内存
 * - 容量与槽位存储方式由 Storage 策略决定：静态（编译期固定，嵌入式）
 *   或动态（运行时指定容量，桌面/服务器）
 * - 可验证指针归属，防止重复 free
 * - alloc O(1)，free O(log n)
 * - 可选线程安全
 * - 支持自定义 LifeManager 和 Reset 策略
 *
 * @warning **Reset 在 alloc() 时调用**：对象归还后其状态不会立即清除，直到下次 alloc()
 * 时 Reset::reset() 才会被调用。如果对象持有外部资源（句柄、锁、引用计数等），
 * 调用者必须在 free() 前自行释放这些资源，否则资源生命周期会延后到下次 alloc。
 * Reset 策略仅负责重置对象值字段，不应用于资源释放。
 *
 * @tparam T 对象类型
 * @tparam Storage 存储策略（detail::StaticPoolStorage / detail::DynamicPoolStorage）
 * @tparam ThreadSafe 是否线程安全（默认 false）
 * @tparam LifeManager 生命周期管理器，提供 create() / destroy(T*)
 * @tparam Reset 重置策略，alloc 时调 reset(T&, args...)，默认空操作
 */
template<typename T, detail::PoolStorage<T> Storage, bool ThreadSafe = false,
         typename LifeManager = detail::DefaultLM<T>, typename Reset = detail::DefaultReset<T>>
class ObjectPool {
public:
    /// 构造静态存储的池（容量由 Storage 决定）
    ObjectPool() : storage_() {
        initialize();
    }

    /**
     * @brief 构造动态存储的池
     * @param capacity 槽位数量（仅 DynamicPoolStorage 可用）
     */
    explicit ObjectPool(std::size_t capacity) : storage_(capacity) {
        initialize();
    }

    ~ObjectPool() {
        clear();
    }

    // 禁止拷贝和移动
    ObjectPool(const ObjectPool &) = delete;
    ObjectPool &operator=(const ObjectPool &) = delete;
    ObjectPool(ObjectPool &&) = delete;
    ObjectPool &operator=(ObjectPool &&) = delete;

    /**
     * @brief 分配对象
     * @param args 传递给 Reset::reset(T&, args...) 的参数
     * @return 对象指针，池空时返回 nullptr，调用者应回退 LifeManager::create()
     *
     * 典型用法：
     * @code
     * auto* p = pool.alloc();
     * if (!p) p = LifeManager::create();
     * @endcode
     */
    template<typename... Args>
    T *alloc(Args &&...args) {
        if constexpr (ThreadSafe) {
            std::lock_guard<std::mutex> lock(mutex_);
            return alloc_impl(std::forward<Args>(args)...);
        }
        else {
            return alloc_impl(std::forward<Args>(args)...);
        }
    }

    /**
     * @brief 归还对象
     * @param obj 对象指针
     * @return true 成功归还，false 指针不属于本池（如 alloc 回退的 create），调用者应回退 LifeManager::destroy()
     *
     * 典型用法：
     * @code
     * if (!pool.free(p)) LifeManager::destroy(p);
     * @endcode
     */
    bool free(T *obj) {
        if (!obj) {
            return false;
        }

        if constexpr (ThreadSafe) {
            std::lock_guard<std::mutex> lock(mutex_);
            return free_impl(obj);
        }
        else {
            return free_impl(obj);
        }
    }

    /**
     * @brief 获取池中可用数量
     */
    std::size_t available() const {
        if constexpr (ThreadSafe) {
            std::lock_guard<std::mutex> lock(mutex_);
            return free_top_;
        }
        else {
            return free_top_;
        }
    }

    /**
     * @brief 获取池总容量
     */
    std::size_t capacity() const {
        return storage_.size();
    }

    /**
     * @brief 清空池（销毁所有对象）
     */
    void clear() {
        if constexpr (ThreadSafe) {
            std::lock_guard<std::mutex> lock(mutex_);
            clear_impl();
        }
        else {
            clear_impl();
        }
    }

    /**
     * @brief 重置池（归还所有对象到池，不删除）
     */
    void reset() {
        if constexpr (ThreadSafe) {
            std::lock_guard<std::mutex> lock(mutex_);
            reset_impl();
        }
        else {
            reset_impl();
        }
    }

private:
    Storage storage_;
    std::size_t free_top_ = 0;
    mutable std::conditional_t<ThreadSafe, std::mutex, char> mutex_{};

    void initialize() {
        auto capacity = storage_.size();
        // 创建对象：内嵌存储就地构造（零堆分配），其它存储交给 LifeManager
        for (std::size_t i = 0; i < capacity; ++i) {
            if constexpr (Storage::embedded_objects) {
                storage_.slot(i) = {storage_.construct(i), false};
            }
            else {
                storage_.slot(i) = {LifeManager::create(), false};
            }
        }
        // 按指针排序，用于二分查找
        std::sort(storage_.begin(), storage_.end(),
                  [](const auto &a, const auto &b) { return a.first < b.first; });
        // 初始化空闲索引栈
        for (std::size_t i = 0; i < capacity; ++i) {
            storage_.free_index(i) = i;
        }
        free_top_ = capacity;
    }

    template<typename... Args>
    T *alloc_impl(Args &&...args) {
        if (free_top_ == 0) {
            return nullptr;
        }
        std::size_t index = storage_.free_index(--free_top_);
        storage_.slot(index).second = true;
        T *obj = storage_.slot(index).first;
        Reset::reset(*obj, std::forward<Args>(args)...);
        return obj;
    }

    bool free_impl(T *obj) {
        // 二分查找指针
        auto begin = storage_.begin();
        auto it = std::lower_bound(begin, storage_.end(), obj,
                                   [](const auto &elem, T *val) { return elem.first < val; });
        if (it == storage_.end() || it->first != obj) {
            return false; // 不是本池的对象
        }
        if (!it->second) {
            return false; // 重复 free
        }
        it->second = false;
        // 计算索引并压回栈
        std::size_t index = static_cast<std::size_t>(it - begin);
        storage_.free_index(free_top_++) = index;
        return true;
    }

    void clear_impl() {
        auto capacity = storage_.size();
        for (std::size_t i = 0; i < capacity; ++i) {
            auto &slot = storage_.slot(i);
            if (slot.first) {
                if constexpr (Storage::embedded_objects) {
                    storage_.destroy(i);
                }
                else {
                    LifeManager::destroy(slot.first);
                }
                slot = {nullptr, false};
            }
        }
        free_top_ = 0;
    }

    void reset_impl() {
        // 归还所有对象到池，不删除
        auto capacity = storage_.size();
        for (std::size_t i = 0; i < capacity; ++i) {
            storage_.slot(i).second = false;
        }
        // 重建空闲索引栈
        for (std::size_t i = 0; i < capacity; ++i) {
            storage_.free_index(i) = i;
        }
        free_top_ = capacity;
    }
};

/**
 * @brief 静态容量对象池：对象内嵌在池里，构造和 alloc/free 都不分配堆内存
 *
 * 槽位数组和 T 对象都在池对象内部（placement new），容量编译期固定。
 * 适用于嵌入式路径。T 必须可默认构造；需要自定义分配语义的类型
 * （如 libusb_transfer 必须由 libusb_alloc_transfer 分配）用
 * ManagedObjectPool。
 *
 * @tparam T 对象类型
 * @tparam PoolSize 池大小
 * @tparam ThreadSafe 是否线程安全
 * @tparam Reset 重置策略
 */
template<typename T, std::size_t PoolSize, bool ThreadSafe = false,
         typename Reset = detail::DefaultReset<T>>
using StaticObjectPool =
        ObjectPool<T, detail::StaticPoolStorage<T, PoolSize>, ThreadSafe, detail::DefaultLM<T>, Reset>;

/**
 * @brief 静态容量 + LifeManager 管理的对象池
 *
 * 容量编译期固定，但 T 对象由 LifeManager::create() 创建（通常在堆上），
 * alloc/free 本身不再分配。用于必须走特定分配器的类型。
 *
 * @tparam T 对象类型
 * @tparam PoolSize 池大小
 * @tparam ThreadSafe 是否线程安全
 * @tparam LifeManager 生命周期管理器
 * @tparam Reset 重置策略
 */
template<typename T, std::size_t PoolSize, bool ThreadSafe = false,
         typename LifeManager = detail::DefaultLM<T>, typename Reset = detail::DefaultReset<T>>
using ManagedObjectPool =
        ObjectPool<T, detail::ManagedPoolStorage<T, PoolSize>, ThreadSafe, LifeManager, Reset>;

/**
 * @brief 动态容量对象池：容量运行时指定（桌面/服务器路径）
 *
 * @tparam T 对象类型
 * @tparam ThreadSafe 是否线程安全
 * @tparam LifeManager 生命周期管理器
 * @tparam Reset 重置策略
 */
template<typename T, bool ThreadSafe = false, typename LifeManager = detail::DefaultLM<T>,
         typename Reset = detail::DefaultReset<T>>
using DynamicObjectPool = ObjectPool<T, detail::DynamicPoolStorage<T>, ThreadSafe, LifeManager, Reset>;

} // namespace usbipdcpp
