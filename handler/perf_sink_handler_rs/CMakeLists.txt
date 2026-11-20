cmake_minimum_required(VERSION 4.0)

# Build Rust perf_sink_handler binaries via Cargo and copy to unified bin/ folder
proxy_add_rust_handler(perf_sink_handler
    PACKAGE perf-sink-handler
    ROLE sink
    PROTOCOL none
    BACKENDS uds shm
)
