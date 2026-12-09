#include "counter_replay.hpp"

#include <iostream>

int main() {
    using namespace minimal;
    LocalOperator principal;
    auto agent = MinimalAgent::create(principal, counter_replay(true));
    if (!agent.ok()) { std::cerr << agent.error().message << '\n'; return 1; }
    auto& root = *agent.value();
    auto output = std::make_shared<OutputMailbox>();
    api::SubmitTaskRequest request;
    request.session_id.value = "counter-demo";
    request.goal.objective = "Read the counter, increment it once with approval, and report both values.";
    request.budget.inferences = 3;
    auto task = root.engine().submit_task(request, output);
    if (!task.ok()) { std::cerr << task.error().message << '\n'; return 1; }

    const auto& id = task.value().task_id;
    auto prompt = output->wait(id, core::OutputDirectiveKind::ConfirmationPrompt);
    if (!prompt) { std::cerr << "Missing confirmation prompt\n"; return 1; }
    auto approval = principal.submit(root.engine(), *prompt, task.value().goal_revision, true);
    if (!approval.ok()) {
        std::cerr << "Approval failed\n";
        return 1;
    }
    auto final = output->wait(id, core::OutputDirectiveKind::FinalResponse);
    if (!final || !output->wait(id, core::OutputDirectiveKind::TaskFinished)) {
        std::cerr << "Missing final output\n";
        return 1;
    }
    root.shutdown();
    auto state = root.engine().query_task(id);
    auto ram = root.ram();
    if (!state.ok() || state.value().task().state != core::TaskState::Completed ||
        final->payload != core::Value{"Counter read 7 and incremented to 8."} ||
        root.reads() != 1 || root.counter() != 8 || ram.allocated_bytes || ram.unconfirmed_bytes) {
        std::cerr << "Unexpected replay outcome or outstanding resource charge\n";
        return 1;
    }
    std::cout << *final->payload.get_if<std::string>() << " Task completed. RAM used 0 B, unconfirmed 0 B.\n";
    return 0;
}
