#pragma once

// 核心类型
#include "usbipdcpp/core/type.h"
#include "usbipdcpp/core/constant.h"
#include "usbipdcpp/core/SetupPacket.h"
#include "usbipdcpp/core/Endpoint.h"
#include "usbipdcpp/core/Interface.h"
#include "usbipdcpp/core/Device.h"

// 传输契约
#include "usbipdcpp/core/transfer/TransferTypes.h"
#include "usbipdcpp/core/transfer/TransferHandle.h"
#include "usbipdcpp/core/transfer/TransferOperator.h"
#include "usbipdcpp/core/transfer/TransferSource.h"
#include "usbipdcpp/core/transfer/TransferDataSink.h"
#include "usbipdcpp/core/transfer/TransferResponder.h"
#include "usbipdcpp/core/transfer/CompletionData.h"
#include "usbipdcpp/core/transfer/MemoryTransferSource.h"

// 工具
#include "usbipdcpp/utils/StringPool.h"