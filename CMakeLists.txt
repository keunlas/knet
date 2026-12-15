cmake_minimum_required(VERSION 3.16)

project(knet)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(knet_interface INTERFACE)
target_include_directories(knet_interface INTERFACE ${PROJECT_SOURCE_DIR}/include)
add_library(knet::knet ALIAS knet_interface)




