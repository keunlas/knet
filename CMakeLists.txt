cmake_minimum_required(VERSION 3.23)

project(knet VERSION 0.1.0 LANGUAGES CXX)

# Build Options
option(BUILD_TESTING "Build tests" OFF)
option(BUILD_KNET_EXAMPLES "Build examples" OFF)
option(BUILD_SHARED_LIBS "Build shared libraries" ON)

# CMake Tools
include(CTest) # for ctest
include(GNUInstallDirs) # for install
include(CMakePackageConfigHelpers) # for install

# Dependencies
find_package(PkgConfig REQUIRED)
pkg_check_modules(liburing REQUIRED IMPORTED_TARGET liburing)

# Project Target
add_library(knet
  src/knet/endpoint.cpp
  src/knet/eventloop.cpp
  src/knet/resolver.cpp
  src/knet/socket.cpp
  src/knet/tcp/acceptor.cpp
)

# Project Target Settings
add_library(knet::knet ALIAS knet)
set_target_properties(knet PROPERTIES
  VERSION ${PROJECT_VERSION}
  SOVERSION ${PROJECT_VERSION_MAJOR}
)
target_compile_features(knet PUBLIC cxx_std_23)
target_compile_options(knet PRIVATE
  $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic>
)
target_link_libraries(knet PUBLIC PkgConfig::liburing)
target_sources(knet PUBLIC
  FILE_SET HEADERS BASE_DIRS include FILES
  include/knet/details/gai_error.h
  include/knet/endpoint.h
  include/knet/eventloop.h
  include/knet/resolver.h
  include/knet/socket.h
  include/knet/socket_message.h
  include/knet/tcp/acceptor.h
)

# Build tests
if(BUILD_TESTING)
  add_subdirectory(test)
endif()

# Build examples
if(BUILD_KNET_EXAMPLES)
  add_subdirectory(example)
endif()

# Install Config
include(knet-install.cmake)
