# AGENTS.md — ConcreteKit Engineering Guide

This file defines the architecture rules, coding constraints, dependency boundaries, and verification workflows for AI coding agents and contributors working in **ConcreteKit**.

---

## 1. Project Overview

**ConcreteKit** is a universal, cross-device **C++17 Standard Agent SDK** for edge deployments (automotive cockpits, mobile devices, smart-home hubs, industrial edge controllers).

- **Namespace & Headers**: C++ namespace `concrete`, public headers under `<concrete/...>`.
- **Current SDK Baseline**: `0.1.0` (`contracts/include/concrete/contracts/version.hpp`, `CMakeLists.txt`).
- **Core Architectural Paradigm** (see [V0.3 Architecture Spec](docs/plan/agent通用架构详细设计.md) and [Contracts V0.1](docs/design/contracts_v0.1.md)):
  - **Core-Driven Modularity**: One shared runtime core (`TaskMachine`, `TaskScheduler`, `LoopCore`, optional `PipelineRunner`) controls task state, progression, async correlation, cancellation, and budgets.
  - **Protocols & Seams**: Cross-layer boundaries depend only on frozen lightweight contracts in `contracts/` and `api/`.
  - **Build-Time Composition Root**: Client products select modules in CMake and wire instances explicitly via constructor injection + RAII startup/shutdown.

### Forbidden Patterns
- **No Plugin Runtime**: Do NOT add dynamic plugin loaders, global Service Locators, generic DI containers, or runtime hook registries.
- **No God Context**: Pass narrow, explicit dependencies and read-only snapshots.
- **No Product/Vendor Leakage**: Never introduce automotive/vendor/OS-private types or business rules into `contracts/`, `runtime/`, `api/`, `governance/`, or generic `modules/`. Client-specific logic belongs in Client Project repositories (e.g., `MasterAgent`), not the SDK.

---

## 2. Repository Layout & Dependency Graph

| Directory | Role |
| --- | --- |
| `contracts/` | Frozen V0.1 pure-header core, model, tool, session, context, decision, resource, data, telemetry contracts (`ConcreteKit::contracts`). |
| `api/` | Frozen application interface `IAgentEngine` (`ConcreteKit::api`) and `AgentRuntime` bridge (`ConcreteKit::agent_runtime`). |
| `runtime/` | Unified runtime core: `task/`, `scheduler/`, `loop/` (`ConcreteKit::runtime`), plus optional `pipeline/` (`ConcreteKit::runtime_pipeline`). |
| `governance/` | Fingerprinting, authorization policies, `MonotonicGuardChain`, risk & environment fact guards (`ConcreteKit::governance`). |
| `modules/` | Independent reusable components: `tools`, `session`, `context`, `resource`, `model`, `routing`, `decision` (plus reserved `memory`, `workflow`, `data`). |
| `adapters/` | Reserved reusable platform/backend adapters. |
| `examples/minimal_agent/` | Reference Composition Root (in-tree & standalone `find_package(ConcreteKit 0.1.0 REQUIRED CONFIG)` consumer). |
| `tests/` | Offline C++ test harness (`support/`), contract/runtime/module/integration suites, symbol pruning checks, and boundary self-tests. |
| `cmake/`, `scripts/` | Build options, compiler flags, install exports, and `scripts/check_boundaries.py`. |
| `docs/` | Architecture design (`docs/plan/`), development roadmap (`docs/plan/开发计划表.md`), and frozen contract catalog (`docs/design/contracts_v0.1.md`). |

### Strict CMake Component Link Graph
Every target's exact allowed `LINK_LIBRARIES` / `INTERFACE_LINK_LIBRARIES` is enforced by `check_component_links` in `tests/CMakeLists.txt` and `scripts/check_boundaries.py`:

| Target | Allowed Dependencies |
| --- | --- |
| `ConcreteKit::contracts` | *(none — INTERFACE)* |
| `ConcreteKit::api` | `ConcreteKit::contracts` *(INTERFACE)* |
| `ConcreteKit::runtime` | `ConcreteKit::contracts`, `Threads::Threads` *(NEVER `api` or `runtime_pipeline`)* |
| `ConcreteKit::runtime_pipeline` | `ConcreteKit::contracts`, `ConcreteKit::runtime` *(optional via `CONCRETE_BUILD_RUNTIME_PIPELINE`)* |
| `ConcreteKit::agent_runtime` | `ConcreteKit::api`, `ConcreteKit::runtime` *(NEVER `runtime_pipeline`)* |
| `ConcreteKit::governance` | `ConcreteKit::contracts` |
| `ConcreteKit::tools` | `ConcreteKit::contracts`, `ConcreteKit::governance`, `Threads::Threads` |
| `ConcreteKit::session` | `ConcreteKit::contracts`, `Threads::Threads` |
| `ConcreteKit::context` | `ConcreteKit::contracts` |
| `ConcreteKit::resource` | `ConcreteKit::contracts`, `Threads::Threads` |
| `ConcreteKit::model` | `ConcreteKit::contracts`, `Threads::Threads` (`CONCRETE_ENABLE_LLAMA_CPP=OFF` by default) |
| `ConcreteKit::routing` | `ConcreteKit::contracts` |
| `ConcreteKit::decision` | `ConcreteKit::contracts`, `Threads::Threads` |

### Frozen Contracts Rule
`contracts/` and `api/include/` are frozen at **`contracts-v0.1`**. Do NOT modify contract types, enums, method signatures, or semantics without an explicit design review and approval.

---

## 3. Coding & Portability Rules

1. **Standard**: Strict C++17 (`CMAKE_CXX_EXTENSIONS OFF`), CMake 3.20+, `POSITION_INDEPENDENT_CODE ON`.
2. **Zero Heavy Third-Party Dependencies**: Portable layers (`contracts/`, `runtime/`, `runtime/pipeline/`, `api/`, `governance/`, core `modules/`) may include ONLY C++17 standard library headers and ConcreteKit SDK headers. No Boost, nlohmann/json, libcurl, JNI, POSIX/Win32 headers, or vendor ML headers.
3. **No Exceptions, No RTTI**: All SDK code and examples MUST compile cleanly with `-fno-exceptions -fno-rtti`. Do NOT use `throw`, `try`, `catch`, or `dynamic_cast`; use `core::Result<T>`, `std::optional`, `std::variant`, and typed virtual interfaces.
4. **Warnings as Errors**: All changes MUST compile cleanly with `-DCONCRETE_WARNINGS_AS_ERRORS=ON`.
5. **Self-Contained Public Headers**: Every public header under `*/include/concrete/**/*.hpp` is compiled standalone via `add_header_checks` in `tests/CMakeLists.txt`. Never rely on transitive or accidental include ordering.
6. **Build-Time Pruning Hygiene**: Keep optional providers (`OpenAiHttpModelProvider`, `LocalEngineModelProvider`, `create_llama_cpp_provider`) and `PipelineRunner` in separate translation units with zero references from Loop-only or Replay paths so static linkers prune unused symbols completely.

---

## 4. Non-Negotiable Safety & Runtime Invariants

- **Default-Safest Semantics**:
  - `SideEffectClass::NonIdempotent`, `Error::retryable = false`, `allow_cloud_upload = false`, `CacheScope::PrivateTask` (`require_strict_isolation = true`).
  - `ToolSelectionFilter` exposes 0 tools by default; `GuardVerdict` defaults to `Deny`; `CompletionCheckResult` defaults to `Failed`; `AdmissionDecision` defaults to `Rejected`.
- **No False Retries & No Receipt Tampering**:
  - Never auto-retry `NonIdempotent` tools or `OperationStatus::Unknown`.
  - Keep authoritative `OperationReceipt` strictly separate from model-facing `ModelToolView`; rendering or truncation errors must never mutate `OperationReceipt`.
- **Monotonic Security & Submission-Time Re-Verification**:
  - Any `Deny` in `MonotonicGuardChain` is irreversible; absence of `Deny` never implies authorization.
  - `IToolPipeline::invoke` MUST re-verify live `SubmissionContext` (current task revision, tool snapshot, live permissions, environment facts, confirmation record, timestamp) at submission time.
  - `ConfirmationRecord::approved_by` MUST be bound by a trusted host authenticator, never trusted solely from external reply payload fields.
- **Resource Lease & Concurrency Safety**:
  - `ResourceLease` MUST NOT return capacity before backend stop is confirmed (`confirm_backend_stopped(lease_id, operation_id)` or `rollback_unused_lease`).
  - Shared SoC memory pool aliases (`DeviceProfile::resolve_physical_pool`) must charge a single physical ledger; `kv_sub_budget_bytes` is a strict subset of pool budget.
  - Maintain single-task Strand serialization; NEVER hold mutexes across async callbacks, observer notifications, or backend I/O.
  - `ILifecycleHook` receives read-only views/snapshots only and must never mutate `Task` directly or recursively drive `LoopCore`.

---

## 5. Verification Matrix (Required Before Merging)

Run all applicable configurations and clean temporary `build*` / `install*` directories before committing:

```sh
# 1. Normal + warnings-as-errors
cmake -S . -B build -G Ninja -DCONCRETE_WARNINGS_AS_ERRORS=ON
cmake --build build && ctest --test-dir build --output-on-failure

# 2. Pipeline pruned
cmake -S . -B build-nopipe -G Ninja -DCONCRETE_BUILD_RUNTIME_PIPELINE=OFF -DCONCRETE_WARNINGS_AS_ERRORS=ON
cmake --build build-nopipe && ctest --test-dir build-nopipe --output-on-failure

# 3. Examples disabled
cmake -S . -B build-noexmp -G Ninja -DCONCRETE_BUILD_EXAMPLES=OFF -DCONCRETE_WARNINGS_AS_ERRORS=ON
cmake --build build-noexmp && ctest --test-dir build-noexmp --output-on-failure

# 4. ASan
cmake -S . -B build-asan -G Ninja -DCONCRETE_ENABLE_ASAN=ON -DCONCRETE_WARNINGS_AS_ERRORS=ON
cmake --build build-asan && ctest --test-dir build-asan --output-on-failure

# 5. TSan + repeated concurrency stress
cmake -S . -B build-tsan -G Ninja -DCONCRETE_ENABLE_TSAN=ON -DCONCRETE_WARNINGS_AS_ERRORS=ON
cmake --build build-tsan && ctest --test-dir build-tsan --output-on-failure
ctest --test-dir build-tsan -R "^integration\\.minimal_agent$" --repeat until-fail:10 --output-on-failure

# 6. No-exceptions & no-RTTI
cmake -S . -B build-noex -G Ninja -DCMAKE_CXX_FLAGS="-fno-exceptions -fno-rtti" -DCONCRETE_WARNINGS_AS_ERRORS=ON
cmake --build build-noex && ctest --test-dir build-noex --output-on-failure

# 7. Install & standalone out-of-tree client build
cmake --install build --prefix "$PWD/install-stage"
cmake -S examples/minimal_agent -B build-consumer -G Ninja -DCMAKE_PREFIX_PATH="$PWD/install-stage"
cmake --build build-consumer && ./build-consumer/concrete_minimal_agent

# 8. Architecture include boundary check (must report 0 violations)
python3 scripts/check_boundaries.py --root .
```

Use `--filter <Substring>` on any `ck_test_*` executable to run a focused subset during iteration (all tests are 100% offline with zero network requirements).

---

## 6. Agent Collaboration Conventions

- Keep edits strictly scoped to the assigned component/phase; inspect `git diff` and `git status` before concluding.
- Do not modify files in the same workspace concurrently while another coding agent job is running in `workspace-write` mode.
- Always update `tests/` (unit, contract, or integration) and `tests/CMakeLists.txt` (`check_component_links`, `add_header_checks`, CTest registration) whenever adding or changing SDK components.
- Never leave temporary `build*` or `install*` artifacts in the repository root.
