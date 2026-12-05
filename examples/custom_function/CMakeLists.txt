file(GLOB_RECURSE src *.cpp *.c)
add_executable(mock_custom_function ${src})
target_link_libraries(mock_custom_function usbipdcpp usbipdcpp_virtual_device cxxopts::cxxopts)
target_include_directories(mock_custom_function PRIVATE .)
