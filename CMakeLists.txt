cmake_minimum_required(VERSION 3.5...4.0)
project(pvr.hts)

find_package(Kodi REQUIRED)

set(CMAKE_CXX_STANDARD 17)

include_directories(${KODI_INCLUDE_DIR}/.. # Hack way with "/..", need bigger Kodi cmake rework to match right include ways
                    ${PROJECT_SOURCE_DIR}/lib)

# Sources and headers
set(HTS_SOURCES src/addon.h
                src/addon.cpp
                src/Tvheadend.cpp
                src/Tvheadend.h)

# Optional features, both need the static OpenSSL (and for WHEP libdatachannel) built from depends/common:
#  - ENABLE_TLS:  HTSP encryption (STARTTLS)
#  - ENABLE_WHEP: WHEP (WebRTC) transport for live TV and recordings, needs ENABLE_TLS
# Both can be switched off (-DENABLE_TLS=OFF -DENABLE_WHEP=OFF): the add-on then speaks plain HTSP only.
option(ENABLE_TLS "HTSP encryption (STARTTLS), needs OpenSSL" ON)
option(ENABLE_WHEP "WHEP (WebRTC) transport, needs libdatachannel and OpenSSL" ON)
if(ENABLE_WHEP AND NOT ENABLE_TLS)
  message(FATAL_ERROR "ENABLE_WHEP needs ENABLE_TLS")
endif()

# Static OpenSSL, libdatachannel with libjuice/libsrtp/usrsctp, include/ and lib/ below one prefix:
#  - Kodi's addon build system (cmake/addons) builds them from depends/common into ADDON_DEPENDS_PATH, which is part of
#    CMAKE_PREFIX_PATH (default)
#  - a prebuilt prefix can be given explicitly through WHEP_DEPS_PREFIX (cache or environment variable)
if(ENABLE_TLS)
  if(ENABLE_WHEP)
    set(_hts_marker_lib datachannel)
    set(_hts_libs datachannel juice srtp2 usrsctp ssl crypto)
  else()
    set(_hts_marker_lib ssl)
    set(_hts_libs ssl crypto)
  endif()
  if(DEFINED ENV{WHEP_DEPS_PREFIX})
    set(WHEP_DEPS_PREFIX "$ENV{WHEP_DEPS_PREFIX}")
  elseif(NOT WHEP_DEPS_PREFIX)
    set(CMAKE_FIND_LIBRARY_SUFFIXES .a .lib)
    find_library(WHEP_DATACHANNEL_LIB NAMES ${_hts_marker_lib} lib${_hts_marker_lib} PATH_SUFFIXES lib NO_CACHE)
    if(WHEP_DATACHANNEL_LIB)
      get_filename_component(_whep_libdir "${WHEP_DATACHANNEL_LIB}" DIRECTORY)
      get_filename_component(WHEP_DEPS_PREFIX "${_whep_libdir}/.." ABSOLUTE)
    else()
      set(WHEP_DEPS_PREFIX "${PROJECT_SOURCE_DIR}/../deps/android-armv7")
    endif()
  endif()
  # static libraries: lib<name>.a (GCC / Clang) or <name>.lib (MSVC, OpenSSL: libssl.lib / libcrypto.lib)
  set(CMAKE_FIND_LIBRARY_SUFFIXES .a .lib)
  set(HTS_DEPS_LIBS)
  foreach(_lib ${_hts_libs})
    find_library(HTS_LIB_${_lib} NAMES ${_lib} lib${_lib} PATHS "${WHEP_DEPS_PREFIX}/lib" NO_DEFAULT_PATH)
    if(NOT HTS_LIB_${_lib})
      message(FATAL_ERROR "dependency ${_lib} not found in ${WHEP_DEPS_PREFIX}/lib (depends/common via Kodi's addon build, or WHEP_DEPS_PREFIX)")
    endif()
    list(APPEND HTS_DEPS_LIBS "${HTS_LIB_${_lib}}")
  endforeach()
  if(WIN32)
    list(APPEND HTS_DEPS_LIBS ws2_32 iphlpapi bcrypt crypt32 user32 advapi32 gdi32)
  endif()
  include_directories(${WHEP_DEPS_PREFIX}/include)
  add_compile_definitions(HTS_ENABLE_TLS)
endif()
if(ENABLE_WHEP)
  add_compile_definitions(HTS_ENABLE_WHEP)
  # the shared WHEP client (RFC 9725 transport) of inputstream.whep: built by Kodi's addon build system from
  # depends/common/whep-client (static library + whep-clientConfig.cmake in the same prefix). For development it can
  # be used straight from a checkout: -DWHEP_CLIENT_SOURCE_DIR=<inputstream.whep>/lib/whep-client
  if(WHEP_CLIENT_SOURCE_DIR)
    add_subdirectory(${WHEP_CLIENT_SOURCE_DIR} whep-client)
  else()
    find_package(whep-client CONFIG REQUIRED)
  endif()
endif()
# keep every symbol of the static dependencies private to the addon (GCC / Clang only)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  add_compile_options(-fvisibility=hidden -fvisibility-inlines-hidden -ffunction-sections -fdata-sections)
endif()
if(WIN32)
  add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS RTC_STATIC)
endif()

set(HTS_SOURCES_AAC
                src/aac/BitStream.cpp
                src/aac/BitStream.h
                src/aac/Decoder.cpp
                src/aac/Decoder.h
                src/aac/Profile.h
                src/aac/SampleFrequency.h)

set(HTS_SOURCES_AAC_ELEMENTS
                src/aac/elements/CCE.cpp
                src/aac/elements/CCE.h
                src/aac/elements/CPE.cpp
                src/aac/elements/CPE.h
                src/aac/elements/DSE.cpp
                src/aac/elements/DSE.h
                src/aac/elements/FIL.cpp
                src/aac/elements/FIL.h
                src/aac/elements/ICS.cpp
                src/aac/elements/ICS.h
                src/aac/elements/ICSInfo.cpp
                src/aac/elements/ICSInfo.h
                src/aac/elements/LFE.cpp
                src/aac/elements/LFE.h
                src/aac/elements/PCE.cpp
                src/aac/elements/PCE.h
                src/aac/elements/SCE.cpp
                src/aac/elements/SCE.h)

set(HTS_SOURCES_AAC_HUFFMAN
                src/aac/huffman/Codebooks.h
                src/aac/huffman/Decoder.cpp
                src/aac/huffman/Decoder.h)

set(HTS_SOURCES_TVHEADEND
                src/tvheadend/AddonSettings.cpp 
                src/tvheadend/AddonSettings.h   
                src/tvheadend/AutoRecordings.cpp
                src/tvheadend/AutoRecordings.h
                src/tvheadend/ChannelTuningPredictor.h
                src/tvheadend/ChannelTuningPredictor.cpp
                src/tvheadend/CustomTimerProperties.h
                src/tvheadend/CustomTimerProperties.cpp
                src/tvheadend/HTSPConnection.h
                src/tvheadend/HTSPConnection.cpp
                src/tvheadend/HTSPDemuxer.h
                src/tvheadend/HTSPDemuxer.cpp
                src/tvheadend/HTSPMessage.h
                src/tvheadend/HTSPTypes.h
                src/tvheadend/HTSPVFS.h
                src/tvheadend/HTSPVFS.cpp
                src/tvheadend/InstanceSettings.h
                src/tvheadend/InstanceSettings.cpp
                src/tvheadend/IHTSPConnectionListener.h
                src/tvheadend/IHTSPDemuxPacketHandler.h
                src/tvheadend/Profile.h
                src/tvheadend/Subscription.cpp
                src/tvheadend/Subscription.h
                src/tvheadend/WHEPDemuxer.h
                src/tvheadend/KodiHttp.h
                src/tvheadend/TimeRecordings.cpp
                src/tvheadend/TimeRecordings.h)

set(HTS_SOURCES_TVHEADEND_ENTITY
                src/tvheadend/entity/AutoRecording.h
                src/tvheadend/entity/AutoRecording.cpp
                src/tvheadend/entity/Channel.h
                src/tvheadend/entity/Entity.h
                src/tvheadend/entity/Event.h
                src/tvheadend/entity/Event.cpp
                src/tvheadend/entity/Provider.h
                src/tvheadend/entity/Recording.h
                src/tvheadend/entity/RecordingBase.h
                src/tvheadend/entity/RecordingBase.cpp
                src/tvheadend/entity/SeriesRecordingBase.h
                src/tvheadend/entity/SeriesRecordingBase.cpp
                src/tvheadend/entity/Schedule.h
                src/tvheadend/entity/Schedule.cpp
                src/tvheadend/entity/Tag.h
                src/tvheadend/entity/Tag.cpp
                src/tvheadend/entity/TimeRecording.h
                src/tvheadend/entity/TimeRecording.cpp)

set(HTS_SOURCES_TVHEADEND_STATUS
                src/tvheadend/status/DescrambleInfo.h
                src/tvheadend/status/DescrambleInfo.cpp
                src/tvheadend/status/Quality.h
                src/tvheadend/status/QueueStatus.h
                src/tvheadend/status/SourceInfo.h
                src/tvheadend/status/TimeshiftStatus.h)

set(HTS_SOURCES_TVHEADEND_UTILITIES
                src/tvheadend/utilities/Utilities.h
                src/tvheadend/utilities/Logger.h
                src/tvheadend/utilities/Logger.cpp
                src/tvheadend/utilities/LifetimeMapper.h
                src/tvheadend/utilities/AsyncState.cpp
                src/tvheadend/utilities/AsyncState.h
                src/tvheadend/utilities/RDSExtractor.h
                src/tvheadend/utilities/RDSExtractor.cpp
                src/tvheadend/utilities/SyncedBuffer.h
                src/tvheadend/utilities/TCPSocket.h
                src/tvheadend/utilities/TCPSocket.cpp
                src/tvheadend/utilities/SettingsMigration.h
                src/tvheadend/utilities/SettingsMigration.cpp)

source_group("Source Files" FILES ${HTS_SOURCES})
source_group("Source Files\\aac" FILES ${HTS_SOURCES_AAC})
source_group("Source Files\\aac\\elements" FILES ${HTS_SOURCES_AAC_ELEMENTS})
source_group("Source Files\\aac\\huffman" FILES ${HTS_SOURCES_AAC_HUFFMAN})
source_group("Source Files\\tvheadend" FILES ${HTS_SOURCES_TVHEADEND})
source_group("Source Files\\tvheadend\\entity" FILES ${HTS_SOURCES_TVHEADEND_ENTITY})
source_group("Source Files\\tvheadend\\status" FILES ${HTS_SOURCES_TVHEADEND_STATUS})
source_group("Source Files\\tvheadend\\utilities" FILES ${HTS_SOURCES_TVHEADEND_UTILITIES})

# Resource files
set(HTS_RESOURCES
                README.md
                pvr.hts/addon.xml
                pvr.hts/changelog.txt
                pvr.hts/icon.png
                pvr.hts/resources/settings.xml
                pvr.hts/resources/language/resource.language.en_gb/strings.po)

source_group("Resource Files" FILES ${HTS_RESOURCES})

if(ENABLE_WHEP)
  list(APPEND HTS_SOURCES_TVHEADEND
              src/tvheadend/WHEPDemuxer.cpp
              src/tvheadend/KodiHttp.cpp)
endif()

# Combine the file lists
list(APPEND HTS_SOURCES
            ${HTS_SOURCES_AAC}
            ${HTS_SOURCES_AAC_ELEMENTS}
            ${HTS_SOURCES_AAC_HUFFMAN}
            ${HTS_SOURCES_TVHEADEND}
            ${HTS_SOURCES_TVHEADEND_ENTITY}
            ${HTS_SOURCES_TVHEADEND_STATUS}
            ${HTS_SOURCES_TVHEADEND_UTILITIES})

add_subdirectory(lib/libhts
                 lib/kissnet)

set(DEPLIBS hts)
if(ENABLE_WHEP)
  list(APPEND DEPLIBS whep-client)
endif()
if(ENABLE_TLS)
  list(APPEND DEPLIBS ${HTS_DEPS_LIBS})
endif()

build_addon(pvr.hts HTS DEPLIBS)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang" AND NOT APPLE)
  target_link_libraries(pvr.hts -Wl,--exclude-libs,ALL -Wl,--gc-sections)
endif()

include(CPack)
