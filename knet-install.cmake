# target knet
install(
  TARGETS knet EXPORT knet-targets
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT rt
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT rt NAMELINK_COMPONENT dev
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT dev
  FILE_SET HEADERS DESTINATION ${CMAKE_INSTALL_INCLUDEDIR} COMPONENT dev
)

# lib/cmake/knet/knet-targets.cmake
install(
  EXPORT knet-targets FILE knet-targets.cmake NAMESPACE knet::
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/knet COMPONENT dev
)

# lib/cmake/knet/knet-config-version.cmake
write_basic_package_version_file(
  ${CMAKE_CURRENT_BINARY_DIR}/knet-config-version.cmake
  VERSION "${PROJECT_VERSION}" COMPATIBILITY SameMajorVersion
)
install(
  FILES ${CMAKE_CURRENT_BINARY_DIR}/knet-config-version.cmake
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/knet COMPONENT dev
)

# lib/cmake/knet/knet-config.cmake
configure_package_config_file(
  ${CMAKE_CURRENT_SOURCE_DIR}/cmake/knet-config.cmake.in
  ${CMAKE_CURRENT_BINARY_DIR}/knet-config.cmake
  INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/knet
)
install(
  FILES ${CMAKE_CURRENT_BINARY_DIR}/knet-config.cmake
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/knet COMPONENT dev
)
