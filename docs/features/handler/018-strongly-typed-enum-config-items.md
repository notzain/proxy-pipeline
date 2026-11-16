# 018: Strongly-Typed Enum Configuration Items (`EnumTraits` & `ConfigItem<E>`)

## 1. Overview & Problem Statement

### Why It's Needed
`Core::Config::ConfigSection` and `Core::Config::ConfigItem<T>` provide strongly-typed configuration contracts for handlers and components. However, configuration options that represent a fixed set of choices (such as transmission mode in `UdpEgressHandler`: `"forward"` vs `"reply_to_origin"`) were previously represented as raw strings (`std::string`).

Using raw strings for categorical configuration fields introduced several shortcomings:
1. **Lack of Compile-Time Type Safety**: Comparisons in handler runtime logic relied on ad-hoc string comparisons (e.g. `m_config.mode != "forward"`). Typos in string literals or configuration checks were only caught via tests or at runtime.
2. **Missing Validation on Invalid Options**: Unrecognized configuration values could silently fall through or produce undefined runtime behaviors if not explicitly guarded with custom validator logic.
3. **Verbose Diagnostics**: Handlers had to manually map strings for formatted logging statements.

### The Solution
We extended the reflection framework in `Core::Serialization` and the configuration system in `Core::Config`:
1. **`Core::Serialization::EnumTraits<E>`**:
   - A zero-overhead, zero-external-dependency customization point for reflecting C++ `enum class` types without requiring boilerplate flags (deduced at compile time via `std::void_t` on `entries()`).
   - Specializations define `entries()` returning a `std::array` of `Core::Serialization::EnumEntry<E>` pairs mapping string literals to enum values (strict 1:1 bidirectional mapping with no fallback aliases).
   - Provides `Core::Serialization::toString()` (constrained to enums via SFINAE) and `Core::Serialization::toEnum()` constexpr conversion functions.
2. **Unified SFINAE Reflection Deduction**:
   - SFINAE deduction (`ReflectedType<T>` via `fields()` and `ReflectedEnum<E>` via `entries()`) eliminates manual `isReflected` booleans across both `TypeTraits<T>` and `EnumTraits<E>`.
3. **First-Class Intermediate Representation (`Ir::Value`) Support**:
   - `Core::Serialization::Ir::toIntermediate<T>()` and `fromIntermediate<T>()` natively support reflected enums, serializing them directly to string names and deserializing them from string or integer IR nodes.
4. **Automatic `ConfigItem<E>` Support & Parsing**:
   - `Core::Config::ConfigItem<E>` supports enum types out-of-the-box. When `load(config)` runs, invalid strings that do not map to valid enum constants fail configuration validation, guaranteeing safety before the handler starts.
5. **Automatic `fmt::formatter` Support**:
   - A generic `fmt::formatter` is provided for any reflected enum, enabling direct use in `PROXY_LOG_*` and `fmt::format` statements (e.g. `m_config.mode`).
6. **Applied Across the Codebase**:
   - Replaced raw string mode in `UdpEgressHandler` with `UdpEgressMode` (`ReplyToOrigin`, `Forward`). Both `"forward"` and `"reply_to_origin"` map strictly 1:1 with no fallback aliases.
   - Replaced raw string framing mode and length endianness in `TcpEgressHandler` with `TcpEgressFramingMode` and `Core::Net::Framing::Endianness`.
   - Created `TcpIngressConfig` and replaced raw string framing mode and length endianness in `TcpIngressHandler` with `TcpIngressFramingMode` and `Core::Net::Framing::Endianness`.
   - Replaced raw string execution model strategy parsing in `Core::HandlerRunner` / `ExecutionModel` with `ExecutionStrategyType` (`Sequential`, `DedicatedThread`, `ThreadPool`, `Simple`).
   - Replaced raw strings for action type (`RouteActionType`), field operator (`FieldOperator`), and text match mode (`TextMatchMode`) in `RouteHandler` (`RouteRuleConfig`, `RouteAction`, `MetadataFieldCondition`, `TextCondition`).
   - Hardened `RouteRuleConfig` to reject malformed operator and action enum values by skipping invalid rules instead of silently defaulting to equality or forwarding.

---

## 2. Architecture & How It Works

```mermaid
classDiagram
    class EnumTraits~E~ {
        +entries() std::array~EnumEntry~
    }

    class EnumEntry~E~ {
        +string_view name
        +E value
    }

    class ConfigItem~E~ {
        -string_view m_key
        -E m_value
        +value() const E&
        +operator const E&()
        +loadFrom(Configuration) bool
        +toIr() Ir::Value
    }

    class UdpEgressConfig {
        +ConfigItem~UdpEgressMode~ mode
        +ConfigItem~string~ destHost
        +ConfigItem~int~ destPort
    }

    ConfigSection <|-- UdpEgressConfig : inherits
    ConfigItem ..> EnumTraits : resolves string conversions via
    UdpEgressConfig *-- ConfigItem : manages
```

---

## 3. Concrete Examples

### 3.1 Defining Reflected Enums with `EnumTraits`
```cpp
// handler/udp_egress_handler/include/UdpEgressConfig.hpp
#pragma once

#include "core/config/ConfigItem.hpp"
#include "core/config/ConfigSection.hpp"
#include "core/serialization/TypeTraits.hpp"
#include <array>
#include <string>

namespace Proxy::Handler {

enum class UdpEgressMode {
    ReplyToOrigin,
    Forward
};

struct UdpEgressConfig : public Core::Config::ConfigSection {
    Core::Config::ConfigItem<UdpEgressMode> mode { this, "egress.mode", UdpEgressMode::ReplyToOrigin };
    Core::Config::ConfigItem<std::string> destHost { this, "egress.dest_host", "127.0.0.1" };
    Core::Config::ConfigItem<int> destPort { this, "egress.dest_port", 9200 };
};

} // namespace Proxy::Handler

namespace Core::Serialization {

template <>
struct EnumTraits<Proxy::Handler::UdpEgressMode> {
    static constexpr auto entries()
    {
        return std::array {
            Core::Serialization::enumEntry("reply_to_origin", Proxy::Handler::UdpEgressMode::ReplyToOrigin),
            Core::Serialization::enumEntry("forward", Proxy::Handler::UdpEgressMode::Forward)
        };
    }
};

} // namespace Core::Serialization
```

### 3.2 Type-Safe Handler Logic
```cpp
// handler/udp_egress_handler/src/UdpEgressHandler.cpp
bool UdpEgressHandler::onConfigure(const Core::Config::Configuration& config)
{
    if (!m_config.load(config)) {
        PROXY_LOG_ERROR("Configuration loading failed due to invalid parameter types");
        return false;
    }

    PROXY_LOG_INFO("Configured on channel '{}' (mode: {}, default target: {}:{})",
        inputChannel().name(), m_config.mode, m_config.destHost, m_config.destPort);
    return true;
}

Backend::MessageResult UdpEgressHandler::onMessageReceived(std::string_view channelName, const Backend::MessageView& message)
{
    if (m_config.mode != UdpEgressMode::Forward) {
        // Dynamic origin reply logic...
    }
    // Forward to configured static host/port...
}
```

---

## 4. Verification Checklist

- [x] Defined `EnumEntry`, `EnumTraits`, `toString`, and `toEnum` in `core/include/core/serialization/TypeTraits.hpp`.
- [x] Added `ReflectedEnum` conversion support to `toIntermediate` and `fromIntermediate` in `core/include/core/serialization/ir/Converter.hpp`.
- [x] Added generic `fmt::formatter` for `ReflectedEnum` types in `core/include/core/config/ConfigItem.hpp`.
- [x] Updated `UdpEgressConfig` to use strongly-typed `UdpEgressMode` enum.
- [x] Updated `UdpEgressHandler.cpp` to compare against enum constants directly and log via `fmt`.
- [x] Updated `TcpEgressConfig` to use `TcpEgressFramingMode` and `Endianness`.
- [x] Created `TcpIngressConfig` with `TcpIngressFramingMode` and `Endianness` and migrated `TcpIngressHandler`.
- [x] Updated `ExecutionModel` to use reflected `ExecutionStrategyType`.
- [x] Updated `RouteConfig` to use reflected `RouteActionType`, `FieldOperator`, and `TextMatchMode`.
- [x] Added unit tests in `test/TestConfigSection.cpp` verifying enum default values, successful loading from string configuration, invalid enum rejection, and IR export.
- [x] Ran full Catch2 test suite (122,495 assertions across 144 test cases) and verified all tests pass.
- [x] Formatted all modified files with `clang-format` according to the WebKit base style.
