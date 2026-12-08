#pragma once

#include <concrete/contracts/core/ids.hpp>

#include <optional>
#include <string>

namespace concrete::model {

enum class CacheScopeKind { PrivateTask, AuthorizedSession, ProductPublicReadOnly };
using CacheNamespaceId = core::Id<struct CacheNamespaceTag>;

struct CacheScope {
    CacheScopeKind kind = CacheScopeKind::PrivateTask;
    // Issued by the trusted host. Never derive this identity from message text.
    // An empty ID grants no shared namespace.
    CacheNamespaceId namespace_id;
    // Use isolated storage, cold prefill, or reject if isolation cannot be met.
    // Host authorization applies at every scope regardless of this flag.
    bool require_strict_isolation = true;
};

enum class RetentionClass { Default, Ephemeral, Session, HighFrequencyPublic };

struct CacheHint {
    CacheScope scope;
    std::optional<core::SessionId> session_affinity;
    RetentionClass retention = RetentionClass::Default;
    // Optional host fingerprint of weights, quantization, adapter and template.
    // Reuse still requires matching backend state, actual input prefix and scope.
    std::optional<std::string> compatibility_tag;
};

}  // namespace concrete::model
