#pragma once

#include <concrete/api/agent_engine.hpp>
#include <concrete/contracts/decision/hooks.hpp>
#include <concrete/contracts/resource/monitor.hpp>
#include <concrete/contracts/session/event_log.hpp>
#include <concrete/modules/model/replay_model_provider.hpp>

#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>

namespace minimal {
using namespace concrete;

// The host owns this capability. Only decisions recorded on the instance
// injected at startup can authenticate a reply. Reply data alone has no authority.
class LocalOperator {
public:
    core::Result<void> submit(api::IAgentEngine&, const core::OutputDirective& prompt,
                            core::GoalRevision revision, bool approved);
    std::optional<tool::ConfirmationRecord> authenticate(const api::ConfirmationReply&,
        const core::TaskSnapshot&, core::SteadyTimePoint);
private:
    struct Decision { api::ConfirmationReply reply; tool::ConfirmationRecord record; };
    std::mutex mutex_;
    std::map<std::thread::id, Decision> decisions_;
};

class OutputMailbox final : public api::IOutputObserver {
public:
    void on_directive(const core::OutputDirective& directive) override;
    std::optional<core::OutputDirective> wait(const core::TaskId&, core::OutputDirectiveKind);
private:
    std::mutex mutex_;
    std::condition_variable changed_;
    std::vector<core::OutputDirective> directives_;
};

class MinimalAgent {
public:
    using Replay = modules::model::ReplayModelProvider::Handler;
    // Borrow the trusted operator and any product hooks through shutdown.
    static core::Result<std::unique_ptr<MinimalAgent>> create(LocalOperator&, Replay,
        std::vector<decision::ILifecycleHook*> hooks = {});
    ~MinimalAgent();
    api::IAgentEngine& engine();
    void set_tool_access(std::vector<std::string> permissions, bool environment_ready);
    const session::ISessionEventLog& log() const;
    std::vector<model::ModelRequest> requests() const;
    resource::PoolUsageSnapshot ram() const;
    int reads() const;
    int counter() const;
    void shutdown();
private:
    struct Composition;
    explicit MinimalAgent(std::unique_ptr<Composition>);
    std::unique_ptr<Composition> root_;
};

}  // namespace minimal
