#include <concrete/runtime/scheduler/subtask_join.hpp>

#include <set>
#include <string>

namespace concrete::runtime {
using namespace concrete::core;

Value SubtaskJoinResult::to_value() const {
    Value::Array results;
    for (const auto& outcome : outcomes) {
        Value::Object item{{"child_task_id", outcome.child_task_id.value},
                           {"final_state", static_cast<int>(outcome.final_state)}};
        if (const auto& error = outcome.terminal_error) {
            Value::Object detail{{"code", static_cast<int>(error->code)}, {"message", error->message},
                                 {"retryable", error->retryable}};
            if (error->source) detail.emplace("source", *error->source);
            item.emplace("terminal_error", std::move(detail));
        }
        if (outcome.cancel_reason) item.emplace("cancel_reason", static_cast<int>(*outcome.cancel_reason));
        if (const auto& obs = outcome.last_observation) {
            item.emplace("last_observation", Value::Object{{"operation_id", obs->operation_id.value},
                {"goal_revision", std::to_string(obs->goal_revision.value())}, {"step_id", obs->step_id.value},
                {"status", static_cast<int>(obs->status)}, {"summary", obs->summary}, {"is_late", obs->is_late}});
        }
        results.emplace_back(std::move(item));
    }
    Value::Array cancel;
    for (const auto& child : children_to_cancel) cancel.emplace_back(child.value);
    return Value::Object{{"delegate_operation_id", delegate_operation_id.value}, {"parent_task_id", parent_task_id.value},
        {"parent_goal_revision", std::to_string(parent_goal_revision.value())}, {"policy", static_cast<int>(policy)},
        {"succeeded", succeeded}, {"outcomes", std::move(results)}, {"children_to_cancel", std::move(cancel)}};
}

Result<void> SubtaskJoinTracker::register_group(TaskId parent, GoalRevision revision, OperationId op,
                                               JoinPolicy policy, std::vector<TaskId> children) {
    Key key{parent, op};
    if (parent.value.empty() || op.value.empty() || children.empty() || groups_.count(key)) {
        return Result<void>::failure({ErrorCode::InvalidArgument, "Invalid or duplicate delegation group"});
    }
    std::set<TaskId> unique;
    for (const auto& id : children) {
        if (id.value.empty() || id == parent || membership_.count(id) || !unique.insert(id).second) {
            return Result<void>::failure({ErrorCode::InvalidArgument, "Invalid or already delegated child"});
        }
    }
    for (const auto& id : children) membership_.emplace(id, key);
    groups_.emplace(std::move(key), Group{revision, policy, std::move(children), {}});
    return Result<void>::success();
}

std::optional<SubtaskJoinResult> SubtaskJoinTracker::on_child_terminal(const SubtaskOutcome& outcome) {
    auto member = membership_.find(outcome.child_task_id);
    if (member == membership_.end() || !is_terminal(outcome.final_state)) return {};
    const auto& key = member->second;
    auto& group = groups_.find(key)->second;
    if (!group.outcomes.emplace(outcome.child_task_id, outcome).second || group.resolved) return {};
    const bool success = outcome.final_state == TaskState::Completed;
    if (success) ++group.successes;
    const bool all_done = group.outcomes.size() == group.children.size();
    if (!all_done && !(group.policy == JoinPolicy::Any && success) && !(group.policy == JoinPolicy::All && !success)) {
        return {};
    }
    group.resolved = true;
    bool succeeded = group.policy == JoinPolicy::All ? group.successes == group.children.size() : group.successes > 0;
    SubtaskJoinResult result{key.second, key.first, group.revision, group.policy, succeeded, {}, {}};
    for (const auto& child : group.children) {
        auto it = group.outcomes.find(child);
        if (it == group.outcomes.end()) result.children_to_cancel.push_back(child);
        else result.outcomes.push_back(it->second);
    }
    return result;
}

std::vector<TaskId> SubtaskJoinTracker::active_children_of(const TaskId& parent) const {
    std::vector<TaskId> children;
    auto it = groups_.lower_bound({parent, OperationId{}});
    for (; it != groups_.end() && it->first.first == parent; ++it) {
        for (const auto& id : it->second.children) {
            if (!it->second.outcomes.count(id)) children.push_back(id);
        }
    }
    return children;
}

}  // namespace concrete::runtime
