cmake_minimum_required(VERSION 3.21)

project(knet VERSION 0.1.0 LANGUAGES C CXX)

include(GNUInstallDirs) # for install
include(CMakePackageConfigHelpers) # for install

# Build Options
option(BUILD_TESTING "Build tests" OFF)
option(BUILD_EXAMPLES "Build examples" OFF)
option(BUILD_SHARED_LIBS "Build shared libraries" ON)

# Dependencies
find_library(LIBURING NAMES uring REQUIRED NO_CACHE DOC "path to liburing")

# Project Target
add_library(knet
  src/knet/endpoint.cpp
  src/knet/resolver.cpp
  src/knet/socket.cpp
)
target_compile_features(knet PUBLIC cxx_std_23)
target_link_libraries(knet PUBLIC
  $<BUILD_INTERFACE:${LIBURING}>
  $<INSTALL_INTERFACE:uring>
)
target_include_directories(knet PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)

# Build tests
if(BUILD_TESTING)
  enable_testing()
  add_subdirectory(test)
endif()

# Build examples
if(BUILD_EXAMPLES)
  add_subdirectory(example)
endif()

# Install Config
include(knet-install.cmake)
