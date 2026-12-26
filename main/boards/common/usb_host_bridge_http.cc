#include "usb_host_bridge.h"

#include <driver/usb_serial_jtag.h>
#include <esp_log.h>
#include <cJSON.h>
#include <mbedtls/base64.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

constexpr char kHttpTag[] = "UsbHttpProxy";
constexpr size_t kHttpRawChunkBytes = 540;  // 720 base64 chars
constexpr size_t kHttpB64BufBytes = 768;
constexpr size_t kMaxHttpResponseBytes = 65536;
constexpr int kDefaultTimeoutMs = 10000;

std::string ToLowerAscii(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

NetworkError MapProxyError(const std::string& err) {
    if (err == "dns_failed") {
        return NetworkError::DnsFailed();
    }
    if (err == "timeout") {
        return NetworkError::Timeout();
    }
    if (err == "tls_failed") {
        return NetworkError::TlsFailed();
    }
    if (err == "connect_failed") {
        return NetworkError::ConnectFailed();
    }
    if (err == "usb_disconnected" || err == "bridge_stopped") {
        return NetworkError::NetworkUnavailable();
    }
    return NetworkError::HttpFailed();
}

}  // namespace

struct UsbHostBridge::HttpProxyState {
    std::mutex mutex;
    std::condition_variable cv;
    bool ok = false;
    bool done = false;
    bool truncated = false;
    int status_code = 0;
    std::string error;
    std::map<std::string, std::string> headers;
    std::string body;
};

class UsbHostBridge::UsbProxyHttp final : public Http {
public:
    explicit UsbProxyHttp(UsbHostBridge& bridge) : bridge_(bridge) {}
    ~UsbProxyHttp() override { Close(); }

    void SetTimeout(int timeout_ms) override {
        if (timeout_ms > 0) {
            timeout_ms_ = std::clamp(timeout_ms, 1000, 30000);
        }
    }

    void SetHeader(const std::string& key, const std::string& value) override {
        req_headers_[key] = value;
    }

    void SetContent(std::string&& content) override { req_content_ = std::move(content); }

    void SetKeepAlive(bool enable) override { (void)enable; }

    NetworkResult<> Open(const std::string& method, const std::string& url) override {
        Close();
        if (!usb_serial_jtag_is_connected() || !bridge_.IsHostBridgeActive()) {
            return Fail(NetworkError::NetworkUnavailable());
        }
        if (method.empty() || url.empty()) {
            return Fail(NetworkError::InvalidArgument());
        }

        auto state = std::make_shared<HttpProxyState>();
        int req_id = 0;
        {
            std::lock_guard<std::mutex> lock(bridge_.http_mutex_);
            if (bridge_.http_requests_.size() >= 4) {
                return Fail(NetworkError::NetworkUnavailable());
            }
            req_id = static_cast<int>(bridge_.next_http_id_++);
            if (bridge_.next_http_id_ == 0 || bridge_.next_http_id_ > 0x70000000u) {
                bridge_.next_http_id_ = 1;
            }
            bridge_.http_requests_[req_id] = state;
        }

        cJSON* root = cJSON_CreateObject();
        cJSON* hdrs = cJSON_CreateObject();
        if (root == nullptr || hdrs == nullptr) {
            cJSON_Delete(root);
            cJSON_Delete(hdrs);
            ReleaseSlot(req_id);
            return Fail(NetworkError::HttpFailed());
        }
        cJSON_AddStringToObject(root, "type", "http_req_begin");
        cJSON_AddNumberToObject(root, "id", req_id);
        cJSON_AddStringToObject(root, "method", method.c_str());
        cJSON_AddStringToObject(root, "url", url.c_str());
        cJSON_AddNumberToObject(root, "timeout_ms", timeout_ms_);
        for (const auto& [k, v] : req_headers_) {
            cJSON_AddStringToObject(hdrs, k.c_str(), v.c_str());
        }
        cJSON_AddItemToObject(root, "headers", hdrs);
        char* printed = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        if (printed == nullptr) {
            ReleaseSlot(req_id);
            return Fail(NetworkError::HttpFailed());
        }
        const bool sent = bridge_.SendJsonLine(printed);
        cJSON_free(printed);
        if (!sent) {
            ReleaseSlot(req_id);
            return Fail(NetworkError::TransmitFailed());
        }

        req_id_ = req_id;
        state_ = std::move(state);
        opened_ = true;
        executed_ = false;
        read_offset_ = 0;

        if (!req_content_.empty()) {
            const bool ok =
                bridge_.SendHttpReqChunks(req_id_, req_content_.data(), req_content_.size());
            req_content_.clear();
            if (!ok) {
                Close();
                return Fail(NetworkError::TransmitFailed());
            }
        }
        return {};
    }

    NetworkResult<int> Write(const char* buffer, size_t buffer_size) override {
        if (!opened_ || req_id_ == 0) {
            return FailValue<int>(NetworkError::NotInitialized());
        }
        if (buffer == nullptr || buffer_size == 0) {
            return 0;
        }
        if (!bridge_.SendHttpReqChunks(req_id_, buffer, buffer_size)) {
            return FailValue<int>(NetworkError::TransmitFailed());
        }
        return static_cast<int>(buffer_size);
    }

    NetworkResult<int> GetStatusCode() override {
        auto ready = EnsureExecuted();
        if (!ready) {
            return std::unexpected(ready.error());
        }
        std::lock_guard<std::mutex> lock(state_->mutex);
        return state_->status_code;
    }

    std::string GetResponseHeader(const std::string& key) const override {
        if (!state_ || !executed_) {
            return {};
        }
        std::lock_guard<std::mutex> lock(state_->mutex);
        auto it = state_->headers.find(ToLowerAscii(key));
        return it != state_->headers.end() ? it->second : std::string{};
    }

    size_t GetBodyLength() override {
        if (!EnsureExecuted()) {
            return 0;
        }
        std::lock_guard<std::mutex> lock(state_->mutex);
        return state_->body.size();
    }

    NetworkResult<int> Read(char* buffer, size_t buffer_size) override {
        auto ready = EnsureExecuted();
        if (!ready) {
            return std::unexpected(ready.error());
        }
        if (buffer == nullptr || buffer_size == 0) {
            return 0;
        }
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (read_offset_ >= state_->body.size()) {
            return 0;
        }
        const size_t avail = state_->body.size() - read_offset_;
        const size_t n = std::min(buffer_size, avail);
        std::memcpy(buffer, state_->body.data() + read_offset_, n);
        read_offset_ += n;
        return static_cast<int>(n);
    }

    std::string ReadAll() override {
        if (!EnsureExecuted()) {
            return {};
        }
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (read_offset_ >= state_->body.size()) {
            return {};
        }
        std::string out = state_->body.substr(read_offset_);
        read_offset_ = state_->body.size();
        return out;
    }

    void Close() override {
        if (req_id_ != 0) {
            const int id = req_id_;
            req_id_ = 0;
            if (opened_ && !executed_ && usb_serial_jtag_is_connected()) {
                char buf[64];
                std::snprintf(buf, sizeof(buf), "{\"type\":\"http_req_cancel\",\"id\":%d}", id);
                bridge_.SendJsonLine(buf);
            }
            ReleaseSlot(id);
        }
        opened_ = false;
        executed_ = false;
        read_offset_ = 0;
        state_.reset();
    }

private:
    void ReleaseSlot(int id) {
        std::lock_guard<std::mutex> lock(bridge_.http_mutex_);
        bridge_.http_requests_.erase(id);
    }

    NetworkResult<> EnsureExecuted() {
        if (!opened_ || !state_ || req_id_ == 0) {
            return Fail(NetworkError::NotInitialized());
        }
        if (executed_) {
            if (!exec_result_) {
                return std::unexpected(exec_result_.error());
            }
            return {};
        }
        executed_ = true;
        char end_line[64];
        std::snprintf(end_line, sizeof(end_line), "{\"type\":\"http_req_end\",\"id\":%d}", req_id_);
        if (!bridge_.SendJsonLine(end_line)) {
            exec_result_ = Fail(NetworkError::TransmitFailed());
            return exec_result_;
        }

        std::unique_lock<std::mutex> lock(state_->mutex);
        const bool completed = state_->cv.wait_for(lock, std::chrono::milliseconds(timeout_ms_),
                                                   [this]() { return state_->done; });
        if (!completed) {
            ESP_LOGW(kHttpTag, "USB HTTP proxy timeout (id=%d, %dms)", req_id_, timeout_ms_);
            exec_result_ = Fail(NetworkError::Timeout());
            return exec_result_;
        }
        if (!state_->ok) {
            ESP_LOGW(kHttpTag, "USB HTTP proxy failed (id=%d): %s", req_id_, state_->error.c_str());
            exec_result_ = Fail(MapProxyError(state_->error));
            return exec_result_;
        }
        exec_result_ = {};
        return {};
    }

    UsbHostBridge& bridge_;
    int timeout_ms_ = kDefaultTimeoutMs;
    std::map<std::string, std::string> req_headers_;
    std::string req_content_;
    int req_id_ = 0;
    std::shared_ptr<HttpProxyState> state_;
    bool opened_ = false;
    bool executed_ = false;
    NetworkResult<> exec_result_{};
    size_t read_offset_ = 0;
};

class UsbHostBridge::UsbProxyNetwork final : public NetworkInterface {
public:
    UsbProxyNetwork(UsbHostBridge& bridge, NetworkInterface* fallback)
        : bridge_(bridge), fallback_(fallback) {}

    void SetFallback(NetworkInterface* fallback) { fallback_ = fallback; }

    std::unique_ptr<Http> CreateHttp(int connect_id = -1) override {
        (void)connect_id;
        return bridge_.CreateProxyHttp();
    }

    std::unique_ptr<Tcp> CreateTcp(int connect_id = -1) override {
        return fallback_ ? fallback_->CreateTcp(connect_id) : nullptr;
    }

    std::unique_ptr<Tcp> CreateSsl(int connect_id = -1) override {
        return fallback_ ? fallback_->CreateSsl(connect_id) : nullptr;
    }

    std::unique_ptr<Udp> CreateUdp(int connect_id = -1) override {
        return fallback_ ? fallback_->CreateUdp(connect_id) : nullptr;
    }

    std::unique_ptr<Mqtt> CreateMqtt(int connect_id = -1) override {
        return fallback_ ? fallback_->CreateMqtt(connect_id) : nullptr;
    }

    std::unique_ptr<WebSocket> CreateWebSocket(int connect_id = -1) override {
        return fallback_ ? fallback_->CreateWebSocket(connect_id) : nullptr;
    }

private:
    UsbHostBridge& bridge_;
    NetworkInterface* fallback_ = nullptr;
};

std::unique_ptr<Http> UsbHostBridge::CreateProxyHttp() {
    return std::make_unique<UsbProxyHttp>(*this);
}

NetworkInterface* UsbHostBridge::GetProxyNetwork(NetworkInterface* fallback) {
    std::lock_guard<std::mutex> lock(http_mutex_);
    if (!proxy_network_) {
        proxy_network_ = std::make_unique<UsbProxyNetwork>(*this, fallback);
    } else {
        static_cast<UsbProxyNetwork*>(proxy_network_.get())->SetFallback(fallback);
    }
    return proxy_network_.get();
}

bool UsbHostBridge::SendHttpReqChunks(int req_id, const char* data, size_t size) {
    std::vector<unsigned char> b64(kHttpB64BufBytes);
    std::string line;
    line.reserve(kHttpB64BufBytes + 48);
    char hdr[64];
    size_t offset = 0;
    while (offset < size) {
        const size_t n = std::min(kHttpRawChunkBytes, size - offset);
        size_t b64_len = 0;
        if (mbedtls_base64_encode(b64.data(), b64.size(), &b64_len,
                                  reinterpret_cast<const unsigned char*>(data + offset), n) != 0) {
            return false;
        }
        std::snprintf(hdr, sizeof(hdr), "{\"type\":\"http_req_chunk\",\"id\":%d,\"d\":\"", req_id);
        line.clear();
        line.append(hdr);
        line.append(reinterpret_cast<const char*>(b64.data()), b64_len);
        line.append("\"}");
        if (!SendJsonLine(line)) {
            return false;
        }
        offset += n;
    }
    return true;
}

void UsbHostBridge::HandleHttpResBegin(const cJSON* root) {
    const cJSON* id_item = cJSON_GetObjectItemCaseSensitive(root, "id");
    if (!cJSON_IsNumber(id_item)) {
        return;
    }
    const int req_id = static_cast<int>(id_item->valuedouble);
    std::shared_ptr<HttpProxyState> state;
    {
        std::lock_guard<std::mutex> lock(http_mutex_);
        auto it = http_requests_.find(req_id);
        if (it == http_requests_.end()) {
            return;
        }
        state = it->second;
    }
    const bool ok = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "ok"));
    const cJSON* status_item = cJSON_GetObjectItemCaseSensitive(root, "status");
    const cJSON* err_item = cJSON_GetObjectItemCaseSensitive(root, "error");
    const cJSON* hdrs = cJSON_GetObjectItemCaseSensitive(root, "headers");

    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->ok = ok;
        if (cJSON_IsNumber(status_item)) {
            state->status_code = static_cast<int>(status_item->valuedouble);
        }
        if (cJSON_IsString(err_item) && err_item->valuestring != nullptr) {
            state->error = err_item->valuestring;
        }
        if (cJSON_IsObject(hdrs)) {
            for (const cJSON* item = hdrs->child; item != nullptr; item = item->next) {
                if (item->string && cJSON_IsString(item) && item->valuestring) {
                    state->headers[ToLowerAscii(item->string)] = item->valuestring;
                }
            }
        }
        if (!ok) {
            state->done = true;
        }
    }
    if (!ok) {
        state->cv.notify_all();
    }
}

void UsbHostBridge::HandleHttpResChunk(const cJSON* root) {
    const cJSON* id_item = cJSON_GetObjectItemCaseSensitive(root, "id");
    const cJSON* data_item = cJSON_GetObjectItemCaseSensitive(root, "d");
    if (!cJSON_IsNumber(id_item) || !cJSON_IsString(data_item) ||
        data_item->valuestring == nullptr) {
        return;
    }
    const int req_id = static_cast<int>(id_item->valuedouble);
    std::shared_ptr<HttpProxyState> state;
    {
        std::lock_guard<std::mutex> lock(http_mutex_);
        auto it = http_requests_.find(req_id);
        if (it == http_requests_.end()) {
            return;
        }
        state = it->second;
    }
    const size_t b64_len = std::strlen(data_item->valuestring);
    if (b64_len == 0) {
        return;
    }
    std::vector<unsigned char> decoded((b64_len * 3) / 4 + 4);
    size_t out_len = 0;
    if (mbedtls_base64_decode(decoded.data(), decoded.size(), &out_len,
                              reinterpret_cast<const unsigned char*>(data_item->valuestring),
                              b64_len) != 0 ||
        out_len == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->body.size() >= kMaxHttpResponseBytes) {
        state->truncated = true;
        return;
    }
    const size_t take = std::min(out_len, kMaxHttpResponseBytes - state->body.size());
    state->body.append(reinterpret_cast<const char*>(decoded.data()), take);
    if (take < out_len) {
        state->truncated = true;
    }
}

void UsbHostBridge::HandleHttpResEnd(const cJSON* root) {
    const cJSON* id_item = cJSON_GetObjectItemCaseSensitive(root, "id");
    if (!cJSON_IsNumber(id_item)) {
        return;
    }
    const int req_id = static_cast<int>(id_item->valuedouble);
    std::shared_ptr<HttpProxyState> state;
    {
        std::lock_guard<std::mutex> lock(http_mutex_);
        auto it = http_requests_.find(req_id);
        if (it == http_requests_.end()) {
            return;
        }
        state = it->second;
    }
    const bool ok = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "ok"));
    const cJSON* err_item = cJSON_GetObjectItemCaseSensitive(root, "error");
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (!ok) {
            state->ok = false;
            if (cJSON_IsString(err_item) && err_item->valuestring != nullptr) {
                state->error = err_item->valuestring;
            }
        }
        state->done = true;
    }
    state->cv.notify_all();
}

void UsbHostBridge::CancelAllHttpRequests(const char* error) {
    std::vector<std::shared_ptr<HttpProxyState>> active;
    {
        std::lock_guard<std::mutex> lock(http_mutex_);
        active.reserve(http_requests_.size());
        for (auto& [_, st] : http_requests_) {
            active.push_back(st);
        }
    }
    for (auto& st : active) {
        {
            std::lock_guard<std::mutex> lock(st->mutex);
            if (!st->done) {
                st->ok = false;
                st->error = error ? error : "cancelled";
                st->done = true;
            }
        }
        st->cv.notify_all();
    }
}
