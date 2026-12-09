#include <concrete/runtime/pipeline/pipeline_runner.hpp>

#include <set>

namespace concrete::runtime {
using namespace concrete::core;
namespace {
Error invalid(std::string message) { return {ErrorCode::InvalidArgument, std::move(message)}; }

struct Route {
    std::string next;
    std::optional<std::string> on_error;
    Value state;
    std::vector<OperationId> operations;
    std::uint64_t retries;
};
struct Cursor {
    const PipelineDefinition* definition = nullptr;
    GoalRevision goal;
    std::optional<Error> initialization_error;
    std::string step;
    Value state;
    std::optional<Route> pending;
    std::size_t local_turns = 0;
};

}  // namespace

Result<void> PipelineDefinition::validate() const {
    if (pipeline_id.empty() || entry_step_id.empty() || !steps.count(entry_step_id))
        return Result<void>::failure(invalid("Pipeline needs an ID and an existing entry step"));
    for (const auto& step : steps) {
        if (step.first.empty() || !step.second) return Result<void>::failure(invalid("Invalid pipeline step"));
    }
    return Result<void>::success();
}

struct PipelineRunner::Impl : IOperationDispatcher {
    explicit Impl(PipelineDependencies deps)
        : backend(deps.services.dispatcher), select(std::move(deps.select_pipeline)),
          limit(deps.max_consecutive_transitions),
          engine({*this, deps.services.event_sink, deps.services.completion_validator, deps.services.tool_snapshots,
                  std::move(deps.services.hooks), std::move(deps.services.on_output), std::move(deps.services.schedule_timer)},
                 [this](TaskMachine& task, const decision::DecisionInput& input, SteadyTimePoint now) {
                     return decide(task, input, now);
                 }) {
        for (auto& definition : deps.definitions) definitions.emplace(definition.pipeline_id, std::move(definition));
    }

    IOperationDispatcher& backend;
    std::map<std::string, PipelineDefinition> definitions;
    std::function<std::string(const TaskSnapshot&)> select;
    std::size_t limit;
    std::mutex mutex;
    std::map<TaskId, Cursor> cursors;
    LoopCore engine;

    // Nodes stay stable while another strand inserts or erases its own task.
    Cursor& cursor(const TaskId& id) {
        std::lock_guard<std::mutex> lock(mutex);
        return cursors[id];
    }
    DispatchOutcome dispatch(const DispatchRequest& request, IEventSink& sink) override {
        auto out = backend.dispatch(request, sink);
        auto& pending = cursor(request.operation.task_id).pending;
        // A rejected submission can take an explicit error branch on the next turn.
        if (out.status == DispatchStatus::Rejected && pending && pending->on_error) out.recoverable = true;
        if (pending && (out.status == DispatchStatus::Accepted || out.status == DispatchStatus::CompletedSynchronously))
            pending->operations.push_back(request.operation.operation_id);
        return out;
    }
    void cancel_operation(const OperationId& id) noexcept override { backend.cancel_operation(id); }

    bool move_to(TaskMachine& task, Cursor& c, std::string step, Value state, std::optional<PlanRevision> prior) {
        const auto next = prior.value_or(PlanRevision{}).next();
        if (!next) return false;
        c.step = std::move(step);
        c.state = std::move(state);
        task.set_plan_revision(*next);
        task.set_fact("pipeline.id", c.definition->pipeline_id);
        task.set_fact("pipeline.step", c.step);
        task.set_fact("pipeline.branch_state", c.state);
        return true;
    }

    void initialize(TaskMachine& task, SteadyTimePoint now) {
        const auto snap = task.snapshot(now);
        auto& c = cursor(snap.task().task_id);
        if (c.goal == snap.task().goal_revision) return;
        c = {};
        c.goal = snap.task().goal_revision;
        const auto id = select ? select(snap) : definitions.begin()->first;
        const auto found = definitions.find(id);
        if (found == definitions.end()) {
            c.initialization_error = Error{ErrorCode::NotFound, "Selected pipeline is not registered"};
        } else {
            c.definition = &found->second;
            if (!move_to(task, c, c.definition->entry_step_id, {}, snap.task().plan_revision))
                c.initialization_error = Error{ErrorCode::BudgetExhausted, "Pipeline revision space exhausted"};
        }
    }

    Result<DriverStep> decide(TaskMachine& task, const decision::DecisionInput& in, SteadyTimePoint now) {
        using R = Result<DriverStep>;
        const auto& original = in.task.task();
        auto& c = cursor(original.task_id);
        auto decision = [&](Decision::Proposal proposal) {
            const auto live = task.snapshot(now);
            return R::success(Decision{StepId{c.step}, original.goal_revision, live.task().plan_revision,
                                       {}, std::move(proposal)});
        };
        auto fail = [&](Error error) { return decision(FailProposal{std::move(error)}); };
        const Error exhausted{ErrorCode::BudgetExhausted, "Pipeline transition budget exhausted"};
        if (c.goal != original.goal_revision) return R::failure({ErrorCode::StaleDecision, "Pipeline goal changed"});
        if (c.initialization_error) return fail(*c.initialization_error);
        auto known = [&](const std::string& step) { return c.definition->steps.count(step) != 0; };
        if (c.pending) {
            auto route = std::move(*c.pending);
            c.pending.reset();
            std::optional<Error> failure;
            if (original.usage.retries != route.retries)
                failure = Error{ErrorCode::GuardRejected, "Pipeline proposal rejected"};
            // Reconciliation for an older step may be the last observation.
            // Only the operations actually dispatched by this step select its branch.
            for (const auto& id : route.operations) {
                const auto* tracked = task.operations().find(id);
                if (!tracked || !tracked->terminal_observation) return fail({ErrorCode::InternalError, "Missing step receipt"});
                const auto& obs = *tracked->terminal_observation;
                if (obs.status != OperationStatus::Succeeded) {
                    failure = obs.error.value_or(Error{is_outcome_certain(obs.status) ? ErrorCode::BackendError :
                        ErrorCode::OutcomeUnknown, "Pipeline operation did not succeed"});
                    break;
                }
            }
            if (failure && !route.on_error) return fail(*failure);
            if (!move_to(task, c, failure ? *route.on_error : route.next, std::move(route.state), original.plan_revision))
                return fail(exhausted);
        }
        // Retain effective constraints supplied by before_decision along with
        // the progress that was just committed on this strand.
        Task view = original;
        const auto progress = task.snapshot(now);
        view.plan_revision = progress.task().plan_revision;
        view.facts = progress.task().facts;
        const TaskSnapshot snap{view};
        auto action = c.definition->steps.at(c.step)({snap, c.definition->pipeline_id, c.step, in.last_observation,
            in.last_tool_result, in.model_response, in.tools, c.state});
        const auto live = task.snapshot(now);
        if (live.task().goal_revision != original.goal_revision)
            return R::failure({ErrorCode::StaleDecision, "Goal changed during pipeline step"});
        if (auto* p = std::get_if<TransitionTo>(&action)) {
            if (!known(p->next_step_id)) return fail(invalid("Unknown transition target"));
            if (!original.budget.steps && ++c.local_turns > limit) return fail(exhausted);
            const auto previous = c.step;
            const bool changed = c.state != p->updated_state;
            if (!move_to(task, c, std::move(p->next_step_id), std::move(p->updated_state), snap.task().plan_revision))
                return fail(exhausted);
            return R::success(YieldStep{changed ? "transition/" + std::to_string(snap.task().plan_revision->value()) : "transition/" + previous});
        }
        c.local_turns = 0;
        if (auto* p = std::get_if<SubmitOperation>(&action)) {
            if (!known(p->next_step_id) || (p->on_error_step_id && !known(*p->on_error_step_id)) ||
                std::holds_alternative<CompleteProposal>(p->proposal) || std::holds_alternative<FailProposal>(p->proposal))
                return fail(invalid("Invalid operation or continuation step"));
            auto result = decision(std::move(p->proposal));
            c.pending = Route{std::move(p->next_step_id), std::move(p->on_error_step_id), std::move(p->updated_state),
                              {}, original.usage.retries};
            return result;
        }
        if (auto* p = std::get_if<Complete>(&action)) {
            if (p->on_needs_more_work_step_id && !known(*p->on_needs_more_work_step_id))
                return fail(invalid("Unknown completion recovery step"));
            c.pending = Route{c.step, p->on_needs_more_work_step_id.value_or(c.step), c.state,
                              {}, original.usage.retries};
            return decision(std::move(p->proposal));
        }
        return fail(std::move(std::get<Fail>(action).error));
    }
};

Result<std::unique_ptr<PipelineRunner>> PipelineRunner::create(PipelineDependencies deps) {
    using R = Result<std::unique_ptr<PipelineRunner>>;
    if (deps.definitions.empty() || (!deps.select_pipeline && deps.definitions.size() != 1) ||
        !deps.max_consecutive_transitions) return R::failure(invalid("Invalid pipeline configuration"));
    std::set<std::string> ids;
    for (const auto& def : deps.definitions) {
        auto valid = def.validate();
        if (!valid.ok()) return R::failure(valid.error());
        if (!ids.insert(def.pipeline_id).second) return R::failure(invalid("Duplicate pipeline ID"));
    }
    return R::success(std::unique_ptr<PipelineRunner>(new PipelineRunner(std::move(deps))));
}
PipelineRunner::PipelineRunner(PipelineDependencies deps) : impl_(std::make_unique<Impl>(std::move(deps))) {}
PipelineRunner::~PipelineRunner() = default;
void PipelineRunner::on_task_event(TaskMachine& task, const Event& event, SteadyTimePoint now) {
    on_scheduled_event(task, event, now, task.cancel_token());
}
void PipelineRunner::on_scheduled_event(TaskMachine& task, const Event& event, SteadyTimePoint now, const CancelToken& token) {
    if (task.state() == TaskState::Running && task.allow_advance(now).allowed) impl_->initialize(task, now);
    impl_->engine.on_scheduled_event(task, event, now, token);
    if (is_terminal(task.state())) {
        const auto snap = task.snapshot(now);
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->cursors.erase(snap.task().task_id);
    }
}
bool PipelineRunner::submit_confirmation(const TaskId& task, const EventId& prompt, const OperationId& op,
                                         tool::ConfirmationRecord record) {
    return impl_->engine.submit_confirmation(task, prompt, op, std::move(record));
}
}  // namespace concrete::runtime
