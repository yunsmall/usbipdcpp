#pragma once

#include "usbipdcpp/usbipdcpp_core.h"

// 虚拟设备基类
#include "usbipdcpp/device/VirtualDeviceHandler.h"
#include "usbipdcpp/device/SimpleVirtualDeviceHandler.h"
#include "usbipdcpp/device/VirtualInterfaceHandler.h"
#include "usbipdcpp/device/VirtualDeviceTransferOperator.h"

// 功能（多接口协同）与构建器
#include "usbipdcpp/device/VirtualFunction.h"
#include "usbipdcpp/device/VirtualDeviceBuilder.h"
#include "usbipdcpp/device/MsOsDescriptorHost.h"
#include "usbipdcpp/device/CdcAcmFunction.h"
#include "usbipdcpp/device/EcmFunction.h"
#include "usbipdcpp/device/RndisFunction.h"
#include "usbipdcpp/device/UvcCameraFunction.h"
#include "usbipdcpp/device/UacFunction.h"

// HID
#include "usbipdcpp/device/HidVirtualInterfaceHandler.h"
#include "usbipdcpp/device/HidConstants.h"
#include "usbipdcpp/device/devices/AbsoluteMouseHandler.h"
#include "usbipdcpp/device/devices/RelativeMouseHandler.h"
#include "usbipdcpp/device/devices/KeyboardHandler.h"
#include "usbipdcpp/device/devices/GamepadHandler.h"
#include "usbipdcpp/device/devices/DigitizerHandler.h"

// CDC ACM
#include "usbipdcpp/device/CdcAcmVirtualInterfaceHandler.h"
#include "usbipdcpp/device/CdcAcmConstants.h"

// MSC
#include "usbipdcpp/device/MscConstants.h"
#include "usbipdcpp/device/devices/MscBulkOnlyHandler.h"
#include "usbipdcpp/device/storage_backends/StorageBackend.h"
#include "usbipdcpp/device/storage_backends/StorageIoTransfer.h"
#include "usbipdcpp/device/storage_backends/StorageTransferOperator.h"
#include "usbipdcpp/device/storage_backends/RawImageBackend.h"
#include "usbipdcpp/device/storage_backends/MemoryBackend.h"

// UVC
#include "usbipdcpp/device/UvcConstants.h"
#include "usbipdcpp/device/UvcVirtualInterfaceHandler.h"
#include "usbipdcpp/device/video_sources/VideoSource.h"
#include "usbipdcpp/device/video_sources/ColorBarSource.h"

// UAC
#include "usbipdcpp/device/UacConstants.h"
#include "usbipdcpp/device/UacVirtualInterfaceHandler.h"
#include "usbipdcpp/device/audio_sources/AudioSource.h"
#include "usbipdcpp/device/audio_sources/SineWaveSource.h"
#include "usbipdcpp/device/audio_sources/FourierSource.h"
#include "usbipdcpp/device/audio_sinks/AudioSink.h"
#include "usbipdcpp/device/audio_sinks/WavFileSink.h"
