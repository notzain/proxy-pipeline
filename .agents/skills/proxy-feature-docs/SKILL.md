---
name: proxy-feature-docs
description: >-
  Use this skill when creating or updating documentation in docs/architecture/ or docs/features/,
  or when documenting a new feature, refactor, or architectural change.
---

# Proxy Documentation Workflow

## 1. Explanation Style (Junior-Friendly)
- Always write documentation (feature docs, architecture docs, Doxygen, and code comments) as if explaining to a junior developer: clearly explain **why** a design choice or mechanism exists, not just **what** it does.

## 2. `docs/architecture/` (Living System Specifications)
- Stores authoritative, system-wide architectural specifications and guides.
- **Update in place** whenever the codebase evolves so it always reflects the current state of the system.

## 3. `docs/features/` (Chronological Feature & Migration History)
- Stores chronological records of discrete feature implementations, migrations, refactors, and fixes.
- **Immutability rule**: **Never edit older feature documents** to reflect subsequent changes. Always create a **new** numbered markdown file (e.g., `docs/features/<subsystem>/<NNN-feature-name>.md`) and cross-reference earlier documents if helpful.

### Required Structure for New Feature Docs
1. **Overview & Problem Statement**: Explain **why** the feature is needed and the specific problems it solves.
2. **Architecture & How It Works**: Explain **how** it works under the hood with clear **Mermaid** or PlantUML diagrams.
3. **Design Decisions**: Rationale, trade-offs, and alternatives considered.
4. **Concrete Examples**: Actionable C++ snippets, TOML/JSON configs, or CLI invocations.
5. **Tasks / Checklist**: Interactive markdown checklist (`- [ ]` / `- [x]`) of concrete steps.

## 4. Path Convention
- **Never** use absolute filesystem paths in markdown documentation. Always use relative paths from the repository root (e.g., `core/include/...`, `docs/architecture/...`).

## 5. Pre-Merge Documentation Check
Before merging any feature branch into `master`, verify both:
- **`docs/features/`**: A new numbered feature doc exists if the branch introduces a feature, refactor, or architectural change (do not edit older feature docs).
- **`docs/architecture/`**: All living docs affected by renamed/removed types, changed interfaces, or new subsystems have been updated in place.
