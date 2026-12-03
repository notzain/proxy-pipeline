cmake_minimum_required(VERSION 4.0)
project(backend-uds LANGUAGES CXX)

if(NOT TARGET backend-interface::backend-interface)
  find_package(backend-interface REQUIRED)
endif()

if(NOT TARGET proxylog::proxylog AND NOT TARGET proxylog)
  find_package(proxylog REQUIRED)
endif()

file(GLOB_RECURSE SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/include/*.hpp"
)

add_library(backend-uds ${SOURCES})

set(PROXY_UDS_MODE "stream" CACHE STRING "UDS transport mode: 'stream' (SOCK_STREAM) or 'dgram' (SOCK_DGRAM)")
set_property(CACHE PROXY_UDS_MODE PROPERTY STRINGS "stream" "dgram")
string(TOLOWER "${PROXY_UDS_MODE}" _proxy_uds_mode_lower)
if(_proxy_uds_mode_lower STREQUAL "stream")
  target_compile_definitions(backend-uds PRIVATE PROXY_UDS_USE_STREAM=1)
elseif(_proxy_uds_mode_lower STREQUAL "dgram")
  target_compile_definitions(backend-uds PRIVATE PROXY_UDS_USE_STREAM=0)
else()
  message(FATAL_ERROR "Invalid PROXY_UDS_MODE='${PROXY_UDS_MODE}'. Expected 'stream' or 'dgram'.")
endif()

target_include_directories(backend-uds
    PUBLIC
        "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
        "$<INSTALL_INTERFACE:include>"
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

target_link_libraries(backend-uds
    PUBLIC
        backend-interface::backend-interface
        proxylog::proxylog
)

target_compile_features(backend-uds PUBLIC cxx_std_${CMAKE_CXX_STANDARD})

if(NOT TARGET backend-uds::backend-uds)
  add_library(backend-uds::backend-uds ALIAS backend-uds)
endif()
