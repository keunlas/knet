cmake_minimum_required(VERSION 3.21)

project(knet VERSION 0.1.0 LANGUAGES C CXX)

include(GNUInstallDirs) # for install
include(CMakePackageConfigHelpers) # for install

# Dependencies
find_library(LIBURING NAMES uring REQUIRED NO_CACHE DOC "path to liburing")

# Project Target
add_library(knet INTERFACE)
target_compile_features(knet INTERFACE cxx_std_23)
target_link_libraries(knet INTERFACE ${LIBURING})
target_include_directories(knet INTERFACE
  "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
  "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>"
)

# Build tests
option(${PROJECT_NAME}_BUILD_TESTING "Build tests" OFF)
if(${PROJECT_NAME}_BUILD_TESTING)
  enable_testing()
  add_subdirectory(test)
endif()

# Build examples
option(${PROJECT_NAME}_BUILD_EXAMPLES "Build examples" OFF)
if(${PROJECT_NAME}_BUILD_EXAMPLES)
  add_subdirectory(example)
endif()

# Install Config
include(knet-install.cmake)
