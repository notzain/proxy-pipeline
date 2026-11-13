# Feature: Configuration Simplification & Cache Elimination

## Overview & Problem Statement
The configuration subsystem previously inherited `Configuration` directly from `ConfigNodeView` and relied on free-function readers (`ConfigReader`). This introduced unnecessary complexity and subtle maintenance pitfalls:
1. **Self-Referential Lifetime Pitfall (`bindNode`)**: Because `Configuration` owned `Ir::Value m_root` while `ConfigNodeView` stored a non-owning observer pointer `ObserverPtr<const Ir::Value>`, moves and reassignments required manual `bindNode()` calls on every move constructor, assignment, and mutating method (`set()`) to avoid dangling pointer bugs.
2. **Mutable Caching & Thread-Safety Hazards**: `ConfigNodeView` cached string representations of non-string scalars in `mutable std::string m_cachedScalarString` to satisfy `getString() const -> optional<string_view>`, and allocated sub-node views into `mutable std::vector<unique_ptr<ConfigNodeView>> m_cachedChildren` to satisfy `getNode()` and `getChildren()`. This caused data race risks during concurrent reads and necessitated frequent `clearCachedViews()` invalidations.
3. **Complex Hierarchy & Redundant Abstractions**: Having `Configuration`, `ConfigNodeView`, and a separate `ConfigReader` created overlapping paths to extract configuration data.

Since configuration is loaded during startup and initialization (not in the high-frequency packet processing path), simplicity, safety, and straightforward value semantics are prioritized over zero-allocation views.

---

## Architecture & How It Works

```mermaid
flowchart TD
    JSON[JSON Config String / File] -->|fromJson / fromJsonFile| Factory[Factory Methods]
    Factory -->|returns std::optional| Configuration[Core::Config::Configuration]
    
    Configuration -->|Implements| IConfig[Backend::IConfig]
    Configuration -->|Internal ref-counted root| RootVal[std::shared_ptr Ir::Value]
    Configuration -->|Points to current node| CurrentNode[const Ir::Value*]
    
    Configuration -->|get / children| SubConfig[Core::Config::Configuration Sub-Nodes]
    Configuration -->|as / asOr / get / getOr| TypedData[Direct Structs, Primitives & Vectors]
    IConfig -->|Adapters for 3rd-party vendor SDKs| VendorAdapter[Vendor Configuration Adapters]
```

### Key Design Decisions
1. **Value-Based Sub-Node Navigation**:
   - `get(std::string_view path) const -> std::optional<Configuration>`
   - `children(std::string_view path = "") const -> std::vector<Configuration>`
   - Both sub-node queries return `Configuration` instances by value sharing ownership of the root `m_root` via `std::shared_ptr<const Core::Serialization::Ir::Value>`.
   - Completely eliminated `ConfigNodeView`, `bindNode()`, and `mutable std::vector<std::unique_ptr<ConfigNodeView>> m_children`.
2. **Simplified `IConfig` Return Value**:
   - `IConfig::getString(std::string_view key) const` returns `std::optional<std::string>` by value.
   - Eliminates `mutable std::string m_cachedScalarString` and lifetime-extension hacks for numeric and boolean string conversions.
3. **Decoupled Reflection & Conversion**:
   - `as<T>()` and `get<T>(path)` directly invoke `Core::Serialization::Ir::fromIntermediate<T>(*m_node)`.
   - Any reflected struct registered with `TypeTraits<T>` works automatically out of the box with zero runtime overhead or separate reader classes (such as `ConfigReader.hpp`, which has been completely removed).
4. **Guaranteed Valid State & Explicit Ingestion**:
   - Default constructor creates a valid empty configuration object.
   - Constructors hiding `Ir::Value` or `shared_ptr` from public API.
   - Ingestion methods return `std::optional<Configuration>`:
     - `Configuration::fromJson(std::string_view jsonStr)`
     - `Configuration::fromJsonFile(const std::filesystem::path& path)`
5. **Vendor Adaptability**:
   - `Backend::IConfig` is preserved as a lean abstract base class (`getString` and `has`), enabling vendor backends and third-party SDKs to adapt their configuration cleanly without coupling to `Core::Serialization::Ir`.

---

## Tasks / Checklist

- [x] Analyze `Configuration`, `ConfigNodeView`, and `bindNode` usage across the codebase.
- [x] Refactor `Configuration` to a value-based store sharing `Ir::Value` root.
- [x] Delete `ConfigNodeView.hpp`, `ConfigNodeView.cpp`, and `ConfigReader.hpp`.
- [x] Update `Backend::IConfig` to return `std::optional<std::string>` by value and remove node caching methods.
- [x] Migrate all handlers and test suites to `Configuration::fromJsonFile` / `fromJson` and direct `.get<T>()` / `.children()` methods.
- [x] Run `clang-format` on all modified files.
- [x] Verify complete build of all handler targets and pass the entire test suite (`proxy_tests`).
