cmake_minimum_required(VERSION 3.22)
project(usbipdcpp VERSION 1.2.0)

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

option(USBIPDCPP_BUILD_VIRTUAL_DEVICE "Build virtual device component" ON)
option(USBIPDCPP_BUILD_LIBUSB_COMPONENTS "Build libusb component" ON)
option(USBIPDCPP_BUILD_LOOPBACK "Build in-process loopback transport" ON)
# raw-gadget 依赖内核 uapi（linux/usb/raw_gadget.h），只在 Linux 构建
if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(USBIPDCPP_BUILD_RAW_GADGET_DEFAULT ON)
else ()
    set(USBIPDCPP_BUILD_RAW_GADGET_DEFAULT OFF)
endif ()
option(USBIPDCPP_BUILD_RAW_GADGET "Build raw-gadget transport (Linux only)" ${USBIPDCPP_BUILD_RAW_GADGET_DEFAULT})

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
option(USBIPDCPP_BUILD_PYTHON_BINDINGS "Build Python bindings" OFF)
option(USBIPDCPP_BUILD_SHARED_LIBS "Build as shared library (recommended for LGPL compliance)" ON)
option(USBIPDCPP_INSTALL_EXAMPLES "Install example executables" OFF)

option(USBIPDCPP_FORCE_TRACK_PACKAGE "Force to track package even in Release build" OFF)
option(USBIPDCPP_USE_PKGCONF_ASIO "Use pkgconf to find asio instead of find_package" OFF)

if (USBIPDCPP_USE_PKGCONF_ASIO)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(asio REQUIRED IMPORTED_TARGET asio)
else ()
    find_package(asio REQUIRED)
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
# LibusbServer 是“USB/IP 传输 + libusb 执行器”的导出组合，归 libusb 组件，
# 不编进核心库
set(LIBUSB_EXPORT_SRC_FILES ${CMAKE_CURRENT_SOURCE_DIR}/src/transport/usbip/LibusbServer.cpp)
list(REMOVE_ITEM USBIP_SRC_FILES ${LIBUSB_EXPORT_SRC_FILES})
file(GLOB VIRTUAL_DEVICE_SRC_FILES CONFIGURE_DEPENDS src/device/*.cpp)
file(GLOB VIRTUAL_DEVICE_DEVICES_SRC_FILES CONFIGURE_DEPENDS src/device/devices/*.cpp)
file(GLOB VIRTUAL_DEVICE_STORAGE_BACKENDS_SRC_FILES CONFIGURE_DEPENDS src/device/storage_backends/*.cpp)
file(GLOB VIRTUAL_DEVICE_VIDEO_SOURCES_SRC_FILES CONFIGURE_DEPENDS src/device/video_sources/*.cpp)
file(GLOB VIRTUAL_DEVICE_AUDIO_SOURCES_SRC_FILES CONFIGURE_DEPENDS src/device/audio_sources/*.cpp)
file(GLOB VIRTUAL_DEVICE_AUDIO_SINKS_SRC_FILES CONFIGURE_DEPENDS src/device/audio_sinks/*.cpp)
file(GLOB VIRTUAL_DEVICE_NETWORK_BACKENDS_SRC_FILES CONFIGURE_DEPENDS src/device/network_backends/*.cpp)
# TunBackend 依赖 Linux 的 /dev/net/tun + TUNSETIFF ioctl（Android/termux 内核同样
# 提供），macOS 无此接口（utun 是三层设备且无公开 TAP API），不编译
list(FILTER VIRTUAL_DEVICE_NETWORK_BACKENDS_SRC_FILES EXCLUDE REGEX ".*TunBackend\\.cpp$")
# termux 原生编译时 CMAKE_SYSTEM_NAME 是 Linux，Windows 侧 NDK 交叉编译是 Android，
# 两者都提供 TUN；其他 UNIX 没有这套 ioctl
if (CMAKE_SYSTEM_NAME STREQUAL "Linux" OR CMAKE_SYSTEM_NAME STREQUAL "Android")
    list(APPEND VIRTUAL_DEVICE_NETWORK_BACKENDS_SRC_FILES
            ${CMAKE_CURRENT_SOURCE_DIR}/src/device/network_backends/TunBackend.cpp)
endif ()
file(GLOB LIBUSB_SRC_FILES CONFIGURE_DEPENDS src/host/libusb/*.cpp)
file(GLOB LOOPBACK_SRC_FILES CONFIGURE_DEPENDS src/transport/loopback/*.cpp)
file(GLOB RAW_GADGET_SRC_FILES CONFIGURE_DEPENDS src/transport/raw_gadget/*.cpp)
file(GLOB USBREDIR_SRC_FILES CONFIGURE_DEPENDS src/transport/usbredir/*.cpp)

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

# std::signal 在部分嵌入式平台（如 ESP-IDF）的 libc 只有声明没有实现，链接失败。
# 默认关闭；不经过本 CMakeLists 的构建系统（如 esp32 的 IDF）直接定义
# USBIPDCPP_DISABLE_SIGNAL 宏即可，效果等同此选项
option(USBIPDCPP_DISABLE_SIGNAL "Disable std::signal usage (platforms whose libc declares it but has no implementation)" OFF)

# 核心库：传输无关的设备模型、传输契约与抽象 handler。
# 不依赖 asio，也不含任何 USB/IP 代码
add_library(${PROJECT_NAME}_core ${LIB_TYPE} ${CORE_SRC_FILES} ${CORE_TRANSFER_SRC_FILES} ${CORE_HANDLER_SRC_FILES} ${UTILS_SRC_FILES})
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

# USB/IP 传输库：USB/IP 线协议、Server/Session 与 Socket 适配层
add_library(${PROJECT_NAME} ${LIB_TYPE} ${USBIP_SRC_FILES})
if (USBIPDCPP_BUILD_SHARED_LIBS)
    target_compile_definitions(${PROJECT_NAME} PRIVATE USBIPDCPP_USBIP_EXPORTS)
endif ()
target_link_libraries(${PROJECT_NAME} PUBLIC ${PROJECT_NAME}_core)
if (USBIPDCPP_USE_PKGCONF_ASIO)
    target_link_libraries(${PROJECT_NAME} PUBLIC PkgConfig::asio)
else ()
    target_link_libraries(${PROJECT_NAME} PUBLIC asio::asio)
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
    add_library(${PROJECT_NAME}_loopback ${LIB_TYPE} ${LOOPBACK_SRC_FILES})
    set_target_properties(${PROJECT_NAME}_loopback PROPERTIES EXPORT_NAME loopback)
    if (USBIPDCPP_BUILD_SHARED_LIBS)
        target_compile_definitions(${PROJECT_NAME}_loopback PRIVATE USBIPDCPP_LOOPBACK_EXPORTS)
    endif ()
    target_link_libraries(${PROJECT_NAME}_loopback PUBLIC ${PROJECT_NAME}_core)
    target_include_directories(${PROJECT_NAME}_loopback PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>" "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
endif ()

# raw-gadget 传输：Linux 用户态 UDC，把虚拟设备直接枚举到本机总线
if (USBIPDCPP_BUILD_RAW_GADGET AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_library(${PROJECT_NAME}_raw_gadget ${LIB_TYPE} ${RAW_GADGET_SRC_FILES})
    set_target_properties(${PROJECT_NAME}_raw_gadget PROPERTIES EXPORT_NAME raw_gadget)
    if (USBIPDCPP_BUILD_SHARED_LIBS)
        target_compile_definitions(${PROJECT_NAME}_raw_gadget PRIVATE USBIPDCPP_RAW_GADGET_EXPORTS)
    endif ()
    target_link_libraries(${PROJECT_NAME}_raw_gadget PUBLIC ${PROJECT_NAME}_core)
    target_include_directories(${PROJECT_NAME}_raw_gadget PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>" "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
endif ()

# usbredir 传输：设备侧协议实现基于系统的 usbredirparser
if (USBIPDCPP_BUILD_USBREDIR)
    add_library(${PROJECT_NAME}_usbredir ${LIB_TYPE} ${USBREDIR_SRC_FILES})
    set_target_properties(${PROJECT_NAME}_usbredir PROPERTIES EXPORT_NAME usbredir)
    if (USBIPDCPP_BUILD_SHARED_LIBS)
        target_compile_definitions(${PROJECT_NAME}_usbredir PRIVATE USBIPDCPP_USBREDIR_EXPORTS)
    endif ()
    target_link_libraries(${PROJECT_NAME}_usbredir PUBLIC ${PROJECT_NAME}_core)
    if (USBIPDCPP_USE_PKGCONF_ASIO)
        target_link_libraries(${PROJECT_NAME}_usbredir PUBLIC PkgConfig::asio)
    else ()
        target_link_libraries(${PROJECT_NAME}_usbredir PUBLIC asio::asio)
    endif ()
    target_include_directories(${PROJECT_NAME}_usbredir PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>" "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
    target_include_directories(${PROJECT_NAME}_usbredir PRIVATE ${USBREDIR_INCLUDE_DIR})
    target_link_libraries(${PROJECT_NAME}_usbredir PRIVATE ${USBREDIRPARSER_LIBRARY})
endif ()

# 虚拟设备库：只依赖核心库（设备模型），不依赖任何传输
if (USBIPDCPP_BUILD_VIRTUAL_DEVICE)
    add_library(${PROJECT_NAME}_virtual_device ${LIB_TYPE} ${VIRTUAL_DEVICE_SRC_FILES} ${VIRTUAL_DEVICE_DEVICES_SRC_FILES} ${VIRTUAL_DEVICE_STORAGE_BACKENDS_SRC_FILES} ${VIRTUAL_DEVICE_VIDEO_SOURCES_SRC_FILES} ${VIRTUAL_DEVICE_AUDIO_SOURCES_SRC_FILES} ${VIRTUAL_DEVICE_AUDIO_SINKS_SRC_FILES} ${VIRTUAL_DEVICE_NETWORK_BACKENDS_SRC_FILES})
    set_target_properties(${PROJECT_NAME}_virtual_device PROPERTIES EXPORT_NAME virtual_device)
    if (USBIPDCPP_BUILD_SHARED_LIBS)
        target_compile_definitions(${PROJECT_NAME}_virtual_device PRIVATE USBIPDCPP_EXPORTS)
    endif ()
    target_link_libraries(${PROJECT_NAME}_virtual_device PUBLIC ${PROJECT_NAME}_core)
    # 帧调度与 HID 缓冲区接口用的是 asio 的定时器/const_buffer，属于通用
    # 异步 I/O 工具，不是 USB/IP 依赖
    if (USBIPDCPP_USE_PKGCONF_ASIO)
        target_link_libraries(${PROJECT_NAME}_virtual_device PUBLIC PkgConfig::asio)
    else ()
        target_link_libraries(${PROJECT_NAME}_virtual_device PUBLIC asio::asio)
    endif ()
    target_include_directories(${PROJECT_NAME}_virtual_device PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>" "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
endif ()

if (USBIPDCPP_BUILD_LIBUSB_COMPONENTS)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(libusb REQUIRED IMPORTED_TARGET libusb-1.0)

    add_library(${PROJECT_NAME}_libusb ${LIB_TYPE} ${LIBUSB_SRC_FILES} ${LIBUSB_EXPORT_SRC_FILES})
    set_target_properties(${PROJECT_NAME}_libusb PROPERTIES EXPORT_NAME libusb)
    if (USBIPDCPP_BUILD_SHARED_LIBS)
        target_compile_definitions(${PROJECT_NAME}_libusb PRIVATE USBIPDCPP_LIBUSB_EXPORTS)
    endif ()
    target_link_libraries(${PROJECT_NAME}_libusb PUBLIC PkgConfig::libusb)
    # LibusbServer 是 USB/IP 传输与 libusb 执行器的组合，依赖 USB/IP 库
    target_link_libraries(${PROJECT_NAME}_libusb PUBLIC ${PROJECT_NAME})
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

# Python bindings
if (USBIPDCPP_BUILD_PYTHON_BINDINGS AND USBIPDCPP_BUILD_VIRTUAL_DEVICE)
    add_subdirectory(bindings)
endif ()

if (IS_TOP_LEVEL)
    set(EXPORT_TARGETS ${PROJECT_NAME}_core ${PROJECT_NAME})
    if (TARGET ${PROJECT_NAME}_loopback)
        list(APPEND EXPORT_TARGETS ${PROJECT_NAME}_loopback)
    endif ()
    if (TARGET ${PROJECT_NAME}_raw_gadget)
        list(APPEND EXPORT_TARGETS ${PROJECT_NAME}_raw_gadget)
    endif ()
    if (TARGET ${PROJECT_NAME}_usbredir)
        list(APPEND EXPORT_TARGETS ${PROJECT_NAME}_usbredir)
    endif ()
    if (TARGET ${PROJECT_NAME}_virtual_device)
        list(APPEND EXPORT_TARGETS ${PROJECT_NAME}_virtual_device)
    endif ()
    if (TARGET ${PROJECT_NAME}_libusb)
        list(APPEND EXPORT_TARGETS ${PROJECT_NAME}_libusb)
    endif ()

    export(TARGETS ${EXPORT_TARGETS}
            NAMESPACE ${PROJECT_NAME}::
            FILE ${PROJECT_NAME}Targets.cmake
    )

    # 安装头文件
    if (USBIPDCPP_BUILD_LOOPBACK)
        set(LOOPBACK_HEADER_EXCLUDE)
    else ()
        set(LOOPBACK_HEADER_EXCLUDE PATTERN "loopback" EXCLUDE)
    endif ()
    if (USBIPDCPP_BUILD_RAW_GADGET AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
        set(RAW_GADGET_HEADER_EXCLUDE)
    else ()
        set(RAW_GADGET_HEADER_EXCLUDE PATTERN "raw_gadget" EXCLUDE)
    endif ()
    if (USBIPDCPP_BUILD_USBREDIR)
        set(USBREDIR_HEADER_EXCLUDE)
    else ()
        set(USBREDIR_HEADER_EXCLUDE PATTERN "usbredir" EXCLUDE)
    endif ()
    if (USBIPDCPP_BUILD_VIRTUAL_DEVICE)
        if (USBIPDCPP_BUILD_LIBUSB_COMPONENTS)
            install(DIRECTORY include/${PROJECT_NAME}/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/${PROJECT_NAME}
                    ${LOOPBACK_HEADER_EXCLUDE}
                    ${RAW_GADGET_HEADER_EXCLUDE}
                    ${USBREDIR_HEADER_EXCLUDE})
        else ()
            install(DIRECTORY include/${PROJECT_NAME}/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/${PROJECT_NAME}
                    PATTERN "host" EXCLUDE
                    PATTERN "LibusbServer.h" EXCLUDE
                    ${LOOPBACK_HEADER_EXCLUDE}
                    ${RAW_GADGET_HEADER_EXCLUDE}
                    ${USBREDIR_HEADER_EXCLUDE})
        endif ()
    else ()
        if (USBIPDCPP_BUILD_LIBUSB_COMPONENTS)
            install(DIRECTORY include/${PROJECT_NAME}/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/${PROJECT_NAME}
                    PATTERN "device" EXCLUDE
                    PATTERN "usbipdcpp_device.h" EXCLUDE
                    ${LOOPBACK_HEADER_EXCLUDE}
                    ${RAW_GADGET_HEADER_EXCLUDE}
                    ${USBREDIR_HEADER_EXCLUDE})
        else ()
            install(DIRECTORY include/${PROJECT_NAME}/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/${PROJECT_NAME}
                    PATTERN "device" EXCLUDE
                    PATTERN "usbipdcpp_device.h" EXCLUDE
                    PATTERN "host" EXCLUDE
                    PATTERN "LibusbServer.h" EXCLUDE
                    ${LOOPBACK_HEADER_EXCLUDE}
                    ${RAW_GADGET_HEADER_EXCLUDE}
                    ${USBREDIR_HEADER_EXCLUDE})
        endif ()
    endif ()


    install(EXPORT ${PROJECT_NAME}Targets
            FILE ${PROJECT_NAME}Targets.cmake
            NAMESPACE ${PROJECT_NAME}::
            DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/${PROJECT_NAME}
    )

    install(TARGETS ${PROJECT_NAME}_core
            EXPORT ${PROJECT_NAME}Targets
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
            LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
            ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    )
    install(TARGETS ${PROJECT_NAME}
            EXPORT ${PROJECT_NAME}Targets
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
            LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
            ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    )
    if (TARGET ${PROJECT_NAME}_loopback)
        install(TARGETS ${PROJECT_NAME}_loopback
                EXPORT ${PROJECT_NAME}Targets
                RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
                LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
                ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        )
    endif ()
    if (TARGET ${PROJECT_NAME}_raw_gadget)
        install(TARGETS ${PROJECT_NAME}_raw_gadget
                EXPORT ${PROJECT_NAME}Targets
                RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
                LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
                ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        )
    endif ()
    if (TARGET ${PROJECT_NAME}_usbredir)
        install(TARGETS ${PROJECT_NAME}_usbredir
                EXPORT ${PROJECT_NAME}Targets
                RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
                LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
                ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        )
    endif ()
    if (USBIPDCPP_BUILD_VIRTUAL_DEVICE)
        install(TARGETS ${PROJECT_NAME}_virtual_device
                EXPORT ${PROJECT_NAME}Targets
                RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
                LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
                ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        )
    endif ()
    if (USBIPDCPP_BUILD_LIBUSB_COMPONENTS)
        install(TARGETS ${PROJECT_NAME}_libusb
                EXPORT ${PROJECT_NAME}Targets
                RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
                LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
                ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        )
    endif ()
    #install(TARGETS mock_mouse empty_server libusb_server
    #        RUNTIME DESTINATION example
    #)


    include(CMakePackageConfigHelpers)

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