#include <concrete/modules/resource/device_profile_loader.hpp>
#include <concrete/modules/resource/fixed_device_resource_manager.hpp>

#include "ck_test.hpp"

#include <atomic>
#include <chrono>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
namespace core = concrete::core;
using namespace concrete::resource;
using namespace concrete::modules::resource;
using Code = core::ErrorCode;
using Value = core::Value;
using Class = WorkloadClass;
using Status = AdmissionStatus;
using Manager = FixedDeviceResourceManager;
using Options = FixedDeviceResourceManagerOptions;
using Admission = core::Result<AdmissionDecision>;
using namespace std::chrono_literals;

Value::Object pool_fields() {
    return {{"pool_id", "dram"}, {"domain", "shared_soc_memory"}, {"budget_bytes", 120},
            {"safety_headroom_bytes", 5}, {"system_reserved_bytes", 4}, {"weights_reserved_bytes", 10},
            {"domain_reserved_bytes", 1}, {"kv_sub_budget_bytes", 48}};
}
Value::Object profile_fields() {
    return {{"profile_id", "soc"}, {"memory_pools", Value::Array{pool_fields()}},
            {"pool_aliases", Value::Array{Value::Object{{"alias_name", "gpu-vram"}, {"pool_id", "dram"}},
                                          Value::Object{{"alias_name", "cpu-ram"}, {"pool_id", "dram"}}}},
            {"placements", Value::Array{Value::Object{{"workload_class", "inference"}, {"unit_id", "gpu0"},
                                                      {"unit_kind", "gpu"}, {"max_concurrency", 3}}}}};
}

DeviceProfile profile() {
    DeviceProfile result;
    result.profile_id = "device";
    result.memory_pools = {{PhysicalPoolId{"dram"}, MemoryDomain::SharedSocMemory, 120, 20, 0, 0, 0, 40}};
    result.pool_aliases = {{"gpu-vram", PhysicalPoolId{"dram"}}, {"cpu-ram", PhysicalPoolId{"dram"}}};
    result.max_inference_concurrency = 4;
    result.queue_capacity = 8;
    return result;
}

ResourceRequest request(std::string id, std::uint64_t bytes, Class cls = Class::Background,
                        std::string pool = "cpu-ram") {
    ResourceRequest r;
    r.operation_id = core::OperationId{"op-" + id};
    r.workload_id = WorkloadId{std::move(id)};
    r.pool_name = std::move(pool);
    r.workload_class = cls;
    r.incremental_memory_bytes = bytes;
    return r;
}

bool rejected(const Admission& result, Code code) {
    return result.ok() && result.value().status == Status::Rejected && !result.value().lease &&
           !result.value().queue_position && result.value().rejection_error && result.value().rejection_error->code == code;
}
bool granted(const Admission& result) {
    return result.ok() && result.value().status == Status::Granted && result.value().lease &&
           result.value().lease->is_active() && !result.value().queue_position && !result.value().rejection_error;
}
bool queued(const Admission& result, std::size_t position) {
    return result.ok() && result.value().status == Status::Queued && !result.value().lease &&
           result.value().queue_position == position && !result.value().rejection_error;
}

struct Observer final : IAdmissionObserver {
    using Callback = std::function<void(const WorkloadId&, AdmissionDecision)>;
    explicit Observer(Callback callback) : callback(std::move(callback)) {}
    void on_admission(const WorkloadId& id, AdmissionDecision decision) noexcept override {
        callback(id, std::move(decision));
    }
    Callback callback;
};

template<class T>
bool invalid(const core::Result<T>& result) {
    return !result.ok() && result.error().code == Code::InvalidArgument;
}
}  // namespace

CK_TEST(DeviceProfileLoader, ValueAndJsonResolveTheSamePhysicalBudget) {
    auto value = DeviceProfileLoader::from_value(profile_fields());
    CK_ASSERT_TRUE(value.ok());
    CK_EXPECT_EQ(value.value().profile_version.value(), 1u);
    CK_EXPECT_EQ(value.value().max_inference_concurrency, 1u);
    CK_EXPECT_EQ(value.value().queue_capacity, 0u);
    CK_EXPECT_EQ(value.value().queue_timeout, 0ms);
    auto json = DeviceProfileLoader::from_json(R"({
        "profile_id":"\u8bbe备-\uD83D\uDE80\"\\\/\b\f\n\r\t","profile_version":2,
        "max_inference_concurrency":3,"queue_capacity":8,"queue_timeout_ms":2000,
        "memory_pools":[{"pool_id":"dram","domain":"shared_soc_memory","budget_bytes":120,
        "safety_headroom_bytes":5,"system_reserved_bytes":4,"weights_reserved_bytes":10,
        "domain_reserved_bytes":1,"kv_sub_budget_bytes":48}],
        "pool_aliases":[{"alias_name":"gpu-vram","pool_id":"dram"},{"alias_name":"cpu-ram","pool_id":"dram"}],
        "placements":[{"workload_class":"inference","unit_id":"gpu0","unit_kind":"gpu","max_concurrency":3}]
    })");
    CK_ASSERT_TRUE(json.ok());
    CK_EXPECT_EQ(json.value().profile_id, u8"设备-🚀\"\\/\b\f\n\r\t");
    CK_EXPECT_EQ(json.value().profile_version.value(), 2u);
    CK_EXPECT_EQ(json.value().max_inference_concurrency, 3u);
    CK_EXPECT_EQ(json.value().queue_capacity, 8u);
    CK_EXPECT_EQ(json.value().queue_timeout, 2000ms);
    for (const auto* p : {&value.value(), &json.value()}) {
        CK_ASSERT_EQ(p->memory_pools.size(), 1u);
        const auto& pool = p->memory_pools.front();
        CK_EXPECT_EQ(p->resolve_physical_pool("cpu-ram"), &pool);
        CK_EXPECT_EQ(p->resolve_physical_pool("gpu-vram"), &pool);
        CK_EXPECT_EQ(pool.domain, MemoryDomain::SharedSocMemory);
        CK_EXPECT_EQ(pool.available_dynamic_budget_bytes(), 100u);
        CK_EXPECT_EQ(pool.kv_sub_budget_bytes, 48u);
        CK_ASSERT_EQ(p->placements.size(), 1u);
        CK_EXPECT_EQ(p->placements.front().workload_class, Class::Inference);
        CK_EXPECT_EQ(p->placements.front().unit_id.value, "gpu0");
        CK_EXPECT_EQ(p->placements.front().unit_kind, ComputeUnitKind::Gpu);
        CK_EXPECT_EQ(p->placements.front().max_concurrency, 3u);
    }
}

CK_TEST(DeviceProfileLoader, RejectsMalformedJsonAndInvalidUnicode) {
    const std::string prefix = R"({"profile_id":"soc","memory_pools":[],"queue_capacity":)";
    for (const auto* token : {"", "00", "01", "-01", "+1", "-0.5", ".1", "1.", "1e+", "1e999", "NaN", "Infinity",
                              "9223372036854775808", "-9223372036854775809", "true", "null", "1,",
                              "1/*comment*/", "1} garbage", R"(1,"queue_\u0063apacity":2)"}) {
        CK_EXPECT_TRUE(invalid(DeviceProfileLoader::from_json(prefix + token + "}")));
    }
    CK_EXPECT_TRUE(invalid(DeviceProfileLoader::from_json(prefix + std::string(8192, '[') + "0" + std::string(8192, ']') + "}")));
    const std::string head = R"({"memory_pools":[],"profile_id":")";
    for (const std::string s : {R"(\uD800)", R"(\uDD00)", R"(\uD800\u007f)", R"(\x41)", R"(\u01q0)",
                                "\n", "\x80", "\xc0\xaf", "\xe0\x80\x80", "\xed\xa0\x80", "\xf4\x90\x80\x80", "\xe2\x82"}) {
        CK_EXPECT_TRUE(invalid(DeviceProfileLoader::from_json(head + s + R"("})")));
    }
    CK_EXPECT_TRUE(invalid(DeviceProfileLoader::from_json(head + std::string(1, '\0') + R"("})")));
    CK_EXPECT_TRUE(invalid(DeviceProfileLoader::from_json(R"({"profile_id":"soc","memory_pools":[{"pool_id":"a","pool_id":"b","domain":"other","budget_bytes":0}]})")));
    CK_EXPECT_TRUE(invalid(DeviceProfileLoader::from_json(R"({"profile_id":"soc","memory_pools":[],})")));
}

CK_TEST(DeviceProfileLoader, RejectsWrongSchemaBudgetsAndBindings) {
    auto bad_field = [](const char* key, Value value) {
        auto config = profile_fields();
        config[key] = std::move(value);
        return invalid(DeviceProfileLoader::from_value(config));
    };
    CK_EXPECT_TRUE(invalid(DeviceProfileLoader::from_value(Value::Array{})));
    CK_EXPECT_TRUE(invalid(DeviceProfileLoader::from_value(Value::Object{{"memory_pools", Value::Array{}}})));
    CK_EXPECT_TRUE(bad_field("profile_id", ""));
    CK_EXPECT_TRUE(bad_field("unknown", 1));
    CK_EXPECT_TRUE(bad_field("profile_version", -1));
    CK_EXPECT_TRUE(bad_field("max_inference_concurrency", 0));
    CK_EXPECT_TRUE(bad_field("queue_capacity", 1.0));
    CK_EXPECT_TRUE(bad_field("queue_timeout_ms", false));
    CK_EXPECT_TRUE(bad_field("queue_timeout_ms", std::numeric_limits<std::int64_t>::max()));
    CK_EXPECT_TRUE(bad_field("placements", Value::Object{}));
    CK_EXPECT_TRUE(bad_field("memory_pools", Value::Array{pool_fields(), pool_fields()}));
    for (const auto& [key, value] : Value::Object{{"pool_id", ""}, {"domain", "ssd"}, {"budget_bytes", -1},
                    {"kv_sub_budget_bytes", 101}, {"system_reserved_bytes", 121}, {"extra", nullptr}}) {
        auto pool = pool_fields();
        pool[key] = value;
        CK_EXPECT_TRUE(bad_field("memory_pools", Value::Array{pool}));
    }
    auto placement = Value::Object{{"workload_class", "vision"}, {"unit_id", "npu0"}, {"unit_kind", "npu"}, {"max_concurrency", 1}};
    CK_EXPECT_TRUE(bad_field("placements", Value::Array{placement, placement}));
    for (const auto& [key, value] : Value::Object{{"unit_id", ""}, {"unit_kind", "auto"}, {"workload_class", "all"},
                                                 {"max_concurrency", 0}, {"extension", 0}}) {
        auto p = placement;
        p[key] = value;
        CK_EXPECT_TRUE(bad_field("placements", Value::Array{p}));
    }
    const Value alias = Value::Object{{"alias_name", "gpu"}, {"pool_id", "dram"}};
    for (const auto& extra : {Value::Object{{"alias_name", "gpu"}, {"pool_id", "dram"}},
                              Value::Object{{"alias_name", "dram"}, {"pool_id", "dram"}},
                              Value::Object{{"alias_name", "cpu"}, {"pool_id", "missing"}},
                              Value::Object{{"alias_name", "cpu"}, {"pool_id", "gpu"}},
                              Value::Object{{"alias_name", "cpu"}, {"pool_id", "dram"}, {"extension", true}}}) {
        CK_EXPECT_TRUE(bad_field("pool_aliases", Value::Array{alias, extra}));
    }
}

CK_TEST(FixedDeviceResourceManager, FactoryValidatesPhysicalReservationsAndConcurrency) {
    auto p = profile();
    Options options;
    options.reservations = {{"unknown", Class::Vision, 0}};
    CK_EXPECT_TRUE(invalid(Manager::create(p, options)));
    options.reservations = {{"cpu-ram", Class::Vision, 0}, {"gpu-vram", Class::Vision, 0}};
    CK_EXPECT_TRUE(invalid(Manager::create(p, options)));
    options.reservations = {{"dram", Class::Vision, 51}, {"gpu-vram", Class::Audio, 50}};
    CK_EXPECT_TRUE(invalid(Manager::create(p, options)));
    p.memory_pools.front().budget_bytes = std::numeric_limits<std::uint64_t>::max();
    p.memory_pools.front().safety_headroom_bytes = 0;
    options.reservations.front().reserved_bytes = std::numeric_limits<std::uint64_t>::max();
    CK_EXPECT_TRUE(invalid(Manager::create(p, options)));
    options.reservations.resize(1);
    CK_EXPECT_TRUE(Manager::create(p, options).ok());
    p.placements = {{Class::Audio, DeviceUnitId{"dsp"}, ComputeUnitKind::Dsp, 0}};
    CK_EXPECT_TRUE(invalid(Manager::create(p)));
    p.placements.front().max_concurrency = 1;
    p.placements.push_back(p.placements.front());
    CK_EXPECT_TRUE(invalid(Manager::create(p)));
    p.placements.clear();
    p.max_inference_concurrency = 0;
    CK_EXPECT_TRUE(invalid(Manager::create(p)));
    p = profile();
    p.pool_aliases.front().pool_id.value = "missing";
    CK_EXPECT_TRUE(invalid(Manager::create(p)));
}

CK_TEST(FixedDeviceResourceManager, MalformedExpiredDuplicateAndImpossibleRequestsDoNotQueue) {
    Options options;
    options.now = [] { return core::SteadyTimePoint{}; };
    auto manager = Manager::create(profile(), options).value();
    unsigned calls = 0;
    auto observer = std::make_shared<Observer>([&](const auto&, auto d) {
        ++calls;
        CK_EXPECT_EQ(d.status, Status::Rejected);
    });
    auto r = request("one", 100);
    auto malformed = [&](ResourceRequest bad) { return invalid(manager->admit(bad, observer)); };
    r.workload_id.value.clear();
    CK_EXPECT_TRUE(malformed(r));
    r = request("one", 100);
    r.operation_id.value.clear();
    CK_EXPECT_TRUE(malformed(r));
    r = request("one", 100);
    r.concurrency_slots = 0;
    CK_EXPECT_TRUE(malformed(r));
    r = request("one", 100);
    r.pool_name = "missing";
    CK_EXPECT_TRUE(malformed(r));
    r = request("one", std::numeric_limits<std::uint64_t>::max());
    r.workspace_peak_bytes = 1;
    CK_EXPECT_TRUE(malformed(r));
    r = request("large", 101);
    CK_EXPECT_TRUE(rejected(manager->admit(r, observer), Code::BudgetExhausted));
    r = request("slots", 0, Class::Inference);
    r.concurrency_slots = 5;
    CK_EXPECT_TRUE(rejected(manager->admit(r, observer), Code::ResourceUnavailable));
    core::CancelSource source;
    source.cancel();
    r = request("cancelled", 1);
    r.cancel_token = source.token();
    CK_EXPECT_TRUE(rejected(manager->admit(r, observer), Code::Cancelled));
    r = request("expired", 1);
    r.deadline = core::Deadline::at({});
    CK_EXPECT_TRUE(rejected(manager->admit(r, observer), Code::Timeout));
    auto owner = manager->admit(request("one", 100));
    CK_ASSERT_TRUE(granted(owner));
    CK_EXPECT_TRUE(malformed(request("one", 1)));
    CK_ASSERT_TRUE(queued(manager->admit(request("two", 1), observer), 0));
    CK_EXPECT_TRUE(malformed(request("two", 1)));
    CK_EXPECT_EQ(calls, 0u);
    manager->cancel_queued(WorkloadId{"two"});
    CK_EXPECT_EQ(calls, 1u);
    auto p = profile();
    p.queue_capacity = 0;
    auto no_queue = Manager::create(p).value();
    auto full = no_queue->admit(request("one", 100));
    CK_ASSERT_TRUE(granted(full));
    CK_EXPECT_TRUE(rejected(no_queue->admit(request("two", 1), observer), Code::ResourceUnavailable));
}

CK_TEST(FixedDeviceResourceManager, AliasesAndHostMonitorReportOnePhysicalCharge) {
    struct Monitor final : IResourceMonitor {
        bool available = true;
        core::Result<ResourceSnapshot> sample() const override {
            if (!available) return core::Result<ResourceSnapshot>::failure({Code::ResourceUnavailable, "no sample"});
            ResourceSnapshot sample;
            sample.thermal_throttled = false;
            sample.host_available_memory_bytes = 999;
            sample.pools.push_back({PhysicalPoolId{"external"}, 999, 0, 900, 0, 0, 0, 0});
            return core::Result<ResourceSnapshot>::success(std::move(sample));
        }
    } monitor;
    Options options;
    options.system_now = [] { return core::SystemTimePoint{} + 42s; };
    options.host_monitor = &monitor;
    auto manager = Manager::create(profile(), options).value();
    auto gpu = request("gpu", 55, Class::Inference, "gpu-vram");
    gpu.workspace_peak_bytes = 5;
    auto first = manager->admit(gpu);
    CK_ASSERT_TRUE(granted(first));
    CK_EXPECT_EQ(first.value().lease->pool_id().value, "dram");
    CK_EXPECT_EQ(first.value().lease->granted_memory_bytes(), 60u);
    manager->report_reclaimable_cache_bytes("gpu-vram", 40);
    CK_EXPECT_TRUE(rejected(manager->admit(request("cpu", 41)), Code::ResourceUnavailable));
    auto second = manager->admit(request("cpu", 40));
    CK_ASSERT_TRUE(granted(second));
    manager->report_reclaimable_cache_bytes("cpu-ram", 21);
    manager->report_reclaimable_cache_bytes("absent", 88);
    auto s = manager->snapshot();
    CK_EXPECT_EQ(s.captured_at, core::SystemTimePoint{} + 42s);
    CK_EXPECT_EQ(s.thermal_throttled, false);
    CK_EXPECT_EQ(s.host_available_memory_bytes, 999u);
    CK_ASSERT_EQ(s.pools.size(), 1u);
    CK_EXPECT_EQ(s.pools[0].pool_id.value, "dram");
    CK_EXPECT_EQ(s.pools[0].budget_bytes, 120u);
    CK_EXPECT_EQ(s.pools[0].safety_headroom_bytes, 20u);
    CK_EXPECT_EQ(s.pools[0].allocated_bytes, 100u);
    CK_EXPECT_EQ(s.pools[0].active_leases, 2u);
    CK_EXPECT_EQ(s.pools[0].reclaimable_cache_bytes, 21u);
    monitor.available = false;
    s = manager->snapshot();
    CK_EXPECT_FALSE(s.thermal_throttled.has_value());
    CK_EXPECT_FALSE(s.host_available_memory_bytes.has_value());
    CK_EXPECT_EQ(s.pools[0].allocated_bytes, 100u);
}

CK_TEST(FixedDeviceResourceManager, ReservationAndFairnessAcrossAliasesAndIndependentPools) {
    auto p = profile();
    p.memory_pools.push_back({PhysicalPoolId{"npu-sram"}, MemoryDomain::NpuSram, 64});
    Options options;
    options.reservations = {{"gpu-vram", Class::Vision, 30}, {"dram", Class::Audio, 10}};
    auto manager = Manager::create(p, options).value();
    std::vector<std::string> grants;
    auto observer = std::make_shared<Observer>([&](const auto& id, auto d) {
        CK_ASSERT_EQ(d.status, Status::Granted);
        grants.push_back(id.value);
        d.lease->release_unused();
    });
    auto held = manager->admit(request("inference", 55, Class::Inference));
    CK_ASSERT_TRUE(granted(held));
    auto high = request("high", 60);
    high.priority = core::TaskPriority::High;
    CK_ASSERT_TRUE(queued(manager->admit(high, observer), 0));
    CK_EXPECT_TRUE(rejected(manager->admit(request("too-large", 61), observer), Code::BudgetExhausted));
    // The five currently free shared bytes must accumulate for the older waiter.
    CK_EXPECT_TRUE(rejected(manager->admit(request("small", 1)), Code::ResourceUnavailable));
    CK_ASSERT_TRUE(queued(manager->admit(request("small", 1), observer), 1));
    auto other = manager->admit(request("other", 64, Class::Background, "npu-sram"));
    auto vision = manager->admit(request("vision", 30, Class::Vision));
    auto audio = manager->admit(request("audio", 10, Class::Audio));
    CK_ASSERT_TRUE(granted(other) && granted(vision) && granted(audio));
    auto usage = manager->snapshot().pools;
    CK_ASSERT_EQ(usage.size(), 2u);
    CK_EXPECT_EQ(usage[0].queued_requests, 2u);
    CK_EXPECT_EQ(usage[0].allocated_bytes, 95u);
    CK_EXPECT_EQ(usage[1].pool_id.value, "npu-sram");
    CK_EXPECT_EQ(usage[1].allocated_bytes, 64u);
    CK_EXPECT_TRUE(grants.empty());
    held.value().lease->release_unused();
    CK_EXPECT_EQ(grants, (std::vector<std::string>{"high", "small"}));
    // Vision may use both its reservation and shared capacity. Releasing its
    // oldest lease first must restore shared space first.
    auto v2 = manager->admit(request("vision-shared", 60, Class::Vision));
    CK_ASSERT_TRUE(granted(v2));
    vision.value().lease->release_unused();
    auto bg = manager->admit(request("background", 30));
    CK_ASSERT_TRUE(granted(bg));
    CK_EXPECT_TRUE(rejected(manager->admit(request("blocked", 1)), Code::ResourceUnavailable));
    v2.value().lease->release_unused();
    auto protected_again = manager->admit(request("camera", 60, Class::Vision));
    CK_EXPECT_TRUE(granted(protected_again));
}

CK_TEST(FixedDeviceResourceManager, KvSubBudgetAndSharedUnitLimitsSurviveUnconfirmedRelease) {
    auto p = profile();
    p.placements = {{Class::Inference, DeviceUnitId{"gpu"}, ComputeUnitKind::Gpu, 3},
                    {Class::Vision, DeviceUnitId{"gpu"}, ComputeUnitKind::Gpu, 1}};
    p.max_inference_concurrency = 2;
    Options options;
    options.bytes_per_kv_token = 4;
    auto manager = Manager::create(p, options).value();
    auto kv = request("kv", 2);
    kv.kv_tokens_requested = std::numeric_limits<std::uint64_t>::max();
    CK_EXPECT_TRUE(rejected(manager->admit(kv), Code::BudgetExhausted));
    kv.kv_tokens_requested = 11;
    CK_EXPECT_TRUE(rejected(manager->admit(kv), Code::BudgetExhausted));
    kv.kv_tokens_requested = 10;
    auto first = manager->admit(kv);
    CK_ASSERT_TRUE(granted(first));
    CK_EXPECT_EQ(manager->snapshot().pools[0].allocated_bytes, 2u);
    auto next = request("kv2", 0);
    next.kv_tokens_requested = 1;
    auto id = first.value().lease->lease_id();
    first.value().lease.reset();
    CK_EXPECT_TRUE(rejected(manager->admit(next), Code::ResourceUnavailable));
    manager->confirm_backend_stopped(id, kv.operation_id);
    auto second = manager->admit(next);
    CK_ASSERT_TRUE(granted(second));
    second.value().lease->confirm_backend_stopped();
    second.value().lease.reset();
    auto all_kv = manager->admit(kv);
    CK_ASSERT_TRUE(granted(all_kv));
    auto inf = request("inference", 0, Class::Inference);
    inf.concurrency_slots = 3;
    CK_EXPECT_TRUE(rejected(manager->admit(inf), Code::ResourceUnavailable));
    inf.concurrency_slots = 2;
    auto model = manager->admit(inf);
    CK_ASSERT_TRUE(granted(model));
    CK_EXPECT_EQ(model.value().lease->granted_slots(), 2u);
    auto vision = request("vision", 0, Class::Vision);
    vision.concurrency_slots = 2;
    CK_EXPECT_TRUE(rejected(manager->admit(vision), Code::ResourceUnavailable));
    vision.concurrency_slots = 1;
    auto camera = manager->admit(vision);
    CK_ASSERT_TRUE(granted(camera));
    auto cid = camera.value().lease->lease_id();
    camera.value().lease.reset();
    CK_EXPECT_TRUE(rejected(manager->admit(vision), Code::ResourceUnavailable));
    manager->confirm_backend_stopped(cid, vision.operation_id);
    camera = manager->admit(vision);
    CK_EXPECT_TRUE(granted(camera));

    // Distinct classes that both have room individually must share the unit ceiling.
    p.max_inference_concurrency = 3;
    auto shared = Manager::create(p).value();
    auto camera2 = shared->admit(vision);
    CK_ASSERT_TRUE(granted(camera2));
    inf.concurrency_slots = 3;
    CK_EXPECT_TRUE(rejected(shared->admit(inf), Code::ResourceUnavailable));
    camera2.value().lease->release_unused();
    auto wide = shared->admit(inf);
    CK_ASSERT_TRUE(granted(wide));
}

CK_TEST(FixedDeviceResourceManager, EachReleasePathReconcilesExactlyOnceAndWakesWaiters) {
    Options options;
    options.bytes_per_kv_token = 4;
    auto p = profile();
    p.max_inference_concurrency = 1;
    auto manager = Manager::create(p, options).value();
    unsigned grants = 0;
    std::optional<ResourceLease> handed_off;
    auto observer = std::make_shared<Observer>([&](const WorkloadId&, AdmissionDecision d) {
        CK_ASSERT_EQ(d.status, Status::Granted);
        CK_ASSERT_TRUE(d.lease);
        handed_off = std::move(d.lease);
        ++grants;
    });
    for (unsigned path = 0; path < 4; ++path) {
        auto r = request("owner", 100, Class::Inference);
        r.kv_tokens_requested = 10;
        auto holder = manager->admit(r);
        CK_ASSERT_TRUE(granted(holder));
        auto& lease = *holder.value().lease;
        auto id = lease.lease_id();
        auto next = r;
        next.workload_id.value = "wait";
        next.operation_id.value = "op-wait";
        CK_ASSERT_TRUE(queued(manager->admit(next, observer), 0));
        manager->confirm_backend_stopped(id, r.operation_id);  // Still active.
        manager->rollback_unused_lease(id, next.operation_id);
        CK_EXPECT_EQ(manager->snapshot().pools[0].active_leases, 1u);
        if (path == 0) {
            lease.confirm_backend_stopped();
            holder.value().lease.reset();
        } else if (path == 1) {
            lease.release_unused();
        } else if (path == 2) {
            manager->rollback_unused_lease(id, r.operation_id);
            manager->rollback_unused_lease(id, r.operation_id);
            holder.value().lease.reset();  // Stale RAII handle.
        } else {
            holder.value().lease.reset();
            manager->rollback_unused_lease(id, r.operation_id);  // Already dispatched.
            manager->confirm_backend_stopped(LeaseId{"unknown"}, r.operation_id);
            manager->confirm_backend_stopped(id, next.operation_id);
            auto usage = manager->snapshot().pools[0];
            CK_EXPECT_EQ(usage.active_leases, 0u);
            CK_EXPECT_EQ(usage.allocated_bytes, 100u);
            CK_EXPECT_EQ(usage.unconfirmed_bytes, 100u);
            CK_EXPECT_EQ(usage.queued_requests, 1u);
            CK_EXPECT_EQ(grants, path);
            manager->confirm_backend_stopped(id, r.operation_id);
        }
        manager->confirm_backend_stopped(id, r.operation_id);
        CK_ASSERT_TRUE(handed_off && handed_off->is_active());
        CK_EXPECT_NE(handed_off->lease_id(), id);
        CK_EXPECT_EQ(grants, path + 1);
        auto usage = manager->snapshot().pools[0];
        CK_EXPECT_EQ(usage.allocated_bytes, 100u);
        CK_EXPECT_EQ(usage.unconfirmed_bytes, 0u);
        CK_EXPECT_EQ(usage.active_leases, 1u);
        CK_EXPECT_EQ(usage.queued_requests, 0u);
        handed_off->release_unused();
        handed_off.reset();
        CK_EXPECT_EQ(manager->snapshot().pools[0].allocated_bytes, 0u);
    }
}

CK_TEST(FixedDeviceResourceManager, PriorityFifoAndReentrantObserverDelivery) {
    auto p = profile();
    p.queue_capacity = 4;
    auto manager = Manager::create(p).value();
    auto owner = manager->admit(request("holder", 100));
    CK_ASSERT_TRUE(granted(owner));
    std::vector<std::string> events;
    auto observer = std::make_shared<Observer>([&](const auto& id, AdmissionDecision d) {
        events.push_back(id.value);
        const auto s = manager->snapshot();
        if (id.value == "low") {
            CK_ASSERT_TRUE(d.rejection_error && d.rejection_error->code == Code::Cancelled);
            return;
        }
        CK_ASSERT_TRUE(d.status == Status::Granted && d.lease);
        CK_EXPECT_EQ(s.pools[0].allocated_bytes, 100u);
        if (id.value == "high1") {
            CK_EXPECT_TRUE(rejected(manager->admit(request("reenter", 1)), Code::ResourceUnavailable));
            manager->cancel_queued(WorkloadId{"low"});
            manager->cancel_queued(WorkloadId{"low"});
        }
        d.lease->confirm_backend_stopped();
        d.lease->release();
    });
    auto enqueue = [&](const char* name, core::TaskPriority priority) {
        auto r = request(name, 100);
        r.priority = priority;
        return manager->admit(r, observer);
    };
    CK_ASSERT_TRUE(queued(enqueue("low", core::TaskPriority::Low), 0));
    CK_ASSERT_TRUE(queued(enqueue("normal", core::TaskPriority::Normal), 0));
    CK_ASSERT_TRUE(queued(enqueue("high1", core::TaskPriority::High), 0));
    CK_ASSERT_TRUE(queued(enqueue("high2", core::TaskPriority::High), 1));
    CK_EXPECT_TRUE(rejected(enqueue("full", core::TaskPriority::Critical), Code::QueueFull));
    owner.value().lease->release_unused();
    CK_EXPECT_EQ(events, (std::vector<std::string>{"high1", "low", "high2", "normal"}));
    CK_EXPECT_EQ(manager->snapshot().pools[0].allocated_bytes, 0u);
}

CK_TEST(FixedDeviceResourceManager, ReentrantReleaseDeliversEarlierGrantsFirstWithBoundedStack) {
    auto p = profile();
    p.queue_capacity = 128;
    auto manager = Manager::create(p).value();
    auto holder = manager->admit(request("holder", 100));
    CK_ASSERT_TRUE(granted(holder));
    unsigned count = 0;
    bool inside_callback = false;
    auto observer = std::make_shared<Observer>([&](const auto& id, auto d) {
        CK_EXPECT_FALSE(inside_callback);
        inside_callback = true;
        CK_EXPECT_EQ(id.value, std::to_string(count++));
        CK_ASSERT_TRUE(d.status == Status::Granted && d.lease);
        d.lease->release_unused();
        inside_callback = false;
    });
    // The initial refund grants 0 and 1 together. Returning 0 wakes 2.
    for (unsigned i = 0; i < p.queue_capacity; ++i) {
        CK_ASSERT_TRUE(queued(manager->admit(request(std::to_string(i), 50), observer), i));
    }
    holder.value().lease->release_unused();
    CK_EXPECT_EQ(count, p.queue_capacity);
    CK_EXPECT_EQ(manager->snapshot().pools[0].allocated_bytes, 0u);
}

CK_TEST(FixedDeviceResourceManager, ExpiryCancellationAndPurgeBeforeQueueFull) {
    auto p = profile();
    p.queue_capacity = 2;
    p.queue_timeout = 10ms;
    core::SteadyTimePoint now{};
    Options options;
    options.now = [&] { return now; };
    auto manager = Manager::create(p, options).value();
    auto owner = manager->admit(request("holder", 100));
    CK_ASSERT_TRUE(granted(owner));
    std::vector<std::pair<std::string, Code>> events;
    auto observer = std::make_shared<Observer>([&](const auto& id, auto d) {
        CK_ASSERT_TRUE(d.status == Status::Rejected && d.rejection_error && !d.lease && !d.queue_position);
        events.emplace_back(id.value, d.rejection_error->code);
        manager->snapshot();
    });
    auto early = request("early", 1);
    early.deadline = core::Deadline::after(3ms, now);
    CK_ASSERT_TRUE(queued(manager->admit(early, observer), 0));
    core::CancelSource source;
    auto cancelled = request("cancel", 1);
    cancelled.cancel_token = source.token();
    CK_ASSERT_TRUE(queued(manager->admit(cancelled, observer), 1));
    now += 2ms;
    manager->poll_timeouts();
    CK_EXPECT_TRUE(events.empty());
    source.cancel();
    now += 1ms;
    auto later = request("later", 1);
    later.deadline = core::Deadline::after(1h, now);
    CK_ASSERT_TRUE(queued(manager->admit(later, observer), 0));
    CK_EXPECT_EQ(events, (std::vector<std::pair<std::string, Code>>{{"early", Code::Timeout}, {"cancel", Code::Cancelled}}));
    now += 9ms;
    manager->poll_timeouts();
    CK_EXPECT_EQ(events.size(), 2u);
    now += 1ms;
    manager->poll_timeouts();
    manager->poll_timeouts();
    CK_ASSERT_EQ(events.size(), 3u);
    CK_EXPECT_EQ(events.back(), std::make_pair(std::string("later"), Code::Timeout));
    auto release_time = request("release-time", 1);
    CK_ASSERT_TRUE(queued(manager->admit(release_time, observer), 0));
    now += 10ms;
    owner.value().lease->release_unused();
    CK_ASSERT_EQ(events.size(), 4u);
    CK_EXPECT_EQ(events.back(), std::make_pair(std::string("release-time"), Code::Timeout));
}

CK_TEST(FixedDeviceResourceManager, ShutdownAndDestructorDeliverOneFinalCancellation) {
    for (bool explicit_shutdown : {false, true}) {
        auto manager = Manager::create(profile()).value();
        auto* borrowed = manager.get();
        unsigned count = 0;
        auto observer = std::make_shared<Observer>([&](const auto& id, auto d) {
            ++count;
            CK_ASSERT_TRUE(d.status == Status::Rejected && d.rejection_error && d.rejection_error->code == Code::Cancelled);
            CK_EXPECT_EQ(borrowed->snapshot().pools[0].queued_requests, 0u);
            borrowed->cancel_queued(id);
            CK_EXPECT_TRUE(rejected(borrowed->admit(request("late", 0)), Code::Cancelled));
        });
        auto holder = manager->admit(request("holder", 100));
        CK_ASSERT_TRUE(granted(holder));
        CK_ASSERT_TRUE(queued(manager->admit(request("one", 1), observer), 0));
        CK_ASSERT_TRUE(queued(manager->admit(request("two", 1), observer), 1));
        holder.value().lease.reset();  // No handle outlives the manager.
        std::weak_ptr<IAdmissionObserver> retained(observer);
        observer.reset();
        CK_EXPECT_FALSE(retained.expired());
        if (explicit_shutdown) {
            manager->shutdown();
            manager->shutdown();
        }
        manager.reset();
        CK_EXPECT_EQ(count, 2u);
        CK_EXPECT_TRUE(retained.expired());
    }
}

CK_TEST(FixedDeviceResourceManager, ConcurrentAdmissionCancellationReconciliationAndSnapshots) {
    constexpr unsigned workers = 6;
    constexpr unsigned iterations = 100;
    constexpr unsigned total = workers * iterations;
    auto p = profile();
    p.max_inference_concurrency = 2;
    p.queue_capacity = total;
    Options options;
    options.bytes_per_kv_token = 4;
    auto manager = Manager::create(p, options).value();
    auto held = manager->admit(request("initial", 100));
    CK_ASSERT_TRUE(granted(held));
    std::atomic<unsigned> ready{0}, errors{0}, queued_count{0}, notices{0}, cancelled{0};
    std::atomic<bool> start{false}, finished{false};
    std::vector<std::atomic<unsigned>> completions(total);
    for (auto& count : completions) count.store(0);
    auto release = [&](ResourceLease& lease, unsigned index) {
        const auto id = lease.lease_id();
        const auto op = lease.operation_id();
        switch (index % 4) {
        case 0: lease.confirm_backend_stopped(); lease.release(); break;
        case 1: lease.release_unused(); break;
        case 2: manager->rollback_unused_lease(id, op); break;
        default:
            lease.release();
            std::this_thread::yield();
            manager->confirm_backend_stopped(id, op);
            break;
        }
    };
    std::thread sampler([&] {
        while (!finished.load()) {
            auto s = manager->snapshot().pools.front();
            if (s.allocated_bytes > 100 || s.unconfirmed_bytes > s.allocated_bytes || s.active_leases > 2 ||
                s.queued_requests > total) ++errors;
            manager->poll_timeouts();
            std::this_thread::yield();
        }
    });
    std::vector<std::thread> producers;
    for (unsigned w = 0; w < workers; ++w) {
        producers.emplace_back([&, w] {
            for (unsigned i = 0; i < iterations; ++i) {
                const auto index = w * iterations + i;
                auto r = request(std::to_string(index), 45, Class::Inference, i % 2 ? "cpu-ram" : "gpu-vram");
                r.kv_tokens_requested = 5;
                r.priority = i % 3 ? core::TaskPriority::Normal : core::TaskPriority::High;
                auto observer = std::make_shared<Observer>([&, index](const auto&, auto d) {
                    ++notices;
                    if (d.status == Status::Granted && d.lease) release(*d.lease, index);
                    else if (d.status == Status::Rejected && d.rejection_error && d.rejection_error->code == Code::Cancelled) ++cancelled;
                    else ++errors;
                    ++completions[index];
                });
                auto decision = manager->admit(r, observer);
                if (granted(decision)) {
                    release(*decision.value().lease, index);
                    ++completions[index];
                } else if (decision.ok() && decision.value().status == Status::Queued) {
                    ++queued_count;
                    if ((i && i % 3 == 0) || (!i && w % 2 == 0)) manager->cancel_queued(r.workload_id);
                } else {
                    ++errors;
                }
                if (!i) {
                    ++ready;
                    while (!start.load()) std::this_thread::yield();
                }
            }
        });
    }
    while (ready.load() != workers) std::this_thread::yield();
    start = true;
    held.value().lease->release_unused();
    for (auto& worker : producers) worker.join();
    finished = true;
    sampler.join();
    CK_EXPECT_EQ(errors.load(), 0u);
    CK_EXPECT_TRUE(queued_count.load() >= workers);
    CK_EXPECT_TRUE(cancelled.load() >= workers / 2);
    CK_EXPECT_EQ(notices.load(), queued_count.load());
    for (const auto& count : completions) CK_EXPECT_EQ(count.load(), 1u);
    const auto end = manager->snapshot().pools.front();
    CK_EXPECT_EQ(end.active_leases, 0u);
    CK_EXPECT_EQ(end.queued_requests, 0u);
    CK_EXPECT_EQ(end.allocated_bytes, 0u);
    CK_EXPECT_EQ(end.unconfirmed_bytes, 0u);
}
