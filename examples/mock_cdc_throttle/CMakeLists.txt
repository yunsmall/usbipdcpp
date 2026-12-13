file(GLOB_RECURSE src *.cpp *.c)
add_executable(mock_cdc_throttle ${src})
target_link_libraries(mock_cdc_throttle usbipdcpp usbipdcpp_device cxxopts::cxxopts)
target_include_directories(mock_cdc_throttle PRIVATE .)

if (TARGET usbipdcpp_raw_gadget)
    target_link_libraries(mock_cdc_throttle usbipdcpp_raw_gadget)
    target_compile_definitions(mock_cdc_throttle PRIVATE USBIPDCPP_EXAMPLE_HAVE_RAW_GADGET=1)
endif ()