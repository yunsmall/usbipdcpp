file(GLOB_RECURSE src *.cpp *.c)
add_executable(loopback_keyboard ${src})
target_link_libraries(loopback_keyboard usbipdcpp_loopback usbipdcpp_virtual_device)
target_include_directories(loopback_keyboard PRIVATE .)
