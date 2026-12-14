# DCD 后端测试：传输层契约（test_dcd_transport）与各虚拟设备的 DCD 集成测试
# 分文件登记，每种设备一个测试可执行文件；公共桩与 Setup 辅助在头文件里。
add_test_file(test_dcd_transport)
target_link_libraries(test_dcd_transport PRIVATE usbipdcpp_dcd usbipdcpp_device)
target_include_directories(test_dcd_transport PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../device)

add_test_file(test_dcd_hid)
target_link_libraries(test_dcd_hid PRIVATE usbipdcpp_dcd usbipdcpp_device)
target_include_directories(test_dcd_hid PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../device)

add_test_file(test_dcd_uac)
target_link_libraries(test_dcd_uac PRIVATE usbipdcpp_dcd usbipdcpp_device)
target_include_directories(test_dcd_uac PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../device)

add_test_file(test_dcd_uvc)
target_link_libraries(test_dcd_uvc PRIVATE usbipdcpp_dcd usbipdcpp_device)
target_include_directories(test_dcd_uvc PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../device)

add_test_file(test_dcd_msc)
target_link_libraries(test_dcd_msc PRIVATE usbipdcpp_dcd usbipdcpp_device)
target_include_directories(test_dcd_msc PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../device)

add_test_file(test_dcd_direct_io)
target_link_libraries(test_dcd_direct_io PRIVATE usbipdcpp_dcd usbipdcpp_device)
target_include_directories(test_dcd_direct_io PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../device)
