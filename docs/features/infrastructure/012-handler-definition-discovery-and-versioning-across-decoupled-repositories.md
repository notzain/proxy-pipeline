# 012 - Handler Definition Discovery, Validation, and Versioning Across Decoupled Repositories

## Overview & Problem Statement

During validation of chain configuration files using `proxyctl validate`, an invalid handler configuration key (`dummy.delay_mss` instead of `dummy.delay_ms`) was passed in `chains/custom_chain.toml`. Initially, `proxyctl validate` reported the chain as valid because schema validation had not been enforcing unknown property rejection (`additionalProperties: false`) on handler options.

Investigating and resolving this issue triggered a cascade of architectural questions:
1. **Verification Requirements**: Strict configuration verification requires inspecting the handler's schema definition (`handler.schema.json` / `handler.json`) rather than just channel routing topology.
2. **Definition Discovery**: Where do handler definitions live? In-tree discovery scans `handler/*/handler.schema.json` or `build/<preset>/bin/*.schema.json`. However, `proxyctl validate` was explicitly designed to operate without requiring compiled binaries or a build preset.
3. **Decoupled Repositories**: If `proxyctl` is moved into its own independent repository, or if individual handlers are factored out into their own discrete repositories, local source directory traversal (`handler/*`) will no longer exist.
4. **Versioning Cascades**: If handlers evolve independently in separate repositories or Conan packages, chains must be able to pin or constrain specific handler versions (e.g. `version = "1.2.0"` or `version = "^1.0.0"`). A chain cannot reliably validate handler options or channel contracts without knowing which version of the handler definition to validate against.

```mermaid
flowchart TD
    Issue["Invalid handler config passed validation<br/>(`dummy.delay_mss`)"] --> NeedDef["Requires reading authoritative handler definition/schema"]
    NeedDef --> Discovery["How to discover handler definitions?"]
    Discovery --> Decoupled["What if proxyctl or handlers live in separate repos?"]
    Decoupled --> Versioning["Requires version tags in chain handlers & Conan package discovery"]
```

---

## Architectural Analysis & Design Decisions

### 1. Handler Definition Discovery Tiers

To support both monorepo development and completely decoupled repositories, handler definition discovery must follow a multi-tiered lookup hierarchy:

```mermaid
flowchart TD
    Req["Request schema for Handler `H` (version `V`)"] --> T1{"Tier 1: Explicit Path / Cache"}
    T1 -- Found --> Done["Load Schema"]
    T1 -- Not Found --> T2{"Tier 2: In-Tree Source or Binary Dir<br/>(if in monorepo)"}
    T2 -- Found --> Done
    T2 -- Not Found --> T3{"Tier 3: Conan 2 Package Cache<br/>`conan list` / `conan cache path`"}
    T3 -- Found --> Done
    T3 -- Not Found --> T4{"Tier 4: Remote Registry / Fallback"}
    T4 -- Found --> Done
    T4 -- Not Found --> Err["Fail Validation with Missing Handler / Version Error"]
```

1. **Tier 1 (Explicit & Local Cache)**: Look up in user-configured search paths or local schema cache (`~/.cache/proxyctl/schemas/` or `.proxy/schemas/`).
2. **Tier 2 (In-Tree Monorepo)**: If running inside the proxy repository, discover `handler/<type>/handler.schema.json` or `${CMAKE_BINARY_DIR}/bin/<type>.schema.json`.
3. **Tier 3 (Conan 2 Dependency Cache)**: When running decoupled or with external handlers:
   - Handler packages export their definition as a resource: `package_folder / "res" / "handler.schema.json"`.
   - Query Conan 2 local cache: `conan cache path <handler_name>/<version>`.
4. **Tier 4 (Conan Remote / OCI Artifacts)**: If not present locally in Conan cache, prompt or optionally fetch package metadata from the configured Conan remote.

### 2. Version Keys in Chain Configurations

To ensure deterministic validation and execution across distributed repositories, the chain specification (`chain.toml` / `chain.json`) must support an optional `version` field for each handler:

```toml
backend = "socket"

[config]
"channel.in.host" = "127.0.0.1"
"channel.in.port" = 9000

[[handlers]]
name = "ingress"
type = "dummy_receive"
version = "0.1.0"           # Exact or SemVer constraint
input_channel = "in"

[[handlers]]
name = "processor"
type = "split_handler"
version = "^1.0.0"          # Discovered via Conan or package registry
input_channel = "in"
output_channel = "out"
```

- **Omitted Version**: When `version` is omitted in a local monorepo environment, `proxyctl` defaults to the currently checked-out in-tree handler definition.
- **Explicit Version**: When `version` is specified, `proxyctl validate` strictly resolves the schema matching that version, rejecting unknown configuration properties or incompatible channel schemas.

### 3. Packaging Handler Definitions in Conan 2

Each handler recipe (`handler/<type>/conanfile.py` or standalone repository `conanfile.py`) must package its schema alongside its binary:

```python
from conan import ConanFile
from conan.tools.files import copy

class HandlerConan(ConanFile):
    name = "dummy_send"
    version = "0.1.0"
    exports_sources = "handler.schema.json", "CMakeLists.txt", "src/*", "include/*"

    def package(self):
        # Package binary targets
        # ...
        # Package definition schema sidecar
        copy(self, "handler.schema.json", 
             src=self.source_folder, 
             dst=os.path.join(self.package_folder, "res"))
```

### 4. Decoupled `proxyctl` Architecture

If `proxyctl` is extracted into its own repository (e.g. `github.com/org/proxyctl`):
- `proxyctl` depends solely on Python standard libraries and the Conan 2 CLI/API.
- `proxyctl validate <chain.toml>`:
  - Parses `chain.toml`.
  - For each handler: checks if a handler definition exists locally. If not, runs `conan cache path <type>/<version>` or inspects the dependency graph.
  - Loads `<type>.schema.json` from the package resource directory.
  - Validates handler parameters, rejecting unknown options (`additionalProperties: false`), invalid types, and broken channel connections.
  - Requires **zero compiler toolchain, zero CMake presets, and zero binary builds**.

---

## Concrete Action Items & Implementation Plan

- [ ] **Phase 1: Revert & Verify Working State**
  - [ ] Revert the intentional test typo in `chains/custom_chain.toml` (`dummy.delay_mss` -> `dummy.delay_ms`).
  - [ ] Verify test suite passes (`python3 -m unittest discover -s test -p "test_*.py"` and `tools/proxyctl/tests`).
  - [ ] Request approval and commit the staged `tools/` script consolidation and schema validation updates.

- [ ] **Phase 2: Chain Version Field Specification**
  - [ ] Add `version: Optional[str] = None` support to `HandlerSpec` in `tools/proxy_runner/config.py`.
  - [ ] Update `tools/proxy_runner/schema_validator.py` to parse and track handler versions during validation.
  - [ ] Add unit tests verifying chains with version specifications parse correctly.

- [ ] **Phase 3: Conan 2 Handler Definition Discovery**
  - [ ] Implement Conan 2 package cache resolver in `tools/proxy_runner/schema_validator.py` (`conan cache path <handler>/<version>`).
  - [ ] Update handler CMake / Conan export flows to ensure `handler.schema.json` is packaged under `res/`.
  - [ ] Support fallback from Conan cache -> in-tree source directory -> binary preset directory.

- [ ] **Phase 4: Decoupled Operation Verification**
  - [ ] Add test case validating a chain containing external/versioned handlers outside the local git repository.
  - [ ] Verify `proxyctl validate` produces clear, actionable diagnostic messages when a specified handler version is not installed in the Conan cache.
