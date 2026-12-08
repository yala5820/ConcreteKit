#include <concrete/contracts/core/cancel.hpp>
#include <concrete/contracts/core/ids.hpp>
#include <concrete/contracts/core/time.hpp>

#include "ck_test.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <thread>
#include <type_traits>
#include <vector>

using namespace concrete::core;
using namespace std::chrono_literals;

CK_TEST(CoreIds, DomainsRevisionsAndPriority) {
    static_assert(!std::is_convertible_v<TaskId, SessionId>);
    static_assert(!std::is_same_v<StepId, OperationId>);
    static_assert(!std::is_same_v<EventId, ArtifactId>);
    static_assert(!std::is_convertible_v<GoalRevision, PlanRevision>);
    static_assert(!std::is_convertible_v<ToolSnapshotVersion, GoalRevision>);
    static_assert(GoalRevision{}.next() == GoalRevision{1});
    static_assert(PlanRevision{3} < PlanRevision{4});
    static_assert(!GoalRevision{std::numeric_limits<std::uint64_t>::max()}.next());
    static_assert(TaskPriority::Critical > TaskPriority::High);
    static_assert(TaskPriority::High > TaskPriority::Normal && TaskPriority::Normal > TaskPriority::Low);
    CK_EXPECT_EQ(TaskId{"task-a"}, TaskId{"task-a"});
    CK_EXPECT_NE(TaskId{"task-a"}, TaskId{"task-b"});
    CK_EXPECT_TRUE(TaskId{"task-a"} < TaskId{"task-b"});
}

CK_TEST(CoreTime, UnboundedAndExactExpiry) {
    static_assert(!std::is_same_v<SystemTimePoint, SteadyTimePoint>);
    const SteadyTimePoint start{20ms};
    const auto none = Deadline::none();
    CK_EXPECT_FALSE(none.is_expired(SteadyTimePoint::max()));
    CK_EXPECT_FALSE(none.remaining(start).has_value());
    const auto deadline = Deadline::after(7ms, start);
    CK_EXPECT_FALSE(deadline.is_expired(start + 6ms));
    CK_EXPECT_EQ(deadline.remaining(start + 6ms), 1ms);
    CK_EXPECT_TRUE(deadline.is_expired(start + 7ms));
    CK_EXPECT_EQ(deadline.remaining(start + 7ms), Duration::zero());
    CK_EXPECT_EQ(deadline.remaining(start + 8ms), Duration::zero());
    CK_EXPECT_TRUE(Deadline::at(start).is_expired(start));
    CK_EXPECT_TRUE(Deadline::after(-1ms, start).is_expired(start));
    CK_EXPECT_TRUE(Deadline::after(0ms).is_expired(std::chrono::steady_clock::now()));
}

CK_TEST(CoreTime, SaturatesUnrepresentableDurations) {
    const auto last = SteadyTimePoint::max();
    const auto first = SteadyTimePoint::min();
    const auto end = Deadline::after(Duration::max(), last - Duration{1});
    CK_EXPECT_EQ(end.remaining(last - Duration{1}), Duration{1});
    CK_EXPECT_TRUE(end.is_expired(last));
    CK_EXPECT_EQ(end.remaining(first), Duration::max());
    CK_EXPECT_EQ(Deadline::at(first + Duration{2}).remaining(first), Duration{2});
}

CK_TEST(CoreCancel, FirstRequestAndAncestorLifetime) {
    CancelToken empty;
    CK_EXPECT_FALSE(empty.is_cancelled());
    CancelToken leaf;
    {
        CancelSource root;
        CancelSource child(root.token());
        CancelSource grandchild(child.token());
        leaf = grandchild.token();
        CK_EXPECT_FALSE(leaf.reason());
        const auto writer = root;
        CK_EXPECT_TRUE(writer.cancel(CancelReason::SupersededByGoalUpdate));
        CK_EXPECT_FALSE(root.cancel(CancelReason::SystemShutdown));
        CK_EXPECT_EQ(root.token().reason(), CancelReason::SupersededByGoalUpdate);
        CK_EXPECT_EQ(leaf.reason(), CancelReason::ParentCancelled);
        CK_EXPECT_FALSE(child.cancel());
        CK_EXPECT_EQ(child.token().reason(), CancelReason::ParentCancelled);
        CK_EXPECT_TRUE(CancelSource{root.token()}.token().is_cancelled());
    }
    CK_EXPECT_EQ(leaf.reason(), CancelReason::ParentCancelled);
}

CK_TEST(CoreCancel, ChildCancellationIsScoped) {
    CancelSource root;
    CancelSource child(root.token());
    CancelSource sibling(root.token());
    CK_EXPECT_TRUE(child.cancel(CancelReason::BudgetExhausted));
    CK_EXPECT_FALSE(root.token().is_cancelled());
    CK_EXPECT_FALSE(sibling.token().is_cancelled());
    CK_EXPECT_TRUE(root.cancel(CancelReason::TimedOut));
    CK_EXPECT_EQ(child.token().reason(), CancelReason::BudgetExhausted);
    CK_EXPECT_EQ(sibling.token().reason(), CancelReason::ParentCancelled);
}

CK_TEST(CoreCancel, ConcurrentReadersAndWriters) {
    // Keep checks on the test thread. Each worker writes only to its own slot.
    const CancelSource root;
    const CancelSource child(root.token());
    const auto leaf = CancelSource{child.token()}.token();
    constexpr std::array reasons{CancelReason::TimedOut, CancelReason::UserRequested,
                                 CancelReason::BudgetExhausted, CancelReason::SystemShutdown};
    std::atomic<unsigned> ready{0};
    std::atomic<bool> start{false};
    auto rendezvous = [&] {
        ++ready;
        while (!start.load()) std::this_thread::yield();
    };
    std::array<bool, reasons.size()> won{};
    std::array<bool, reasons.size()> stable{};
    std::vector<std::thread> workers;
    for (std::size_t i = 0; i < reasons.size(); ++i) {
        workers.emplace_back([&, i] {
            rendezvous();
            won[i] = root.cancel(reasons[i]);
        });
        workers.emplace_back([&, i] {
            rendezvous();
            bool seen = false;
            stable[i] = true;
            for (int sample = 0; sample < 256; ++sample) {
                const auto reason = leaf.reason();
                if ((seen && !reason) || (reason && reason != CancelReason::ParentCancelled)) {
                    stable[i] = false;
                }
                seen = reason.has_value();
            }
        });
    }
    while (ready.load() != workers.size()) std::this_thread::yield();
    start.store(true);
    for (auto& worker : workers) worker.join();
    unsigned winners = 0;
    for (std::size_t i = 0; i < won.size(); ++i) {
        CK_EXPECT_TRUE(stable[i]);
        if (won[i]) {
            ++winners;
            CK_EXPECT_EQ(root.token().reason(), reasons[i]);
        }
    }
    CK_EXPECT_EQ(winners, 1u);
    CK_EXPECT_EQ(leaf.reason(), CancelReason::ParentCancelled);
}
