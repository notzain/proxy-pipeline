# 014: MergeHandler Array of Strings Configuration Support

## Overview & Problem Statement

Prior to this change, `MergeHandler` retrieved its input channels using `config.getOr<std::string>("merge.input_channels", "")` and split that single comma-delimited string using an ad-hoc helper (`splitString(inChannelsStr, ',')`). 

With the introduction of hierarchical JSON and intermediate representation (`Ir::Value`) support in the configuration subsystem (`docs/features/common/009-hierarchical-json-config.md`), pipeline configurations natively represent multiple channels as structured arrays (e.g. `["ch1", "ch2"]`). 

Relying solely on comma-separated string parsing in `MergeHandler` had several disadvantages:
1. **Inconsistency with Configuration Schemas & Pipelines**: Pipeline topologies declared in JSON or TOML (such as `chains/example_merge_chain.toml` and Visual Builder manifests) declare `input_channels = ["file_producer_a", "file_producer_b"]`. When serialized directly into structured JSON configurations, string-only lookups could fail to extract the channels as a list.
2. **Channel Naming Restrictions**: Comma-delimited splitting precluded channel identifiers containing commas or whitespace without escaping.
3. **Redundant String Processing**: Converting structured lists into serialized strings and immediately re-parsing them back into vector tokens introduced unnecessary overhead and failure modes.

This feature updates `MergeHandler::onConfigure` to strictly query `Core::Config::get<std::vector<std::string>>(config, "merge.input_channels")`. Multiple input channels must now be configured as an array of strings in the configuration. In accordance with alpha development conventions (`AGENTS.md` Section 6), no backwards compatibility shims or comma-delimited string parsing are retained.

---

## Architecture & How It Works

```mermaid
flowchart TD
    ConfigStore["Core::Config::Configuration\n(JSON / IR)"]
    MergeConfig["MergeHandler::onConfigure()"]
    GetVector{"Core::Config::get&lt;std::vector&lt;std::string&gt;&gt;\n('merge.input_channels')"}
    ValidVector["Array of Strings\n['ch_in_1', 'ch_in_2', ...]"]
    ChannelBind["backend().channels().bindInput(name)\nbackend().channels().connect(inputs, out)"]
    Reject["Reject configuration\n(Return false)"]

    ConfigStore --> MergeConfig
    MergeConfig --> GetVector
    GetVector -- "Valid non-empty array" --> ValidVector
    GetVector -- "Missing or empty" --> Reject
    ValidVector --> ChannelBind
```

---

## Design Decisions

1. **Direct Array of Strings (No Legacy Fallback)**:
   - In accordance with the alpha development guidelines (`AGENTS.md` Section 6: "The project is in active alpha development. Do not maintain backwards compatibility shims..."), `MergeHandler` expects a structured array (`std::vector<std::string>`) under `merge.input_channels` and rejects missing or empty values.
2. **Python Runner Alignment**:
   - `scripts/proxy_runner/config.py` now maps `input_channels` directly as a list under `merge.input_channels`.
3. **Comprehensive Test Coverage**:
   - Added unit test suite in `test/TestMergeHandler.cpp` verifying valid string array configuration and rejection of missing/empty channel lists.

---

## Concrete Examples

### 1. Structured JSON / Array Configuration (Recommended)
```json
{
  "merge": {
    "input_channels": [
      "file_producer_a",
      "file_producer_b"
    ],
    "output_channel": "file_merged_sink"
  }
}
```

### 2. TOML Pipeline Configuration (`chains/example_merge_chain.toml`)
```toml
[[handlers]]
name = "merger_1"
type = "merge_handler"
input_channels = ["file_producer_a", "file_producer_b"]
output_channel = "file_merged_sink"
```

---

## Tasks / Checklist

- [x] Update `handler/merge_handler/src/MergeHandler.cpp` to support `Core::Config::get<std::vector<std::string>>` with legacy CSV fallback (`feat/merge-handler-array-config`).
- [x] Add `TestMergeHandler.cpp` covering both array of strings and legacy comma-separated string configuration.
- [x] Register `MergeHandler.cpp` and `handler/merge_handler/include` in `test/CMakeLists.txt`.
- [x] Run test suite and verify all unit tests pass.
