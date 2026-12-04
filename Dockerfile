# syntax=docker/dockerfile:1
# -----------------------------------------------------------------------------
# Base Builder Stage: Compiles Linux binaries using Conan and CMake
# -----------------------------------------------------------------------------
FROM gcc:14-bookworm AS builder

RUN apt-get update && apt-get install -y --no-install-recommends \
    ninja-build \
    python3 \
    python3-pip \
    python3-venv \
    && rm -rf /var/lib/apt/lists/*

# Install Conan 2 and CMake >= 4.0 into virtualenv
RUN python3 -m venv /opt/venv && \
    /opt/venv/bin/pip install --no-cache-dir --upgrade conan "cmake>=4.0"
ENV PATH="/opt/venv/bin:$PATH"

WORKDIR /workspace

# Copy dependency manifests first for maximum Docker layer caching
COPY conanfile.py .
COPY common/conanfile.py common/
COPY log/conanfile.py log/
COPY core/conanfile.py core/
COPY backend/interface/conanfile.py backend/interface/
COPY backend/socket/conanfile.py backend/socket/
COPY backend/file/conanfile.py backend/file/
COPY backend/shm/conanfile.py backend/shm/
COPY backend/uds/conanfile.py backend/uds/
COPY backend/sim/conanfile.py backend/sim/

# Pre-generate Conan default profile
RUN conan profile detect --force

# Copy complete source code
COPY . .

# Export subproject recipes to local Conan cache for dependency resolution
RUN conan export common && \
    conan export log && \
    conan export backend/interface && \
    conan export backend/file && \
    conan export backend/socket && \
    conan export backend/shm && \
    conan export backend/uds && \
    conan export backend/sim && \
    conan export core

# Build all C++ targets in Release mode
RUN cmake -B build -S . -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DPROXY_ENABLE_RUST=OFF \
    -DCMAKE_PROJECT_TOP_LEVEL_INCLUDES=cmake/conan_provider.cmake && \
    cmake --build build

# Strip all generated handler binaries to minimize OCI image size
RUN find build/bin -type f -exec strip -s {} + 2>/dev/null || true

# -----------------------------------------------------------------------------
# Runtime OCI Stage: Packaging a single handler target into a minimal image
# -----------------------------------------------------------------------------
FROM gcr.io/distroless/cc-debian12:nonroot AS runtime

# The target binary name (e.g. print_handler_file, print_handler_socket)
ARG TARGET

WORKDIR /app

# Copy the specific stripped binary selected by TARGET
COPY --from=builder /workspace/build/bin/${TARGET} /app/handler
COPY --from=builder /workspace/proxy.conf /app/proxy.conf

USER nonroot:nonroot

ENTRYPOINT ["/app/handler"]
CMD ["/app/proxy.conf"]
