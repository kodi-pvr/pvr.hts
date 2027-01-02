# Builds and installs the shared WHEP (RFC 9725) client of inputstream.whep (subdirectory lib/whep-client of the
# source tarball) as a static library with a CMake package config (find_package(whep-client CONFIG)).
cmake_minimum_required(VERSION 3.10)
project(whep-client CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# the static libdatachannel/OpenSSL prefix: Kodi's depends build installs them to CMAKE_INSTALL_PREFIX
if(NOT WHEP_DEPS_PREFIX)
  set(WHEP_DEPS_PREFIX "${CMAKE_INSTALL_PREFIX}")
endif()

set(WHEP_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/lib/whep-client")
add_library(whep-client STATIC ${WHEP_SRC_DIR}/WHEPTransport.cpp)
set_target_properties(whep-client PROPERTIES POSITION_INDEPENDENT_CODE ON)
if(WIN32)
  target_compile_definitions(whep-client PRIVATE RTC_STATIC NOMINMAX WIN32_LEAN_AND_MEAN)
endif()
target_include_directories(whep-client PRIVATE ${WHEP_SRC_DIR} ${WHEP_DEPS_PREFIX}/include)

include(GNUInstallDirs)
install(TARGETS whep-client ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(FILES ${WHEP_SRC_DIR}/WHEPTransport.h ${WHEP_SRC_DIR}/whep_bwe.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/whep-client)

file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/whep-clientConfig.cmake [=[
get_filename_component(_whep_prefix "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
if(NOT TARGET whep-client)
  add_library(whep-client STATIC IMPORTED)
  set_target_properties(whep-client PROPERTIES
    IMPORTED_LOCATION "${_whep_prefix}/@CMAKE_INSTALL_LIBDIR@/@CMAKE_STATIC_LIBRARY_PREFIX@whep-client@CMAKE_STATIC_LIBRARY_SUFFIX@"
    INTERFACE_INCLUDE_DIRECTORIES "${_whep_prefix}/@CMAKE_INSTALL_INCLUDEDIR@/whep-client")
endif()
unset(_whep_prefix)
]=])
configure_file(${CMAKE_CURRENT_BINARY_DIR}/whep-clientConfig.cmake ${CMAKE_CURRENT_BINARY_DIR}/whep-clientConfig.cmake.in @ONLY)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/whep-clientConfig.cmake.in
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/whep-client RENAME whep-clientConfig.cmake)
