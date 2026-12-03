cmake_minimum_required(VERSION 4.0)
project(ProxyTests LANGUAGES CXX)

find_package(Catch2 3 REQUIRED)

if(NOT TARGET proxylog::proxylog AND NOT TARGET proxylog)
  find_package(proxylog REQUIRED)
endif()

set(TEST_EXTRA_LIBS)

if(PROXY_ENABLE_LIBXML2)
    find_package(libxml2 REQUIRED)
    list(APPEND TEST_EXTRA_LIBS LibXml2::LibXml2)
endif()

if(PROXY_ENABLE_LUA)
    find_package(lua REQUIRED)
    find_package(sol2 REQUIRED)
    list(APPEND TEST_EXTRA_LIBS sol2::sol2 lua::lua)
endif()

file(GLOB_RECURSE TEST_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/*.hpp"
)

set(TEST_HANDLER_LIBS
    order_validation_handler_lib
    udp_ingress_handler_lib
    udp_egress_handler_lib
    tcp_ingress_handler_lib
    tcp_egress_handler_lib
    route_handler_lib
    scatter_handler_lib
    gather_handler_lib
    merge_handler_lib
    file_ingress_handler_lib
    file_egress_handler_lib
    perf_benchmark_handler_lib
)
if(TARGET xml_verification_handler_lib)
    list(APPEND TEST_HANDLER_LIBS xml_verification_handler_lib)
endif()

add_executable(proxy_tests ${TEST_SOURCES})

target_link_libraries(proxy_tests PRIVATE
    core
    core-simulation
    common
    backend-socket
    backend-uds
    backend-shm
    backend-file
    backend-inproc
    backend-vendor
    proxylog::proxylog
    Catch2::Catch2WithMain
    ${TEST_HANDLER_LIBS}
    ${TEST_EXTRA_LIBS}
)

target_compile_features(proxy_tests PRIVATE cxx_std_${CMAKE_CXX_STANDARD})
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    # GCC -O3 emits a false-positive -Wstringop-overflow when inlining std::atomic::load
    # from vendored moodycamel::ConcurrentQueue::ExplicitProducer::enqueue_bulk.
    set_source_files_properties(
        "${CMAKE_CURRENT_SOURCE_DIR}/TestConcurrentQueue.cpp"
        PROPERTIES COMPILE_OPTIONS "-Wno-stringop-overflow"
    )
endif()
target_precompile_headers(proxy_tests PRIVATE
    <catch2/catch_test_macros.hpp>
    <atomic>
    <chrono>
    <cstddef>
    <cstdint>
    <memory>
    <optional>
    <string>
    <string_view>
    <thread>
    <vector>
    <fmt/core.h>
)

include(CTest)
include(Catch)
catch_discover_tests(proxy_tests)

find_package(Python3 COMPONENTS Interpreter REQUIRED)
add_test(
    NAME simulation_trace_regression_test
    COMMAND ${Python3_EXECUTABLE} "${CMAKE_SOURCE_DIR}/proxyctl" run
        "${CMAKE_SOURCE_DIR}/chains/example_shm_full_proxy_chain.toml"
        --pcap "${CMAKE_SOURCE_DIR}/pcaps/sample_orders.pcap"
        --assert-trace "${CMAKE_SOURCE_DIR}/test/traces/example_shm_full_proxy_chain.trace.json"
        --bin-dir "$<TARGET_FILE_DIR:proxy_tests>"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
)
add_test(
    NAME live_telemetry_tests
    COMMAND ${Python3_EXECUTABLE} -m unittest discover
        -s "${CMAKE_SOURCE_DIR}/test"
        -p "test_live_telemetry.py"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
)
add_test(
    NAME frontend_runner_tests
    COMMAND ${Python3_EXECUTABLE} -m unittest discover
        -s "${CMAKE_SOURCE_DIR}/test"
        -p "test_frontend_runner.py"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
)
add_test(
    NAME handler_schemas_tests
    COMMAND ${Python3_EXECUTABLE} -m unittest discover
        -s "${CMAKE_SOURCE_DIR}/test"
        -p "test_handler_schemas.py"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
)
