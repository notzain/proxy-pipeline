---
name: proxy-packaging-and-backends
description: >-
  Use this skill when adding or modifying CMake subprojects, handlers, backends,
  Conan 2 recipes (conanfile.py), ProxyBackends.cmake targets, or OCI/Docker images.
---

# Proxy Packaging, CMake & Backends Workflow

## 1. CMake Source Globbing Rule
Always collect sources and headers using `file(GLOB_RECURSE ... CONFIGURE_DEPENDS ...)` rather than listing individual files manually:

```cmake
file(GLOB_RECURSE SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/include/*.hpp"
)
add_library(my_subproject ${SOURCES})
target_include_directories(my_subproject PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
```

## 2. Conan 2 + `cmake-conan` Dependency Management
- `cmake/conan_provider.cmake` acts as CMake's top-level dependency provider.
- Root manifest: `conanfile.py`.
- **CMakeLists.txt agnosticism**: Never add Conan-specific logic inside target `CMakeLists.txt`. Use standard `find_package(<pkg> REQUIRED)` and `target_link_libraries(<target> PRIVATE <pkg>::<pkg>)`.
- Subproject recipes (`common`, `log`, `backend/interface`, `backend/file`, `backend/socket`, `backend/inproc`, `backend/uds`, `backend/shm`, `backend/sim`, `backend/vendor`, `core`) can be exported to the local Conan 2 cache:

```bash
conan export common
conan export log
conan export backend/interface
conan export backend/file
conan export backend/socket
conan export backend/inproc
conan export backend/uds
conan export backend/shm
conan export backend/sim
conan export backend/vendor
conan export core
```

## 3. Multi-Backend Handler Generation (`cmake/ProxyBackends.cmake`)
- `proxy_discover_backends()` discovers backends via the Conan 2 dependency graph (`ConanBackends.cmake`).
- `proxy_add_handler_all_backends(<handler_base_name> SOURCES ... [INCLUDE_DIRS ...])` generates `<handler_base_name>_<backend_name>` executables in `bin/`.
- `proxy_export_targets_manifest(<output_file>)` generates `manifest.json` and `child-pipeline.yml` for GitLab CI matrix builds.

## 4. OCI Container Packaging
- Multi-stage `Dockerfile` packages stripped Linux binaries into `gcr.io/distroless/cc-debian12:nonroot`.
- Local build:
  ```bash
  ./scripts/build-oci.sh
  # or single target:
  ./scripts/build-oci.sh print_handler_socket
  ```
- CI/CD automation is driven by `.gitlab-ci.yml` + `manifest.json` + `child-pipeline.yml`.
