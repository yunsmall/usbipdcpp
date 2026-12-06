file(GLOB_RECURSE src *.cpp *.c)
add_executable(usbredir_pipe ${src})
target_link_libraries(usbredir_pipe usbipdcpp_usbredir usbipdcpp_virtual_device cxxopts::cxxopts)
target_include_directories(usbredir_pipe PRIVATE .)
