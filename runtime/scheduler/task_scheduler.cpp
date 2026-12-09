#include <concrete/runtime/scheduler/task_scheduler.hpp>

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <limits>
#include <map>
#include <mutex>
#include <thread>
#include <utility>

namespace concrete::runtime {
using namespace concrete::core;

namespace {
Error closed_error() { return {ErrorCode::ResourceUnavailable, "Scheduler is closed"}; }
Error missing_task() { return {ErrorCode::NotFound, "Task is not registered"}; }

Event addressed(EventKind kind, const TaskId& id) {
    Event event;
    event.kind = kind;
    event.task_id = id;
    event.source = EventSource::Runtime;
    return event;
}

SubtaskOutcome outcome_of(const Task& task) {
    return {task.task_id, task.state, task.terminal_error, task.cancel_reason, task.last_observation};
}
}  // namespace

struct TaskScheduler::State : std::enable_shared_from_this<State> {
    struct Message {
        Event event;
        std::optional<GoalRevision> join_revision{};
        bool join_succeeded = false;
    };
    struct Slot {
        Slot(TaskMachine task, ITaskDriver& driver, CancelSource signal, SteadyTimePoint created)
            : machine(std::move(task)), driver(driver), signal(std::move(signal)), created(created),
              published(machine.snapshot(created)), token(machine.cancel_token()) {}
        TaskMachine machine;
        ITaskDriver& driver;
        CancelSource signal;
        SteadyTimePoint created;
        TaskSnapshot published;
        CancelToken token;
        std::thread::id owner;
        std::deque<Message> mailbox;
        std::vector<Slot*> children;
        bool cancel_pending = false;
    };
    static Result<std::unique_ptr<Slot>> make_slot(TaskCreateParams params, ITaskDriver& driver) {
        using R = Result<std::unique_ptr<Slot>>;
        const auto created = params.created_at;
        CancelSource signal{params.parent_cancel.value_or(CancelToken{})};
        params.parent_cancel = signal.token();
        auto machine = TaskMachine::create(std::move(params));
        if (!machine.ok()) return R::failure(machine.error());
        return R::success(std::make_unique<Slot>(std::move(machine).value(), driver, std::move(signal), created));
    }
    using Lock = std::unique_lock<std::mutex>;
    using TimerKey = std::pair<SteadyTimePoint, TimerId>;

    State(IExecutor& executor, SchedulerOptions options) : executor(executor), options(std::move(options)) {}
    IExecutor& executor;
    SchedulerOptions options;
    std::mutex mutex;
    std::condition_variable changed;
    std::condition_variable timer_changed;
    std::map<TaskId, std::unique_ptr<Slot>> slots;
    std::map<TaskPriority, std::deque<Slot*>, std::greater<TaskPriority>> ready;
    SubtaskJoinTracker joins;
    std::map<TimerKey, Event> timers;
    std::map<TimerId, TimerKey> timer_ids;
    TimerId last_timer = 0;
    std::thread timer_thread;
    std::once_flag timer_joined;
    bool closed = false;
    std::size_t active = 0;
    std::size_t posting = 0;
    static thread_local State* driving;

    Slot* find(const TaskId& id) {
        auto it = slots.find(id);
        return it == slots.end() ? nullptr : it->second.get();
    }

    // Obtain synchronous access at a turn boundary. The owning callback may
    // enter directly. A driver never waits for another driver's strand.
    Result<void> access(Lock& lock, Slot& slot) {
        auto accessible = [&] { return slot.owner == std::thread::id{} || slot.owner == std::this_thread::get_id(); };
        if (!accessible() && driving) {
            return Result<void>::failure({ErrorCode::ResourceUnavailable, "Target task is executing another turn", {}, true});
        }
        changed.wait(lock, [&] { return closed || accessible(); });
        if (closed) return Result<void>::failure(closed_error());
        return Result<void>::success();
    }

    // Tickets are interchangeable: a worker always claims the highest priority
    // ready task when it actually starts. An early worker waits for admission
    // to finish publishing. No lock is held across the injected executor call.
    bool ticket(Lock& lock) {
        auto weak = weak_from_this();
        ++posting;
        lock.unlock();
        const bool ok = executor.post([weak] {
            if (auto self = weak.lock()) self->run_one(true);
        });
        lock.lock();
        --posting;
        changed.notify_all();
        return ok;
    }

    void make_ready(Slot& slot) {
        ready[slot.published.task().priority].push_back(&slot);
        changed.notify_all();
    }

    bool idle(const Slot& slot) const { return slot.owner == std::thread::id{} && slot.mailbox.empty(); }

    void push(Slot& slot, Message message) {
        if (idle(slot)) make_ready(slot);
        slot.mailbox.push_back(std::move(message));
    }

    // Internal notifications are already committed state changes. If the
    // borrowed executor closes early they remain ready for shutdown to drain.
    void notify(Slot& slot, Message message, std::size_t& tickets) {
        if (idle(slot)) ++tickets;
        push(slot, std::move(message));
    }

    void wake_workers(Lock& lock, std::size_t count) {
        for (std::size_t i = 0; i < count && !closed; ++i) ticket(lock);
    }

    bool post(Event event) {
        Lock lock(mutex);
        if (!event.task_id || closed) return false;
        auto* slot = find(*event.task_id);
        if (!slot) return false;
        if (idle(*slot) && !ticket(lock)) return false;
        if (closed) return false;
        push(*slot, {std::move(event)});
        return true;
    }

    void cancel_tree(Slot& root, CancelReason reason, std::size_t& tickets) {
        std::vector<Slot*> pending{&root};
        while (!pending.empty()) {
            auto* slot = pending.back();
            pending.pop_back();
            if (slot->cancel_pending) continue;  // Its subtree was already signalled in the same transaction.
            // A terminal intermediate child can still have live descendants.
            pending.insert(pending.end(), slot->children.begin(), slot->children.end());
            if (is_terminal(slot->published.task().state)) continue;
            slot->cancel_pending = true;
            slot->signal.cancel(slot == &root ? reason : CancelReason::ParentCancelled);
            auto request = addressed(EventKind::CancelRequested, slot->published.task().task_id);
            request.payload = static_cast<int>(*slot->signal.token().reason());
            notify(*slot, {std::move(request)}, tickets);
        }
    }

    void resolved(SubtaskJoinResult result, std::size_t& tickets) {
        // Registration may race the completion of several children. Include
        // already published outcomes when replaying them into a new group.
        std::vector<TaskId> active_children;
        for (const auto& id : result.children_to_cancel) {
            auto& child = *find(id);
            if (is_terminal(child.published.task().state)) {
                result.outcomes.push_back(outcome_of(child.published.task()));
            } else {
                active_children.push_back(id);
                cancel_tree(child, CancelReason::ParentCancelled, tickets);
            }
        }
        result.children_to_cancel = std::move(active_children);
        auto event = addressed(EventKind::SubtaskCompleted, result.parent_task_id);
        event.source = EventSource::Subtask;
        event.operation_id = result.delegate_operation_id;
        event.payload = result.to_value();
        notify(*find(result.parent_task_id), {std::move(event), result.parent_goal_revision, result.succeeded}, tickets);
    }

    void dispatch(Slot& slot, const Message& message, SteadyTimePoint now) {
        auto& machine = slot.machine;
        const auto& event = message.event;
        Result<EventApplyResult> applied = Result<EventApplyResult>::success({});
        if (message.join_revision) {
            // A prepared Delegate is an operation too. Apply its receipt once,
            // preserving late evidence even when the parent changed goals.
            const auto* op = machine.operations().find(*event.operation_id);
            if (op) {
                Event receipt = event;
                receipt.kind = EventKind::OperationCompleted;
                Observation obs;
                obs.operation_id = *event.operation_id;
                obs.task_id = *event.task_id;
                obs.step_id = op->operation.step_id;
                obs.goal_revision = *message.join_revision;
                obs.status = message.join_succeeded ? OperationStatus::Succeeded : OperationStatus::Failed;
                obs.output = std::get<Value>(event.payload);
                obs.observed_at = std::chrono::system_clock::now();
                receipt.payload = std::move(obs);
                applied = machine.apply_event(receipt, now);
            } else {
                const auto snapshot = machine.snapshot(now);
                if (snapshot.task().goal_revision != *message.join_revision) return;
                applied = machine.apply_event(event, now);
            }
        } else {
            applied = machine.apply_event(event, now);
        }
        if (!applied.ok()) return;
        const bool terminal_transition = applied.value().state_changed && is_terminal(machine.state());
        const bool wants_terminal = slot.driver.wants_terminal_event();
        const bool runnable = applied.value().can_advance && (wants_terminal || !slot.token.is_cancelled());
        if (runnable || (terminal_transition && wants_terminal)) {
            slot.driver.on_scheduled_event(machine, event, now, slot.signal.token());
        }
    }

    bool run_one(bool executor_turn) {
        Lock lock(mutex);
        if (executor_turn) {
            changed.wait(lock, [&] { return closed || !ready.empty() || posting == 0; });
            if (closed) return false;
        } else if (active) {
            return false;
        }
        if (ready.empty()) return false;
        auto queue = ready.begin();
        Slot& slot = *queue->second.front();
        queue->second.pop_front();
        if (queue->second.empty()) ready.erase(queue);
        auto message = std::move(slot.mailbox.front());
        slot.mailbox.pop_front();
        slot.owner = std::this_thread::get_id();
        ++active;
        lock.unlock();

        auto* previous = driving;
        driving = this;
        const auto now = options.now();
        dispatch(slot, message, now);
        auto snapshot = slot.machine.snapshot(now);
        driving = previous;

        lock.lock();
        const bool terminal = is_terminal(snapshot.task().state) && !is_terminal(slot.published.task().state);
        slot.published = std::move(snapshot);
        std::size_t tickets = 0;
        if (terminal) {
            if (slot.published.task().state == TaskState::Cancelled && !slot.cancel_pending) {
                for (auto* child : slot.children) cancel_tree(*child, CancelReason::ParentCancelled, tickets);
            }
            if (auto result = joins.on_child_terminal(outcome_of(slot.published.task()))) resolved(std::move(*result), tickets);
        }
        slot.owner = {};
        if (!slot.mailbox.empty()) {
            make_ready(slot);
            ++tickets;
        }
        wake_workers(lock, tickets);
        --active;
        changed.notify_all();
        return true;
    }

    void fire_due(Lock& lock, SteadyTimePoint now) {
        std::size_t tickets = 0;
        while (!timers.empty() && timers.begin()->first.first <= now) {
            auto it = timers.begin();
            auto* slot = find(*it->second.task_id);
            notify(*slot, {std::move(it->second)}, tickets);
            timer_ids.erase(it->first.second);
            timers.erase(it);
        }
        wake_workers(lock, tickets);
    }

    void timer_loop() {
        Lock lock(mutex);
        while (!closed) {
            if (timers.empty()) {
                timer_changed.wait(lock);
                continue;
            }
            lock.unlock();
            const auto real_now = std::chrono::steady_clock::now();
            const auto now = options.now();
            lock.lock();
            if (closed || timers.empty()) continue;
            const auto next = timers.begin()->first.first;
            if (next <= now) {
                fire_due(lock, now);
                continue;
            }
            const auto delay = *Deadline::at(next).remaining(now);
            const auto until = real_now > SteadyTimePoint::max() - delay ? SteadyTimePoint::max() : real_now + delay;
            timer_changed.wait_until(lock, until);
        }
    }
};

thread_local TaskScheduler::State* TaskScheduler::State::driving = nullptr;

TaskScheduler::TaskScheduler(IExecutor& executor, SchedulerOptions options)
    : state_(std::make_shared<State>(executor, std::move(options))) {
    if (state_->options.background_timers) {
        state_->timer_thread = std::thread([state = state_] { state->timer_loop(); });
    }
}

TaskScheduler::~TaskScheduler() { shutdown(); }
bool TaskScheduler::post_event(Event event) noexcept { return state_->post(std::move(event)); }

Result<TaskId> TaskScheduler::register_task(TaskCreateParams params, ITaskDriver& driver) {
    using R = Result<TaskId>;
    auto& s = *state_;
    const auto now = s.options.now();
    State::Lock lock(s.mutex);
    if (s.closed) return R::failure(closed_error());
    if (params.task_id.value.empty()) return R::failure({ErrorCode::InvalidArgument, "Missing task ID"});
    State::Slot* parent = nullptr;
    if (params.parent_task_id) {
        parent = s.find(*params.parent_task_id);
        if (!parent) return R::failure(missing_task());
        auto access = s.access(lock, *parent);
        if (!access.ok()) return R::failure(access.error());
        if (is_terminal(parent->machine.state()) || parent->token.is_cancelled()) {
            return R::failure({ErrorCode::IllegalStateTransition, "Parent task has finished or is cancelling"});
        }
        params.parent_cancel = parent->token;
    }
    auto id = params.task_id;
    if (s.find(id)) return R::failure({ErrorCode::InvalidArgument, "Duplicate task ID"});
    auto made = State::make_slot(std::move(params), driver);
    if (!made.ok()) return R::failure(made.error());
    auto slot = std::move(made).value();
    if (parent) {
        parent->children.push_back(slot.get());
        parent->machine.record_subtask_spawned();
        if (parent->owner == std::thread::id{}) parent->published = parent->machine.snapshot(now);
    }
    s.slots.emplace(id, std::move(slot));
    return R::success(std::move(id));
}

namespace {
template<class T> void cap(std::optional<T>& value, const std::optional<T>& ceiling) {
    if (ceiling && (!value || *ceiling < *value)) value = ceiling;
}
TaskBudget child_budget(TaskBudget requested, TaskBudget remaining) {
    if (remaining.delegation_depth) --*remaining.delegation_depth;
    for (auto member : {&TaskBudget::steps, &TaskBudget::inferences, &TaskBudget::input_tokens,
                        &TaskBudget::output_tokens, &TaskBudget::total_tokens, &TaskBudget::retries,
                        &TaskBudget::subtasks, &TaskBudget::delegation_depth}) {
        cap(requested.*member, remaining.*member);
    }
    cap(requested.total_time, remaining.total_time);
    return requested;
}
}

Result<void> TaskScheduler::submit_tasks(std::vector<TaskSubmission> submissions, std::optional<DelegationGroup> group) {
    using R = Result<void>;
    if (submissions.empty() || (!group && submissions.size() != 1))
        return R::failure({ErrorCode::InvalidArgument, "Expected a root task or a nonempty delegation group"});
    auto& s = *state_;
    const auto now = s.options.now();
    State::Lock lock(s.mutex);
    if (s.closed) return R::failure(closed_error());
    // Reserve a worker before committing anything. ticket releases and reacquires
    // the lock. All validation and publication below form a single transaction.
    if (!s.ticket(lock) || s.closed) return R::failure(closed_error());
    State::Slot* parent = nullptr;
    std::optional<TaskSnapshot> live;
    std::optional<telemetry::TraceContext> parent_trace;
    if (group) {
        parent = s.find(group->parent);
        if (!parent) return R::failure(missing_task());
        if (parent->owner != std::thread::id{} && parent->owner != std::this_thread::get_id())
            return R::failure({ErrorCode::ResourceUnavailable, "Parent strand is busy", {}, true});
        live = parent->machine.snapshot(now);
        if (live->task().state != TaskState::Running || parent->token.is_cancelled())
            return R::failure({ErrorCode::IllegalStateTransition, "Delegation requires a running parent"});
        if (live->task().goal_revision != group->revision)
            return R::failure({ErrorCode::VersionMismatch, "Delegation goal has changed"});
        const auto* op = parent->machine.operations().find(group->operation);
        if (!op || op->operation.kind != OperationKind::Delegate || op->has_terminal_receipt() ||
            op->operation.goal_revision != group->revision)
            return R::failure({ErrorCode::InvalidArgument, "Expected a current delegate operation"});
        parent_trace = parent->machine.operation_trace(op->operation, now);
        const auto& remaining = live->remaining_budget();
        if ((remaining.delegation_depth && !*remaining.delegation_depth) ||
            (remaining.subtasks && submissions.size() > *remaining.subtasks))
            return R::failure({ErrorCode::BudgetExhausted, "Parent delegation budget exhausted"});
        auto check = parent->machine.allow_advance(now);
        if (!check.allowed) return R::failure(*check.stop_error);
    }
    std::map<TaskId, std::unique_ptr<State::Slot>> staged;
    std::vector<TaskId> ids;
    for (auto& submission : submissions) {
        auto& p = submission.params;
        const auto id = p.task_id;
        if (s.find(id) || staged.count(id) || p.parent_task_id)
            return R::failure({ErrorCode::InvalidArgument, "Duplicate task or conflicting parent"});
        if (parent) {
            p.parent_task_id = group->parent;
            p.parent_cancel = parent->token;
            p.trace = parent_trace;
            p.session_id = live->task().session_id;
            p.allow_cloud_upload = live->task().allow_cloud_upload;
            p.deadline = live->task().deadline;
            p.budget = child_budget(p.budget, live->remaining_budget());
        }
        auto slot = State::make_slot(std::move(p), submission.driver);
        if (!slot.ok()) return R::failure(slot.error());
        staged.emplace(id, std::move(slot).value());
        ids.push_back(id);
    }
    if (group) {
        auto joined = s.joins.register_group(group->parent, group->revision, group->operation, group->policy, ids);
        if (!joined.ok()) return joined;
    }
    s.slots.merge(staged);
    for (const auto& id : ids) {
        auto* slot = s.find(id);
        if (parent) {
            parent->children.push_back(slot);
            parent->machine.record_subtask_spawned();
        }
        s.push(*slot, {addressed(EventKind::TaskSubmitted, id)});
    }
    if (parent && parent->owner == std::thread::id{}) parent->published = parent->machine.snapshot(now);
    s.wake_workers(lock, ids.size() - 1);
    return R::success();
}

Result<void> TaskScheduler::register_subtask_group(const TaskId& parent_id, const OperationId& delegate_op_id,
        JoinPolicy policy, std::vector<TaskId> children) {
    using R = Result<void>;
    auto& s = *state_;
    const auto now = s.options.now();
    State::Lock lock(s.mutex);
    auto* parent = s.find(parent_id);
    if (!parent) return R::failure(missing_task());
    auto access = s.access(lock, *parent);
    if (!access.ok()) return access;
    if (is_terminal(parent->machine.state()) || parent->token.is_cancelled()) {
        return R::failure({ErrorCode::IllegalStateTransition, "Parent task has finished or is cancelling"});
    }
    const auto snapshot = parent->machine.snapshot(now);
    const auto revision = snapshot.task().goal_revision;
    if (const auto* op = parent->machine.operations().find(delegate_op_id)) {
        if (op->operation.kind != OperationKind::Delegate || op->has_terminal_receipt() ||
            op->operation.goal_revision != revision) {
            return R::failure({ErrorCode::InvalidArgument, "Expected a current, in-flight Delegate operation"});
        }
    }
    for (const auto& id : children) {
        auto* child = s.find(id);
        if (!child) return R::failure(missing_task());
        if (child->published.task().parent_task_id != parent_id) {
            return R::failure({ErrorCode::InvalidArgument, "Child is not delegated by this parent"});
        }
    }
    auto registered = s.joins.register_group(parent_id, revision, delegate_op_id, policy, children);
    if (!registered.ok()) return registered;
    std::size_t tickets = 0;
    for (const auto& id : children) {
        const auto& task = s.find(id)->published.task();
        if (is_terminal(task.state)) {
            if (auto result = s.joins.on_child_terminal(outcome_of(task))) s.resolved(std::move(*result), tickets);
        }
    }
    s.wake_workers(lock, tickets);
    return R::success();
}

Result<GoalRevision> TaskScheduler::update_goal(const TaskId& id, TaskGoal goal, std::optional<GoalRevision> expected) {
    using R = Result<GoalRevision>;
    auto& s = *state_;
    const auto now = s.options.now();
    State::Lock lock(s.mutex);
    auto* slot = s.find(id);
    if (!slot) return R::failure(missing_task());
    auto access = s.access(lock, *slot);
    if (!access.ok()) return R::failure(access.error());
    if (slot->cancel_pending) return R::failure({ErrorCode::Cancelled, "Task cancellation requested"});
    auto revision = slot->machine.update_goal(std::move(goal), expected, now);
    if (revision.ok()) {
        // The owner publishes all changes together at the end of its turn.
        if (slot->owner == std::thread::id{}) slot->published = slot->machine.snapshot(now);
        std::size_t tickets = 0;
        s.notify(*slot, {addressed(EventKind::GoalUpdated, id)}, tickets);
        s.wake_workers(lock, tickets);
    }
    return revision;
}

Result<void> TaskScheduler::cancel_task(const TaskId& id, CancelReason reason) {
    auto& s = *state_;
    State::Lock lock(s.mutex);
    if (s.closed) return Result<void>::failure(closed_error());
    if (reason < CancelReason::UserRequested || reason > CancelReason::SystemShutdown) {
        return Result<void>::failure({ErrorCode::InvalidArgument, "Invalid cancel reason"});
    }
    auto* slot = s.find(id);
    if (!slot) return Result<void>::failure(missing_task());
    if (is_terminal(slot->published.task().state)) {
        return Result<void>::failure({ErrorCode::IllegalStateTransition, "Task is terminal"});
    }
    std::size_t tickets = 0;
    s.cancel_tree(*slot, reason, tickets);
    s.wake_workers(lock, tickets);
    return Result<void>::success();
}

Result<TaskSnapshot> TaskScheduler::query_task(const TaskId& id) const {
    auto& s = *state_;
    const auto now = s.options.now();
    State::Lock lock(s.mutex);
    auto* slot = s.find(id);
    if (!slot) return Result<TaskSnapshot>::failure(missing_task());
    if (slot->owner == std::thread::id{} || slot->owner == std::this_thread::get_id()) {
        return Result<TaskSnapshot>::success(slot->machine.snapshot(now));
    }
    Task copy = slot->published.task();
    if (!is_terminal(copy.state)) {
        copy.usage.elapsed = std::max(copy.usage.elapsed, *Deadline::at(now).remaining(slot->created));
    }
    return Result<TaskSnapshot>::success(TaskSnapshot{copy});
}

Result<TimerId> TaskScheduler::schedule_timer(const TaskId& id, SteadyTimePoint fire_at, Event event) {
    using R = Result<TimerId>;
    auto& s = *state_;
    State::Lock lock(s.mutex);
    if (s.closed) return R::failure(closed_error());
    if (!s.find(id)) return R::failure(missing_task());
    if (event.task_id && *event.task_id != id) return R::failure({ErrorCode::InvalidArgument, "Timer task ID mismatch"});
    if (s.last_timer == std::numeric_limits<TimerId>::max()) {
        return R::failure({ErrorCode::ResourceUnavailable, "Timer IDs exhausted"});
    }
    event.task_id = id;
    event.source = EventSource::Timer;
    const State::TimerKey key{fire_at, ++s.last_timer};
    s.timers.emplace(key, std::move(event));
    s.timer_ids.emplace(key.second, key);
    s.timer_changed.notify_one();
    return R::success(key.second);
}

bool TaskScheduler::cancel_timer(TimerId id) noexcept {
    auto& s = *state_;
    State::Lock lock(s.mutex);
    auto it = s.timer_ids.find(id);
    if (it == s.timer_ids.end()) return false;
    s.timers.erase(it->second);
    s.timer_ids.erase(it);
    s.timer_changed.notify_one();
    return true;
}

void TaskScheduler::poll_timers(SteadyTimePoint now) {
    State::Lock lock(state_->mutex);
    if (!state_->closed) state_->fire_due(lock, now);
}

void TaskScheduler::shutdown() noexcept { (void)stop({}); }
bool TaskScheduler::shutdown(CancelReason reason) noexcept { return stop(reason); }

bool TaskScheduler::stop(std::optional<CancelReason> reason) noexcept {
    auto& s = *state_;
    {
        State::Lock lock(s.mutex);
        if (reason) {
            std::size_t tickets = 0;
            for (auto& item : s.slots)
                if (!item.second->published.task().parent_task_id) s.cancel_tree(*item.second, *reason, tickets);
        }
        s.closed = true;
        s.timers.clear();
        s.timer_ids.clear();
        s.timer_changed.notify_one();
        s.changed.notify_all();
    }
    if (State::driving) return false;
    std::call_once(s.timer_joined, [&] {
        if (s.timer_thread.joinable()) s.timer_thread.join();
    });
    State::Lock lock(s.mutex);
    for (;;) {
        // Finish running turns first. Concurrent shutdown callers must not
        // introduce parallel callbacks into a single-thread host during drain.
        s.changed.wait(lock, [&] { return !s.active && (!s.ready.empty() || !s.posting); });
        if (s.ready.empty()) return true;
        lock.unlock();
        s.run_one(false);
        lock.lock();
    }
}

}  // namespace concrete::runtime
