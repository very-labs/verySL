#pragma once

#include "vsl/lsp/session.hpp"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <istream>
#include <memory>
#include <mutex>
#include <ostream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace vsl::lsp {

/// Zero-dependency LSP 3.17 JSON-RPC 2.0 server over arbitrary streams (stdio or in-memory test streams).
/// Supports both deterministic synchronous execution (`run`) and async worker execution with true
/// mid-flight `$/cancelRequest` interruption (`run_async`).
///
/// Threading model:
/// - Foreground LSP dispatch is deliberately **single-threaded and FIFO**. LSP requires a request
///   to observe every notification sent before it, so reordering or parallelising document
///   notifications (`didOpen` / `didChange` / `didSave`) would corrupt document state.
/// - Order-insensitive work (project scan, cache warmup) runs on a **background worker pool** and
///   takes `session_mu_`, so it never races the foreground worker.
class LspServer {
public:
    LspServer() = default;
    ~LspServer();

    DocumentSession& session() { return session_; }
    const DocumentSession& session() const { return session_; }

    /// Run the synchronous `Content-Length` framed JSON-RPC message loop until `exit` or EOF.
    /// Fully deterministic: no background workers are started, and `initialize` scans inline.
    void run(std::istream& in, std::ostream& out);

    /// Run with a dedicated worker thread so `$/cancelRequest` arriving on the reader thread
    /// immediately flips the in-flight request's atomic cancellation token (and suppresses stale responses
    /// with JSON-RPC `-32800 RequestCancelled`).
    void run_async(std::istream& in, std::ostream& out);

    /// Process a single raw JSON-RPC message string, writing any responses/notifications to `out`.
    /// Returns false when `exit` has been received.
    bool handle_message(std::string_view json_body, std::ostream& out);

    /// Thread-safe cooperative cancellation by JSON-encoded request id (e.g. `"5"` or `"\"req-1\""`).
    /// Sets any in-flight request's atomic cancel flag and records it for queued requests.
    void cancel_request(std::string_view id_key);

    /// Bounded queue for run_async(); reader waits when full (no silent message drop).
    void set_max_queue_depth(size_t depth) { max_queue_depth_ = depth == 0 ? 1 : depth; }

    /// Background worker count for order-insensitive work. 0 disables background work
    /// (everything then runs inline on the foreground worker). Default 1.
    void set_background_workers(size_t n) { background_workers_ = n; }
    size_t background_workers() const { return background_workers_; }

    /// Block until all queued background tasks have finished.
    void wait_background_idle();

    /// Optional hook invoked right before executing a request (used for deterministic mid-flight
    /// cancellation testing without flaky sleeps).
    void set_before_request_hook(std::function<void(std::string_view id_key, const std::atomic<bool>& cancelled)> hook) {
        before_request_hook_ = std::move(hook);
    }

    /// Utility: frame a JSON payload with `Content-Length: N\r\n\r\n`.
    static void write_frame(std::ostream& out, std::string_view json_body);

    /// Utility: read one `Content-Length` framed JSON payload from `in`. Returns false on EOF.
    static bool read_frame(std::istream& in, std::string& json_body_out);

private:
    void publish_diagnostics(const std::string& uri, std::ostream& out);
    void publish_syntax_diagnostics(const std::string& uri, std::ostream& out);
    bool dispatch_message(std::string_view json_body, std::ostream& out);

    struct BackgroundTask {
        int priority = 0;  // higher runs first; equal priorities stay FIFO
        std::function<void()> fn;
    };
    void post_background(int priority, std::function<void()> fn);
    void background_loop();
    void start_background(std::ostream& out);
    void stop_background();

    DocumentSession session_;
    mutable std::mutex cancel_mu_;
    std::unordered_set<std::string> cancelled_ids_;
    std::unordered_map<std::string, std::shared_ptr<std::atomic<bool>>> active_cancels_;
    std::function<void(std::string_view, const std::atomic<bool>&)> before_request_hook_;
    size_t max_queue_depth_ = 1024;
    bool shutdown_requested_ = false;

    /// Guards `session_` between the foreground worker and background tasks.
    mutable std::mutex session_mu_;
    /// Guards writes to the output stream when background tasks emit notifications.
    std::mutex out_mu_;

    std::mutex bg_mu_;
    std::condition_variable bg_cv_;
    std::condition_variable bg_idle_cv_;
    std::deque<BackgroundTask> bg_queue_;
    std::vector<std::thread> bg_threads_;
    size_t background_workers_ = 1;
    size_t bg_active_ = 0;
    bool bg_stop_ = false;
    bool bg_started_ = false;
    bool async_mode_ = false;
};

}  // namespace vsl::lsp
