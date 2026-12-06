file(GLOB_RECURSE src *.cpp *.c)
add_executable(raw_gadget_pipe ${src})
target_link_libraries(raw_gadget_pipe usbipdcpp_raw_gadget usbipdcpp_virtual_device cxxopts::cxxopts)
target_include_directories(raw_gadget_pipe PRIVATE .)
