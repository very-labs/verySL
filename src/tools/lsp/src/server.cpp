#include "vsl/lsp/server.hpp"

#include <cctype>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <sstream>
#include <thread>
#include <variant>
#include <vector>

namespace vsl::lsp {

namespace {

// ---------------------------------------------------------------------------
// Minimal zero-dependency JSON value / parser / serializer for LSP 3.17
// ---------------------------------------------------------------------------
struct Json {
    using Object = std::map<std::string, Json>;
    using Array = std::vector<Json>;
    using Storage = std::variant<std::nullptr_t, bool, i64, double, std::string, Array, Object>;

    Storage val{nullptr};

    Json() = default;
    Json(std::nullptr_t) : val(nullptr) {}
    Json(bool b) : val(b) {}
    Json(i64 i) : val(i) {}
    Json(int i) : val(static_cast<i64>(i)) {}
    Json(u32 i) : val(static_cast<i64>(i)) {}
    Json(double d) : val(d) {}
    Json(std::string s) : val(std::move(s)) {}
    Json(const char* s) : val(std::string(s)) {}
    Json(Array a) : val(std::move(a)) {}
    Json(Object o) : val(std::move(o)) {}

    bool is_null() const { return std::holds_alternative<std::nullptr_t>(val); }
    bool is_object() const { return std::holds_alternative<Object>(val); }
    bool is_array() const { return std::holds_alternative<Array>(val); }
    bool is_string() const { return std::holds_alternative<std::string>(val); }
    bool is_int() const { return std::holds_alternative<i64>(val); }

    const Object& as_object() const { return std::get<Object>(val); }
    const Array& as_array() const { return std::get<Array>(val); }
    const std::string& as_string() const { return std::get<std::string>(val); }
    i64 as_int() const {
        if (std::holds_alternative<i64>(val)) return std::get<i64>(val);
        if (std::holds_alternative<double>(val)) return static_cast<i64>(std::get<double>(val));
        return 0;
    }

    const Json* get(std::string_view key) const {
        if (!is_object()) return nullptr;
        const auto& obj = as_object();
        auto it = obj.find(std::string(key));
        return it == obj.end() ? nullptr : &it->second;
    }
};

std::string json_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    out.push_back('"');
    return out;
}

std::string json_dump(const Json& j) {
    if (j.is_null()) return "null";
    if (std::holds_alternative<bool>(j.val)) return std::get<bool>(j.val) ? "true" : "false";
    if (std::holds_alternative<i64>(j.val)) return std::to_string(std::get<i64>(j.val));
    if (std::holds_alternative<double>(j.val)) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.17g", std::get<double>(j.val));
        return std::string(buf);
    }
    if (j.is_string()) return json_escape(j.as_string());
    if (j.is_array()) {
        std::string out = "[";
        const auto& arr = j.as_array();
        for (size_t i = 0; i < arr.size(); ++i) {
            if (i > 0) out.push_back(',');
            out += json_dump(arr[i]);
        }
        out.push_back(']');
        return out;
    }
    std::string out = "{";
    bool first = true;
    for (const auto& [k, v] : j.as_object()) {
        if (!first) out.push_back(',');
        first = false;
        out += json_escape(k);
        out.push_back(':');
        out += json_dump(v);
    }
    out.push_back('}');
    return out;
}

class JsonParser {
public:
    explicit JsonParser(std::string_view s) : s_(s) {}

    bool parse(Json& out) {
        skip_ws();
        if (!parse_value(out)) return false;
        skip_ws();
        return pos_ == s_.size();
    }

private:
    void skip_ws() {
        while (pos_ < s_.size() && (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\r' || s_[pos_] == '\n')) {
            ++pos_;
        }
    }

    bool parse_value(Json& out) {
        skip_ws();
        if (pos_ >= s_.size()) return false;
        char c = s_[pos_];
        if (c == '{') return parse_object(out);
        if (c == '[') return parse_array(out);
        if (c == '"') {
            std::string str;
            if (!parse_string(str)) return false;
            out = Json(std::move(str));
            return true;
        }
        if (c == 't' && s_.substr(pos_, 4) == "true") { pos_ += 4; out = Json(true); return true; }
        if (c == 'f' && s_.substr(pos_, 5) == "false") { pos_ += 5; out = Json(false); return true; }
        if (c == 'n' && s_.substr(pos_, 4) == "null") { pos_ += 4; out = Json(nullptr); return true; }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) return parse_number(out);
        return false;
    }

    bool parse_string(std::string& out) {
        if (pos_ >= s_.size() || s_[pos_] != '"') return false;
        ++pos_;
        out.clear();
        while (pos_ < s_.size()) {
            char c = s_[pos_++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos_ >= s_.size()) return false;
                char e = s_[pos_++];
                switch (e) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        if (pos_ + 4 > s_.size()) return false;
                        unsigned int cp = 0;
                        for (int k = 0; k < 4; ++k) {
                            char h = s_[pos_++];
                            cp <<= 4;
                            if (h >= '0' && h <= '9') cp |= static_cast<unsigned int>(h - '0');
                            else if (h >= 'a' && h <= 'f') cp |= static_cast<unsigned int>(h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') cp |= static_cast<unsigned int>(h - 'A' + 10);
                            else return false;
                        }
                        if (cp < 0x80) out.push_back(static_cast<char>(cp));
                        else if (cp < 0x800) {
                            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                        } else {
                            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                        }
                        break;
                    }
                    default: out.push_back(e); break;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    bool parse_number(Json& out) {
        size_t start = pos_;
        if (s_[pos_] == '-') ++pos_;
        bool is_float = false;
        while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        if (pos_ < s_.size() && s_[pos_] == '.') {
            is_float = true;
            ++pos_;
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            is_float = true;
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        std::string num(s_.substr(start, pos_ - start));
        if (is_float) out = Json(std::strtod(num.c_str(), nullptr));
        else out = Json(static_cast<i64>(std::strtoll(num.c_str(), nullptr, 10)));
        return true;
    }

    bool parse_array(Json& out) {
        ++pos_;  // '['
        Json::Array arr;
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == ']') { ++pos_; out = Json(std::move(arr)); return true; }
        while (pos_ < s_.size()) {
            Json elem;
            if (!parse_value(elem)) return false;
            arr.push_back(std::move(elem));
            skip_ws();
            if (pos_ < s_.size() && s_[pos_] == ',') { ++pos_; continue; }
            if (pos_ < s_.size() && s_[pos_] == ']') { ++pos_; out = Json(std::move(arr)); return true; }
            return false;
        }
        return false;
    }

    bool parse_object(Json& out) {
        ++pos_;  // '{'
        Json::Object obj;
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == '}') { ++pos_; out = Json(std::move(obj)); return true; }
        while (pos_ < s_.size()) {
            skip_ws();
            std::string key;
            if (!parse_string(key)) return false;
            skip_ws();
            if (pos_ >= s_.size() || s_[pos_] != ':') return false;
            ++pos_;
            Json val;
            if (!parse_value(val)) return false;
            obj[std::move(key)] = std::move(val);
            skip_ws();
            if (pos_ < s_.size() && s_[pos_] == ',') { ++pos_; continue; }
            if (pos_ < s_.size() && s_[pos_] == '}') { ++pos_; out = Json(std::move(obj)); return true; }
            return false;
        }
        return false;
    }

    std::string_view s_;
    size_t pos_ = 0;
};

Json make_position_json(Position p) {
    return Json::Object{{"line", p.line}, {"character", p.character}};
}

Json make_range_json(Range r) {
    return Json::Object{{"start", make_position_json(r.start)},
                        {"end", make_position_json(r.end)}};
}

Position read_position(const Json* j) {
    if (!j || !j->is_object()) return {};
    Position p;
    if (const auto* l = j->get("line")) p.line = static_cast<u32>(l->as_int());
    if (const auto* c = j->get("character")) p.character = static_cast<u32>(c->as_int());
    return p;
}

Range read_range(const Json* j) {
    if (!j || !j->is_object()) return {};
    return {read_position(j->get("start")), read_position(j->get("end"))};
}

std::string uri_to_path(std::string_view uri) {
    if (uri.rfind("file://", 0) != 0) return {};
    std::string p(uri.substr(7));
    std::string out;
    out.reserve(p.size());
    for (size_t i = 0; i < p.size(); ++i) {
        if (p[i] == '%' && i + 2 < p.size()) {
            auto hex = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            int hi = hex(p[i + 1]), lo = hex(p[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(p[i]);
    }
    return out;
}

void send_response(std::ostream& out, const Json& id, Json result) {
    Json::Object resp;
    resp["jsonrpc"] = "2.0";
    resp["id"] = id;
    resp["result"] = std::move(result);
    LspServer::write_frame(out, json_dump(resp));
}

void send_error(std::ostream& out, const Json& id, int code, const std::string& message) {
    Json::Object resp;
    resp["jsonrpc"] = "2.0";
    resp["id"] = id;
    resp["error"] = Json::Object{{"code", code}, {"message", message}};
    LspServer::write_frame(out, json_dump(resp));
}

void send_notification(std::ostream& out, const std::string& method, Json params) {
    Json::Object notif;
    notif["jsonrpc"] = "2.0";
    notif["method"] = method;
    notif["params"] = std::move(params);
    LspServer::write_frame(out, json_dump(notif));
}

}  // namespace

void LspServer::write_frame(std::ostream& out, std::string_view json_body) {
    out << "Content-Length: " << json_body.size() << "\r\n\r\n" << json_body;
    out.flush();
}

bool LspServer::read_frame(std::istream& in, std::string& json_body_out) {
    std::string line;
    size_t content_len = 0;
    bool got_header = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) {
            if (got_header) break;
            continue;
        }
        const std::string prefix = "Content-Length:";
        if (line.size() >= prefix.size()) {
            bool match = true;
            for (size_t i = 0; i < prefix.size(); ++i) {
                if (std::tolower(static_cast<unsigned char>(line[i])) !=
                    std::tolower(static_cast<unsigned char>(prefix[i]))) {
                    match = false;
                    break;
                }
            }
            if (match) {
                const char* p = line.c_str() + prefix.size();
                while (*p == ' ' || *p == '\t') ++p;
                if (*p == '-' || *p == '\0' || !std::isdigit(static_cast<unsigned char>(*p))) {
                    return false;
                }
                char* endp = nullptr;
                unsigned long long val = std::strtoull(p, &endp, 10);
                constexpr unsigned long long kMaxContentLength = 64ull * 1024ull * 1024ull;
                if (endp == p || val > kMaxContentLength) return false;
                content_len = static_cast<size_t>(val);
                got_header = true;
            }
        }
    }
    if (!got_header) return false;
    json_body_out.assign(content_len, '\0');
    in.read(json_body_out.data(), static_cast<std::streamsize>(content_len));
    return static_cast<size_t>(in.gcount()) == content_len;
}

void LspServer::publish_diagnostics(const std::string& uri, std::ostream& out) {
    Json::Array diags_arr;
    for (const auto& d : session_.diagnostics(uri)) {
        int severity = (!d.code.empty() && d.code[0] == 'W') ? 2 : 1;  // 1=Error, 2=Warning
        diags_arr.push_back(Json::Object{
            {"range", make_range_json(d.range)},
            {"severity", severity},
            {"code", d.code},
            {"source", "verySL"},
            {"message", d.message},
        });
    }
    send_notification(out, "textDocument/publishDiagnostics",
                      Json::Object{{"uri", uri}, {"diagnostics", std::move(diags_arr)}});
}

void LspServer::publish_syntax_diagnostics(const std::string& uri, std::ostream& out) {
    Json::Array diags_arr;
    for (const auto& d : session_.syntax_diagnostics(uri)) {
        int severity = (!d.code.empty() && d.code[0] == 'W') ? 2 : 1;
        diags_arr.push_back(Json::Object{
            {"range", make_range_json(d.range)},
            {"severity", severity},
            {"code", d.code},
            {"source", "verySL"},
            {"message", d.message},
        });
    }
    send_notification(out, "textDocument/publishDiagnostics",
                      Json::Object{{"uri", uri}, {"diagnostics", std::move(diags_arr)}});
}

void LspServer::cancel_request(std::string_view id_key) {
    std::lock_guard<std::mutex> lk(cancel_mu_);
    std::string k(id_key);
    if (auto it = active_cancels_.find(k); it != active_cancels_.end()) {
        it->second->store(true, std::memory_order_release);
    } else {
        cancelled_ids_.insert(std::move(k));
    }
}

// ---------------------------------------------------------------------------
// Background worker pool (order-insensitive work only)
// ---------------------------------------------------------------------------

LspServer::~LspServer() { stop_background(); }

void LspServer::post_background(int priority, std::function<void()> fn) {
    {
        std::lock_guard<std::mutex> lk(bg_mu_);
        if (bg_stop_) return;
        // Stable insert: equal priorities keep FIFO order.
        auto it = bg_queue_.begin();
        while (it != bg_queue_.end() && it->priority >= priority) ++it;
        bg_queue_.insert(it, BackgroundTask{priority, std::move(fn)});
    }
    bg_cv_.notify_one();
}

void LspServer::background_loop() {
    while (true) {
        BackgroundTask task;
        {
            std::unique_lock<std::mutex> lk(bg_mu_);
            bg_cv_.wait(lk, [&]() { return bg_stop_ || !bg_queue_.empty(); });
            if (bg_stop_ && bg_queue_.empty()) return;
            if (bg_queue_.empty()) continue;
            task = std::move(bg_queue_.front());
            bg_queue_.pop_front();
            ++bg_active_;
        }
        try {
            task.fn();
        } catch (...) {
            // A background task must never take the server down.
        }
        {
            std::lock_guard<std::mutex> lk(bg_mu_);
            --bg_active_;
        }
        bg_idle_cv_.notify_all();
    }
}

void LspServer::start_background(std::ostream& out) {
    (void)out;
    std::lock_guard<std::mutex> lk(bg_mu_);
    if (bg_started_ || background_workers_ == 0) return;
    bg_started_ = true;
    bg_stop_ = false;
    bg_threads_.reserve(background_workers_);
    for (size_t i = 0; i < background_workers_; ++i) {
        bg_threads_.emplace_back([this]() { background_loop(); });
    }
}

void LspServer::stop_background() {
    std::vector<std::thread> threads;
    {
        std::lock_guard<std::mutex> lk(bg_mu_);
        if (!bg_started_) return;
        bg_stop_ = true;
        threads.swap(bg_threads_);
        bg_started_ = false;
    }
    bg_cv_.notify_all();
    bg_idle_cv_.notify_all();
    for (auto& t : threads) {
        if (t.joinable()) t.join();
    }
}

void LspServer::wait_background_idle() {
    std::unique_lock<std::mutex> lk(bg_mu_);
    bg_idle_cv_.wait(lk, [&]() { return bg_queue_.empty() && bg_active_ == 0; });
}

bool LspServer::handle_message(std::string_view json_body, std::ostream& out) {
    return dispatch_message(json_body, out);
}

bool LspServer::dispatch_message(std::string_view json_body, std::ostream& raw_out) {
    Json msg;
    JsonParser parser(json_body);
    if (!parser.parse(msg) || !msg.is_object()) return true;

    const Json* method_j = msg.get("method");
    if (!method_j || !method_j->is_string()) return true;
    const std::string& method = method_j->as_string();
    const Json* id_j = msg.get("id");
    const Json* params_j = msg.get("params");

    if (method == "$/cancelRequest") {
        if (params_j) {
            if (const auto* cid = params_j->get("id")) {
                cancel_request(json_dump(*cid));
            }
        }
        return true;
    }

    std::string id_key;
    std::shared_ptr<std::atomic<bool>> cancel_tok;
    if (id_j) {
        id_key = json_dump(*id_j);
        {
            std::lock_guard<std::mutex> lk(cancel_mu_);
            if (auto cit = cancelled_ids_.find(id_key); cit != cancelled_ids_.end()) {
                cancelled_ids_.erase(cit);
                std::lock_guard<std::mutex> olk(out_mu_);
                send_error(raw_out, *id_j, -32800, "Request cancelled");
                return true;
            }
            cancel_tok = std::make_shared<std::atomic<bool>>(false);
            active_cancels_[id_key] = cancel_tok;
        }
    }

    struct ActiveGuard {
        std::mutex& mu;
        std::unordered_map<std::string, std::shared_ptr<std::atomic<bool>>>& map;
        std::string key;
        ~ActiveGuard() {
            if (!key.empty()) {
                std::lock_guard<std::mutex> lk(mu);
                map.erase(key);
            }
        }
    } active_guard{cancel_mu_, active_cancels_, id_key};

    if (cancel_tok && before_request_hook_) {
        before_request_hook_(id_key, *cancel_tok);
    }
    if (cancel_tok && cancel_tok->load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> olk(out_mu_);
        send_error(raw_out, *id_j, -32800, "Request cancelled");
        return true;
    }

    // Foreground and background tasks share `session_`; hold the lock for the handler body.
    // Placed after the early cancel checks so an already-cancelled request never blocks on it.
    std::lock_guard<std::mutex> session_lk(session_mu_);

    std::ostringstream buffered;
    const bool check_cancel = (cancel_tok != nullptr && method != "initialize" && method != "shutdown");
    std::ostream& out = buffered;
    struct FlushGuard {
        bool check_cancel;
        std::ostringstream& buf;
        std::ostream& raw;
        std::mutex& out_mu;
        const Json* id_ptr;
        std::shared_ptr<std::atomic<bool>>& tok;
        ~FlushGuard() {
            std::lock_guard<std::mutex> olk(out_mu);
            if (check_cancel && tok && tok->load(std::memory_order_acquire)) {
                send_error(raw, *id_ptr, -32800, "Request cancelled");
            } else {
                const std::string s = buf.str();
                if (!s.empty()) {
                    raw << s;
                    raw.flush();
                }
            }
        }
    } flush_guard{check_cancel, buffered, raw_out, out_mu_, id_j, cancel_tok};

    if (method == "initialize") {
        if (params_j) {
            if (const auto* init = params_j->get("initializationOptions")) {
                if (const auto* cache_dir = init->get("cacheDir");
                    cache_dir && cache_dir->is_string()) {
                    session_.set_cache_dir(cache_dir->as_string());
                }
                if (const auto* root = init->get("projectRoot");
                    root && root->is_string()) {
                    const std::string root_dir = root->as_string();
                    if (async_mode_ && background_workers_ > 0) {
                        // Project scan is order-insensitive w.r.t. document edits, so it runs in
                        // the background and the initialize handshake returns immediately.
                        post_background(0, [this, root_dir, &raw_out]() {
                            std::lock_guard<std::mutex> lk(session_mu_);
                            const auto st = session_.scan_project(root_dir);
                            Json::Object p;
                            p["type"] = 3;  // Info
                            p["message"] = "verySL project scan: files=" + std::to_string(st.files) +
                                           " parsed=" + std::to_string(st.parsed) +
                                           " cache_hits=" + std::to_string(st.cache_hits) +
                                           " snapshot=" + (st.snapshot_hit ? "yes" : "no");
                            std::lock_guard<std::mutex> olk(out_mu_);
                            send_notification(raw_out, "window/logMessage", std::move(p));
                        });
                    } else {
                        (void)session_.scan_project(root_dir);
                    }
                }
            }
        }
        Json::Object caps;
        caps["textDocumentSync"] = 2;  // Incremental!
        caps["completionProvider"] = Json::Object{
            {"triggerCharacters", Json::Array{":", "#", "[", "!", ".", ">", "/", "{"}},
        };
        caps["hoverProvider"] = true;
        caps["definitionProvider"] = true;
        caps["referencesProvider"] = true;
        caps["renameProvider"] = true;
        caps["executeCommandProvider"] = Json::Object{
            {"commands", Json::Array{"vsl.refactor.rename", "vsl.refactor.changeType",
                                     "vsl.refactor.inline", "vsl.refactor.extract",
                                     "vsl.refactor.move", "vsl.refactor.undo"}},
        };
        caps["documentFormattingProvider"] = true;
        caps["workspaceSymbolProvider"] = true;
        caps["semanticTokensProvider"] = Json::Object{
            {"legend", Json::Object{
                {"tokenTypes", Json::Array{
                    "namespace", "type", "decorator", "property", "variable",
                    "string", "number", "operator", "comment", "keyword"
                }},
                {"tokenModifiers", Json::Array{}},
            }},
            {"full", true},
        };

        Json::Object res;
        res["capabilities"] = std::move(caps);
        res["serverInfo"] = Json::Object{{"name", "verySL-lsp"}, {"version", "0.7.0"}};
        if (id_j) send_response(out, *id_j, std::move(res));
        return true;
    }

    if (method == "initialized") {
        return true;
    }

    if (method == "shutdown") {
        shutdown_requested_ = true;
        if (id_j) send_response(out, *id_j, nullptr);
        return true;
    }

    if (method == "exit") {
        return false;
    }

    if (method == "textDocument/didOpen" && params_j) {
        if (const auto* td = params_j->get("textDocument")) {
            const auto* uri_j = td->get("uri");
            const auto* text_j = td->get("text");
            if (uri_j && uri_j->is_string() && text_j && text_j->is_string()) {
                const std::string uri = uri_j->as_string();
                const std::string path = uri_to_path(uri);
                if (!path.empty()) session_.note_file_path(uri, path);
                session_.open_document_cached(uri, text_j->as_string());
                publish_diagnostics(uri, out);
            }
        }
        return true;
    }

    if (method == "textDocument/didChange" && params_j) {
        const auto* td = params_j->get("textDocument");
        const auto* cc = params_j->get("contentChanges");
        if (td && cc && cc->is_array()) {
            const auto* uri_j = td->get("uri");
            if (uri_j && uri_j->is_string()) {
                std::vector<TextChange> changes;
                for (const auto& item : cc->as_array()) {
                    const auto* text_j = item.get("text");
                    if (!text_j || !text_j->is_string()) continue;
                    TextChange tc;
                    tc.text = text_j->as_string();
                    if (const auto* range_j = item.get("range")) {
                        tc.range = read_range(range_j);
                    }
                    changes.push_back(std::move(tc));
                }
                session_.apply_text_changes(uri_j->as_string(), changes);
                // P0: publish fast syntax diagnostics only; full L3/L4 diagnostics are pulled
                // on didSave / textDocument/diagnostic / the next feature request.
                publish_syntax_diagnostics(uri_j->as_string(), out);
            }
        }
        return true;
    }

    if (method == "textDocument/didSave" && params_j) {
        if (const auto* td = params_j->get("textDocument")) {
            if (const auto* uri_j = td->get("uri"); uri_j && uri_j->is_string()) {
                session_.refresh_file_stamp(uri_j->as_string());
                publish_diagnostics(uri_j->as_string(), out);
            }
        }
        return true;
    }

    if (method == "textDocument/diagnostic" && id_j && params_j) {
        if (const auto* td = params_j->get("textDocument")) {
            if (const auto* uri_j = td->get("uri"); uri_j && uri_j->is_string()) {
                Json::Array items;
                for (const auto& d : session_.diagnostics(uri_j->as_string())) {
                    int severity = (!d.code.empty() && d.code[0] == 'W') ? 2 : 1;
                    items.push_back(Json::Object{
                        {"range", make_range_json(d.range)},
                        {"severity", severity},
                        {"code", d.code},
                        {"source", "verySL"},
                        {"message", d.message},
                    });
                }
                send_response(out, *id_j,
                              Json::Object{{"kind", "full"}, {"items", std::move(items)}});
                return true;
            }
        }
        send_error(out, *id_j, -32602, "missing textDocument.uri");
        return true;
    }

    if (method == "workspace/didChangeWatchedFiles" && params_j) {
        if (const auto* changes = params_j->get("changes"); changes && changes->is_array()) {
            for (const auto& ch : changes->as_array()) {
                if (!ch.is_object()) continue;
                const auto* uri_j = ch.get("uri");
                const auto* type_j = ch.get("type");
                if (!uri_j || !uri_j->is_string()) continue;
                const std::string uri = uri_j->as_string();
                const int type = type_j && type_j->is_int() ? static_cast<int>(type_j->as_int()) : 2;
                if (type == 3) {
                    session_.on_watched_file_deleted(uri);
                } else {
                    if (session_.reload_file_if_changed(uri, true)) {
                        publish_diagnostics(uri, out);
                    }
                }
            }
        }
        return true;
    }

    if (method == "textDocument/didClose" && params_j) {
        if (const auto* td = params_j->get("textDocument")) {
            const auto* uri_j = td->get("uri");
            if (uri_j && uri_j->is_string()) {
                session_.close_document(uri_j->as_string());
                send_notification(out, "textDocument/publishDiagnostics",
                                  Json::Object{{"uri", uri_j->as_string()}, {"diagnostics", Json::Array{}}});
            }
        }
        return true;
    }

    if (method == "textDocument/completion" && id_j && params_j) {
        Json::Array items;
        const auto* td = params_j->get("textDocument");
        const auto* pos_j = params_j->get("position");
        if (td && pos_j) {
            const auto* uri_j = td->get("uri");
            if (uri_j && uri_j->is_string()) {
                Position pos = read_position(pos_j);
                for (const auto& c : session_.completions_at(uri_j->as_string(), pos)) {
                    items.push_back(Json::Object{
                        {"label", c.label},
                        {"detail", c.type.empty() ? c.detail : (c.type + " — " + c.detail)},
                    });
                }
            }
        }
        send_response(out, *id_j, std::move(items));
        return true;
    }

    if (method == "textDocument/hover" && id_j && params_j) {
        const auto* td = params_j->get("textDocument");
        const auto* pos_j = params_j->get("position");
        if (td && pos_j) {
            const auto* uri_j = td->get("uri");
            if (uri_j && uri_j->is_string()) {
                if (auto h = session_.hover_at(uri_j->as_string(), read_position(pos_j))) {
                    std::ostringstream md;
                    md << "`" << h->canonical_path << "`";
                    if (!h->type_name.empty()) md << " : `" << h->type_name << "`";
                    if (!h->evaluated_value.empty()) md << "\n\nValue: `" << h->evaluated_value << "`";
                    if (!h->materialized_fields.empty()) {
                        md << "\n\nFields:";
                        for (const auto& [k, v] : h->materialized_fields) {
                            md << "\n- `" << k << "` = `" << v << "`";
                        }
                    }
                    send_response(out, *id_j,
                                  Json::Object{{"contents", Json::Object{{"kind", "markdown"}, {"value", md.str()}}}});
                    return true;
                }
            }
        }
        send_response(out, *id_j, nullptr);
        return true;
    }

    if (method == "textDocument/definition" && id_j && params_j) {
        const auto* td = params_j->get("textDocument");
        const auto* pos_j = params_j->get("position");
        if (td && pos_j) {
            const auto* uri_j = td->get("uri");
            if (uri_j && uri_j->is_string()) {
                if (auto loc = session_.definition_at(uri_j->as_string(), read_position(pos_j))) {
                    send_response(out, *id_j,
                                  Json::Object{{"uri", loc->uri}, {"range", make_range_json(loc->range)}});
                    return true;
                }
            }
        }
        send_response(out, *id_j, nullptr);
        return true;
    }

    if (method == "textDocument/formatting" && id_j && params_j) {
        Json::Array edits;
        if (const auto* td = params_j->get("textDocument")) {
            const auto* uri_j = td->get("uri");
            if (uri_j && uri_j->is_string()) {
                const auto* doc = session_.find_document(uri_j->as_string());
                if (doc) {
                    std::string formatted = session_.format_document(uri_j->as_string());
                    Position end_pos = doc->line_index.position_of(static_cast<u32>(doc->source.size()));
                    edits.push_back(Json::Object{
                        {"range", make_range_json({{0, 0}, end_pos})},
                        {"newText", std::move(formatted)},
                    });
                }
            }
        }
        send_response(out, *id_j, std::move(edits));
        return true;
    }

    if (method == "workspace/symbol" && id_j) {
        std::string query;
        if (params_j) {
            if (const auto* qj = params_j->get("query"); qj && qj->is_string()) {
                query = qj->as_string();
            }
        }
        Json::Array syms;
        for (const auto& s : session_.workspace_symbols(query, 100)) {
            int kind = 13;  // Variable
            if (s.type_name == "Type") kind = 5;       // Class
            else if (s.type_name == "Trait") kind = 11; // Interface
            else if (s.type_name == "Rule") kind = 12;  // Function
            else if (s.type_name == "Domain") kind = 3; // Namespace
            syms.push_back(Json::Object{
                {"name", s.name},
                {"kind", kind},
                {"containerName", s.container_package},
                {"location", Json::Object{
                    {"uri", s.uri},
                    {"range", make_range_json(s.range)},
                }},
            });
        }
        send_response(out, *id_j, std::move(syms));
        return true;
    }

    if (method == "textDocument/semanticTokens/full" && id_j && params_j) {
        Json::Array data;
        if (const auto* td = params_j->get("textDocument")) {
            if (const auto* uri_j = td->get("uri"); uri_j && uri_j->is_string()) {
                for (u32 v : session_.semantic_tokens(uri_j->as_string())) {
                    data.push_back(Json(v));
                }
            }
        }
        send_response(out, *id_j, Json::Object{{"data", std::move(data)}});
        return true;
    }

    if (method == "textDocument/references" && id_j && params_j) {
        Json::Array locs;
        const auto* td = params_j->get("textDocument");
        const auto* pos_j = params_j->get("position");
        bool include_decl = true;
        if (const auto* ctx_j = params_j->get("context")) {
            if (const auto* inc_j = ctx_j->get("includeDeclaration");
                inc_j && std::holds_alternative<bool>(inc_j->val)) {
                include_decl = std::get<bool>(inc_j->val);
            }
        }
        if (td && pos_j) {
            if (const auto* uri_j = td->get("uri"); uri_j && uri_j->is_string()) {
                for (const auto& loc : session_.references_at(uri_j->as_string(), read_position(pos_j), include_decl)) {
                    locs.push_back(Json::Object{
                        {"uri", loc.uri},
                        {"range", make_range_json(loc.range)},
                    });
                }
            }
        }
        send_response(out, *id_j, std::move(locs));
        return true;
    }

    if (method == "textDocument/rename" && id_j && params_j) {
        const auto* td = params_j->get("textDocument");
        const auto* pos_j = params_j->get("position");
        const auto* new_name_j = params_j->get("newName");
        if (td && pos_j && new_name_j && new_name_j->is_string()) {
            if (const auto* uri_j = td->get("uri"); uri_j && uri_j->is_string()) {
                if (auto edit = session_.rename_at(uri_j->as_string(), read_position(pos_j),
                                                   new_name_j->as_string())) {
                    Json::Object changes;
                    for (const auto& [u, edits] : edit->changes) {
                        Json::Array arr;
                        for (const auto& te : edits) {
                            arr.push_back(Json::Object{
                                {"range", make_range_json(te.range)},
                                {"newText", te.new_text},
                            });
                        }
                        changes[u] = std::move(arr);
                    }
                    send_response(out, *id_j, Json::Object{{"changes", std::move(changes)}});
                    return true;
                }
            }
        }
        send_response(out, *id_j, nullptr);
        return true;
    }

    if (method == "workspace/executeCommand" && id_j && params_j) {
        const auto* cmd_j = params_j->get("command");
        const auto* args_j = params_j->get("arguments");
        if (cmd_j && cmd_j->is_string()) {
            const std::string cmd = cmd_j->as_string();
            const Json* args =
                (args_j && args_j->is_array() && !args_j->as_array().empty())
                    ? &args_j->as_array().front()
                    : nullptr;

            auto emit_edit = [&](const WorkspaceEdit& edit) {
                Json::Object changes;
                for (const auto& [u, edits] : edit.changes) {
                    Json::Array arr;
                    for (const auto& te : edits) {
                        arr.push_back(Json::Object{
                            {"range", make_range_json(te.range)},
                            {"newText", te.new_text},
                        });
                    }
                    changes[u] = std::move(arr);
                }
                send_response(out, *id_j, Json::Object{{"changes", std::move(changes)}});
                return true;
            };

            if (cmd == "vsl.refactor.rename" && args && args->is_object()) {
                const auto* td = args->get("textDocument");
                const auto* pos_j = args->get("position");
                const auto* name_j = args->get("newName");
                if (td && pos_j && name_j && name_j->is_string()) {
                    if (const auto* uri_j = td->get("uri"); uri_j && uri_j->is_string()) {
                        auto edit = session_.rename_at(uri_j->as_string(),
                                                       read_position(pos_j),
                                                       name_j->as_string());
                        if (edit) {
                            session_.record_refactor("rename", *edit);
                            return emit_edit(*edit);
                        }
                        send_response(out, *id_j, Json::Object{
                            {"error", session_.last_rename_error()}});
                        return true;
                    }
                }
            } else if (cmd == "vsl.refactor.changeType" && args && args->is_object()) {
                const auto* uri_j = args->get("uri");
                const auto* path_j = args->get("path");
                const auto* type_j = args->get("newType");
                if (uri_j && uri_j->is_string() && path_j && path_j->is_string() && type_j &&
                    type_j->is_string()) {
                    auto edit = session_.change_type_at(uri_j->as_string(), path_j->as_string(),
                                                        type_j->as_string());
                    if (edit) {
                        session_.record_refactor("change-type", *edit);
                        return emit_edit(*edit);
                    }
                    send_response(out, *id_j,
                                  Json::Object{{"error", session_.last_change_type_error()}});
                    return true;
                }
            } else if (cmd == "vsl.refactor.inline" && args && args->is_object()) {
                const auto* uri_j = args->get("uri");
                const auto* path_j = args->get("path");
                if (uri_j && uri_j->is_string() && path_j && path_j->is_string()) {
                    auto edit = session_.inline_at(uri_j->as_string(), path_j->as_string());
                    if (edit) {
                        session_.record_refactor("inline", *edit);
                        return emit_edit(*edit);
                    }
                    send_response(out, *id_j,
                                  Json::Object{{"error", session_.last_inline_error()}});
                    return true;
                }
            } else if (cmd == "vsl.refactor.extract" && args && args->is_object()) {
                const auto* uri_j = args->get("uri");
                const auto* path_j = args->get("path");
                const auto* name_j = args->get("wrapper");
                if (uri_j && uri_j->is_string() && path_j && path_j->is_string() && name_j &&
                    name_j->is_string()) {
                    auto edit = session_.extract_at(uri_j->as_string(), path_j->as_string(),
                                                    name_j->as_string());
                    if (edit) {
                        session_.record_refactor("extract", *edit);
                        return emit_edit(*edit);
                    }
                    send_response(out, *id_j,
                                  Json::Object{{"error", session_.last_extract_error()}});
                    return true;
                }
            } else if (cmd == "vsl.refactor.move" && args && args->is_object()) {
                const auto* uri_j = args->get("uri");
                const auto* path_j = args->get("path");
                const auto* parent_j = args->get("newParent");
                if (!parent_j) parent_j = args->get("parent");
                if (uri_j && uri_j->is_string() && path_j && path_j->is_string() &&
                    parent_j && parent_j->is_string()) {
                    auto edit = session_.move_at(uri_j->as_string(), path_j->as_string(),
                                                 parent_j->as_string());
                    if (edit) {
                        session_.record_refactor("move", *edit);
                        return emit_edit(*edit);
                    }
                    send_response(out, *id_j,
                                  Json::Object{{"error", session_.last_move_error()}});
                    return true;
                }
            } else if (cmd == "vsl.refactor.undo") {
                auto edit = session_.undo_refactor();
                if (edit) return emit_edit(*edit);
                send_response(out, *id_j,
                              Json::Object{{"error", session_.last_undo_error()}});
                return true;
            }
        }
        send_response(out, *id_j, Json::Object{{"error", "unsupported command"}});
        return true;
    }

    if (id_j) send_response(out, *id_j, nullptr);
    return true;
}

void LspServer::run(std::istream& in, std::ostream& out) {
    std::string body;
    while (read_frame(in, body)) {
        if (!handle_message(body, out)) break;
    }
}

void LspServer::run_async(std::istream& in, std::ostream& out) {
    async_mode_ = true;
    start_background(out);

    std::mutex q_mu;
    std::condition_variable q_cv;
    std::condition_variable q_space_cv;
    std::deque<std::string> queue;
    bool eof_or_exit = false;

    std::thread worker([&]() {
        while (true) {
            std::string body;
            {
                std::unique_lock<std::mutex> lk(q_mu);
                q_cv.wait(lk, [&]() { return !queue.empty() || eof_or_exit; });
                if (queue.empty()) break;
                body = std::move(queue.front());
                queue.pop_front();
                q_space_cv.notify_one();
            }
            bool keep_running = true;
            try {
                keep_running = dispatch_message(body, out);
            } catch (const std::exception& ex) {
                Json::Object p;
                p["type"] = 1;
                p["message"] = std::string("verySL LSP internal error: ") + ex.what();
                std::lock_guard<std::mutex> olk(out_mu_);
                send_notification(out, "window/logMessage", std::move(p));
            } catch (...) {
                Json::Object p;
                p["type"] = 1;
                p["message"] = "verySL LSP internal error: unknown exception";
                std::lock_guard<std::mutex> olk(out_mu_);
                send_notification(out, "window/logMessage", std::move(p));
            }
            if (!keep_running) {
                {
                    std::lock_guard<std::mutex> lk(q_mu);
                    eof_or_exit = true;
                }
                q_space_cv.notify_all();
                break;
            }
        }
    });

    std::string body;
    while (read_frame(in, body)) {
        // Intercept `$/cancelRequest` immediately on the reader thread so it can interrupt
        // an in-flight request running on the worker thread.
        if (body.find("$/cancelRequest") != std::string::npos) {
            Json msg;
            JsonParser parser(body);
            if (parser.parse(msg) && msg.is_object()) {
                const Json* m = msg.get("method");
                const Json* p = msg.get("params");
                if (m && m->is_string() && m->as_string() == "$/cancelRequest") {
                    if (p) {
                        if (const auto* cid = p->get("id")) {
                            cancel_request(json_dump(*cid));
                        }
                    }
                    continue;
                }
            }
        }
        {
            std::unique_lock<std::mutex> lk(q_mu);
            q_space_cv.wait(lk, [&]() {
                return eof_or_exit || queue.size() < max_queue_depth_;
            });
            if (eof_or_exit) break;
            queue.push_back(std::move(body));
        }
        q_cv.notify_one();
    }
    {
        std::lock_guard<std::mutex> lk(q_mu);
        eof_or_exit = true;
    }
    q_cv.notify_all();
    q_space_cv.notify_all();
    if (worker.joinable()) worker.join();
    wait_background_idle();
    stop_background();
    async_mode_ = false;
}

}  // namespace vsl::lsp
