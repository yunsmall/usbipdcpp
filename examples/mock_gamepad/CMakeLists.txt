file(GLOB_RECURSE src *.cpp *.c)
add_executable(mock_gamepad ${src})
target_link_libraries(mock_gamepad usbipdcpp usbipdcpp_device cxxopts::cxxopts)
target_include_directories(mock_gamepad PRIVATE .)

if (TARGET usbipdcpp_raw_gadget)
    target_link_libraries(mock_gamepad usbipdcpp_raw_gadget)
    target_compile_definitions(mock_gamepad PRIVATE USBIPDCPP_EXAMPLE_HAVE_RAW_GADGET=1)
endif ()
