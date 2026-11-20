cmake_minimum_required(VERSION 4.0)

# Build Rust print_handler binaries via Cargo and copy to unified bin/ folder
proxy_add_rust_handler(print_handler_rs
    PACKAGE print-handler
    ROLE processor
    PROTOCOL none
    BACKENDS uds shm
)
