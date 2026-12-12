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

# WHEP (WebRTC) transport: static libdatachannel + OpenSSL (see build-deps.sh)
if(DEFINED ENV{WHEP_DEPS_PREFIX})
  set(WHEP_DEPS_PREFIX "$ENV{WHEP_DEPS_PREFIX}")
elseif(NOT WHEP_DEPS_PREFIX)
  set(WHEP_DEPS_PREFIX "${PROJECT_SOURCE_DIR}/../deps/android-armv7")
endif()
foreach(_lib datachannel juice srtp2 usrsctp ssl crypto)
  if(NOT EXISTS "${WHEP_DEPS_PREFIX}/lib/lib${_lib}.a")
    message(FATAL_ERROR "WHEP dependency lib${_lib}.a not found in ${WHEP_DEPS_PREFIX}/lib (run build-deps.sh)")
  endif()
endforeach()
include_directories(${WHEP_DEPS_PREFIX}/include)
# the shared WHEP client (RFC 9725 transport) is the library of the inputstream.whep git submodule
if(NOT WHEP_COMMON_DIR)
  set(WHEP_COMMON_DIR "${PROJECT_SOURCE_DIR}/lib/whep-client-src/lib/whep-client")
endif()
if(NOT EXISTS "${WHEP_COMMON_DIR}/CMakeLists.txt")
  message(FATAL_ERROR "whep-client not found in ${WHEP_COMMON_DIR} (git submodule update --init --recursive)")
endif()
add_subdirectory(${WHEP_COMMON_DIR} whep-client)
# keep every symbol of the static dependencies private to the addon
add_compile_options(-fvisibility=hidden -fvisibility-inlines-hidden -ffunction-sections -fdata-sections)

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
                src/tvheadend/WHEPDemuxer.cpp
                src/tvheadend/KodiHttp.cpp
                src/tvheadend/KodiHttp.h
                src/tvheadend/WHEPDemuxer.h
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

set(DEPLIBS hts
            whep-client
            ${WHEP_DEPS_PREFIX}/lib/libdatachannel.a
            ${WHEP_DEPS_PREFIX}/lib/libjuice.a
            ${WHEP_DEPS_PREFIX}/lib/libsrtp2.a
            ${WHEP_DEPS_PREFIX}/lib/libusrsctp.a
            ${WHEP_DEPS_PREFIX}/lib/libssl.a
            ${WHEP_DEPS_PREFIX}/lib/libcrypto.a)

build_addon(pvr.hts HTS DEPLIBS)

target_link_libraries(pvr.hts -Wl,--exclude-libs,ALL -Wl,--gc-sections)

include(CPack)
