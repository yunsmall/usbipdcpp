cmake_minimum_required(VERSION 3.22)
project(usbipdcpp VERSION 2.0.0)

set(CMAKE_CXX_STANDARD 23)

# find_package 统一 config 优先、Find 模块兜底（CMake 3.15+ 的
# CMAKE_FIND_PACKAGE_PREFER_CONFIG）：vcpkg/新版依赖导出 *Config.cmake 走
# config 模式；只有老式布局（无 config、仅 CMake 内置 Find 模块如 FindGTest）
# 的环境自动落模块模式。因此全项目 find_package 一律不写 CONFIG/MODULE 关键字
set(CMAKE_FIND_PACKAGE_PREFER_CONFIG TRUE)

include(GNUInstallDirs)

if (CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(IS_TOP_LEVEL ON)
else ()
    set(IS_TOP_LEVEL OFF)
endif ()
option(USBIPDCPP_BUILD_EXAMPLES "Build example applications" ${IS_TOP_LEVEL})
option(USBIPDCPP_BUILD_EXAMPLE_LIBUSB_SERVER "Build example libusb server applications" ${IS_TOP_LEVEL})

if ((UNIX AND NOT APPLE) OR ANDROID)
    set(CAN_THIS_SYSTEM_SUPPORT_EVDEV TRUE)
else ()
    set(CAN_THIS_SYSTEM_SUPPORT_EVDEV FALSE)
endif ()

if (IS_TOP_LEVEL AND CAN_THIS_SYSTEM_SUPPORT_EVDEV)
    set(USBIPDCPP_BUILD_EXAMPLE_LIBEVDEV_MOUSE_DEFAULT ON)
else ()
    set(USBIPDCPP_BUILD_EXAMPLE_LIBEVDEV_MOUSE_DEFAULT OFF)
endif ()
option(
        USBIPDCPP_BUILD_EXAMPLE_LIBEVDEV_MOUSE
        "Build example libevdev mouse applications"
        ${USBIPDCPP_BUILD_EXAMPLE_LIBEVDEV_MOUSE_DEFAULT}
)

if (IS_TOP_LEVEL AND ANDROID)
    set(USBIPDCPP_BUILD_EXAMPLE_TERMUX_LIBUSB_SERVER_DEFAULT ON)
else ()
    set(USBIPDCPP_BUILD_EXAMPLE_TERMUX_LIBUSB_SERVER_DEFAULT OFF)
endif ()
option(
        USBIPDCPP_BUILD_EXAMPLE_TERMUX_LIBUSB_SERVER
        "Build example libusb applications that can be run in termux by termux-usb"
        ${USBIPDCPP_BUILD_EXAMPLE_TERMUX_LIBUSB_SERVER_DEFAULT}
)

if (IS_TOP_LEVEL AND ANDROID)
    set(USBIPDCPP_BUILD_EXAMPLE_TERMUX_USBREDIR_DEFAULT ON)
else ()
    set(USBIPDCPP_BUILD_EXAMPLE_TERMUX_USBREDIR_DEFAULT OFF)
endif ()
option(
        USBIPDCPP_BUILD_EXAMPLE_TERMUX_USBREDIR
        "Build example usbredir applications that can be run in termux by termux-usb"
        ${USBIPDCPP_BUILD_EXAMPLE_TERMUX_USBREDIR_DEFAULT}
)

option(USBIPDCPP_BUILD_EXAMPLE_MOCK_MOUSE "Build example mock mouse applications" ${IS_TOP_LEVEL})
option(USBIPDCPP_BUILD_EXAMPLE_MOCK_KEYBOARD "Build example mock keyboard applications" ${IS_TOP_LEVEL})
option(USBIPDCPP_BUILD_EXAMPLE_MOCK_GAMEPAD "Build example mock gamepad applications" ${IS_TOP_LEVEL})
option(USBIPDCPP_BUILD_EXAMPLE_MOCK_CDC_ACM "Build example mock CDC ACM (virtual serial port) applications" ${IS_TOP_LEVEL})
option(USBIPDCPP_BUILD_EXAMPLE_MOCK_CDC_THROTTLE "Build example throttled CDC ACM (OUT NAK) virtual serial applications" ${IS_TOP_LEVEL})
option(USBIPDCPP_BUILD_EXAMPLE_MOCK_MSC "Build example mock MSC (virtual USB flash drive) applications" ${IS_TOP_LEVEL})
option(USBIPDCPP_BUILD_EXAMPLE_MOCK_UVC "Build example mock UVC (virtual USB camera) applications" ${IS_TOP_LEVEL})
option(USBIPDCPP_BUILD_EXAMPLE_MOCK_AUDIO "Build example mock UAC (virtual USB microphone) applications" ${IS_TOP_LEVEL})
option(USBIPDCPP_BUILD_EXAMPLE_MOCK_SPEAKER "Build example mock UAC (virtual USB speaker) applications" ${IS_TOP_LEVEL})
option(USBIPDCPP_BUILD_EXAMPLE_MULTI_DEVICES "Build example multi devices applications" ${IS_TOP_LEVEL})
option(USBIPDCPP_BUILD_EXAMPLE_ABSOLUTE_MOUSE "Build example absolute mouse applications" ${IS_TOP_LEVEL})
option(USBIPDCPP_BUILD_EXAMPLE_MOCK_UVC_FFMPEG "Build example mock UVC applications with FFmpeg" ${IS_TOP_LEVEL})
option(USBIPDCPP_BUILD_EXAMPLE_MULTI_INTERFACE_HID "Build example multi-interface HID (mouse + keyboard) applications" ${IS_TOP_LEVEL})
option(USBIPDCPP_BUILD_EXAMPLE_MOCK_PIPE "Build example mock generic pipe applications" ${IS_TOP_LEVEL})
option(USBIPDCPP_BUILD_EXAMPLE_MOCK_PIPE_HID "Build example mock HID keyboard via generic pipe applications" ${IS_TOP_LEVEL})
option(USBIPDCPP_BUILD_EXAMPLE_MOCK_ECM "Build example mock CDC ECM (virtual ethernet adapter) applications" ${IS_TOP_LEVEL})
option(USBIPDCPP_BUILD_EXAMPLE_MOCK_RNDIS "Build example mock CDC RNDIS (virtual ethernet adapter, driverless on Windows) applications" ${IS_TOP_LEVEL})
option(USBIPDCPP_BUILD_EXAMPLE_MOCK_WEBCAM "Build example mock UVC+UAC webcam (virtual camera + microphone) applications" ${IS_TOP_LEVEL})
option(USBIPDCPP_BUILD_EXAMPLE_CUSTOM_FUNCTION "Build example custom VirtualFunction (multi-interface vendor device) applications" ${IS_TOP_LEVEL})

if (IS_TOP_LEVEL AND WIN32)
    set(USBIPDCPP_BUILD_EXAMPLE_LIBUSB_WINDOWS_SERVICE_DEFAULT ON)
else ()
    set(USBIPDCPP_BUILD_EXAMPLE_LIBUSB_WINDOWS_SERVICE_DEFAULT OFF)
endif ()
option(
        USBIPDCPP_BUILD_EXAMPLE_LIBUSB_WINDOWS_SERVICE
        "Build example libusb Windows Service applications"
        ${USBIPDCPP_BUILD_EXAMPLE_LIBUSB_WINDOWS_SERVICE_DEFAULT}
)

option(USBIPDCPP_BUILD_USBIP "Build USB/IP transport" ON)
# 1.x 选项名兼容：下游仍传 USBIPDCPP_BUILD_VIRTUAL_DEVICE 时映射到新名字
if (DEFINED USBIPDCPP_BUILD_VIRTUAL_DEVICE AND NOT DEFINED USBIPDCPP_BUILD_DEVICE)
    set(USBIPDCPP_BUILD_DEVICE ${USBIPDCPP_BUILD_VIRTUAL_DEVICE} CACHE BOOL
            "Build endpoint-first device stack" FORCE)
    message(DEPRECATION
            "USBIPDCPP_BUILD_VIRTUAL_DEVICE is deprecated; use USBIPDCPP_BUILD_DEVICE")
endif ()
option(USBIPDCPP_BUILD_DEVICE "Build endpoint-first device stack" ON)
option(USBIPDCPP_BUILD_LIBUSB_COMPONENTS "Build transport-independent libusb executor component" ON)
option(USBIPDCPP_BUILD_LOOPBACK "Build in-process loopback transport" ON)
option(USBIPDCPP_BUILD_DCD "Build MCU device-controller (DCD) transport" ON)
# raw-gadget 依赖内核 uapi（linux/usb/raw_gadget.h，内核 5.7+）。不能只看
# CMAKE_SYSTEM_NAME：Termux/老发行版的 UAPI 头可能没有这个文件。默认值按
# 头文件是否存在决定，显式打开但头缺失时直接报错
include(CheckIncludeFileCXX)
if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
    check_include_file_cxx("linux/usb/raw_gadget.h" USBIPDCPP_HAVE_RAW_GADGET_HEADER)
else ()
    set(USBIPDCPP_HAVE_RAW_GADGET_HEADER OFF)
endif ()
option(USBIPDCPP_BUILD_RAW_GADGET "Build raw-gadget transport (Linux only)"
        ${USBIPDCPP_HAVE_RAW_GADGET_HEADER})
if (USBIPDCPP_BUILD_RAW_GADGET AND NOT USBIPDCPP_HAVE_RAW_GADGET_HEADER)
    message(FATAL_ERROR
            "USBIPDCPP_BUILD_RAW_GADGET=ON but linux/usb/raw_gadget.h was not found "
            "(needs Linux kernel UAPI headers from 5.7+; install newer kernel headers "
            "or set USBIPDCPP_BUILD_RAW_GADGET=OFF)")
endif ()

# usbredir 设备侧只依赖系统的 usbredirparser（不需要 usbredirhost）。
# 没装就默认不构建这个组件；显式打开但找不到时直接报错，避免半开状态
find_path(USBREDIR_INCLUDE_DIR usbredirparser.h)
find_library(USBREDIRPARSER_LIBRARY NAMES usbredirparser)
if (USBREDIR_INCLUDE_DIR AND USBREDIRPARSER_LIBRARY)
    set(USBIPDCPP_BUILD_USBREDIR_DEFAULT ON)
else ()
    set(USBIPDCPP_BUILD_USBREDIR_DEFAULT OFF)
endif ()
option(USBIPDCPP_BUILD_USBREDIR "Build usbredir transport (requires system usbredirparser)"
        ${USBIPDCPP_BUILD_USBREDIR_DEFAULT})
if (USBIPDCPP_BUILD_USBREDIR AND NOT (USBREDIR_INCLUDE_DIR AND USBREDIRPARSER_LIBRARY))
    message(FATAL_ERROR
            "USBIPDCPP_BUILD_USBREDIR=ON but usbredirparser was not found "
            "(install the usbredir development package or set USBIPDCPP_BUILD_USBREDIR=OFF)")
endif ()
option(USBIPDCPP_BUILD_TESTS "Build tests" ${IS_TOP_LEVEL})
option(USBIPDCPP_BUILD_BENCHMARKS "Build throughput benchmarks (not part of ctest)" OFF)
option(USBIPDCPP_BUILD_PYTHON_BINDINGS "Build Python bindings" OFF)
option(USBIPDCPP_BUILD_SHARED_LIBS "Build as shared library (recommended for LGPL compliance)" ON)
option(USBIPDCPP_INSTALL_EXAMPLES "Install example executables" OFF)

option(USBIPDCPP_FORCE_TRACK_PACKAGE "Force to track package even in Release build" OFF)
option(USBIPDCPP_USE_PKGCONF_ASIO "Use pkgconf to find asio instead of find_package" OFF)
# ==================== 运行期零堆配置 ====================
# 契约：初始化/连接建立阶段允许分配；主机流量处理阶段零分配。
# 优先级：显式 -D 单项 > 配置档 USBIPDCPP_DEVICE_RUNTIME_NO_HEAP > 0（无上限）。
# 所有预算项统一语义：0 = 不设上限/按需分配，非 0 = 预算值。
option(USBIPDCPP_DEVICE_RUNTIME_NO_HEAP "Device-model runtime zero-heap profile (DCD/DeviceHandler; init may allocate)" OFF)

# 数值项：auto + OFF → 0；auto + ON → MCU 默认值；显式数字原样
function(usbipdcpp_resolve_budget name mcu_default)
    set(value "${${name}}")
    if (value STREQUAL "auto")
        if (USBIPDCPP_DEVICE_RUNTIME_NO_HEAP)
            set(value "${mcu_default}")
        else ()
            set(value "0")
        endif ()
    endif ()
    if (NOT value MATCHES "^[0-9]+$")
        message(FATAL_ERROR "${name} must be a non-negative integer or auto, got '${value}'")
    endif ()
    set(${name} "${value}" PARENT_SCOPE)
endfunction()

# 数值项：auto + OFF → 0；auto + ON → 跟随另一个预算项；显式数字原样。
# 用于“单笔 OUT 容量必须等于单笔传输容量”这类派生关系，避免两个上限互相矛盾
function(usbipdcpp_resolve_derived_budget name source)
    set(value "${${name}}")
    if (value STREQUAL "auto")
        if (USBIPDCPP_DEVICE_RUNTIME_NO_HEAP)
            set(value "${${source}}")
        else ()
            set(value "0")
        endif ()
    endif ()
    if (NOT value MATCHES "^[0-9]+$")
        message(FATAL_ERROR "${name} must be a non-negative integer or auto, got '${value}'")
    endif ()
    set(${name} "${value}" PARENT_SCOPE)
endfunction()

# 布尔项：auto + OFF → off_default；auto + ON → on_default；显式只接受 0/1
function(usbipdcpp_resolve_bool name off_default on_default)
    set(value "${${name}}")
    if (value STREQUAL "auto")
        if (USBIPDCPP_DEVICE_RUNTIME_NO_HEAP)
            set(value "${on_default}")
        else ()
            set(value "${off_default}")
        endif ()
    endif ()
    if (NOT value MATCHES "^[01]$")
        message(FATAL_ERROR "${name} must be 0, 1 or auto, got '${value}'")
    endif ()
    set(${name} "${value}" PARENT_SCOPE)
endfunction()

# 资源受限平台（MCU）可按需调小：传输池槽位数与每槽缓存的最大 payload 容量
set(USBIPDCPP_TRANSFER_POOL_SIZE 8 CACHE STRING "GenericTransfer object pool slots")
set(USBIPDCPP_MAX_CACHED_TRANSFER_BYTES 65536 CACHE STRING
        "Max payload bytes kept per transfer pool slot (larger buffers are freed)")
# USB 规范硬上限：数据端点数最大 32；可按设备调小以省 RAM
set(USBIPDCPP_MAX_ENDPOINTS 32 CACHE STRING "Maximum endpoints tracked by fixed containers (1..32)")
# RNDIS 聚合帧上限；0 = 动态（零堆配置档下按 TRANSFER_PAYLOAD_BYTES / 44 + 1 推导）
set(USBIPDCPP_MAX_RNDIS_FRAMES 0 CACHE STRING
        "Max RNDIS frames per transfer (0 = dynamic; derived from payload budget in zero-heap profile)")

# 预算项（0 = 不设上限）
set(USBIPDCPP_TRANSFER_PAYLOAD_BYTES auto CACHE STRING
        "Per-transfer payload budget (0 = allocate on demand; auto = 4096 in device-runtime-no-heap)")
set(USBIPDCPP_TRANSFER_ISO_PACKETS auto CACHE STRING
        "ISO descriptor budget per transfer (0 = allocate on demand; auto = 8 in device-runtime-no-heap)")
set(USBIPDCPP_TRANSFER_POOL_ALLOW_HEAP auto CACHE STRING
        "1 = allocate on transfer pool exhaustion; 0 = reject (auto = 0 in device-runtime-no-heap)")
set(USBIPDCPP_DCD_ENDPOINT_BYTES auto CACHE STRING
        "Per-endpoint DCD buffer budget (0 = allocate on demand; auto = 4096 in device-runtime-no-heap)")
set(USBIPDCPP_DCD_CONTROL_BYTES auto CACHE STRING
        "EP0 control buffer budget (0 = allocate on demand; auto = 4096 in device-runtime-no-heap)")
set(USBIPDCPP_IN_REQUESTS_PER_ENDPOINT auto CACHE STRING
        "Suspended IN requests per endpoint (0 = unbounded; auto = 8 in device-runtime-no-heap)")
set(USBIPDCPP_IN_MESSAGE_SLOTS auto CACHE STRING
        "InMessageChannel fixed slots (0 = unbounded deque; auto = 8 in device-runtime-no-heap)")
set(USBIPDCPP_IN_MESSAGE_BYTES auto CACHE STRING
        "Inline bytes per message slot (required when slots > 0; auto = 1024 in device-runtime-no-heap)")
set(USBIPDCPP_IN_STREAM_SCRATCH_BYTES auto CACHE STRING
        "Inline scratch for byte-stream IN responses (0 = reusable heap buffer; auto = 256 in device-runtime-no-heap)")
set(USBIPDCPP_OUT_MESSAGE_SLOTS auto CACHE STRING
        "OUT message queue fixed slots (0 = unbounded deque; auto = 8 in device-device-runtime-no-heap)")
set(USBIPDCPP_OUT_MESSAGE_BYTES auto CACHE STRING
        "Inline bytes per OUT message slot (required when slots > 0; auto = TRANSFER_PAYLOAD_BYTES in device-device-runtime-no-heap)")
set(USBIPDCPP_OUT_STREAM_BYTES auto CACHE STRING
        "Ring buffer for byte-stream OUT endpoints; must hold one OUT transfer (0 = reusable heap buffer; auto = TRANSFER_PAYLOAD_BYTES in device-device-runtime-no-heap)")

usbipdcpp_resolve_budget(USBIPDCPP_TRANSFER_PAYLOAD_BYTES 4096)
usbipdcpp_resolve_budget(USBIPDCPP_TRANSFER_ISO_PACKETS 8)
usbipdcpp_resolve_bool(USBIPDCPP_TRANSFER_POOL_ALLOW_HEAP 1 0)
usbipdcpp_resolve_budget(USBIPDCPP_DCD_ENDPOINT_BYTES 4096)
usbipdcpp_resolve_budget(USBIPDCPP_DCD_CONTROL_BYTES 4096)
usbipdcpp_resolve_budget(USBIPDCPP_IN_REQUESTS_PER_ENDPOINT 8)
usbipdcpp_resolve_budget(USBIPDCPP_IN_MESSAGE_SLOTS 8)
usbipdcpp_resolve_budget(USBIPDCPP_IN_MESSAGE_BYTES 1024)
usbipdcpp_resolve_budget(USBIPDCPP_IN_STREAM_SCRATCH_BYTES 256)
usbipdcpp_resolve_budget(USBIPDCPP_OUT_MESSAGE_SLOTS 8)
# OUT 的单笔容量跟随传输预算：设备模型零堆档下超过它连传输对象都分配不到
usbipdcpp_resolve_derived_budget(USBIPDCPP_OUT_MESSAGE_BYTES USBIPDCPP_TRANSFER_PAYLOAD_BYTES)
usbipdcpp_resolve_derived_budget(USBIPDCPP_OUT_STREAM_BYTES USBIPDCPP_TRANSFER_PAYLOAD_BYTES)

if (NOT USBIPDCPP_MAX_ENDPOINTS MATCHES "^[0-9]+$" OR USBIPDCPP_MAX_ENDPOINTS LESS 1
        OR USBIPDCPP_MAX_ENDPOINTS GREATER 32)
    message(FATAL_ERROR "USBIPDCPP_MAX_ENDPOINTS must be an integer in 1..32")
endif ()
if (USBIPDCPP_IN_MESSAGE_SLOTS GREATER 0 AND USBIPDCPP_IN_MESSAGE_BYTES EQUAL 0)
    message(FATAL_ERROR "USBIPDCPP_IN_MESSAGE_BYTES must be > 0 when USBIPDCPP_IN_MESSAGE_SLOTS > 0")
endif ()
if (USBIPDCPP_OUT_MESSAGE_SLOTS GREATER 0 AND USBIPDCPP_OUT_MESSAGE_BYTES EQUAL 0)
    message(FATAL_ERROR "USBIPDCPP_OUT_MESSAGE_BYTES must be > 0 when USBIPDCPP_OUT_MESSAGE_SLOTS > 0")
endif ()
if (USBIPDCPP_DEVICE_RUNTIME_NO_HEAP AND USBIPDCPP_TRANSFER_PAYLOAD_BYTES EQUAL 0)
    message(FATAL_ERROR "device-device-runtime-no-heap profile requires USBIPDCPP_TRANSFER_PAYLOAD_BYTES > 0 (RNDIS frame capacity derives from it)")
endif ()
if (USBIPDCPP_DEVICE_RUNTIME_NO_HEAP)
    set(USBIPDCPP_DEVICE_RUNTIME_NO_HEAP_DEF 1)
else ()
    set(USBIPDCPP_DEVICE_RUNTIME_NO_HEAP_DEF 0)
endif ()
# 全局堆守卫：编进一个可选的静态库，替换全局 new/delete，用来在测试/固件里
# 证明初始化之后不再分配。默认关闭
option(USBIPDCPP_BUILD_HEAP_GUARD "Build the optional global heap guard library" OFF)

# asio 只被 USB/IP 和 usbredir 使用；core/loopback/raw-gadget/device
# 不依赖它，全关掉时无需查找（设备栈的帧调度器由线程驱动，不含 asio）
if (USBIPDCPP_BUILD_USBIP OR USBIPDCPP_BUILD_USBREDIR)
    if (USBIPDCPP_USE_PKGCONF_ASIO)
        find_package(PkgConfig REQUIRED)
        pkg_check_modules(asio REQUIRED IMPORTED_TARGET asio)
    else ()
        find_package(asio REQUIRED)
    endif ()
endif ()
find_package(spdlog REQUIRED)

if (MSVC)
    add_compile_options("/Zc:preprocessor")
endif ()


if (CMAKE_BUILD_TYPE STREQUAL "Release")
    add_compile_definitions(
            SPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_INFO
            NDEBUG
    )
elseif (CMAKE_BUILD_TYPE STREQUAL "RelWithDebInfo")
    add_compile_definitions(
            #            SPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_DEBUG
            SPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_INFO
            NDEBUG
    )
else ()
    add_compile_definitions(
            SPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_TRACE
            TRANSFER_DELAY_RECORD
    )
endif ()

file(GLOB CORE_SRC_FILES CONFIGURE_DEPENDS src/core/*.cpp)
file(GLOB CORE_TRANSFER_SRC_FILES CONFIGURE_DEPENDS src/core/transfer/*.cpp)
file(GLOB CORE_HANDLER_SRC_FILES CONFIGURE_DEPENDS src/core/handler/*.cpp)
file(GLOB UTILS_SRC_FILES CONFIGURE_DEPENDS src/utils/*.cpp)
file(GLOB USBIP_SRC_FILES CONFIGURE_DEPENDS src/transport/usbip/*.cpp)
# LibusbServer 属于 USB/IP 组件（USB/IP 传输 + libusb 执行器的组合），
# 单独成库，不编进核心 USB/IP 库，也不属于传输无关的 libusb 执行器
set(USBIP_LIBUSB_SRC_FILES ${CMAKE_CURRENT_SOURCE_DIR}/src/transport/usbip/LibusbServer.cpp)
list(REMOVE_ITEM USBIP_SRC_FILES ${USBIP_LIBUSB_SRC_FILES})
file(GLOB DEVICE_ROOT_SRC_FILES CONFIGURE_DEPENDS src/device/*.cpp)
# 通用设备服务只依赖核心传输契约：编进核心库，设备栈与传输后端共用
set(CORE_SHARED_DEVICE_SRC_FILES
        ${CMAKE_CURRENT_SOURCE_DIR}/src/device/IsoPacer.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/device/IsoSchedulerDriver.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/device/TransferScheduler.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/device/NetworkBackend.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/device/AudioInterfaces.cpp)
list(REMOVE_ITEM DEVICE_ROOT_SRC_FILES ${CORE_SHARED_DEVICE_SRC_FILES})
file(GLOB DEVICE_IMPL_SRC_FILES CONFIGURE_DEPENDS src/device/devices/*.cpp src/device/functions/*.cpp)
file(GLOB DEVICE_STORAGE_BACKENDS_SRC_FILES CONFIGURE_DEPENDS src/device/storage_backends/*.cpp)
file(GLOB DEVICE_VIDEO_SOURCES_SRC_FILES CONFIGURE_DEPENDS src/device/video_sources/*.cpp)
file(GLOB DEVICE_AUDIO_SOURCES_SRC_FILES CONFIGURE_DEPENDS src/device/audio_sources/*.cpp)
file(GLOB DEVICE_AUDIO_SINKS_SRC_FILES CONFIGURE_DEPENDS src/device/audio_sinks/*.cpp)
file(GLOB DEVICE_NETWORK_BACKENDS_SRC_FILES CONFIGURE_DEPENDS src/device/network_backends/*.cpp)
# TunBackend 依赖 Linux 的 /dev/net/tun + TUNSETIFF ioctl（Android/termux 内核同样
# 提供），macOS 无此接口（utun 是三层设备且无公开 TAP API），不编译
list(FILTER DEVICE_NETWORK_BACKENDS_SRC_FILES EXCLUDE REGEX ".*TunBackend\\.cpp$")
# termux 原生编译时 CMAKE_SYSTEM_NAME 是 Linux，Windows 侧 NDK 交叉编译是 Android，
# 两者都提供 TUN；其他 UNIX 没有这套 ioctl
if (CMAKE_SYSTEM_NAME STREQUAL "Linux" OR CMAKE_SYSTEM_NAME STREQUAL "Android")
    list(APPEND DEVICE_NETWORK_BACKENDS_SRC_FILES
            ${CMAKE_CURRENT_SOURCE_DIR}/src/device/network_backends/TunBackend.cpp)
endif ()
file(GLOB LIBUSB_SRC_FILES CONFIGURE_DEPENDS src/host/libusb/*.cpp)
file(GLOB LOOPBACK_SRC_FILES CONFIGURE_DEPENDS src/transport/loopback/*.cpp)
file(GLOB RAW_GADGET_SRC_FILES CONFIGURE_DEPENDS src/transport/raw_gadget/*.cpp)
file(GLOB DCD_SRC_FILES CONFIGURE_DEPENDS src/transport/dcd/*.cpp)
file(GLOB USBREDIR_SRC_FILES CONFIGURE_DEPENDS src/transport/usbredir/*.cpp)
# usbredir 的 libusb 胶水层：usbredir 传输 + libusb 执行器的组合，
# 单独成库；usbredir 核心传输不依赖 libusb
set(USBREDIR_LIBUSB_SRC_FILES ${CMAKE_CURRENT_SOURCE_DIR}/src/transport/usbredir/LibusbServer.cpp)
list(REMOVE_ITEM USBREDIR_SRC_FILES ${USBREDIR_LIBUSB_SRC_FILES})

# 控制编译动态库还是静态库
set(LIB_TYPE STATIC)
if (USBIPDCPP_BUILD_SHARED_LIBS)
    set(LIB_TYPE SHARED)

    set(CMAKE_BUILD_RPATH_USE_ORIGIN ON)
    if (APPLE)
        set(CMAKE_BUILD_RPATH "@loader_path;${CMAKE_INSTALL_FULL_LIBDIR}")
        set(CMAKE_INSTALL_RPATH "@loader_path;@loader_path/../${CMAKE_INSTALL_LIBDIR};${CMAKE_INSTALL_FULL_LIBDIR}")
    else ()
        set(CMAKE_BUILD_RPATH "$ORIGIN;${CMAKE_INSTALL_FULL_LIBDIR}")
        set(CMAKE_INSTALL_RPATH "$ORIGIN;$ORIGIN/../${CMAKE_INSTALL_LIBDIR};${CMAKE_INSTALL_FULL_LIBDIR}")
    endif ()

    if (CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        set(CMAKE_CXX_VISIBILITY_PRESET hidden)
        set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)
    endif ()
endif ()

# 组件库共用模板：建 target、设置导出名/导出宏、链接 core、公开头路径。
# 传输（USB/IP、loopback、raw_gadget、usbredir）和 libusb 执行器都走这里，
# 避免每个组件复制同一段 CMake 时漏掉导出宏或 include 目录。
function(usbipdcpp_add_component target export_name export_define)
    add_library(${target} ${LIB_TYPE} ${ARGN})
    set_target_properties(${target} PROPERTIES EXPORT_NAME ${export_name})
    if (USBIPDCPP_BUILD_SHARED_LIBS)
        target_compile_definitions(${target} PRIVATE ${export_define})
    endif ()
    target_link_libraries(${target} PUBLIC ${PROJECT_NAME}_core)
    target_include_directories(${target} PUBLIC
            "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
            "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
endfunction()

# asio 的查找方式有 find_package 和 pkgconf 两种，统一从这里链接
function(usbipdcpp_link_asio target)
    if (USBIPDCPP_USE_PKGCONF_ASIO)
        target_link_libraries(${target} PUBLIC PkgConfig::asio)
    else ()
        target_link_libraries(${target} PUBLIC asio::asio)
    endif ()
endfunction()

# 库目标安装/导出共用模板（core 与各组件统一走这里）
function(usbipdcpp_install_library target)
    install(TARGETS ${target}
            EXPORT ${PROJECT_NAME}Targets
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
            LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
            ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    )
endfunction()

# std::signal 在部分嵌入式平台（如 ESP-IDF）的 libc 只有声明没有实现，链接失败。
# 默认关闭；不经过本 CMakeLists 的构建系统（如 esp32 的 IDF）直接定义
# USBIPDCPP_DISABLE_SIGNAL 宏即可，效果等同此选项
option(USBIPDCPP_DISABLE_SIGNAL "Disable std::signal usage (platforms whose libc declares it but has no implementation)" OFF)

# 核心库：传输无关的设备模型、传输契约与抽象 handler。
# 不依赖 asio，也不含任何 USB/IP 代码
add_library(${PROJECT_NAME}_core ${LIB_TYPE} ${CORE_SRC_FILES} ${CORE_TRANSFER_SRC_FILES} ${CORE_HANDLER_SRC_FILES} ${UTILS_SRC_FILES} ${CORE_SHARED_DEVICE_SRC_FILES})
set_target_properties(${PROJECT_NAME}_core PROPERTIES EXPORT_NAME core)
if (USBIPDCPP_BUILD_SHARED_LIBS)
    target_compile_definitions(${PROJECT_NAME}_core PRIVATE USBIPDCPP_CORE_EXPORTS)
endif ()
target_link_libraries(${PROJECT_NAME}_core PUBLIC spdlog::spdlog)
target_include_directories(${PROJECT_NAME}_core PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>" "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
if (USBIPDCPP_FORCE_TRACK_PACKAGE)
    target_compile_definitions(${PROJECT_NAME}_core PUBLIC USBIPDCPP_FORCE_TRACK_PACKAGE)
endif ()
# 在创建目标后定义 USBIPDCPP_STATIC 宏，设为 PUBLIC 能传播到使用者使用时
if (NOT USBIPDCPP_BUILD_SHARED_LIBS)
    target_compile_definitions(${PROJECT_NAME}_core PUBLIC USBIPDCPP_STATIC)
endif ()
if (USBIPDCPP_DISABLE_SIGNAL)
    target_compile_definitions(${PROJECT_NAME}_core PUBLIC USBIPDCPP_DISABLE_SIGNAL)
endif ()
# 传输池布局参数：PUBLIC 保证所有 include 该头的使用者看到同一组常量
target_compile_definitions(${PROJECT_NAME}_core PUBLIC
        USBIPDCPP_TRANSFER_POOL_SIZE=${USBIPDCPP_TRANSFER_POOL_SIZE}
        USBIPDCPP_MAX_CACHED_TRANSFER_BYTES=${USBIPDCPP_MAX_CACHED_TRANSFER_BYTES}
        USBIPDCPP_MAX_ENDPOINTS=${USBIPDCPP_MAX_ENDPOINTS}
        USBIPDCPP_MAX_RNDIS_FRAMES=${USBIPDCPP_MAX_RNDIS_FRAMES}
        USBIPDCPP_DEVICE_RUNTIME_NO_HEAP=${USBIPDCPP_DEVICE_RUNTIME_NO_HEAP_DEF}
        USBIPDCPP_TRANSFER_PAYLOAD_BYTES=${USBIPDCPP_TRANSFER_PAYLOAD_BYTES}
        USBIPDCPP_TRANSFER_ISO_PACKETS=${USBIPDCPP_TRANSFER_ISO_PACKETS}
        USBIPDCPP_TRANSFER_POOL_ALLOW_HEAP=${USBIPDCPP_TRANSFER_POOL_ALLOW_HEAP}
        USBIPDCPP_DCD_ENDPOINT_BYTES=${USBIPDCPP_DCD_ENDPOINT_BYTES}
        USBIPDCPP_DCD_CONTROL_BYTES=${USBIPDCPP_DCD_CONTROL_BYTES}
        USBIPDCPP_IN_REQUESTS_PER_ENDPOINT=${USBIPDCPP_IN_REQUESTS_PER_ENDPOINT}
        USBIPDCPP_IN_MESSAGE_SLOTS=${USBIPDCPP_IN_MESSAGE_SLOTS}
        USBIPDCPP_IN_MESSAGE_BYTES=${USBIPDCPP_IN_MESSAGE_BYTES}
        USBIPDCPP_IN_STREAM_SCRATCH_BYTES=${USBIPDCPP_IN_STREAM_SCRATCH_BYTES}
        USBIPDCPP_OUT_MESSAGE_SLOTS=${USBIPDCPP_OUT_MESSAGE_SLOTS}
        USBIPDCPP_OUT_MESSAGE_BYTES=${USBIPDCPP_OUT_MESSAGE_BYTES}
        USBIPDCPP_OUT_STREAM_BYTES=${USBIPDCPP_OUT_STREAM_BYTES})

# 可选的全局堆守卫：替换全局 new/delete，用于在测试/固件里证明初始化之后
# 不再分配。不链进 core（替换全局分配器会污染整个进程），需要的目标显式链接
if (USBIPDCPP_BUILD_HEAP_GUARD)
    add_library(${PROJECT_NAME}_heap_guard STATIC src/debug/HeapGuard.cpp)
    set_target_properties(${PROJECT_NAME}_heap_guard PROPERTIES EXPORT_NAME heap_guard)
    target_include_directories(${PROJECT_NAME}_heap_guard PUBLIC
            "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
            "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
endif ()

# USB/IP 传输库：USB/IP 线协议、Server/Session 与 Socket 适配层
if (USBIPDCPP_BUILD_USBIP)
    usbipdcpp_add_component(${PROJECT_NAME} ${PROJECT_NAME} USBIPDCPP_USBIP_EXPORTS ${USBIP_SRC_FILES})
    usbipdcpp_link_asio(${PROJECT_NAME})
endif ()

# 设置是否强制延时追踪
if (USBIPDCPP_FORCE_TRACK_PACKAGE)
    message(STATUS "USBIPDCPP: Force tracking package")
endif ()
if (USBIPDCPP_DISABLE_SIGNAL)
    message(STATUS "USBIPDCPP: Disable std::signal usage")
endif ()

# 回环传输：进程内直接驱动设备，不依赖网络/asio，也不依赖具体设备实现
if (USBIPDCPP_BUILD_LOOPBACK)
    usbipdcpp_add_component(${PROJECT_NAME}_loopback loopback USBIPDCPP_LOOPBACK_EXPORTS ${LOOPBACK_SRC_FILES})
endif ()

# raw-gadget 传输：Linux 用户态 UDC，把虚拟设备直接枚举到本机总线
if (USBIPDCPP_BUILD_RAW_GADGET AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    usbipdcpp_add_component(${PROJECT_NAME}_raw_gadget raw_gadget USBIPDCPP_RAW_GADGET_EXPORTS ${RAW_GADGET_SRC_FILES})
endif ()

# DCD 传输：MCU 设备控制器后端，硬件访问由集成方实现 DcdOps
if (USBIPDCPP_BUILD_DCD)
    usbipdcpp_add_component(${PROJECT_NAME}_dcd dcd USBIPDCPP_DCD_EXPORTS ${DCD_SRC_FILES})
    if (TARGET ${PROJECT_NAME}_device)
        target_link_libraries(${PROJECT_NAME}_dcd PUBLIC ${PROJECT_NAME}_device)
    endif ()
endif ()

# usbredir 传输：设备侧协议实现基于系统的 usbredirparser
if (USBIPDCPP_BUILD_USBREDIR)
    usbipdcpp_add_component(${PROJECT_NAME}_usbredir usbredir USBIPDCPP_USBREDIR_EXPORTS ${USBREDIR_SRC_FILES})
    usbipdcpp_link_asio(${PROJECT_NAME}_usbredir)
    target_include_directories(${PROJECT_NAME}_usbredir PRIVATE ${USBREDIR_INCLUDE_DIR})
    target_link_libraries(${PROJECT_NAME}_usbredir PRIVATE ${USBREDIRPARSER_LIBRARY})
endif ()

# 设备栈：端点优先的设备模型，自带存储/网络/音频/视频后端实现
if (USBIPDCPP_BUILD_DEVICE)
    usbipdcpp_add_component(${PROJECT_NAME}_device device USBIPDCPP_DEVICE_EXPORTS
            ${DEVICE_ROOT_SRC_FILES}
            ${DEVICE_IMPL_SRC_FILES}
            ${DEVICE_STORAGE_BACKENDS_SRC_FILES}
            ${DEVICE_VIDEO_SOURCES_SRC_FILES}
            ${DEVICE_AUDIO_SOURCES_SRC_FILES}
            ${DEVICE_AUDIO_SINKS_SRC_FILES}
            ${DEVICE_NETWORK_BACKENDS_SRC_FILES})
    # RawImageBackend 的 TransmitFile 零拷贝路径（asio 不再传递这两个系统库）
    if (WIN32)
        target_link_libraries(${PROJECT_NAME}_device PRIVATE ws2_32 mswsock)
    endif ()
endif ()

if (USBIPDCPP_BUILD_LIBUSB_COMPONENTS)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(libusb REQUIRED IMPORTED_TARGET libusb-1.0)

    # libusb 执行器：传输无关，只依赖 core + libusb（LibusbDeviceHandler）
    usbipdcpp_add_component(${PROJECT_NAME}_libusb libusb USBIPDCPP_LIBUSB_EXPORTS ${LIBUSB_SRC_FILES})
    target_link_libraries(${PROJECT_NAME}_libusb PUBLIC PkgConfig::libusb)

    # USB/IP 自带的 libusb 服务器：把物理设备接入 USB/IP 的 Server。
    # 它属于 USB/IP 组件，链接 USB/IP 传输和执行器，不反向污染执行器
    if (USBIPDCPP_BUILD_USBIP)
        usbipdcpp_add_component(${PROJECT_NAME}_usbip_libusb usbip_libusb USBIPDCPP_USBIP_LIBUSB_EXPORTS ${USBIP_LIBUSB_SRC_FILES})
        target_link_libraries(${PROJECT_NAME}_usbip_libusb PUBLIC ${PROJECT_NAME} ${PROJECT_NAME}_libusb)
    endif ()

    # usbredir 自带的 libusb 服务器：内部组合事件循环、设备工厂和 usbredir 传输。
    # usbredir 核心传输保持不依赖 libusb
    if (TARGET ${PROJECT_NAME}_usbredir)
        usbipdcpp_add_component(${PROJECT_NAME}_usbredir_libusb usbredir_libusb USBIPDCPP_USBREDIR_LIBUSB_EXPORTS ${USBREDIR_LIBUSB_SRC_FILES})
        target_link_libraries(${PROJECT_NAME}_usbredir_libusb PUBLIC ${PROJECT_NAME}_usbredir ${PROJECT_NAME}_libusb)
    endif ()
endif ()

if (USBIPDCPP_BUILD_TESTS)
    # 必须在 add_subdirectory 之前调用，否则 examples 等子树不生成
    # CTestTestfile.cmake，其 gtest_discover_tests 测试不会被 ctest 收录
    enable_testing()
endif ()

if (USBIPDCPP_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif ()

if (USBIPDCPP_BUILD_TESTS)
    add_subdirectory(tests)
endif ()

# 吞吐基准（手动运行，不注册进 ctest）
if (USBIPDCPP_BUILD_BENCHMARKS AND TARGET ${PROJECT_NAME}_dcd AND TARGET ${PROJECT_NAME}_device)
    add_subdirectory(benchmarks)
endif ()

# Python bindings
if (USBIPDCPP_BUILD_PYTHON_BINDINGS AND USBIPDCPP_BUILD_DEVICE)
    add_subdirectory(bindings)
endif ()

if (IS_TOP_LEVEL)
    set(EXPORT_TARGETS ${PROJECT_NAME}_core)
    if (TARGET ${PROJECT_NAME})
        list(APPEND EXPORT_TARGETS ${PROJECT_NAME})
    endif ()
    if (TARGET ${PROJECT_NAME}_loopback)
        list(APPEND EXPORT_TARGETS ${PROJECT_NAME}_loopback)
    endif ()
    if (TARGET ${PROJECT_NAME}_raw_gadget)
        list(APPEND EXPORT_TARGETS ${PROJECT_NAME}_raw_gadget)
    endif ()
    if (TARGET ${PROJECT_NAME}_dcd)
        list(APPEND EXPORT_TARGETS ${PROJECT_NAME}_dcd)
    endif ()
    if (TARGET ${PROJECT_NAME}_usbredir)
        list(APPEND EXPORT_TARGETS ${PROJECT_NAME}_usbredir)
    endif ()
    if (TARGET ${PROJECT_NAME}_device)
        list(APPEND EXPORT_TARGETS ${PROJECT_NAME}_device)
    endif ()
    if (TARGET ${PROJECT_NAME}_libusb)
        list(APPEND EXPORT_TARGETS ${PROJECT_NAME}_libusb)
    endif ()
    if (TARGET ${PROJECT_NAME}_usbip_libusb)
        list(APPEND EXPORT_TARGETS ${PROJECT_NAME}_usbip_libusb)
    endif ()
    if (TARGET ${PROJECT_NAME}_usbredir_libusb)
        list(APPEND EXPORT_TARGETS ${PROJECT_NAME}_usbredir_libusb)
    endif ()
    if (TARGET ${PROJECT_NAME}_heap_guard)
        list(APPEND EXPORT_TARGETS ${PROJECT_NAME}_heap_guard)
    endif ()

    export(TARGETS ${EXPORT_TARGETS}
            NAMESPACE ${PROJECT_NAME}::
            FILE ${PROJECT_NAME}Targets.cmake
    )

    # 安装头文件：每个组件关闭时排除自己的头文件目录和汇总头，避免装出去的
    # 汇总头引用未安装的头文件。LibusbServer.h 在 usbip 目录下，USB/IP 关闭时
    # 已随目录排除；USB/IP 开着但 libusb 组件关闭时单独排除
    set(HEADER_EXCLUDE_PATTERNS)
    if (NOT USBIPDCPP_BUILD_USBIP)
        list(APPEND HEADER_EXCLUDE_PATTERNS PATTERN "usbip" EXCLUDE PATTERN "usbipdcpp_usbip.h" EXCLUDE)
    endif ()
    if (NOT USBIPDCPP_BUILD_LOOPBACK)
        list(APPEND HEADER_EXCLUDE_PATTERNS PATTERN "loopback" EXCLUDE)
    endif ()
    if (NOT (USBIPDCPP_BUILD_RAW_GADGET AND CMAKE_SYSTEM_NAME STREQUAL "Linux"))
        list(APPEND HEADER_EXCLUDE_PATTERNS PATTERN "raw_gadget" EXCLUDE)
    endif ()
    if (NOT USBIPDCPP_BUILD_DCD)
        list(APPEND HEADER_EXCLUDE_PATTERNS PATTERN "dcd" EXCLUDE)
    endif ()
    if (NOT USBIPDCPP_BUILD_USBREDIR)
        list(APPEND HEADER_EXCLUDE_PATTERNS PATTERN "usbredir" EXCLUDE)
    endif ()
    if (NOT USBIPDCPP_BUILD_LIBUSB_COMPONENTS)
        list(APPEND HEADER_EXCLUDE_PATTERNS
                PATTERN "host" EXCLUDE
                PATTERN "LibusbServer.h" EXCLUDE
                PATTERN "usbipdcpp_libusb.h" EXCLUDE)
    endif ()
    if (NOT USBIPDCPP_BUILD_DEVICE)
        list(APPEND HEADER_EXCLUDE_PATTERNS PATTERN "device" EXCLUDE PATTERN "usbipdcpp_device.h" EXCLUDE)
    endif ()
    install(DIRECTORY include/${PROJECT_NAME}/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/${PROJECT_NAME}
            ${HEADER_EXCLUDE_PATTERNS})


    install(EXPORT ${PROJECT_NAME}Targets
            FILE ${PROJECT_NAME}Targets.cmake
            NAMESPACE ${PROJECT_NAME}::
            DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/${PROJECT_NAME}
    )

    usbipdcpp_install_library(${PROJECT_NAME}_core)
    if (TARGET ${PROJECT_NAME})
        usbipdcpp_install_library(${PROJECT_NAME})
    endif ()
    if (TARGET ${PROJECT_NAME}_loopback)
        usbipdcpp_install_library(${PROJECT_NAME}_loopback)
    endif ()
    if (TARGET ${PROJECT_NAME}_raw_gadget)
        usbipdcpp_install_library(${PROJECT_NAME}_raw_gadget)
    endif ()
    if (TARGET ${PROJECT_NAME}_dcd)
        usbipdcpp_install_library(${PROJECT_NAME}_dcd)
    endif ()
    if (TARGET ${PROJECT_NAME}_usbredir)
        usbipdcpp_install_library(${PROJECT_NAME}_usbredir)
    endif ()
    if (TARGET ${PROJECT_NAME}_device)
        usbipdcpp_install_library(${PROJECT_NAME}_device)
    endif ()
    if (TARGET ${PROJECT_NAME}_libusb)
        usbipdcpp_install_library(${PROJECT_NAME}_libusb)
    endif ()
    if (TARGET ${PROJECT_NAME}_usbip_libusb)
        usbipdcpp_install_library(${PROJECT_NAME}_usbip_libusb)
    endif ()
    if (TARGET ${PROJECT_NAME}_usbredir_libusb)
        usbipdcpp_install_library(${PROJECT_NAME}_usbredir_libusb)
    endif ()
    if (TARGET ${PROJECT_NAME}_heap_guard)
        usbipdcpp_install_library(${PROJECT_NAME}_heap_guard)
    endif ()
    #install(TARGETS mock_mouse empty_server libusb_server
    #        RUNTIME DESTINATION example
    #)


    include(CMakePackageConfigHelpers)

    # 导出时告诉 Config.cmake 用哪种方式找 asio：pkgconf 模式下导出目标
    # 引用的是 PkgConfig::asio，消费方也必须用 pkg_check_modules 创建同名目标
    set(USBIPDCPP_CONFIG_ASIO_PKGCONF ${USBIPDCPP_USE_PKGCONF_ASIO})

    configure_package_config_file(
            "${CMAKE_CURRENT_SOURCE_DIR}/cmake/${PROJECT_NAME}Config.cmake.in"
            "${CMAKE_BINARY_DIR}/${PROJECT_NAME}Config.cmake"
            INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/${PROJECT_NAME}"
    )


    write_basic_package_version_file(
            "${CMAKE_BINARY_DIR}/${PROJECT_NAME}ConfigVersion.cmake"
            VERSION ${PROJECT_VERSION}
            COMPATIBILITY SameMajorVersion
    )

    install(FILES
            "${CMAKE_BINARY_DIR}/${PROJECT_NAME}Config.cmake"
            "${CMAKE_BINARY_DIR}/${PROJECT_NAME}ConfigVersion.cmake"
            DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/${PROJECT_NAME}"
    )

    if (WIN32)
        # 安装构建目录中 vcpkg 依赖 DLL 到 bin 目录
        # CMAKE_INSTALL_CONFIG_NAME 在 install(CODE) 脚本模式下会设置，
        # 但 CMAKE_CONFIGURATION_TYPES 不会。同时 glob 根目录和配置子目录，
        # 兼容单配置生成器（Ninja，DLL 在 build/）和多配置生成器（VS，DLL 在 build/<Config>/）
        install(CODE "
            file(GLOB dlls
                \"${CMAKE_BINARY_DIR}/*.dll\"
                \"${CMAKE_BINARY_DIR}/\${CMAKE_INSTALL_CONFIG_NAME}/*.dll\")
            if(dlls)
                list(FILTER dlls EXCLUDE REGEX \".*[/\\\\\\\\]usbipdcpp[^/\\\\\\\\]*\\\\.dll$\")
                if(dlls)
                    file(INSTALL DESTINATION \"\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_BINDIR}\" FILES \${dlls})
                endif()
            endif()
        ")
    endif ()
endif ()
