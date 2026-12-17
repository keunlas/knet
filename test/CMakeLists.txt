find_package(Threads REQUIRED)

function(knet_add_test test_name)
  add_executable(${test_name} ${test_name}.cpp)
  target_link_libraries(${test_name} PRIVATE knet)
  target_compile_options(${test_name} PRIVATE -UNDEBUG)
  add_test(NAME ${test_name} COMMAND ${test_name})
endfunction()

knet_add_test(test_endpoint)
knet_add_test(test_gai_error)
knet_add_test(test_resolver)
knet_add_test(test_socket)
target_link_libraries(test_socket PRIVATE Threads::Threads)
