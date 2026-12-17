# Host harness for WHEPDemuxer without Kodi: Kodi's demux thread is simulated, the reconnect logic runs for real.
# cmake -S tools/whep-demux-test -B build && make -C ... -j6
cmake_minimum_required(VERSION 3.5...4.0)
project(whep-demux-test CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
set(DEPS "$ENV{HTS_DEPS_PREFIX}" CACHE PATH "prefix (include/, lib/) of the static libdatachannel and OpenSSL")
set(KODI "$ENV{KODI_DEVKIT_INCLUDE}" CACHE PATH "Kodi addon dev kit headers")
find_package(Threads REQUIRED)
set(SRC ${CMAKE_CURRENT_SOURCE_DIR}/../../src/tvheadend)
set(WHEPLIB ${CMAKE_CURRENT_SOURCE_DIR}/../../lib/whep-client-src/lib/whep-client CACHE PATH "whep-client (inputstream.whep submodule)")
# the demuxer is compiled from copies: its quoted #include "InstanceSettings.h" must find the stub, not the addon's
set(GEN ${CMAKE_CURRENT_BINARY_DIR}/gen)
foreach(f WHEPDemuxer.cpp WHEPDemuxer.h IHTSPDemuxPacketHandler.h)
  add_custom_command(OUTPUT ${GEN}/${f} COMMAND ${CMAKE_COMMAND} -E copy ${SRC}/${f} ${GEN}/${f} DEPENDS ${SRC}/${f})
endforeach()
add_executable(whep-demux-test main.cpp ${GEN}/WHEPDemuxer.cpp ${WHEPLIB}/WHEPTransport.cpp ${SRC}/utilities/Logger.cpp)
target_include_directories(whep-demux-test PRIVATE ${GEN} ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${DEPS}/include ${KODI} ${SRC} ${WHEPLIB})
target_compile_options(whep-demux-test PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(whep-demux-test PRIVATE
  ${DEPS}/lib/libdatachannel.a ${DEPS}/lib/libjuice.a ${DEPS}/lib/libsrtp2.a ${DEPS}/lib/libusrsctp.a
  ${DEPS}/lib/libssl.a ${DEPS}/lib/libcrypto.a Threads::Threads ${CMAKE_DL_LIBS})
