file(GLOB_RECURSE src *.cpp *.c)
add_executable(raw_gadget_keyboard ${src})
target_link_libraries(raw_gadget_keyboard usbipdcpp_raw_gadget usbipdcpp_virtual_device cxxopts::cxxopts)
target_include_directories(raw_gadget_keyboard PRIVATE .)
