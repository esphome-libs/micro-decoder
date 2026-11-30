// Copyright 2026 Kevin Ahrendt
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "platform/http_client.h"

#include "platform/logging.h"
#include <esp_err.h>
#include <esp_http_client.h>

#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
#include <esp_crt_bundle.h>
#endif

#include <charconv>
#include <cstring>
#include <string>
#include <system_error>

namespace micro_decoder {

static constexpr const char* TAG = "micro_decoder.http_client";

static constexpr uint8_t MAX_REDIRECTIONS = 5;
static constexpr uint8_t MAX_HEADER_ATTEMPTS = HTTP_MAX_CONNECT_ATTEMPTS;

/// @brief Timeout esp_http_client_init() substitutes for a timeout_ms of zero
/// esp_http_client_set_timeout_ms() stores zero as is, so a reused handle has to be given the
/// substituted value explicitly to behave like a fresh one.
static constexpr uint32_t ESP_HTTP_DEFAULT_TIMEOUT_MS = 5000;

/// @brief Builds the Host header value esp_http_client_init() would derive from url
/// The URL's authority without userinfo. The port is read as a number, as esp_http_client
/// does, and left out when it is 80 or 443, so ":080" becomes nothing and ":08097" becomes
/// ":8097". IPv6 literals keep the brackets they have in the URL.
/// @param url Absolute HTTP or HTTPS URL
/// @return The header value, or an empty string if url has no authority
static std::string host_header_for(const std::string& url) {
    size_t start = url.find("://");
    if (start == std::string::npos) {
        return {};
    }
    start += 3;
    size_t end = url.find_first_of("/?#", start);
    if (end == std::string::npos) {
        end = url.size();
    }
    size_t at = url.rfind('@', end - 1);
    if (at != std::string::npos && at >= start) {
        start = at + 1;
    }
    std::string host = url.substr(start, end - start);
    // A port follows the last ':' unless that colon sits inside an IPv6 literal
    size_t colon = host.rfind(':');
    size_t bracket = host.rfind(']');
    if (colon != std::string::npos && (bracket == std::string::npos || colon > bracket)) {
        const char* first = host.data() + colon + 1;
        const char* last = host.data() + host.size();
        unsigned port = 0;
        auto [ptr, ec] = std::from_chars(first, last, port);
        if (first == last) {
            host.erase(colon);
        } else if (ec == std::errc{} && ptr == last) {
            host.erase(colon);
            static constexpr unsigned HTTP_PORT = 80;
            static constexpr unsigned HTTPS_PORT = 443;
            if (port != HTTP_PORT && port != HTTPS_PORT) {
                host += ':';
                host += std::to_string(port);
            }
        }
    }
    return host;
}

// ============================================================================
// EspHttpClient
// ============================================================================

/// @brief ESP-IDF HttpClient implementation using esp_http_client
class EspHttpClient final : public HttpClient {
public:
    EspHttpClient() = default;

    ~EspHttpClient() override {
        this->cleanup();
    }

    /// @brief Opens an HTTP connection and begins streaming via esp_http_client
    /// @param request Connection settings, timeouts, and cancellation hook
    /// @return true on success (2xx status), false on connection error or non-2xx status
    bool open(const HttpRequest& request) override {
        // Drops any previous connection but keeps the handle, which is reused below
        this->close();
        this->complete_ = false;
        this->response_ = HttpResponse{};

        esp_http_client_config_t cfg = {};
        cfg.url = request.url.c_str();
        cfg.disable_auto_redirect = false;
        cfg.max_redirection_count = MAX_REDIRECTIONS;
        cfg.event_handler = http_event_handler;
        cfg.user_data = this;
        cfg.buffer_size = static_cast<int>(request.rx_buffer_size);
        cfg.keep_alive_enable = true;
        const uint32_t connect_timeout_ms = request.connect_timeout_ms == 0
                                                ? ESP_HTTP_DEFAULT_TIMEOUT_MS
                                                : request.connect_timeout_ms;
        cfg.timeout_ms = static_cast<int>(connect_timeout_ms);
        if (!request.user_agent.empty()) {
            cfg.user_agent = request.user_agent.c_str();
        }

        // Set up TLS whatever the scheme: a plain HTTP request never touches it, and cfg also
        // builds the fresh handle the redirect loop below moves to when an http:// URL
        // redirects to https://, which needs it to verify the server
        if (!request.ca_certificate.empty()) {
            cfg.cert_pem = request.ca_certificate.c_str();
        } else {
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
            cfg.crt_bundle_attach = esp_crt_bundle_attach;
#endif
        }

        if (this->client_ != nullptr) {
            if (!this->reset_for(request.url, connect_timeout_ms)) {
                // Fall back to a fresh handle rather than fail the playback
                this->cleanup();
            }
        }
        if (this->client_ == nullptr) {
            this->client_ = esp_http_client_init(&cfg);
            if (this->client_ == nullptr) {
                MD_LOGE(TAG, "esp_http_client_init failed");
                return false;
            }
        }

        esp_err_t err = esp_http_client_open(this->client_, 0);
        if (err != ESP_OK) {
            MD_LOGE(TAG, "Failed to open URL: %s", esp_err_to_name(err));
            this->cleanup();
            return false;
        }

        int64_t header_len = esp_http_client_fetch_headers(this->client_);
        // The fetch above is attempt one, so the loop adds MAX_HEADER_ATTEMPTS - 1 more. Starting
        // at zero would spend one connect_timeout_ms more than the budget the decoder waits out
        uint8_t attempts = 1;
        while (header_len < 0 && attempts < MAX_HEADER_ATTEMPTS) {
            if (header_len != -ESP_ERR_HTTP_EAGAIN) {
                MD_LOGE(TAG, "Failed to fetch headers");
                this->cleanup();
                return false;
            }
            if (request.cancel_check != nullptr && request.cancel_check(request.cancel_context)) {
                MD_LOGD(TAG, "Cancelled while fetching headers");
                this->cleanup();
                return false;
            }
            this->cleanup();
            this->response_ = HttpResponse{};
            // Reconnect from a fresh state rather than calling fetch_headers() again on the
            // same handle. ESP_ERR_HTTP_EAGAIN leaves the client in a state where it can miss
            // headers that arrive afterwards, so the same handle may never report them however
            // long it is polled. A slow response -- speech synthesised on demand, for instance
            // -- depends on this. cfg is unchanged across retries; cert_pem and
            // crt_bundle_attach persist.
            this->client_ = esp_http_client_init(&cfg);
            if (this->client_ == nullptr) {
                MD_LOGE(TAG, "esp_http_client_init failed in retry loop");
                return false;
            }
            esp_err_t retry_err = esp_http_client_open(this->client_, 0);
            if (retry_err != ESP_OK) {
                MD_LOGE(TAG, "Failed to open URL in retry: %s", esp_err_to_name(retry_err));
                this->cleanup();
                return false;
            }
            header_len = esp_http_client_fetch_headers(this->client_);
            ++attempts;
        }

        if (header_len < 0) {
            MD_LOGE(TAG, "Failed to fetch headers after %u attempts", attempts);
            this->cleanup();
            return false;
        }

        int status = esp_http_client_get_status_code(this->client_);

        // Follow redirects manually. Note cfg.disable_auto_redirect only applies to
        // esp_http_client_perform(), not the open/fetch_headers path used here.
        uint8_t redirect_count = 0;
        while (redirect_count < MAX_REDIRECTIONS) {
            const esp_http_client_transport_t transport =
                esp_http_client_get_transport_type(this->client_);
            if (esp_http_client_set_redirection(this->client_) != ESP_OK) {
                break;
            }
            if (esp_http_client_get_transport_type(this->client_) != transport) {
                // A handle keeps the transport (TCP or TLS) it picked on its first connect on
                // ESP-IDF 6.x, and on 5.5 with custom transports, so following an http:// to
                // https:// redirect on it would send the request in plain text to the TLS
                // port. Continue on a fresh handle built for the target instead. A change of
                // scheme means Location held an absolute URL, so it can be used as is.
                // Copied out first: the event handler writes location_ during the next fetch.
                const std::string target = this->location_;
                MD_LOGD(TAG, "Redirect changes scheme; continuing on a fresh HTTP client");
                this->cleanup();
                cfg.url = target.c_str();  // esp_http_client_init() copies it
                this->client_ = esp_http_client_init(&cfg);
                if (this->client_ == nullptr) {
                    MD_LOGE(TAG, "esp_http_client_init failed for redirect");
                    return false;
                }
            }
            err = esp_http_client_open(this->client_, 0);
            if (err != ESP_OK) {
                this->cleanup();
                return false;
            }
            header_len = esp_http_client_fetch_headers(this->client_);
            if (header_len < 0) {
                this->cleanup();
                return false;
            }
            status = esp_http_client_get_status_code(this->client_);
            ++redirect_count;
        }

        static constexpr int HTTP_OK_MIN = 200;
        static constexpr int HTTP_OK_MAX = 300;
        if (status < HTTP_OK_MIN || status >= HTTP_OK_MAX) {
            MD_LOGE(TAG, "HTTP error: %d", status);
            this->cleanup();
            return false;
        }

        // The headers are in, so the connect timeout has done its job. Body reads take the
        // short timeout from here on, which is how often the reader can notice a stop request.
        esp_http_client_set_timeout_ms(this->client_, static_cast<int>(request.read_timeout_ms));

        this->response_.status_code = status;
        this->connected_ = true;
        MD_LOGD(TAG, "Connected: status=%d content-type='%s'", status,
                this->response_.content_type.c_str());
        return true;
    }

    /// @brief Returns the HTTP response metadata captured during the event callback
    /// @note Valid after a successful open()
    /// @return HttpResponse with the HTTP status code and Content-Type string
    const HttpResponse& response_info() const override {
        return this->response_;
    }

    /// @brief Reads the next chunk of response body data
    /// @param[out] buffer Destination buffer for received bytes
    /// @param max_length Maximum number of bytes to read
    /// @return Bytes read (>0), 0 when no data is available (check is_complete() for EOF), -1 on
    /// error
    int read(uint8_t* buffer, size_t max_length) override {
        if (this->client_ == nullptr || !this->connected_) {
            return -1;
        }
        if (this->complete_) {
            return 0;
        }
        int received = esp_http_client_read(this->client_, reinterpret_cast<char*>(buffer),
                                            static_cast<int>(max_length));
        if (received < 0) {
            if (received == -ESP_ERR_HTTP_EAGAIN) {
                return 0;  // Timeout, retry
            }
            return -1;
        }
        if (received == 0 && esp_http_client_is_complete_data_received(this->client_)) {
            this->complete_ = true;
        }
        return received;
    }

    /// @brief Returns true when the HTTP response body has been fully received
    /// @return true when all body data has been received, false otherwise
    bool is_complete() const override {
        return this->complete_;
    }

    /// @brief Closes the HTTP connection, keeping the esp_http_client handle for the next open()
    /// @note Safe to call multiple times; a no-op if already closed. The handle, with its
    /// receive buffer and TLS transport, is only freed by the destructor.
    void close() override {
        this->connected_ = false;
        if (this->client_ != nullptr) {
            esp_http_client_close(this->client_);
            // Body bytes cached during the header fetch belong to the old response
            esp_http_client_clear_response_buffer(this->client_);
        }
    }

private:
    /// @brief Handles HTTP client events from esp_http_client
    static esp_err_t http_event_handler(esp_http_client_event_t* evt) {
        auto* self = static_cast<EspHttpClient*>(evt->user_data);
        if (evt->event_id == HTTP_EVENT_ON_HEADER) {
            if (strcasecmp(evt->header_key, "Content-Type") == 0) {
                self->response_.content_type = evt->header_value;
            } else if (strcasecmp(evt->header_key, "Location") == 0) {
                // Kept for a redirect that changes scheme; see open()
                self->location_ = evt->header_value;
            }
        }
        return ESP_OK;
    }

    /// @brief Points the existing handle at request.url, clearing state left by the last request
    /// @note Settings fixed at esp_http_client_init() time (receive buffer, User-Agent, TLS
    /// certificates) carry over from the request the handle was created for, which callers
    /// keep unchanged across opens; see HttpClient::open().
    /// @param url URL of the next request
    /// @param connect_timeout_ms Connect and header-fetch timeout for the next request
    /// @return true if the handle is ready to open, false if it should be replaced
    bool reset_for(const std::string& url, uint32_t connect_timeout_ms) {
        // set_url() only overwrites credentials when the new URL carries some, so clear any
        // a previous URL left behind rather than send them to this host
        esp_http_client_set_username(this->client_, nullptr);
        esp_http_client_set_password(this->client_, nullptr);
        esp_http_client_set_authtype(this->client_, HTTP_AUTH_TYPE_NONE);
        // A previous request may have followed redirects to another URL, and switched to
        // the read timeout once its headers were in
        esp_http_client_reset_redirect_counter(this->client_);
        esp_http_client_set_timeout_ms(this->client_, static_cast<int>(connect_timeout_ms));
        const esp_http_client_transport_t old_transport =
            esp_http_client_get_transport_type(this->client_);
        esp_err_t err = esp_http_client_set_url(this->client_, url.c_str());
        if (err != ESP_OK) {
            MD_LOGW(TAG, "Could not reuse HTTP client: %s", esp_err_to_name(err));
            return false;
        }
        // The handle keeps the transport (TCP or TLS) it picked on its first connect: ESP-IDF
        // 6.x, and 5.5 with custom transports enabled, only choose one while none is set, and
        // nothing clears it. Changing scheme needs a fresh handle. Comparing schemes here is
        // enough because open() never leaves a handle whose scheme and transport disagree:
        // a redirect that changes scheme continues on a fresh handle.
        if (esp_http_client_get_transport_type(this->client_) != old_transport) {
            MD_LOGD(TAG, "URL scheme changed; replacing the HTTP client");
            return false;
        }
        // set_url() rewrites Host only when the host name changes, and then without the
        // port, so a change of port alone (one server's 8123 to another's 8097 on the same
        // box) would keep the old header. Set it the way esp_http_client_init() would.
        const std::string host = host_header_for(url);
        if (host.empty() ||
            esp_http_client_set_header(this->client_, "Host", host.c_str()) != ESP_OK) {
            MD_LOGW(TAG, "Could not set the Host header on a reused HTTP client");
            return false;
        }
        return true;
    }

    /// @brief Closes and frees the HTTP client handle
    void cleanup() {
        this->connected_ = false;
        if (this->client_ != nullptr) {
            esp_http_client_close(this->client_);
            esp_http_client_cleanup(this->client_);
            this->client_ = nullptr;
        }
    }

    // Struct fields
    HttpResponse response_;
    /// @brief Location header of the latest response, for redirects that change scheme
    std::string location_;

    // Pointer fields
    esp_http_client_handle_t client_{nullptr};

    // bool fields
    bool complete_{false};
    bool connected_{false};
};

// ============================================================================
// Factory
// ============================================================================

std::unique_ptr<HttpClient> create_http_client() {
    return std::make_unique<EspHttpClient>();
}

}  // namespace micro_decoder
