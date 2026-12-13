file(GLOB_RECURSE src *.cpp *.c)
add_executable(mock_msc ${src})
target_link_libraries(mock_msc usbipdcpp usbipdcpp_device usbipdcpp_device cxxopts::cxxopts)
target_include_directories(mock_msc PRIVATE .)

# raw-gadget 只在 Linux 上可用；编译进去后 mock_msc 支持
# --transport raw-gadget，e2e 不再需要单独的 raw_gadget_msc 二进制
if (TARGET usbipdcpp_raw_gadget)
    target_link_libraries(mock_msc usbipdcpp_raw_gadget)
    target_compile_definitions(mock_msc PRIVATE USBIPDCPP_EXAMPLE_HAVE_RAW_GADGET=1)
endif ()
