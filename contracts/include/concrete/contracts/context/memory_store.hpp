#pragma once

#include <concrete/contracts/core/ids.hpp>
#include <concrete/contracts/core/result.hpp>
#include <concrete/contracts/core/time.hpp>
#include <concrete/contracts/core/value.hpp>

#include <cstddef>
#include <vector>

namespace concrete::context {

enum class MemoryScope { PrivateSession, UserProfile, DomainShared };
using MemoryId = core::Id<struct MemoryTag>;
using MemoryNamespaceId = core::Id<struct MemoryNamespaceTag>;

struct MemoryRecord {
    MemoryId memory_id;
    MemoryScope scope = MemoryScope::PrivateSession;
    MemoryNamespaceId namespace_id;
    core::Value content;
    std::vector<core::ArtifactId> evidence_artifacts;
    core::SystemTimePoint updated_at{};
};

struct MemoryQuery {
    MemoryScope scope = MemoryScope::PrivateSession;
    MemoryNamespaceId namespace_id;
    std::size_t limit = 64;
};

// Every operation is confined to a host-authorized (scope, namespace).
// PrivateSession namespaces belong to one session. An empty namespace grants no access.
class IMemoryStore {
public:
    virtual ~IMemoryStore() = default;
    virtual core::Result<std::vector<MemoryRecord>> query(const MemoryQuery& query) const = 0;
    virtual core::Result<void> put(MemoryRecord record) = 0;
    virtual core::Result<void> remove(MemoryScope scope, const MemoryNamespaceId& namespace_id,
                                      const MemoryId& memory_id) = 0;
};

}  // namespace concrete::context
