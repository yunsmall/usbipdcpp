file(GLOB_RECURSE src *.cpp *.c)
add_executable(mock_ecm ${src})
target_link_libraries(mock_ecm usbipdcpp usbipdcpp_device usbipdcpp_device cxxopts::cxxopts)
target_include_directories(mock_ecm PRIVATE .)

if (TARGET usbipdcpp_raw_gadget)
    target_link_libraries(mock_ecm usbipdcpp_raw_gadget)
    target_compile_definitions(mock_ecm PRIVATE USBIPDCPP_EXAMPLE_HAVE_RAW_GADGET=1)
endif ()
