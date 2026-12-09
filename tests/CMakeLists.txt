set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})

find_package(GTest REQUIRED)
include(GoogleTest)

# 默认只链核心库：纯 core/传输测试不再拖 USB/IP 和 asio
function(add_test_file name)
    add_executable(${name} ${name}.cpp)
    target_link_libraries(${name} PRIVATE usbipdcpp_core GTest::gtest GTest::gtest_main)
    target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    # PRE_TEST：测试发现移到 ctest 运行时，避免并行构建下多个测试可执行文件
    # 在构建期并发启动（偶发加载动态库失败导致 JSON 解析错误，CI 上出现过）
    gtest_discover_tests(${name} DISCOVERY_MODE PRE_TEST)
endfunction()

# 需要 USB/IP 线协议的测试（test_utils.h 里的 make_cmd_submit、Server 等）。
# USB/IP 组件关闭时不注册这些测试
function(add_usbip_test_file name)
    if (NOT TARGET usbipdcpp)
        return()
    endif ()
    add_executable(${name} ${name}.cpp)
    target_link_libraries(${name} PRIVATE usbipdcpp GTest::gtest GTest::gtest_main)
    target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    gtest_discover_tests(${name} DISCOVERY_MODE PRE_TEST)
endfunction()


function(add_test_dir name)
    file(GLOB_RECURSE src ${name}/*.cpp)
    add_executable(${name} ${src})
    target_link_libraries(${name} PRIVATE usbipdcpp GTest::gtest GTest::gtest_main)
    target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    gtest_discover_tests(${name} DISCOVERY_MODE PRE_TEST)
endfunction()

if (TARGET usbipdcpp)
    add_test_dir(test_protocol)
endif ()

add_usbip_test_file(test_network)
# 连接/停止/竞态类测试（需高频重复才能暴露问题），与纯数据测试分开：
# 高频重复直接 ctest --repeat until-fail:N -R "TestNetworkConnection"
add_usbip_test_file(test_network_connection)
add_test_file(test_stringpool)
add_test_file(test_usb_device)
add_test_file(test_setup_packet)
add_usbip_test_file(test_usbip_response)
add_test_file(test_object_pool)
add_test_file(test_small_vector)
add_test_file(test_fixed_vector)
# 运行期零堆分配验收：链接全局堆守卫，零堆配置构建下断言稳态 0 分配
if (TARGET usbipdcpp_heap_guard)
    add_test_file(test_zero_heap)
    target_link_libraries(test_zero_heap PRIVATE usbipdcpp_heap_guard)
endif ()
add_usbip_test_file(test_transfer_handle)
add_usbip_test_file(test_transfer_source)
add_test_file(test_transfer_operator_pool)
if (TARGET usbipdcpp_loopback)
    add_test_file(test_loopback)
    target_link_libraries(test_loopback PRIVATE usbipdcpp_loopback)
endif ()
# raw-gadget 传输（仅 Linux）：端点分配逻辑与 start 失败路径；真机枚举需要
# dummy_hcd 和 root，手动验证，不注册进 ctest
if (TARGET usbipdcpp_raw_gadget)
    add_test_file(test_raw_gadget)
    target_link_libraries(test_raw_gadget PRIVATE usbipdcpp_raw_gadget)
    # 测试 EPS_INFO 解析（组件内部接口，不在公开头文件里）
    target_include_directories(test_raw_gadget PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/transport/raw_gadget)
endif ()

# DCD 后端：用 MockDcd 覆盖控制传输、端点开关、ZLP、halt 和总线事件，
# 不依赖真实硬件
if (TARGET usbipdcpp_dcd AND TARGET usbipdcpp_virtual_device)
    add_test_file(test_dcd_gadget)
    target_link_libraries(test_dcd_gadget PRIVATE usbipdcpp_dcd usbipdcpp_virtual_device)
    # 具体虚拟设备（UAC/UVC）在 DCD 上的集成测试：设备类知识不进 DCD 契约测试
    add_test_file(test_dcd_virtual_devices)
    target_link_libraries(test_dcd_virtual_devices PRIVATE usbipdcpp_dcd usbipdcpp_virtual_device)
endif ()

# ==================== usbredir ====================
# usbredir 传输：本机回环 TCP + 协议对端（support/usbredir_client），
# 覆盖控制/批量往返、配置/alt setting、中断 IN 流和非法端点
if (TARGET usbipdcpp_usbredir AND TARGET usbipdcpp_virtual_device AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_test_file(test_usbredir)
    target_sources(test_usbredir PRIVATE support/usbredir_client.cpp)
    # 测试客户端自己也用 usbredirparser 实现主机侧
    target_link_libraries(test_usbredir PRIVATE usbipdcpp_usbredir usbipdcpp_virtual_device ${USBREDIRPARSER_LIBRARY})
    target_include_directories(test_usbredir PRIVATE ${USBREDIR_INCLUDE_DIR})
endif ()
# 设备移除通知：handler 标记、会话停止、应用回调、重复通知去重
if (TARGET usbipdcpp_usbredir)
    add_test_file(test_usbredir_removal)
    target_link_libraries(test_usbredir_removal PRIVATE usbipdcpp_usbredir)
endif ()
# usbredir 的 libusb 胶水层：参数校验与生命周期（不需要真实设备）
if (TARGET usbipdcpp_usbredir_libusb)
    add_test_file(test_usbredir_libusb_server)
    target_link_libraries(test_usbredir_libusb_server PRIVATE usbipdcpp_usbredir_libusb)
endif ()
add_usbip_test_file(test_generic_transfer)
add_usbip_test_file(test_transfer_direction)
add_test_file(test_reuse_map)
add_test_file(test_reuse_set)
add_test_file(test_descriptors)
add_test_file(test_ring_buffer)

# OUT 请求长度提示的换算规则（DCD 与 raw-gadget 共用，纯函数，跨平台）
add_test_file(test_out_request_sizing)

# 音频源在虚拟设备库中（FourierSource/SineWaveSource，无第三方依赖；
# AudioFileSource 已随实现搬入 examples/mock_audio，其测试由 mock_audio 的 CMakeLists 添加）
if (TARGET usbipdcpp_virtual_device)
    add_test_file(test_audio_sources)
    target_link_libraries(test_audio_sources PRIVATE usbipdcpp_virtual_device)

    # 虚拟设备处理器的纯逻辑测试，每种设备一个文件
    add_usbip_test_file(test_hid_handler)
    target_link_libraries(test_hid_handler PRIVATE usbipdcpp_virtual_device)

    # 键盘 LED 输出报告：描述符声明 LED Output + SET_REPORT 更新 LED 状态
    add_usbip_test_file(test_keyboard_handler)
    target_link_libraries(test_keyboard_handler PRIVATE usbipdcpp_virtual_device)

    # 手柄震动输出：中断 OUT 下发马达强度，SET_REPORT 作为回退路径
    add_usbip_test_file(test_gamepad_handler)
    target_link_libraries(test_gamepad_handler PRIVATE usbipdcpp_virtual_device)

    # 绝对坐标鼠标：屏幕尺寸设置与中断 IN 报告
    add_usbip_test_file(test_absolute_mouse_handler)
    target_link_libraries(test_absolute_mouse_handler PRIVATE usbipdcpp_virtual_device)

    # 相对坐标鼠标：相对位移/按键/滚轮与中断 IN 报告
    add_usbip_test_file(test_relative_mouse_handler)
    target_link_libraries(test_relative_mouse_handler PRIVATE usbipdcpp_virtual_device)

    # 单点触摸屏：触摸/抬起状态与中断 IN 报告
    add_usbip_test_file(test_digitizer_handler)
    target_link_libraries(test_digitizer_handler PRIVATE usbipdcpp_virtual_device)

    add_test_file(test_cdc_acm_handler)
    target_link_libraries(test_cdc_acm_handler PRIVATE usbipdcpp_virtual_device)

    # 功能（VirtualFunction）与构建器（VirtualDeviceBuilder）装配专项：
    # 通用装配/校验与各设备类分开，保持每种设备一个测试文件
    add_usbip_test_file(test_virtual_device_builder)
    target_link_libraries(test_virtual_device_builder PRIVATE usbipdcpp_virtual_device)

    add_usbip_test_file(test_cdc_acm_function)
    target_link_libraries(test_cdc_acm_function PRIVATE usbipdcpp_virtual_device)

    add_test_file(test_ecm_function)
    target_link_libraries(test_ecm_function PRIVATE usbipdcpp_virtual_device)

    add_test_file(test_rndis_function)
    target_link_libraries(test_rndis_function PRIVATE usbipdcpp_virtual_device)

    add_usbip_test_file(test_uvc_function)
    target_link_libraries(test_uvc_function PRIVATE usbipdcpp_virtual_device)

    add_usbip_test_file(test_uac_function)
    target_link_libraries(test_uac_function PRIVATE usbipdcpp_virtual_device)

    # 走网络的虚拟设备测试（import 后 stop 等）
    add_usbip_test_file(test_network_vdev)
    target_link_libraries(test_network_vdev PRIVATE usbipdcpp_virtual_device)

    # 分块 bulk 传输：设备侧按块从 TransferSource 拉取，覆盖分块边界、内容
    # 完整性与真实 socket 上的流对齐
    add_usbip_test_file(test_bulk_chunking)
    target_link_libraries(test_bulk_chunking PRIVATE usbipdcpp_virtual_device)
    # 设备被物理移除（is_device_removed()）后的释放语义专项：丢弃语义、
    # 断开/stop/多客户端争用等场景
    add_usbip_test_file(test_device_removal)
    target_link_libraries(test_device_removal PRIVATE usbipdcpp_virtual_device)

    # ServerObserver 通知机制专项：各事件触发时机与入参、多观察者、幂等注册、
    # 注销、回调异常隔离、回调中查询 Server（锁外通知）、数量上限
    add_usbip_test_file(test_server_observer)
    target_link_libraries(test_server_observer PRIVATE usbipdcpp_virtual_device)

    # 连接过滤器（来源准入控制）专项：放行/拒绝语义、被拒连接不建立会话也不发
    # 通知、按来源（源端口）过滤、抛异常按拒绝处理、跨 start/stop 保留、清除
    add_usbip_test_file(test_connection_filter)
    target_link_libraries(test_connection_filter PRIVATE usbipdcpp_virtual_device)

    # 通用管道虚拟设备（PipeDeviceHandler）的端到端测试
    add_usbip_test_file(test_pipe_device_handler)
    target_link_libraries(test_pipe_device_handler PRIVATE usbipdcpp_virtual_device)

    # MSC Bulk-Only（U 盘）BOT 状态机数据面测试
    add_usbip_test_file(test_msc_handler)
    target_link_libraries(test_msc_handler PRIVATE usbipdcpp_virtual_device)

    # ECM 网卡数据面测试（bulk 收/发帧）
    add_usbip_test_file(test_ecm_handler)
    target_link_libraries(test_ecm_handler PRIVATE usbipdcpp_virtual_device)

    # RNDIS 网卡测试（封装命令握手、OID 表、数据封装/解封装）
    add_usbip_test_file(test_rndis_handler)
    target_link_libraries(test_rndis_handler PRIVATE usbipdcpp_virtual_device)

    # Microsoft OS 1.0 描述符测试（0xEE 签名串、Compatible ID 特征描述符）
    add_usbip_test_file(test_ms_os_handler)
    target_link_libraries(test_ms_os_handler PRIVATE usbipdcpp_virtual_device)

    # UVC 摄像头 iso IN 取帧/帧时钟测试
    add_usbip_test_file(test_uvc_handler)
    target_link_libraries(test_uvc_handler PRIVATE usbipdcpp_virtual_device)

    # UAC 扬声器（OUT 收流）iso 数据面测试（调度器延迟消费 + 流状态切换）
    add_usbip_test_file(test_uac_speaker_stream)
    target_link_libraries(test_uac_speaker_stream PRIVATE usbipdcpp_virtual_device)

    # UAC 麦克风（IN 送流）每包字节数随 bInterval/速度变化
    add_usbip_test_file(test_uac_microphone_stream)
    target_link_libraries(test_uac_microphone_stream PRIVATE usbipdcpp_virtual_device)

    # 传输调度器（vudc 帧调度等价物）测试
    add_usbip_test_file(test_transfer_scheduler)
    target_link_libraries(test_transfer_scheduler PRIVATE usbipdcpp_virtual_device)

    # IN 数据通道组件（挂起-应答模式）测试
    add_test_file(test_in_channel)
    target_link_libraries(test_in_channel PRIVATE usbipdcpp_virtual_device)

    # OUT 数据通道组件（NAK 背压模式）测试
    add_test_file(test_out_transfer_channel)
    target_link_libraries(test_out_transfer_channel PRIVATE usbipdcpp_virtual_device)

    # OUT 完整消息通道（跨传输重组后的排队与背压）测试
    add_test_file(test_out_message_channel)
    target_link_libraries(test_out_message_channel PRIVATE usbipdcpp_virtual_device)

    # 音频汇（UAC 扬声器方向）AC/AS 描述符拓扑测试
    add_usbip_test_file(test_audio_sinks)
    target_link_libraries(test_audio_sinks PRIVATE usbipdcpp_virtual_device)

    # WavFileSink（库内音频汇）WAV 文件写入测试
    add_test_file(test_wav_file_sink)
    target_link_libraries(test_wav_file_sink PRIVATE usbipdcpp_virtual_device)

    # 标准请求/描述符语义：端点 halt、设备 remote wakeup、BOS 与
    # Device_Qualifier 的存在条件、SuperSpeed 的 EP0 编码
    add_usbip_test_file(test_virtual_device_standard)
    target_link_libraries(test_virtual_device_standard PRIVATE usbipdcpp_virtual_device)
endif ()

# ==================== libusb ====================
# libusb 后端的控制传输方向专项：libusb_fill_control_transfer 把控制传输的
# endpoint 固定为 0，方向必须从 setup 包判断，不能用端点地址
if (TARGET usbipdcpp_libusb)
    # 用到 test_utils.h 的 USB/IP 命令构造，USB/IP 组件关闭时跳过
    if (TARGET usbipdcpp)
        add_usbip_test_file(test_libusb_transfer_direction)
        target_link_libraries(test_libusb_transfer_direction PRIVATE usbipdcpp_libusb)
    endif ()

    add_test_file(test_libusb_submit_error_policy)
    target_link_libraries(test_libusb_submit_error_policy PRIVATE usbipdcpp_libusb)

    # 传输无关的物理设备工厂：非法参数错误码
    add_test_file(test_libusb_host_device)
    target_link_libraries(test_libusb_host_device PRIVATE usbipdcpp_libusb)

    # 公开 API 前置条件与 start 幂等语义（LibusbServer 属于 USB/IP 组件）
    if (TARGET usbipdcpp_usbip_libusb)
        add_usbip_test_file(test_libusb_server_api)
        target_link_libraries(test_libusb_server_api PRIVATE usbipdcpp_usbip_libusb)
    endif ()

    # iso e2e 的包填充/校验格式（设备与客户端共用，填充/校验必须互逆）
    add_test_file(test_iso_pattern)

    # 真机 e2e（FunctionFS 设备 + libusb 客户端）：手动运行，不注册 ctest。
    # 设备侧依赖 Linux 的 FunctionFS 和 linux/usb/ch9.h（macOS 等 UNIX 上编不了）；
    # 客户端用 cxxopts，依赖缺失时跳过（例如 CI 的最小无 asio 构建不装 examples 依赖）
    if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
        find_package(cxxopts QUIET)
        if (cxxopts_FOUND)
            add_subdirectory(e2e/libusb)
        endif ()
        # QEMU usb-redir 等时 e2e（虚拟 ISO 设备 + Alpine guest），手动运行。
        # 设备侧同时用到 usbredir 和虚拟设备，任一组件关闭时没有可链接的目标
        if (TARGET usbipdcpp_usbredir AND TARGET usbipdcpp_virtual_device)
            add_subdirectory(e2e/usbredir)
        endif ()
    endif ()
endif ()
