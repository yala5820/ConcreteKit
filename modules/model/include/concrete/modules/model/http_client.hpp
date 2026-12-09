#pragma once

#include <concrete/modules/model/model_fwd.hpp>
#include <concrete/contracts/core/cancel.hpp>
#include <concrete/contracts/core/result.hpp>
#include <concrete/contracts/core/time.hpp>

#include <string>
#include <string_view>
#include <vector>

namespace concrete::modules::model {
struct HttpHeader {
    std::string name;
    std::string value;
};

struct HttpRequest {
    std::string method;
    std::string url;
    std::vector<HttpHeader> headers;
    std::string body;
    core::Deadline deadline;
    core::CancelToken cancel_token;
    std::string request_tag;
};

struct HttpResponse {
    int status_code = 0;
    std::vector<HttpHeader> headers;
    std::string body;
    bool transport_closed_confirmed = false;
};

class IHttpStreamSink {
public:
    virtual ~IHttpStreamSink() = default;
    virtual bool on_chunk(std::string_view chunk) = 0;
};

class IHttpClient {
public:
    virtual ~IHttpClient() = default;
    virtual core::Result<HttpResponse> send(const HttpRequest&) = 0;
    // Deliver successful response body bytes in order, before returning. On early
    // stop return the available status and explicit transport stop evidence.
    virtual core::Result<HttpResponse> send_stream(const HttpRequest&, IHttpStreamSink&) = 0;
    virtual void cancel(std::string_view request_tag) noexcept = 0;
};
}  // namespace concrete::modules::model
