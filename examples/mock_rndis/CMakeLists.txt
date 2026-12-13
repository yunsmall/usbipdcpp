file(GLOB_RECURSE src *.cpp *.c)
add_executable(mock_rndis ${src})
target_link_libraries(mock_rndis usbipdcpp usbipdcpp_device usbipdcpp_device cxxopts::cxxopts)
target_include_directories(mock_rndis PRIVATE .)

if (TARGET usbipdcpp_raw_gadget)
    target_link_libraries(mock_rndis usbipdcpp_raw_gadget)
    target_compile_definitions(mock_rndis PRIVATE USBIPDCPP_EXAMPLE_HAVE_RAW_GADGET=1)
endif ()
