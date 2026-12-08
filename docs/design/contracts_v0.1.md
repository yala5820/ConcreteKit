# ConcreteKit Contracts V0.1 全景与冻结规范

> **状态**：**Gate 1 已冻结（Frozen `contracts-v0.1`）**  
> **技术基线**：C++17（`CMAKE_CXX_EXTENSIONS OFF`）、零第三方重依赖（纯 C++17 STL）、全量兼容 `-fno-exceptions`、`ConcreteKit::contracts` 与 `ConcreteKit::api` 均为纯头文件 `INTERFACE` 目标。  
> **适用范围**：Phase 2（`runtime/` 统一运行内核）、Phase 3（`modules/` 与 `governance/` 通用模块库）及 Phase 4（`MasterAgent` 座舱重构）的稳定接口基线。

---

## 一、契约全景与依赖 DAG（47 个公开头文件，严格无环）

`contracts/`（45 个头文件）与 `api/`（2 个头文件）共 **47 个公开头文件**，经自动化脚本与独立编译验证：
- **文件级依赖图无环**，**子域级依赖图无环**；
- 全部 **47/47** 个头文件在 Normal / ASan / TSan / `-fno-exceptions`（`-DCONCRETE_WARNINGS_AS_ERRORS=ON`）四套矩阵下均逐个独立编译通过；
- `scripts/check_boundaries.py`（C++17 标准库白名单 + 层级/环路规则）扫描全仓 **0 违规**。

```mermaid
flowchart TB
    API["api (2)<br/>IAgentEngine / ReadinessState"] --> CORE["core (12)<br/>Task / Decision / Operation / Event / Value / Result"]
    API --> TEL["telemetry (2)<br/>TraceContext / ITelemetrySink"]
    API --> VER["version.hpp (1)"]

    CTX["context (3)<br/>IContextBuilder / IStateProvider / IMemoryStore"] --> CORE
    CTX --> MODEL["model (8)<br/>IModelProvider / IModelRouter / CacheHint / Metrics"]
    CTX --> SESS["session (2)<br/>SessionEvent / ISessionEventLog"]
    CTX --> TOOL["tool (6)<br/>IToolPipeline / MonotonicGuard / IToolExecutor"]

    DEC["decision (3)<br/>IDecisionPolicy / ICompletionValidator / ILifecycleHook"] --> CORE
    DEC --> MODEL
    DEC --> TOOL

    TOOL --> CORE
    TOOL --> MODEL
    TOOL --> TEL

    MODEL --> CORE
    MODEL --> TEL

    SESS --> CORE
    RES["resource (4)<br/>DeviceProfile / ResourceLease / IResourceManager"] --> CORE
    DATA["data (4)<br/>ByteSpan / ArtifactRef / BufferLease / IArtifactStore"] --> CORE
    TEL --> CORE
```

---

## 二、九大契约子域 + Application API 清单

| 子域 | 命名空间 | 头文件清单 | 核心职责 |
| --- | --- | --- | --- |
| **Root** | `concrete` | `contracts/version.hpp` | SDK 版本标识 |
| **Core** | `concrete::core` | `ids.hpp`, `time.hpp`, `cancel.hpp`, `error.hpp`, `result.hpp`, `value.hpp`, `budget.hpp`, `operation.hpp`, `observation.hpp`, `task.hpp`, `decision.hpp`, `event.hpp` | 强类型 ID/版本、`steady_clock` 时限、无锁级联取消、`Result<T>`、零依赖有序 `Value`、7 态任务状态机（49 转移矩阵）、双执行模式（`Loop`/`Pipeline`）、操作/观察/决策 9 类提案、控制面事件与输出指令 |
| **Model** | `concrete::model` | `capabilities.hpp`, `cache.hpp`, `metrics.hpp`, `output_constraint.hpp`, `types.hpp`, `stream.hpp`, `provider.hpp`, `router.hpp` | 三态能力描述（`Unknown`/`Unsupported`/`Supported`）、缓存隔离分级与提示、宿主/后端指标口径、采样期输出约束、多模态引用消息、流式片段与完整调用隔离、`IModelProvider`、`IModelRouter` |
| **Tool** | `concrete::tool` | `types.hpp`, `snapshot.hpp`, `guard.hpp`, `executor.hpp`, `registry.hpp`, `pipeline.hpp` | 冻结 `ToolSnapshot`、权威 `OperationReceipt` 与 `ModelToolView` 分离、`ConfirmationRecord` 与单调守卫聚合 `aggregate_guard_verdicts`、同步/异步回执接收器 `IToolReceiptSink`、提交边界双重重验 `SubmissionContext`、`IToolPipeline` |
| **Session** | `concrete::session` | `session_event.hpp`, `event_log.hpp` | Append-Only 不可变会话事件、追加式纠偏（`supersedes_event_id`）、受控清理且不回绕序号的 `ISessionEventLog` |
| **Context** | `concrete::context` | `state_provider.hpp`, `memory_store.hpp`, `context_builder.hpp` | 带过时键标注的 `IStateProvider`、按 `(scope, namespace_id)` 隔离的 `IMemoryStore`、确定性前缀投影 `IContextBuilder` |
| **Decision** | `concrete::decision` | `policy.hpp`, `completion.hpp`, `hooks.hpp` | `IDecisionPolicy`、`ICompletionValidator`、精确 8 个受控类型化生命周期扩展点 `ILifecycleHook`（仅见只读快照、支持恢复时校验确认记录） |
| **Resource** | `concrete::resource` | `device_profile.hpp`, `lease.hpp`, `manager.hpp`, `monitor.hpp` | SoC 共享内存池别名防重复计账 `DeviceProfile`、三态释放 move-only RAII `ResourceLease`、非忙轮询排队通知 `IAdmissionObserver`、按 `(lease_id, operation_id)` 幂等核实停止的 `IResourceManager`、`IResourceMonitor` |
| **Data** | `concrete::data` | `byte_span.hpp`, `artifact.hpp`, `buffer.hpp`, `artifact_store.hpp` | C++17 `ByteSpan`/`ConstByteSpan`、控制面轻量 `ArtifactRef`（无裸指针）、带内存域/同步态/有效期门控的 RAII `BufferLease`、`IArtifactStore` |
| **Telemetry** | `concrete::telemetry` | `trace.hpp`, `sink.hpp` | `TraceContext`（支持 `child_span` 继承与跨模型/工具透传）、有界非阻塞 `noexcept` `ITelemetrySink` |
| **API** | `concrete::api` | `api/api_info.hpp`, `api/agent_engine.hpp` | `ReadinessState`（`CoreReady`/`ModelReady`/`ServiceReady`）、任务提交/乐观锁目标修订/取消/挂起恢复/确认往返/查询接口 `IAgentEngine`、`IOutputObserver` |

---

## 三、核心安全与可靠性不变量（Phase 2 / Phase 3 实现红线）

1. **默认最安全原则**：
   - `Operation::side_effect` / `ToolDescriptor::side_effect` 默认 `NonIdempotent`；`Error::retryable` 默认 `false`；
   - `Task::allow_cloud_upload`、`ModelRequest::allow_cloud_upload`、`RoutingContext::allow_cloud_upload`、`ContextBuildRequest::allow_cloud_upload`、`ArtifactRef::allow_cloud_upload` 全部默认 `false`；
   - `CacheScope` 默认 `PrivateTask` + `require_strict_isolation=true`；
   - `ToolSelectionFilter` 默认暴露 0 个工具；`GuardVerdict` 默认 `Deny`；`CompletionCheckResult` 默认 `Failed`；`AdmissionDecision` 默认 `Rejected`。
2. **禁止虚假重试与事实篡改**：
   - `can_auto_retry` 严格禁止对 `NonIdempotent` 或 `OperationStatus::Unknown` 自动重试；
   - `IToolExecutor::execute` 返回 `Result::failure` 仅代表“未提交”；一旦发出后失联，必须产生 `OperationStatus::Unknown` 回执；
   - `ModelToolView` 的裁剪、脱敏或渲染失败，绝不可改写权威 `OperationReceipt`；`ILifecycleHook::after_action` 从类型系统上无法修改 `OperationReceipt`。
3. **单调安全守卫与提交边界重验**：
   - `aggregate_guard_verdicts` 保证任一 `Deny` 不可被任何后续 `Allow` 覆盖，且无拒绝不等同于授权成功；
   - `IToolPipeline::invoke` 同时校验提案时的 `proposed_tools` 与提交边界的实时 `SubmissionContext`（最新任务版本、当前工具绑定、实时权限、现场环境事实、确认记录与 `now`）；
   - `ConfirmationRecord::approved_by` 必须由受信任宿主鉴权层绑定，不可仅信外部回复自填。
4. **资源防虚假释放与防重复计账**：
   - `DeviceProfile::resolve_physical_pool` 将 SoC 共享物理池的多个逻辑别名映射到同一账本；`kv_sub_budget_bytes` 严格约束为总预算子集；
   - `ResourceLease` 默认析构按 `Unconfirmed` 保留 `unconfirmed_bytes`，仅在匹配 `(lease_id, operation_id)` 的 `IResourceManager::confirm_backend_stopped()`（或未派发前的 `release_unused()` / `rollback_unused_lease()`）时归还物理容量。
5. **控制面与数据面分离**：
   - `Message` 仅以 `ArtifactPart(ArtifactId)` 引用多媒体，控制面 `ArtifactRef` 不含裸指针；
   - `BufferLease::read_only_view(now)` 仅在 `HostMemory`/`SharedMemory` + 有效 CPU 映射 + `SyncState::Ready` + `now < expires_at` 时返回非空 `ConstByteSpan`。
6. **受控 Hook 边界**：
   - 8 个生命周期 Hook 由产品组合根静态固定顺序绑定，全部只读接收快照/视图，无法直接修改 `Task` 或递归驱动 `LoopCore`。

---

## 四、Gate 1 评审闭环与验收证据

在冻结前完成了一轮独立只读二审（`phase1-review`），识别并一次性闭环修复了全部 **5 项 P0 跨模块交接断点** 与 **4 项 P1 一致性微调**：
- **P0-1**：`ToolCallProposal` 保留 `model_call_id` 与 `source_inference_operation_id`，支持同名同参并行工具调用逆序回执精确配对；
- **P0-2**：`ToolExecutionResult` 拆分为 `Executed / Accepted / ConfirmationRequired / Rejected` 四态保留守卫提示与绑定，`ILifecycleHook::before_action` 可读取确认记录防死循环；
- **P0-3**：`IToolPipeline::invoke` 引入 `SubmissionContext` 强制实施提交边界实时重验；
- **P0-4**：`IToolExecutor` 增加 `IToolReceiptSink` 承接异步 `Accepted` 后的终态与晚到回执；
- **P0-5**：`IResourceManager` 增加 `IAdmissionObserver`、`cancel_queued`、`(lease_id, operation_id)` 关联的 `confirm_backend_stopped` 与 `rollback_unused_lease`；
- **P1-1 ~ P1-4**：统一全链路 `allow_cloud_upload`、补齐 `Task::terminal_error` / `cancel_reason`、向 `ModelRequest` / `ToolCall` 透传 `TraceContext`、承接 `ContextBuildRequest::context_requirements` 与显式 `<vector>` 包含。

**验收结论**：Normal / ASan / TSan / `-fno-exceptions` 四套构建矩阵（开启 `-DCONCRETE_WARNINGS_AS_ERRORS=ON`）全部 **15/15 CTest 通过**（含覆盖 `Loop` 与 `Pipeline` 双模式的 `contracts.gate1_integration`），47/47 公开头文件独立编译通过，架构边界扫描 **0 违规**。**Gate 1 正式通过并冻结为 `contracts-v0.1`。**
