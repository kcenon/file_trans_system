/**
 * @file cloud_http_client.cpp
 * @brief Unified HTTP client adapter implementation for cloud storage
 * @version 0.1.0
 */

#include "kcenon/file_transfer/cloud/cloud_http_client.h"
#include "kcenon/file_transfer/cloud/cloud_utils.h"

#include <random>
#include <thread>
#include <utility>
#include <vector>

#include "kcenon/file_transfer/config/feature_flags.h"

#if KCENON_WITH_NETWORK_SYSTEM
#include <kcenon/network/facade/http_facade.h>
#endif

namespace kcenon::file_transfer {

// ============================================================================
// Implementation
// ============================================================================

struct cloud_http_client::impl {
    std::chrono::milliseconds timeout{30000};
    bool available = false;

    explicit impl(std::chrono::milliseconds t) : timeout(t) {
#if KCENON_WITH_NETWORK_SYSTEM
        available = true;
#else
        available = false;
#endif
    }

#if KCENON_WITH_NETWORK_SYSTEM
    static auto convert_response(
        const kcenon::network::http::http_response& resp) -> http_response_base {
        http_response_base result;
        result.status_code = resp.status_code;
        for (const auto& [k, v] : resp.headers) {
            result.headers[k] = v;
        }
        result.body = resp.body;
        return result;
    }

    auto execute(
        const std::string& method,
        const std::string& url,
        const std::vector<uint8_t>& body,
        const std::map<std::string, std::string>& headers)
        -> result<http_response_base> {
        kcenon::network::facade::http_facade::client_config cfg{};
        cfg.timeout = timeout;

        std::string rest = url;
        bool tls = false;
        uint16_t default_port = 80;
        if (rest.rfind("https://", 0) == 0) {
            tls = true;
            default_port = 443;
            rest.erase(0, 8);
        } else if (rest.rfind("http://", 0) == 0) {
            rest.erase(0, 7);
        }

        std::string authority = rest;
        std::string target = "/";
        if (const auto slash = rest.find('/'); slash != std::string::npos) {
            authority = rest.substr(0, slash);
            target = rest.substr(slash);
        }

        std::string host = authority;
        uint16_t port = default_port;
        if (!authority.empty() && authority.front() == '[') {
            const auto rb = authority.find(']');
            if (rb == std::string::npos) {
                return unexpected{error{error_code::invalid_configuration,
                    "Malformed IPv6 URL authority"}};
            }
            host = authority.substr(1, rb - 1);
            if (rb + 1 < authority.size() && authority[rb + 1] == ':') {
                port = static_cast<uint16_t>(std::stoi(authority.substr(rb + 2)));
            }
        } else if (const auto colon = authority.rfind(':'); colon != std::string::npos) {
            host = authority.substr(0, colon);
            port = static_cast<uint16_t>(std::stoi(authority.substr(colon + 1)));
        }

        cfg.host = std::move(host);
        cfg.port = port;
        cfg.use_tls = tls;

        kcenon::network::http::http_request req{};
        req.method = method;
        req.target = std::move(target);
        req.body = body;
        req.headers.assign(headers.begin(), headers.end());

        auto response = kcenon::network::facade::http_facade::send_request(cfg, req);
        if (!response.is_ok()) {
            return unexpected{error{error_code::internal_error,
                "HTTP " + method + " request failed: " + response.error().message}};
        }
        return convert_response(response.value());
    }
#endif
};

// ============================================================================
// Constructor / Destructor
// ============================================================================

cloud_http_client::cloud_http_client(std::chrono::milliseconds timeout)
    : impl_(std::make_unique<impl>(timeout)) {}

cloud_http_client::~cloud_http_client() = default;

cloud_http_client::cloud_http_client(cloud_http_client&&) noexcept = default;
auto cloud_http_client::operator=(cloud_http_client&&) noexcept
    -> cloud_http_client& = default;

// ============================================================================
// HTTP Operations
// ============================================================================

auto cloud_http_client::get(
    const std::string& url,
    const std::map<std::string, std::string>& query,
    const std::map<std::string, std::string>& headers)
    -> result<http_response_base> {
#if KCENON_WITH_NETWORK_SYSTEM
    std::string full_url = url;
    if (!query.empty()) {
        auto url_encode = [](const std::string& s) {
            static constexpr char kHex[] = "0123456789ABCDEF";
            std::string out;
            out.reserve(s.size());
            for (unsigned char c : s) {
                if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
                    out.push_back(static_cast<char>(c));
                } else {
                    out.push_back('%');
                    out.push_back(kHex[c >> 4]);
                    out.push_back(kHex[c & 0x0F]);
                }
            }
            return out;
        };
        full_url += (full_url.find('?') == std::string::npos) ? "?" : "&";
        bool first = true;
        for (const auto& [k, v] : query) {
            if (!first) full_url += "&";
            first = false;
            full_url += url_encode(k) + "=" + url_encode(v);
        }
    }
    return impl_->execute("GET", full_url, {}, headers);
#else
    (void)url;
    (void)query;
    (void)headers;
    return unexpected{error{error_code::internal_error,
        "HTTP client not available (KCENON_WITH_NETWORK_SYSTEM not defined)"}};
#endif
}

auto cloud_http_client::post(
    const std::string& url,
    const std::string& body,
    const std::map<std::string, std::string>& headers)
    -> result<http_response_base> {
    std::vector<uint8_t> bytes(body.begin(), body.end());
    return post(url, bytes, headers);
}

auto cloud_http_client::post(
    const std::string& url,
    const std::vector<uint8_t>& body,
    const std::map<std::string, std::string>& headers)
    -> result<http_response_base> {
#if KCENON_WITH_NETWORK_SYSTEM
    return impl_->execute("POST", url, body, headers);
#else
    (void)url;
    (void)body;
    (void)headers;
    return unexpected{error{error_code::internal_error,
        "HTTP client not available (KCENON_WITH_NETWORK_SYSTEM not defined)"}};
#endif
}

auto cloud_http_client::put(
    const std::string& url,
    const std::string& body,
    const std::map<std::string, std::string>& headers)
    -> result<http_response_base> {
    std::vector<uint8_t> bytes(body.begin(), body.end());
    return put(url, bytes, headers);
}

auto cloud_http_client::put(
    const std::string& url,
    const std::vector<uint8_t>& body,
    const std::map<std::string, std::string>& headers)
    -> result<http_response_base> {
#if KCENON_WITH_NETWORK_SYSTEM
    return impl_->execute("PUT", url, body, headers);
#else
    (void)url;
    (void)body;
    (void)headers;
    return unexpected{error{error_code::internal_error,
        "HTTP client not available (KCENON_WITH_NETWORK_SYSTEM not defined)"}};
#endif
}

auto cloud_http_client::del(
    const std::string& url,
    const std::map<std::string, std::string>& headers)
    -> result<http_response_base> {
#if KCENON_WITH_NETWORK_SYSTEM
    return impl_->execute("DELETE", url, {}, headers);
#else
    (void)url;
    (void)headers;
    return unexpected{error{error_code::internal_error,
        "HTTP client not available (KCENON_WITH_NETWORK_SYSTEM not defined)"}};
#endif
}

auto cloud_http_client::head(
    const std::string& url,
    const std::map<std::string, std::string>& headers)
    -> result<http_response_base> {
#if KCENON_WITH_NETWORK_SYSTEM
    return impl_->execute("HEAD", url, {}, headers);
#else
    (void)url;
    (void)headers;
    return unexpected{error{error_code::internal_error,
        "HTTP client not available (KCENON_WITH_NETWORK_SYSTEM not defined)"}};
#endif
}

// ============================================================================
// Utilities
// ============================================================================

auto cloud_http_client::is_available() const noexcept -> bool {
    return impl_->available;
}

auto cloud_http_client::calculate_retry_delay(
    const cloud_retry_policy& policy,
    std::size_t attempt) -> std::chrono::milliseconds {
    return cloud_utils::calculate_retry_delay(policy, attempt);
}

// ============================================================================
// Factory Function
// ============================================================================

auto make_cloud_http_client(std::chrono::milliseconds timeout)
    -> std::shared_ptr<cloud_http_client> {
    return std::make_shared<cloud_http_client>(timeout);
}

}  // namespace kcenon::file_transfer
