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

if(PROXY_ENABLE_XERCES)
    find_package(XercesC REQUIRED)
    list(APPEND TEST_EXTRA_LIBS XercesC::XercesC)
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

add_executable(proxy_tests
    ${TEST_SOURCES}
    "${CMAKE_SOURCE_DIR}/handler/xml_verification_handler/src/XmlVerificationHandler.cpp"
    "${CMAKE_SOURCE_DIR}/handler/xml_verification_handler/src/XmlSchemaValidator.cpp"
    "${CMAKE_SOURCE_DIR}/handler/order_validation_handler/src/OrderValidationHandler.cpp"
    "${CMAKE_SOURCE_DIR}/handler/order_validation_handler/src/parsers/LibXml2OrderParser.cpp"
    "${CMAKE_SOURCE_DIR}/handler/order_validation_handler/src/parsers/PugiOrderParser.cpp"
    "${CMAKE_SOURCE_DIR}/handler/order_validation_handler/src/parsers/XercesOrderParser.cpp"
    "${CMAKE_SOURCE_DIR}/handler/order_validation_handler/src/validation/OrderValidator.cpp"
    "${CMAKE_SOURCE_DIR}/handler/udp_ingress_handler/src/UdpIngressHandler.cpp"
    "${CMAKE_SOURCE_DIR}/handler/udp_egress_handler/src/UdpEgressHandler.cpp"
    "${CMAKE_SOURCE_DIR}/handler/tcp_ingress_handler/src/TcpIngressHandler.cpp"
    "${CMAKE_SOURCE_DIR}/handler/tcp_egress_handler/src/TcpEgressHandler.cpp"
    "${CMAKE_SOURCE_DIR}/handler/route_handler/src/RouteHandler.cpp"
    "${CMAKE_SOURCE_DIR}/handler/route_handler/src/RouteRule.cpp"
    "${CMAKE_SOURCE_DIR}/handler/route_handler/src/TextCondition.cpp"
    "${CMAKE_SOURCE_DIR}/handler/route_handler/src/PortCondition.cpp"
    "${CMAKE_SOURCE_DIR}/handler/route_handler/src/ProtocolCondition.cpp"
    "${CMAKE_SOURCE_DIR}/handler/route_handler/src/MetadataFieldCondition.cpp"
    "${CMAKE_SOURCE_DIR}/handler/route_handler/src/CompositeConditions.cpp"
    "${CMAKE_SOURCE_DIR}/handler/route_handler/src/ConditionExpressionLexer.cpp"
    "${CMAKE_SOURCE_DIR}/handler/route_handler/src/ConditionExpressionParser.cpp"
    "${CMAKE_SOURCE_DIR}/handler/route_handler/src/LuaCondition.cpp"
    "${CMAKE_SOURCE_DIR}/handler/scatter_handler/src/ScatterHandler.cpp"
    "${CMAKE_SOURCE_DIR}/handler/gather_handler/src/GatherHandler.cpp"
    "${CMAKE_SOURCE_DIR}/handler/merge_handler/src/MergeHandler.cpp"
    "${CMAKE_SOURCE_DIR}/handler/file_ingress_handler/src/FileIngressHandler.cpp"
    "${CMAKE_SOURCE_DIR}/handler/file_egress_handler/src/FileEgressHandler.cpp"
)

target_include_directories(proxy_tests PRIVATE
    "${CMAKE_SOURCE_DIR}/handler/xml_verification_handler/include"
    "${CMAKE_SOURCE_DIR}/handler/order_validation_handler/include"
    "${CMAKE_SOURCE_DIR}/handler/udp_ingress_handler/include"
    "${CMAKE_SOURCE_DIR}/handler/udp_egress_handler/include"
    "${CMAKE_SOURCE_DIR}/handler/tcp_ingress_handler/include"
    "${CMAKE_SOURCE_DIR}/handler/tcp_egress_handler/include"
    "${CMAKE_SOURCE_DIR}/handler/route_handler/include"
    "${CMAKE_SOURCE_DIR}/handler/scatter_handler/include"
    "${CMAKE_SOURCE_DIR}/handler/gather_handler/include"
    "${CMAKE_SOURCE_DIR}/handler/merge_handler/include"
    "${CMAKE_SOURCE_DIR}/handler/file_ingress_handler/include"
    "${CMAKE_SOURCE_DIR}/handler/file_egress_handler/include"
)

target_link_libraries(proxy_tests PRIVATE
    core
    common
    backend-socket
    backend-uds
    backend-shm
    backend-file
    backend-inproc
    backend-vendor
    proxylog::proxylog
    Catch2::Catch2WithMain
    ${TEST_EXTRA_LIBS}
)

target_compile_features(proxy_tests PRIVATE cxx_std_${CMAKE_CXX_STANDARD})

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
