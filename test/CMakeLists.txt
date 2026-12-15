add_executable(test_endpoint test_endpoint.cpp)
target_link_libraries(test_endpoint PRIVATE knet)
target_compile_options(test_endpoint PRIVATE -UNDEBUG)
add_test(NAME test_endpoint COMMAND test_endpoint)

add_executable(test_resolver test_resolver.cpp)
target_link_libraries(test_resolver PRIVATE knet)
target_compile_options(test_resolver PRIVATE -UNDEBUG)
add_test(NAME test_resolver COMMAND test_resolver)
