# lib/cmake/knet
set(KNET_INSTALL_CMAKEDIR "${CMAKE_INSTALL_LIBDIR}/cmake/knet"
  CACHE STRING "Install directory for knet CMake package files"
)

# install headers
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/include/knet"
  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
  FILES_MATCHING
    PATTERN "*.h"
    PATTERN "*.hpp"
)

# install targets
install(TARGETS knet 
  EXPORT knetTargets
  ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
  LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
  RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
  BUNDLE  DESTINATION .
  INCLUDES DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
)

# install lib/cmake/knet/knet-targets.cmake
install(EXPORT knetTargets
  FILE knet-targets.cmake
  NAMESPACE knet::
  DESTINATION "${KNET_INSTALL_CMAKEDIR}"
)

# configure knet-config-version.cmake
write_basic_package_version_file(
  "${CMAKE_CURRENT_BINARY_DIR}/knet-config-version.cmake"
  VERSION "${PROJECT_VERSION}"
  COMPATIBILITY SameMajorVersion
  ARCH_INDEPENDENT
)

# configure knet-config.cmake
configure_package_config_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/cmake/knet-config.cmake.in"
  "${CMAKE_CURRENT_BINARY_DIR}/knet-config.cmake"
  INSTALL_DESTINATION "${KNET_INSTALL_CMAKEDIR}"
)

# install lib/cmake/knet/knet-config.cmake
# install lib/cmake/knet/knet-config-version.cmake
install(FILES
  "${CMAKE_CURRENT_BINARY_DIR}/knet-config.cmake"
  "${CMAKE_CURRENT_BINARY_DIR}/knet-config-version.cmake"
  DESTINATION "${KNET_INSTALL_CMAKEDIR}"
)
