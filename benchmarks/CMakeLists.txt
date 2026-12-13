# 吞吐基准：只在 -DUSBIPDCPP_BUILD_BENCHMARKS=ON 时构建，不注册进 ctest。
# 编译宏/预算由库目标 PUBLIC 传播，堆与零堆构建各用各自的构建目录即可。
#
# 每个目标独立测量一条路径：
#   bench_transfer 设备传输模型（control/bulk/interrupt/iso 四种传输）
#   bench_pipe     PipeDevice
#   bench_cdc      CDC ACM
#   bench_ecm      CDC ECM
#   bench_rndis    RNDIS
#   bench_msc      MSC（内存后端）
#   bench_hid      HID 键盘中断 IN
#   bench_uac      UAC 麦克风 ISO IN
#   bench_uvc      UVC 摄像头 ISO IN
# 与其他目标一致：可执行文件放编译目录根目录，不留在子目录
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})

find_package(cxxopts QUIET)
if (NOT cxxopts_FOUND)
    message(WARNING "cxxopts not found, skipping benchmarks")
    return()
endif ()

set(USBIPDCPP_BENCH_TARGETS bench_transfer bench_pipe bench_cdc bench_ecm bench_rndis
        bench_msc bench_hid bench_uac bench_uvc)
foreach (bench_target IN LISTS USBIPDCPP_BENCH_TARGETS)
    add_executable(${bench_target} ${bench_target}.cpp)
    target_link_libraries(${bench_target} PRIVATE ${PROJECT_NAME}_dcd ${PROJECT_NAME}_device
            ${PROJECT_NAME}_core cxxopts::cxxopts)
    set_target_properties(${bench_target} PROPERTIES EXCLUDE_FROM_ALL TRUE)
endforeach ()
