# AGENTS.md

Always-on guidelines and conventions for AI agents and developers working on Proxy.

- **Reason First, Push Back When Warranted**: Never blindly follow a prompt. Fully reason through every request against the architecture, performance, and maintainability goals—if a requested design decision has flaws or better alternatives, push back and explain why before implementing.

---

## 1. Language, Compatibility & Build

- **Language Standard**: C++20 default (`CMAKE_CXX_STANDARD 20`, extensions OFF) with strict C++17 compatibility via `Common::Compat` (`common/include/common/compat/`).
- **`Common::Compat` Policy**:
  - Always qualify C++20 features (`span`, `jthread`, `stop_token`, `stop_source`, `stop_callback`, `latch`, `bit_cast`, `atomic_wait`, `atomic_notify_*`, `remove_cvref`) under `Common::Compat::`.
  - **Never inject into `namespace std`**: Keep all polyfills strictly inside `Common::Compat`.
- **Root CMake**: Never compiles targets directly; targets live in subdirectories (`common/`, `log/`, `backend/`, `core/`, `handler/`, `test/`, `tools/`).
- **Build Commands**:
  ```bash
  cmake --preset debug   && cmake --build --preset debug
  cmake --preset release && cmake --build --preset release
  ```

---

## 2. Code Style, Memory & API Conventions

- **Formatter**: `clang-format` with WebKit style (`.clang-format` at repo root). Format modified files before committing (`clang-format -i <files>`).
- **Tooling Constraint**: Never invoke `clangd` directly in background scripts or commands. Rely on compiler diagnostics and `clang-format`.
- **Control Flow & Includes**:
  - Prefer early returns, `break`, and `continue` over deep nesting.
  - Remove unused `#include`s whenever touching a header or source file.
- **Memory & Type Abstractions (`Common::Memory`, `Common::Compat`, `Common::Types`)**:
  - Avoid raw `T*` for non-owning pointers across API boundaries.
  - Use `Common::Memory::ObserverPtr<T>` for non-owning nullable pointers, `Common::Memory::Borrow<T>` / `NotNull<T*>` for non-null guarantees, and `Common::Compat::span<T>` instead of pointer + length pairs.
  - Prefer `Common::Types::Variant` and `Common::Memory` primitives (`SmallSpanBuffer`, `BufferPool`) over ad-hoc structures.

---

## 3. Project Structure, Headers & Naming

- **Layout**: Public headers in `include/`, implementations and private headers in `src/`.
- **Declarations vs. Implementations**: Non-templated implementations belong in `.cpp`; `.hpp` is for declarations only (templates are the only exception).
- **Single-Class-Per-File**: Significant or standalone classes must each have their own `<ClassName>.hpp` / `<ClassName>.cpp` pair—never define large helper/strategy classes inline inside another class's `.cpp`.
- **Interface-Only Header Includes**: `.hpp` files must include only abstract interfaces (`IBackend`, `IInputChannel`, `IOutputChannel`, `IHandler`, `IExecutionStrategy`)—never concrete transport or strategy headers (`.cpp` only).
- **Handler Decoupling**: Handlers inherit from `IHandler` and must **never** contain backend `#ifdef`s or include concrete backend headers.
- **Naming**: Interfaces start with `I` (`IBackend`, `IHandler`, `ILogSink`); namespaces are `PascalCase` (`Backend`, `Core`, `Common::Compat`, `Proxy::Log`).
- **Alpha Development (No Backwards Compatibility)**: Never preserve backwards compatibility—breaking old code is expected and acceptable. Update call sites, schemas, and configs directly when refactoring; do not keep legacy fields, fallback config keys, forwarding headers, deprecated aliases, or transitional wrappers.

---

## 4. Documentation & Comments

- **Explain for a Junior Developer**: When writing documentation (feature docs, architecture docs, Doxygen, or code comments), explain concepts clearly—both **how** and **why** something is done—as if explaining it to a junior developer.
- **Doxygen Placement**: Put `/** ... */` comments in `.hpp` alongside declarations (use `.cpp` only for file-static / anonymous-namespace helpers).
- **Path Convention**: Never use absolute filesystem paths in markdown docs; always use relative paths from the repository root.
- **Architecture & Feature Docs**:
  - Living system specs live in `docs/architecture/` and are updated in place. See `docs/architecture/system-overview.md` for the component map.
  - Chronological feature records live in `docs/features/` and are immutable once written (use the `proxy-feature-docs` skill when authoring them).

---

## 5. Git Workflow

- **Feature Branches**: Develop new features and non-trivial changes on dedicated branches (`feat/<name>`, `refactor/<name>`, `fix/<name>`); never develop directly on `master`.
- **Pre-Merge Documentation Check**: Before merging a feature branch, always verify that both `docs/features/` (a new feature doc if applicable) and `docs/architecture/` (all impacted living docs) are up to date with the branch's changes.
- **Explicit Approval Required**: Never run `git commit` without the user's explicit prior approval.
- **Commit Format**: Use Conventional Commits (`feat:`, `fix:`, `refactor:`, `chore:`, `docs:`) with a concise summary line and bulleted details.

---

## 6. Workspace Skills (`.agents/skills/`)

Detailed step-by-step runbooks are stored as on-demand skills so they don't bloat every conversation:
- `proxy-feature-docs`: Creating/updating `docs/features/` and `docs/architecture/` docs.
- `proxy-packaging-and-backends`: CMake globbing, Conan 2 exports, `ProxyBackends.cmake`, and OCI packaging.
- `proxy-running-chains`: Running and validating handler chains via `proxyctl` and `chains/*.toml`.
