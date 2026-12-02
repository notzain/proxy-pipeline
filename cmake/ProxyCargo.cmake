#[=======================================================================[.rst:
ProxyCargo
----------

CMake integration helper for Rust/Cargo crates in the Proxy workspace.
Compiles Rust handler binaries with Cargo and copies them directly into
${CMAKE_RUNTIME_OUTPUT_DIRECTORY} (the unified bin/ folder), automatically
registering them in PROXY_HANDLER_TARGETS for manifest.json and GitLab CI
child-pipeline.yml generation.
#]=======================================================================]

find_program(CARGO_EXECUTABLE cargo)
if(NOT CARGO_EXECUTABLE)
    message(STATUS "Cargo not found; Rust handlers will be skipped")
endif()

function(proxy_add_rust_handler handler_base_name)
    if(NOT CARGO_EXECUTABLE)
        return()
    endif()

    cmake_parse_arguments(ARG "" "ROLE;PROTOCOL;PACKAGE" "BACKENDS" ${ARGN})

    if(NOT ARG_PACKAGE)
        set(ARG_PACKAGE "${handler_base_name}")
    endif()
    if(NOT ARG_ROLE)
        set(ARG_ROLE "processor")
    endif()
    if(NOT ARG_PROTOCOL)
        set(ARG_PROTOCOL "none")
    endif()
    if(NOT ARG_BACKENDS)
        # Default discovered backends
        get_property(registered_backends GLOBAL PROPERTY PROXY_BACKEND_NAMES)
        set(ARG_BACKENDS ${registered_backends})
    endif()

    set(bin_dir "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}")
    if(NOT bin_dir)
        set(bin_dir "${CMAKE_BINARY_DIR}/bin")
    endif()
    file(MAKE_DIRECTORY "${bin_dir}")

    # Emit descriptor JSON
    set(descriptor_content "{\n  \"name\": \"${handler_base_name}\",\n  \"role\": \"${ARG_ROLE}\",\n  \"protocol\": \"${ARG_PROTOCOL}\"\n}\n")
    file(WRITE "${bin_dir}/${handler_base_name}.json" "${descriptor_content}")

    # Cargo build flag based on CMake build type
    set(cargo_profile_flag "")
    set(cargo_profile_dir "debug")
    if(CMAKE_BUILD_TYPE STREQUAL "Release" OR CMAKE_BUILD_TYPE STREQUAL "RelWithDebInfo")
        set(cargo_profile_flag "--release")
        set(cargo_profile_dir "release")
    endif()

    foreach(backend IN LISTS ARG_BACKENDS)
        set(target_exec "${handler_base_name}_${backend}")
        set(cargo_target_output "${CMAKE_SOURCE_DIR}/target/${cargo_profile_dir}/${target_exec}")
        set(final_dest "${bin_dir}/${target_exec}")

        add_custom_target("${target_exec}_cargo" ALL
            COMMAND ${CARGO_EXECUTABLE} build -p ${ARG_PACKAGE} --bin ${target_exec} ${cargo_profile_flag}
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "${cargo_target_output}" "${final_dest}"
            BYPRODUCTS "${final_dest}"
            WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
            COMMENT "Building Rust target ${target_exec} with Cargo and copying to bin/"
            VERBATIM
        )

        # Register generated handler target so proxy_export_targets_manifest captures it!
        set_property(GLOBAL APPEND PROPERTY PROXY_HANDLER_TARGETS "${target_exec}")
    endforeach()
endfunction()
