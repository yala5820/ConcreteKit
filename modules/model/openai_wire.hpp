#pragma once

#include <concrete/modules/model/openai_http_provider.hpp>
#include "exchange.hpp"

namespace concrete::modules::model::detail {
core::Result<HttpRequest> http_request(const OpenAiHttpProviderConfig&, const cm::ModelRequest&,
                                      bool stream, const core::CancelToken&);
bool read_completion(std::string_view json, bool stream, Exchange&);

class SseDecoder final : public IHttpStreamSink {
public:
    explicit SseDecoder(Exchange& exchange) : exchange_(exchange) {}
    bool on_chunk(std::string_view chunk) override;
    bool complete();
private:
    bool end_line();
    bool dispatch();
    Exchange& exchange_;
    std::string line_;
    std::string data_;
    bool done_ = false;
};
}  // namespace concrete::modules::model::detail
