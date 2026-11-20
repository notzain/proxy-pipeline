cmake_minimum_required(VERSION 4.0)

# Build Rust xml_verification_handler binaries via Cargo and copy to unified bin/ folder
proxy_add_rust_handler(xml_verification_handler_rs
    PACKAGE xml-verification-handler
    ROLE processor
    PROTOCOL none
    BACKENDS uds shm
)
