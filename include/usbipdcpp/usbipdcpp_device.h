#pragma once

#include "usbipdcpp/usbipdcpp_core.h"

// 设备栈
#include "usbipdcpp/device/DeviceHandler.h"
#include "usbipdcpp/device/DeviceHooks.h"
#include "usbipdcpp/device/EndpointTypes.h"
#include "usbipdcpp/device/EndpointTransferRouter.h"
#include "usbipdcpp/device/SimpleDeviceHandler.h"
#include "usbipdcpp/device/VirtualInterfaceHandler.h"
#include "usbipdcpp/device/VirtualFunction.h"
#include "usbipdcpp/device/VirtualDeviceBuilder.h"
#include "usbipdcpp/device/VirtualDeviceUrbBridge.h"

// MS OS 描述符
#include "usbipdcpp/device/MsOsDescriptor.h"
#include "usbipdcpp/device/MSOSSimpleDeviceHandler.h"
#include "usbipdcpp/device/RndisMsOsDeviceHandler.h"

// 功能（多接口协同）
#include "usbipdcpp/device/functions/CdcAcmFunction.h"
#include "usbipdcpp/device/functions/EcmFunction.h"
#include "usbipdcpp/device/functions/RndisFunction.h"
#include "usbipdcpp/device/functions/UacFunction.h"
#include "usbipdcpp/device/functions/UvcCameraFunction.h"

// HID
#include "usbipdcpp/device/devices/HidVirtualInterfaceHandler.h"
#include "usbipdcpp/device/HidConstants.h"
#include "usbipdcpp/device/devices/AbsoluteMouseHandler.h"
#include "usbipdcpp/device/devices/RelativeMouseHandler.h"
#include "usbipdcpp/device/devices/KeyboardHandler.h"
#include "usbipdcpp/device/devices/GamepadHandler.h"
#include "usbipdcpp/device/devices/DigitizerHandler.h"

// CDC ACM
#include "usbipdcpp/device/devices/CdcAcmVirtualInterfaceHandler.h"
#include "usbipdcpp/device/CdcAcmConstants.h"

// MSC
#include "usbipdcpp/device/MscConstants.h"
#include "usbipdcpp/device/devices/MscBulkOnlyHandler.h"
#include "usbipdcpp/device/storage_backends/StorageBackend.h"
#include "usbipdcpp/device/storage_backends/RawImageBackend.h"
#include "usbipdcpp/device/storage_backends/MemoryBackend.h"

// ECM / RNDIS
#include "usbipdcpp/device/EcmConstants.h"
#include "usbipdcpp/device/devices/EcmVirtualInterfaceHandler.h"
#include "usbipdcpp/device/RndisConstants.h"
#include "usbipdcpp/device/devices/RndisVirtualInterfaceHandler.h"
#include "usbipdcpp/device/network_backends/NetworkBackend.h"
#include "usbipdcpp/device/network_backends/EthernetEchoBackend.h"

// UVC
#include "usbipdcpp/device/UvcConstants.h"
#include "usbipdcpp/device/devices/UvcHandler.h"
#include "usbipdcpp/device/video_sources/VideoSource.h"
#include "usbipdcpp/device/video_sources/ColorBarSource.h"

// UAC
#include "usbipdcpp/device/UacConstants.h"
#include "usbipdcpp/device/devices/UacHandler.h"
#include "usbipdcpp/device/audio_sources/AudioSource.h"
#include "usbipdcpp/device/audio_sources/SineWaveSource.h"
#include "usbipdcpp/device/audio_sources/FourierSource.h"
#include "usbipdcpp/device/audio_sinks/AudioSink.h"
#include "usbipdcpp/device/audio_sinks/WavFileSink.h"

// 通用管道
#include "usbipdcpp/device/devices/PipeHandler.h"
