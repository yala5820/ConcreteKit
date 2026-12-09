#pragma once

namespace concrete::model {
struct Message;
struct ModelToolSet;
}

namespace concrete::modules::model {
// Sibling modules also use model::Message and model::ModelToolSet in their
// public interfaces. Keep those names bound to the same contract in either include order.
using concrete::model::Message;
using concrete::model::ModelToolSet;
namespace detail { class ActiveRequests; }
}  // namespace concrete::modules::model
