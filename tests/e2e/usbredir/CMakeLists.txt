# QEMU usb-redir 等时传输 e2e：手动运行，不注册进 ctest
#
# 设备侧是项目自己的虚拟 ISO 设备，通过 usbredir 导出；QEMU 作为
# usb-redir 的 guest 侧，Alpine live 里的静态 usbfs 客户端驱动 ISO URB。
# 运行方式见 run_qemu_iso.py 和 README.md。

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})

add_executable(e2e_qemu_iso_device qemu_iso_device.cpp)
target_link_libraries(e2e_qemu_iso_device PRIVATE
        usbipdcpp_usbredir
        usbipdcpp_virtual_device
        usbipdcpp)
