cmake_minimum_required(VERSION 4.0)

file(GLOB_RECURSE SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/include/*.hpp"
)

# Automatically create a target and binary for each discovered backend:
# - tcp_egress_handler_shm (linked with backend-shm)
# - tcp_egress_handler_uds (linked with backend-uds)
# - tcp_egress_handler_socket (linked with backend-socket)
# - tcp_egress_handler_file (linked with backend-file)
proxy_add_handler_all_backends(tcp_egress_handler
    ROLE external_egress
    PROTOCOL tcp
    SOURCES ${SOURCES}
    INCLUDE_DIRS
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
