file(GLOB_RECURSE src *.cpp *.c)
add_executable(multi_interface_hid ${src})
target_link_libraries(multi_interface_hid usbipdcpp usbipdcpp_device cxxopts::cxxopts)
target_include_directories(multi_interface_hid PRIVATE .)

if (TARGET usbipdcpp_raw_gadget)
    target_link_libraries(multi_interface_hid usbipdcpp_raw_gadget)
    target_compile_definitions(multi_interface_hid PRIVATE USBIPDCPP_EXAMPLE_HAVE_RAW_GADGET=1)
endif ()
