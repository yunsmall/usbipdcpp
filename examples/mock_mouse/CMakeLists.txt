file(GLOB_RECURSE src *.cpp *.c)
add_executable(mock_mouse ${src})
target_link_libraries(mock_mouse usbipdcpp usbipdcpp_device cxxopts::cxxopts)
target_include_directories(mock_mouse PRIVATE .)

if (TARGET usbipdcpp_raw_gadget)
    target_link_libraries(mock_mouse usbipdcpp_raw_gadget)
    target_compile_definitions(mock_mouse PRIVATE USBIPDCPP_EXAMPLE_HAVE_RAW_GADGET=1)
endif ()
