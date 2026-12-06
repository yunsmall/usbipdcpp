file(GLOB_RECURSE src *.cpp)
add_executable(termux_usbredir ${src})
target_link_libraries(termux_usbredir usbipdcpp_usbredir usbipdcpp_libusb)
