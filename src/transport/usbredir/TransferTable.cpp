#include "TransferTable.h"

namespace usbipdcpp::usbredir::detail {

std::uint32_t TransferTable::alloc_id() {
    for (;;) {
        const auto id = next_transfer_id_.fetch_add(1, std::memory_order_relaxed) + 1;
        if (id != 0) {
            return id;
        }
    }
}

void TransferTable::insert(const std::shared_ptr<TransferContext> &context) {
    std::lock_guard lock(mutex_);
    contexts_[context->transfer_id] = context;
}

std::shared_ptr<TransferContext> TransferTable::take(std::uint32_t transfer_id) {
    std::lock_guard lock(mutex_);
    const auto it = contexts_.find(transfer_id);
    if (it == contexts_.end()) {
        return nullptr;
    }
    auto context = std::move(it->second);
    contexts_.erase(it);
    return context;
}

std::vector<std::uint32_t> TransferTable::mark_cancelled_by_redir(std::uint64_t redir_id) {
    std::vector<std::uint32_t> transfer_ids;
    std::lock_guard lock(mutex_);
    for (const auto &[transfer_id, context]: contexts_) {
        // 流里的上下文没有主机可见的 redir id（等时流甚至是 0），
        // 主机取消的是单条数据包，不能误伤整条流
        if (context->redir_id != redir_id || context->cancelled || context->is_stream ||
            context->iso_stream) {
            continue;
        }
        context->cancelled = true;
        transfer_ids.push_back(transfer_id);
    }
    return transfer_ids;
}

std::vector<std::shared_ptr<TransferContext>> TransferTable::mark_cancelled_for_stream(
        const std::shared_ptr<InterruptStream> &stream) {
    std::vector<std::shared_ptr<TransferContext>> targets;
    std::lock_guard lock(mutex_);
    for (auto &[id, context]: contexts_) {
        if (context->is_stream && context->stream == stream && !context->cancelled) {
            context->cancelled = true;
            targets.push_back(context);
        }
    }
    return targets;
}

std::vector<std::shared_ptr<TransferContext>> TransferTable::mark_cancelled_for_iso_stream(
        const std::shared_ptr<IsoStream> &stream) {
    std::vector<std::shared_ptr<TransferContext>> targets;
    std::lock_guard lock(mutex_);
    for (auto &[id, context]: contexts_) {
        if (context->iso_stream == stream && !context->cancelled) {
            context->cancelled = true;
            targets.push_back(context);
        }
    }
    return targets;
}

std::vector<std::shared_ptr<TransferContext>> TransferTable::mark_all_cancelled() {
    std::vector<std::shared_ptr<TransferContext>> targets;
    std::lock_guard lock(mutex_);
    targets.reserve(contexts_.size());
    for (auto &[id, context]: contexts_) {
        if (!context->cancelled) {
            context->cancelled = true;
            targets.push_back(context);
        }
    }
    return targets;
}

} // namespace usbipdcpp::usbredir::detail
