file(GLOB_RECURSE src *.cpp *.c)
add_executable(mock_cdc_acm ${src})
target_link_libraries(mock_cdc_acm usbipdcpp usbipdcpp_device cxxopts::cxxopts)
target_include_directories(mock_cdc_acm PRIVATE .)

if (TARGET usbipdcpp_raw_gadget)
    target_link_libraries(mock_cdc_acm usbipdcpp_raw_gadget)
    target_compile_definitions(mock_cdc_acm PRIVATE USBIPDCPP_EXAMPLE_HAVE_RAW_GADGET=1)
endif ()
