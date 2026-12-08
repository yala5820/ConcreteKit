#pragma once

#include <concrete/contracts/data/artifact.hpp>
#include <concrete/contracts/data/byte_span.hpp>

#include <utility>

namespace concrete::data {

class IBufferReleaser {
public:
    virtual ~IBufferReleaser() = default;
    virtual void release_buffer(const core::ArtifactId& artifact_id) noexcept = 0;
};

// The store pins this artifact's backing storage until every reader returns
// its lease after its final access (including async device work). The releaser
// must outlive those leases. Readiness is the provider's fence state at acquisition.
class BufferLease {
public:
    BufferLease() = default;
    BufferLease(core::ArtifactId id, DataMemoryDomain domain, BufferMetadata metadata, SyncState sync,
                ConstByteSpan mapping, IBufferReleaser& releaser) noexcept
        : artifact_id_(std::move(id)), domain_(domain), metadata_(std::move(metadata)),
          sync_(sync), mapping_(mapping), releaser_(&releaser) {}
    ~BufferLease() { release(); }
    BufferLease(const BufferLease&) = delete;
    BufferLease& operator=(const BufferLease&) = delete;
    BufferLease(BufferLease&& other) noexcept { *this = std::move(other); }
    BufferLease& operator=(BufferLease&& other) noexcept {
        if (this != &other) {
            release();
            artifact_id_ = std::move(other.artifact_id_);
            domain_ = other.domain_;
            metadata_ = std::move(other.metadata_);
            sync_ = std::exchange(other.sync_, SyncState::Expired);
            mapping_ = std::exchange(other.mapping_, ConstByteSpan{});
            releaser_ = std::exchange(other.releaser_, nullptr);
        }
        return *this;
    }

    const core::ArtifactId& artifact_id() const & noexcept { return artifact_id_; }
    const core::ArtifactId& artifact_id() const && = delete;
    const BufferMetadata& metadata() const & noexcept { return metadata_; }
    const BufferMetadata& metadata() const && = delete;
    DataMemoryDomain memory_domain() const noexcept { return domain_; }
    SyncState sync_state() const noexcept { return sync_; }
    bool is_active() const noexcept { return releaser_ != nullptr; }
    // A CPU mapping is present. Check readiness and expiry when borrowing it.
    bool is_host_accessible() const noexcept {
        return is_active() && mapping_.data() &&
               (domain_ == DataMemoryDomain::HostMemory || domain_ == DataMemoryDomain::SharedMemory);
    }
    // Borrow at most the declared extent, until expiry or release, whichever comes first.
    ConstByteSpan read_only_view(core::SteadyTimePoint now) const & noexcept {
        if (!is_host_accessible() || sync_ != SyncState::Ready || now >= metadata_.expires_at ||
            metadata_.size_bytes > mapping_.size()) return {};
        return mapping_.subspan(0, static_cast<std::size_t>(metadata_.size_bytes));
    }
    ConstByteSpan read_only_view(core::SteadyTimePoint) const && = delete;
    void release() noexcept {
        mapping_ = {};
        sync_ = SyncState::Expired;
        if (auto* owner = std::exchange(releaser_, nullptr)) owner->release_buffer(artifact_id_);
    }

private:
    core::ArtifactId artifact_id_;
    DataMemoryDomain domain_ = DataMemoryDomain::ExternalHandle;
    BufferMetadata metadata_;
    SyncState sync_ = SyncState::Expired;
    ConstByteSpan mapping_;
    IBufferReleaser* releaser_ = nullptr;
};

}  // namespace concrete::data
