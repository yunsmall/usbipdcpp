#pragma once

#include <cstddef>
#include <system_error>
#include <vector>

#include "usbipdcpp/Export.h"
#include "usbipdcpp/core/type.h"
#include "usbipdcpp/core/transfer/TransferTypes.h"

namespace usbipdcpp {

/**
 * @brief 读取一条完成消息里的 IN 数据
 *
 * 通过完成持有的 TransferOperator 把 payload 写进 out；等时传输的描述符
 * （若有）追加到 iso_descriptors。IN 数据为零或完成不携带 transfer 时
 * 返回 0，不修改 out。
 *
 * 各传输后端（回环、raw-gadget 等）拿到完成消息后要自己把数据取出来发给
 * 主机，取数逻辑与本后端的线格式无关，因此放在核心库而不是某个传输里。
 * @param completion 完成消息
 * @param out 输出 payload（追加写入）
 * @param iso_descriptors 可选输出等时描述符；不需要时传 nullptr
 * @param ec 错误码
 * @return 写入 out 的 payload 字节数
 */
USBIPDCPP_CORE_API std::size_t read_completion_data(TransferCompletion &completion, data_type &out,
                                                    std::vector<IsoPacketDescriptor> *iso_descriptors,
                                                    std::error_code &ec);

/// 同上，不需要等时描述符时的重载
inline std::size_t read_completion_data(TransferCompletion &completion, data_type &out,
                                        std::error_code &ec) {
    return read_completion_data(completion, out, nullptr, ec);
}

} // namespace usbipdcpp
