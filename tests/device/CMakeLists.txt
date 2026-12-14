add_test_file(test_device_core)
target_link_libraries(test_device_core PRIVATE usbipdcpp_device)

add_test_file(test_urb_bridge)
target_link_libraries(test_urb_bridge PRIVATE usbipdcpp_device)

add_test_file(test_operator_provisioning)
target_link_libraries(test_operator_provisioning PRIVATE usbipdcpp_device)

add_test_file(test_keyboard)
target_link_libraries(test_keyboard PRIVATE usbipdcpp_device)

add_test_file(test_hid_devices)
target_link_libraries(test_hid_devices PRIVATE usbipdcpp_device)

add_test_file(test_hid_base)
target_link_libraries(test_hid_base PRIVATE usbipdcpp_device)

add_test_file(test_cdc_acm)
target_link_libraries(test_cdc_acm PRIVATE usbipdcpp_device)

add_test_file(test_msc)
target_link_libraries(test_msc PRIVATE usbipdcpp_device)

add_test_file(test_uac)
target_link_libraries(test_uac PRIVATE usbipdcpp_device)

add_test_file(test_uvc)
target_link_libraries(test_uvc PRIVATE usbipdcpp_device)

add_usbip_test_file(test_keyboard_urb)
target_link_libraries(test_keyboard_urb PRIVATE usbipdcpp_device)
target_include_directories(test_keyboard_urb PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)

if (TARGET usbipdcpp_dcd)
    add_test_file(test_dcd_backend)
    target_link_libraries(test_dcd_backend PRIVATE usbipdcpp_dcd usbipdcpp_device)
    target_include_directories(test_dcd_backend PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../dcd)
endif ()

add_test_file(test_ecm)
target_link_libraries(test_ecm PRIVATE usbipdcpp_device)

add_test_file(test_rndis)
target_link_libraries(test_rndis PRIVATE usbipdcpp_device)

add_test_file(test_pipe)
target_link_libraries(test_pipe PRIVATE usbipdcpp_device)

add_test_file(test_virtual_device)
target_link_libraries(test_virtual_device PRIVATE usbipdcpp_device)

if (TARGET usbipdcpp_loopback)
    add_test_file(test_device_loopback)
    target_link_libraries(test_device_loopback PRIVATE usbipdcpp_device usbipdcpp_loopback)
endif ()

add_usbip_test_file(test_device_usbip_network)
target_link_libraries(test_device_usbip_network PRIVATE usbipdcpp_device)
# MSC 直接 I/O 线协议测试用 RawImageBackend 提供 mmap + TransmitFile/splice
target_include_directories(test_device_usbip_network PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
