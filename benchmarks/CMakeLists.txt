# 吞吐基准工具：手动运行，不注册进 ctest，也不属于测试。
#
# bulk OUT 基准复用 tests/e2e/libusb 的 dummy_hcd + FunctionFS 环境和启动
# 脚本（那是唯一维护真实 USB 拓扑的地方），这里只放测量客户端和场景脚本。

find_package(cxxopts REQUIRED)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})

add_executable(libusb_bulk_out_bench
        libusb_bulk_out/bulk_bench_client.cpp
        ${CMAKE_SOURCE_DIR}/tests/e2e/libusb/clients/client_common.cpp)
target_include_directories(libusb_bulk_out_bench
        PRIVATE ${CMAKE_SOURCE_DIR}/tests/e2e/libusb
                ${CMAKE_SOURCE_DIR}/tests/e2e/libusb/clients)
target_link_libraries(libusb_bulk_out_bench PRIVATE usbipdcpp_libusb cxxopts::cxxopts)
