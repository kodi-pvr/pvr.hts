# Host-only test tool for WHEPTransport (not part of the addon).
# cmake -S tools/whep-cli -B build && make -C ... -j8
cmake_minimum_required(VERSION 3.5...4.0)
project(whep-cli CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
set(DEPS "$ENV{HTS_DEPS_PREFIX}" CACHE PATH "prefix (include/, lib/) of the static libdatachannel and OpenSSL")
find_package(Threads REQUIRED)
set(WHEPLIB ${CMAKE_CURRENT_SOURCE_DIR}/../../lib/whep-client-src/lib/whep-client CACHE PATH "whep-client (inputstream.whep submodule)")
add_executable(whep-cli whep-cli.cpp ${WHEPLIB}/WHEPTransport.cpp)
target_include_directories(whep-cli PRIVATE ${DEPS}/include ${WHEPLIB})
target_compile_options(whep-cli PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(whep-cli PRIVATE
  ${DEPS}/lib/libdatachannel.a ${DEPS}/lib/libjuice.a ${DEPS}/lib/libsrtp2.a ${DEPS}/lib/libusrsctp.a
  ${DEPS}/lib/libssl.a ${DEPS}/lib/libcrypto.a Threads::Threads ${CMAKE_DL_LIBS})
