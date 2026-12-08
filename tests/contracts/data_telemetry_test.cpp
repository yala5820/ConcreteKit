#include <concrete/contracts/data/artifact_store.hpp>
#include <concrete/contracts/telemetry/sink.hpp>

#include "ck_test.hpp"

#include <array>
#include <chrono>
#include <limits>
#include <type_traits>
#include <utility>

using namespace concrete::data;
namespace core = concrete::core;
namespace telemetry = concrete::telemetry;
using namespace std::chrono_literals;

CK_TEST(DataSpan, ClampsBothBoundsAndPreservesConstness) {
    static_assert(std::is_convertible_v<ByteSpan, ConstByteSpan>);
    static_assert(!std::is_convertible_v<ConstByteSpan, ByteSpan>);
    static_assert(std::is_same_v<decltype(ConstByteSpan{}.data()), const std::byte*>);
    constexpr auto max = std::numeric_limits<std::size_t>::max();
    std::array<std::byte, 4> bytes{};
    ByteSpan span{bytes.data(), bytes.size()};
    span.subspan(2, max).data()[0] = std::byte{42};
    const ConstByteSpan read = span;
    CK_EXPECT_EQ(read.data(), bytes.data());
    CK_EXPECT_EQ(read.size(), 4u);
    CK_EXPECT_EQ(read.subspan(2, max).size(), 2u);
    CK_EXPECT_EQ(read.subspan(2, 1).data()[0], std::byte{42});
    CK_EXPECT_TRUE(read.subspan(4, max).empty());
    CK_EXPECT_TRUE(read.subspan(max, max).empty());
    CK_EXPECT_TRUE(span.subspan(1, 0).empty());
    const ByteSpan missing{nullptr, max};
    CK_EXPECT_TRUE(missing.empty());
    CK_EXPECT_EQ(missing.subspan(max, max).data(), nullptr);
}

namespace {
struct PinCounter final : IBufferReleaser {
    unsigned returns = 0;
    void release_buffer(const core::ArtifactId&) noexcept override { ++returns; }
};
}  // namespace

CK_TEST(BufferLease, RequiresHostDomainReadyFenceAndUnexpiredExtent) {
    constexpr std::array domains{DataMemoryDomain::HostMemory, DataMemoryDomain::SharedMemory,
        DataMemoryDomain::GpuDevice, DataMemoryDomain::NpuDevice, DataMemoryDomain::ExternalHandle};
    constexpr std::array states{SyncState::Pending, SyncState::Ready, SyncState::Failed, SyncState::Expired};
    std::array<std::byte, 3> bytes{};
    const ConstByteSpan mapping{bytes.data(), bytes.size()};
    BufferMetadata meta;
    meta.size_bytes = 2;
    meta.expires_at = core::SteadyTimePoint{20ms};
    PinCounter counter;
    for (auto domain : domains) {
        for (auto state : states) {
            BufferLease lease{core::ArtifactId{"a"}, domain, meta, state, mapping, counter};
            const bool host = domain == DataMemoryDomain::HostMemory || domain == DataMemoryDomain::SharedMemory;
            CK_EXPECT_EQ(lease.is_host_accessible(), host);
            const auto view = lease.read_only_view(meta.expires_at - 1ms);
            CK_EXPECT_EQ(view.size(), host && state == SyncState::Ready ? 2u : 0u);
            if (!view.empty()) CK_EXPECT_EQ(view.data(), mapping.data());
            CK_EXPECT_TRUE(lease.read_only_view(meta.expires_at).empty());
            CK_EXPECT_TRUE(lease.read_only_view(meta.expires_at + 1ms).empty());
        }
    }
    CK_EXPECT_EQ(counter.returns, 20u);
    BufferLease unmapped{core::ArtifactId{"unmapped"}, domains[1], meta, SyncState::Ready, {}, counter};
    CK_EXPECT_FALSE(unmapped.is_host_accessible());
    CK_EXPECT_TRUE(unmapped.read_only_view(meta.expires_at - 1ms).empty());
    meta.size_bytes = std::numeric_limits<std::uint64_t>::max();
    BufferLease short_mapping{core::ArtifactId{"short"}, domains[0], meta, SyncState::Ready, mapping, counter};
    CK_EXPECT_TRUE(short_mapping.read_only_view(meta.expires_at - 1ms).empty());
}

namespace {
class FrameStore final : public IArtifactStore, public IBufferReleaser {
public:
    unsigned readers = 0;
    unsigned returns = 0;
    FrameStore() {
        ref_.artifact_id = core::ArtifactId{"frame/7"};
        ref_.media_type = "application/octet-stream";
        ref_.memory_domain = DataMemoryDomain::SharedMemory;
        ref_.metadata.format = "gray8";
        ref_.metadata.dimensions = {2, 2};
        ref_.metadata.strides_bytes = {2, 1};
        ref_.metadata.size_bytes = bytes_.size();
        ref_.metadata.source_device_id = "camera";
        ref_.metadata.frame_sequence = 7;
        ref_.metadata.expires_at = core::SteadyTimePoint{10ms};
    }
    core::Result<ArtifactRef> describe(const core::ArtifactId& id, const core::TaskId& task) const override {
        using Result = core::Result<ArtifactRef>;
        if (task.value != "inspection") return Result::failure({core::ErrorCode::PermissionDenied, "private frame"});
        if (id != ref_.artifact_id) return Result::failure({core::ErrorCode::NotFound, "unknown frame"});
        return Result::success(ref_);
    }
    core::Result<BufferLease> acquire_read_lease(const core::ArtifactId& id, const core::TaskId& task,
                                                core::Deadline deadline) override {
        using Result = core::Result<BufferLease>;
        auto ref = describe(id, task);
        if (!ref.ok()) return Result::failure(ref.error());
        if (deadline.is_expired(core::SteadyTimePoint{1ms})) return Result::failure({core::ErrorCode::Timeout, "expired"});
        BufferLease lease{id, ref_.memory_domain, ref_.metadata, SyncState::Ready, {bytes_.data(), bytes_.size()}, *this};
        ++readers;
        return Result::success(std::move(lease));
    }
    void release_buffer(const core::ArtifactId& id) noexcept override {
        if (id == ref_.artifact_id) {
            ++returns;
            --readers;
        }
    }
private:
    ArtifactRef ref_;
    std::array<std::byte, 4> bytes_{std::byte{17}};
};
}  // namespace

CK_TEST(ArtifactStore, AuthorizedPinsSurviveMovesAndReturnOnce) {
    static_assert(!std::is_copy_constructible_v<BufferLease> && !std::is_copy_assignable_v<BufferLease>);
    static_assert(std::is_nothrow_move_constructible_v<BufferLease> && std::is_nothrow_move_assignable_v<BufferLease>);
    FrameStore fixture;
    IArtifactStore& store = fixture;
    const core::ArtifactId id{"frame/7"};
    const core::TaskId task{"inspection"};
    auto ref = store.describe(id, task);
    CK_ASSERT_TRUE(ref.ok());
    CK_EXPECT_FALSE(ref.value().allow_cloud_upload || ref.value().requires_redaction);
    CK_EXPECT_EQ(ref.value().backpressure, BackpressurePolicy::Reject);
    CK_EXPECT_EQ(ref.value().metadata.frame_sequence, 7u);
    ref.value().metadata.size_bytes = 0;
    const auto denied = store.acquire_read_lease(id, core::TaskId{"other"}, {});
    CK_ASSERT_TRUE(!denied.ok());
    CK_EXPECT_EQ(denied.error().code, core::ErrorCode::PermissionDenied);
    CK_EXPECT_FALSE(store.acquire_read_lease(id, task, core::Deadline::at(core::SteadyTimePoint{})).ok());
    CK_EXPECT_EQ(fixture.readers, 0u);
    {
        auto first = store.acquire_read_lease(id, task, {}).value();
        auto second = store.acquire_read_lease(id, task, {}).value();
        CK_ASSERT_EQ(fixture.readers, 2u);
        BufferLease held{std::move(second)};
        CK_EXPECT_FALSE(second.is_active());
        CK_EXPECT_TRUE(second.read_only_view(core::SteadyTimePoint{}).empty());
        first = std::move(held);
        CK_EXPECT_FALSE(held.is_active());
        CK_EXPECT_EQ(fixture.readers, 1u);
        CK_EXPECT_EQ(fixture.returns, 1u);
        const auto view = first.read_only_view(core::SteadyTimePoint{2ms});
        CK_ASSERT_EQ(view.size(), 4u);
        CK_EXPECT_EQ(view.data()[0], std::byte{17});
        CK_EXPECT_EQ(first.artifact_id(), id);
    }
    CK_EXPECT_EQ(fixture.readers, 0u);
    auto lease = store.acquire_read_lease(id, task, {}).value();
    lease.release();
    lease.release();
    CK_EXPECT_FALSE(lease.is_host_accessible());
    CK_EXPECT_TRUE(lease.read_only_view(core::SteadyTimePoint{}).empty());
    CK_EXPECT_EQ(fixture.returns, 3u);
}

CK_TEST(Telemetry, NestedSpansPreserveCorrelationAndBoundedEmission) {
    using namespace telemetry;
    static_assert(!std::is_convertible_v<TraceId, SpanId>);
    TraceContext root{TraceId{"trace"}, SpanId{"root"}, {}, core::SessionId{"s"}, core::TaskId{"t"},
                      core::StepId{"step"}, core::OperationId{"op"}, core::SteadyTimePoint{1ms}};
    const auto child = root.child_span(SpanId{"child"}, core::SteadyTimePoint{2ms});
    const auto leaf = child.child_span(SpanId{"leaf"}, core::SteadyTimePoint{3ms});
    CK_EXPECT_FALSE(root.parent_span_id);
    CK_EXPECT_EQ(child.parent_span_id, root.span_id);
    CK_EXPECT_EQ(leaf.parent_span_id, child.span_id);
    CK_EXPECT_EQ(leaf.span_id, SpanId{"leaf"});
    CK_EXPECT_EQ(leaf.started_at, core::SteadyTimePoint{3ms});
    CK_EXPECT_EQ(leaf.trace_id, root.trace_id);
    CK_EXPECT_EQ(leaf.session_id, root.session_id);
    CK_EXPECT_EQ(leaf.task_id, root.task_id);
    CK_EXPECT_EQ(leaf.step_id, root.step_id);
    CK_EXPECT_EQ(leaf.operation_id, root.operation_id);

    struct BoundedSink final : ITelemetrySink {
        std::array<TelemetryEventKind, 2> kinds{};
        std::size_t count = 0;
        unsigned dropped = 0;
        void emit(const TelemetryRecord& record) noexcept override {
            if (count < kinds.size()) kinds[count++] = record.kind;
            else ++dropped;
        }
    } fixture;
    ITelemetrySink& sink = fixture;
    TelemetryRecord record;
    static_assert(noexcept(sink.emit(record)));
    record.trace = child;
    record.name = "acquire";
    for (auto kind : {TelemetryEventKind::SpanStart, TelemetryEventKind::ResourceEvent, TelemetryEventKind::SpanEnd}) {
        record.kind = kind;
        sink.emit(record);
    }
    CK_EXPECT_EQ(fixture.count, 2u);
    CK_EXPECT_EQ(fixture.kinds[0], TelemetryEventKind::SpanStart);
    CK_EXPECT_EQ(fixture.kinds[1], TelemetryEventKind::ResourceEvent);
    CK_EXPECT_EQ(fixture.dropped, 1u);
}
