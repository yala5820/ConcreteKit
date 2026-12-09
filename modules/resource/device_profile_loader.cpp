#include <concrete/modules/resource/device_profile_loader.hpp>

#include "profile_validation.hpp"

#include <initializer_list>
#include <limits>
#include <ratio>
#include <utility>

namespace concrete::modules::resource {
namespace {
using namespace concrete::resource;
using core::Value;

// Each schema field is read once. Any remaining object members are unknown.
class Fields {
public:
    explicit Fields(const Value& value) : object_(value.get_if<Value::Object>()) {
        if (!object_) error_ = "Expected an object";
    }

    const Value* field(const char* key, bool required) {
        if (!object_) return nullptr;
        const auto it = object_->find(key);
        if (it != object_->end()) {
            ++seen_;
            return &it->second;
        }
        if (required) fail(key, "missing field");
        return nullptr;
    }
    void fail(const std::string& key, const std::string& why) {
        if (error_.empty()) error_ = key + ": " + why;
    }
    void string(const char* key, std::string& out) {
        if (const auto* value = field(key, true)) {
            const auto* s = value->get_if<std::string>();
            if (s && !s->empty()) out = *s;
            else fail(key, "expected a non-empty string");
        }
    }

    template<class Enum>
    void enumeration(const char* key, Enum& out, std::initializer_list<std::pair<std::string_view, Enum>> names) {
        std::string name;
        string(key, name);
        for (const auto& entry : names) {
            if (entry.first == name) {
                out = entry.second;
                return;
            }
        }
        fail(key, "unknown enum value");
    }
    template<class Integer>
    void integer(const char* key, Integer& out, bool required = false) {
        if (const auto* value = field(key, required)) {
            const auto* n = value->get_if<std::int64_t>();
            if (n && *n >= 0 && static_cast<std::uint64_t>(*n) <= std::numeric_limits<Integer>::max()) {
                out = static_cast<Integer>(*n);
            } else {
                fail(key, "expected a representable unsigned integer");
            }
        }
    }
    template<class T>
    void array(const char* key, std::vector<T>& out, void (*read)(Fields&, T&), bool required = false) {
        const auto* value = field(key, required);
        if (!value) return;
        const auto* items = value->get_if<Value::Array>();
        if (!items) {
            fail(key, "expected an array");
            return;
        }
        for (const auto& item : *items) {
            Fields nested(item);
            T entry;
            read(nested, entry);
            if (auto error = nested.finish(); !error.empty()) {
                fail(key + std::string("[") + std::to_string(out.size()) + "]", error);
                return;
            }
            out.push_back(std::move(entry));
        }
    }
    std::string finish() const {
        if (!error_.empty()) return error_;
        return seen_ == object_->size() ? "" : "Unknown object member";
    }

private:
    const Value::Object* object_;
    std::size_t seen_ = 0;
    std::string error_;
};

void read_pool(Fields& fields, PhysicalMemoryPool& pool) {
    using D = MemoryDomain;
    fields.string("pool_id", pool.pool_id.value);
    fields.enumeration("domain", pool.domain, {{"host_ram", D::HostRam}, {"discrete_vram", D::DiscreteVram},
        {"shared_soc_memory", D::SharedSocMemory}, {"npu_sram", D::NpuSram}, {"other", D::Other}});
    fields.integer("budget_bytes", pool.budget_bytes, true);
    fields.integer("safety_headroom_bytes", pool.safety_headroom_bytes);
    fields.integer("system_reserved_bytes", pool.system_reserved_bytes);
    fields.integer("weights_reserved_bytes", pool.weights_reserved_bytes);
    fields.integer("domain_reserved_bytes", pool.domain_reserved_bytes);
    fields.integer("kv_sub_budget_bytes", pool.kv_sub_budget_bytes);
}

void read_alias(Fields& fields, PoolAlias& alias) {
    fields.string("alias_name", alias.alias_name);
    fields.string("pool_id", alias.pool_id.value);
}

void read_placement(Fields& fields, ComputePlacement& placement) {
    using W = WorkloadClass;
    using U = ComputeUnitKind;
    fields.enumeration("workload_class", placement.workload_class, {{"inference", W::Inference}, {"vision", W::Vision},
        {"audio", W::Audio}, {"domain_compute", W::DomainCompute}, {"data_transfer", W::DataTransfer},
        {"background", W::Background}});
    fields.string("unit_id", placement.unit_id.value);
    fields.enumeration("unit_kind", placement.unit_kind, {{"cpu", U::Cpu}, {"gpu", U::Gpu}, {"npu", U::Npu},
        {"dsp", U::Dsp}, {"isp", U::Isp}, {"other", U::Other}});
    fields.integer("max_concurrency", placement.max_concurrency, true);
}
}  // namespace

core::Result<DeviceProfile> DeviceProfileLoader::from_value(const core::Value& config) {
    using Result = core::Result<DeviceProfile>;
    DeviceProfile profile;
    Fields fields(config);
    fields.string("profile_id", profile.profile_id);
    std::uint64_t version = 1;
    fields.integer("profile_version", version);
    profile.profile_version = DeviceProfileVersion{version};
    fields.integer("max_inference_concurrency", profile.max_inference_concurrency);
    fields.integer("queue_capacity", profile.queue_capacity);
    std::uint64_t timeout_ms = 0;
    fields.integer("queue_timeout_ms", timeout_ms);
    using Scale = std::ratio_divide<std::milli, core::Duration::period>;
    if (timeout_ms > std::numeric_limits<std::uint64_t>::max() / Scale::num ||
        timeout_ms * Scale::num / Scale::den > static_cast<std::uint64_t>(core::Duration::max().count())) {
        fields.fail("queue_timeout_ms", "timeout exceeds the steady clock range");
    } else {
        profile.queue_timeout = core::Duration(static_cast<core::Duration::rep>(timeout_ms * Scale::num / Scale::den));
    }
    fields.array("memory_pools", profile.memory_pools, read_pool, true);
    fields.array("pool_aliases", profile.pool_aliases, read_alias);
    fields.array("placements", profile.placements, read_placement);
    if (auto error = fields.finish(); !error.empty()) {
        return Result::failure({core::ErrorCode::InvalidArgument, std::move(error)});
    }
    auto valid = detail::validate_profile(profile);
    if (!valid.ok()) return Result::failure(std::move(valid).error());
    return Result::success(std::move(profile));
}

}  // namespace concrete::modules::resource
