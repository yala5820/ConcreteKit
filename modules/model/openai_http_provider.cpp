#include "openai_wire.hpp"

#include <algorithm>
#include <string_view>

namespace concrete::modules::model {
namespace cm = concrete::model;
using detail::Reply;
namespace {
bool header_value(std::string_view s) {
    return std::all_of(s.begin(), s.end(), [](unsigned char c) { return c == '\t' || (c >= 32 && c != 127); });
}

bool extra_header(const HttpHeader& header) {
    if (header.name.empty() || !header_value(header.value)) return false;
    std::string name;
    for (char c : header.name) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
        const bool token = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            std::string_view("!#$%&'*+-.^_`|~").find(c) != std::string_view::npos;
        if (!token) return false;
        name += c;
    }
    // Only the per-request cache scope may supply these headers.
    return name.find("x-concrete-cache-") != 0;
}

core::Error http_error(int status) {
    using Code = core::ErrorCode;
    auto code = Code::BackendError;
    if (status == 401) code = Code::Unauthorized;
    else if (status == 403) code = Code::PermissionDenied;
    else if (status >= 400 && status < 500 && status != 429) code = Code::InvalidArgument;
    return {code, "Inference HTTP status " + std::to_string(status), {}, status == 429 || (status >= 500 && status < 600)};
}
}  // namespace

core::Result<std::unique_ptr<OpenAiHttpModelProvider>> OpenAiHttpModelProvider::create(
    OpenAiHttpProviderConfig config, IHttpClient& client) {
    using Result = core::Result<std::unique_ptr<OpenAiHttpModelProvider>>;
    if (config.endpoint_url.empty() || config.model_name.empty())
        return Result::failure({core::ErrorCode::InvalidArgument, "HTTP endpoint and model name are required"});
    if (!header_value(config.api_key) ||
        !std::all_of(config.extra_headers.begin(), config.extra_headers.end(), extra_header))
        return Result::failure({core::ErrorCode::InvalidArgument, "Invalid or reserved inference HTTP header"});
    if (!config.now) config.now = std::chrono::steady_clock::now;
    if (config.capabilities.model_id.empty()) config.capabilities.model_id = config.model_name;
    return Result::success(std::unique_ptr<OpenAiHttpModelProvider>(new OpenAiHttpModelProvider(std::move(config), client)));
}

OpenAiHttpModelProvider::OpenAiHttpModelProvider(OpenAiHttpProviderConfig config, IHttpClient& client)
    : config_(std::move(config)), client_(client), active_(std::make_unique<detail::ActiveRequests>()) {}
OpenAiHttpModelProvider::~OpenAiHttpModelProvider() = default;
const cm::InferenceCapabilities& OpenAiHttpModelProvider::capabilities() const noexcept { return config_.capabilities; }
Reply OpenAiHttpModelProvider::infer(const cm::ModelRequest& request) { return run(request, nullptr); }
Reply OpenAiHttpModelProvider::infer_stream(const cm::ModelRequest& request, cm::IStreamObserver& observer) {
    return run(request, &observer);
}
void OpenAiHttpModelProvider::request_cancel(const cm::ModelRequestId& id) noexcept {
    active_->cancel(id);
    client_.cancel(id.value);
}

Reply OpenAiHttpModelProvider::run(const cm::ModelRequest& request, cm::IStreamObserver* observer) {
    return active_->run(request, capabilities(), observer, config_.now, [&](detail::Exchange& exchange) {
        auto http = detail::http_request(config_, request, observer != nullptr, exchange.token);
        if (!http.ok()) return detail::reject(http.error());
        if (exchange.token.is_cancelled()) return detail::reject({core::ErrorCode::Cancelled, "Cancelled before HTTP send"});
        if (request.deadline.is_expired(config_.now())) return detail::reject({core::ErrorCode::Timeout, "Deadline before HTTP send"});
        detail::SseDecoder decoder(exchange);
        auto reply = observer ? client_.send_stream(http.value(), decoder) : client_.send(http.value());
        if (!reply.ok()) exchange.response.error = reply.error();
        else {
            const auto& received = reply.value();
            exchange.response.backend_stopped_confirmed = received.transport_closed_confirmed;
            if (received.status_code < 200 || received.status_code >= 300) exchange.response.error = http_error(received.status_code);
            else if (!(observer ? decoder.complete() : detail::read_completion(received.body, false, exchange)))
                exchange.response.error = core::Error{core::ErrorCode::BackendError, "Invalid or truncated HTTP completion"};
        }
        return exchange.finish();
    });
}
}  // namespace concrete::modules::model
