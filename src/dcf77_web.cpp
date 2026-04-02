/**
 * DCF77 Web Monitor — lightweight HTTP server for NTP status dashboard.
 *
 * Parses chronyc output → JSON API, serves static HTML UI.
 * Designed as a separate process from the decoder.
 *
 * Build: cmake --build build
 * Run:   ./build/dcf77_web [--port 8080] [--bind 0.0.0.0]
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <poll.h>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include <CLI/CLI.hpp>

#include "generated/version.h"
#include "httplib.h"
#include "spdlog/sinks/stdout_color_sinks.h"
#include "spdlog/spdlog.h"

// ─── Configuration ──────────────────────────────────────────────────────────

static constexpr int DEFAULT_PORT = 8080;
static constexpr auto DEFAULT_BIND = "0.0.0.0";
static constexpr int SHELL_CMD_TIMEOUT_SEC = 2;

// Cache TTL: avoid fork-bombing under load (multiple clients polling /api/status)
static constexpr int CACHE_TTL_MS = 2000;

// ─── Signal handling ────────────────────────────────────────────────────────

static std::atomic g_running{true};

static void signal_handler(int) { g_running.store(false, std::memory_order_relaxed); }

static void install_signal_handlers() {
    struct sigaction sa{};
    sa.sa_handler = signal_handler;
    sa.sa_flags = 0;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
}

// ─── Shell command execution ────────────────────────────────────────────────

static std::string exec_command(const char *cmd) {
    std::array<char, 4096> buf{};
    std::string result;

    int pipedes[2]{-1, -1};
    if (pipe(pipedes) != 0) {
        spdlog::warn("pipe failed for '{}': {}", cmd, strerror(errno));
        return result;
    }

    const pid_t pid = fork();
    if (pid < 0) {
        spdlog::warn("fork failed for '{}': {}", cmd, strerror(errno));
        close(pipedes[0]);
        close(pipedes[1]);
        return result;
    }

    if (pid == 0) {
        dup2(pipedes[1], STDOUT_FILENO);
        dup2(pipedes[1], STDERR_FILENO);
        close(pipedes[0]);
        close(pipedes[1]);
        execl("/bin/sh", "sh", "-c", cmd, static_cast<char *>(nullptr));
        _exit(127);
    }

    close(pipedes[1]);
    const int out_fd = pipedes[0];

    if (const int flags = fcntl(out_fd, F_GETFL, 0); flags >= 0)
        fcntl(out_fd, F_SETFL, flags | O_NONBLOCK);

    bool child_exited = false;
    int child_status = 0;
    bool out_eof = false;

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(SHELL_CMD_TIMEOUT_SEC);
    while (!(child_exited && out_eof)) {
        while (true) {
            const ssize_t n = read(out_fd, buf.data(), buf.size());
            if (n > 0) {
                result.append(buf.data(), static_cast<size_t>(n));
                continue;
            }
            if (n == 0)
                out_eof = true;
            if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
                out_eof = true;
            break;
        }

        if (!child_exited) {
            const pid_t w = waitpid(pid, &child_status, WNOHANG);
            if (w == pid)
                child_exited = true;
        }
        if (child_exited && out_eof)
            break;

        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            spdlog::warn("command timeout ({}s): {}", SHELL_CMD_TIMEOUT_SEC, cmd);
            kill(pid, SIGTERM);
            const auto kill_deadline = now + std::chrono::milliseconds(500);
            while (std::chrono::steady_clock::now() < kill_deadline) {
                const pid_t w = waitpid(pid, &child_status, WNOHANG);
                if (w == pid) {
                    child_exited = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            if (!child_exited) {
                kill(pid, SIGKILL);
                waitpid(pid, &child_status, 0);
                child_exited = true;
            }
            break;
        }

        pollfd pfd{out_fd, POLLIN | POLLHUP, 0};
        const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        const int wait_ms = static_cast<int>(std::clamp<long long>(rem, 1, 100));
        poll(&pfd, 1, wait_ms);
    }

    close(out_fd);
    if (!child_exited)
        waitpid(pid, &child_status, 0);

    return result;
}

// ─── JSON helpers (no dependency — manual construction) ─────────────────────

static std::string json_escape(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (const char c : s) {
        switch (c) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) {
                char buf[7];
                std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned char>(c));
                out += buf;
            } else {
                out += c;
            }
        }
    }
    return out;
}

static std::string json_kv(const std::string &key, const std::string &val) {
    return "\"" + key + "\":\"" + json_escape(val) + "\"";
}

// ─── Trim ───────────────────────────────────────────────────────────────────

static std::string trim(const std::string &s) {
    const auto start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos)
        return "";
    const auto end = s.find_last_not_of(" \t\r\n");
    return s.substr(start, end - start + 1);
}

static std::vector<std::string> split_lines(const std::string &s) {
    std::vector<std::string> lines;
    std::string::size_type pos = 0;
    while (pos < s.size()) {
        const auto nl = s.find('\n', pos);
        if (nl == std::string::npos) {
            lines.push_back(s.substr(pos));
            break;
        }
        lines.push_back(s.substr(pos, nl - pos));
        pos = nl + 1;
    }
    return lines;
}

// ─── chronyc parsing ────────────────────────────────────────────────────────

// Parse "chronyc -c sources" (CSV mode)
// Fields: M,S,Name,Stratum,Poll,Reach,LastRx,Last sample(offset),Margin
static std::string parse_sources() {
    std::string raw = exec_command("chronyc -c sources 2>/dev/null");
    auto lines = split_lines(raw);

    std::string json = "[";
    bool first = true;

    for (auto &line : lines) {
        if (line.empty())
            continue;

        // CSV fields separated by comma
        std::vector<std::string> fields;
        std::string::size_type pos = 0;
        while (pos <= line.size()) {
            auto comma = line.find(',', pos);
            if (comma == std::string::npos) {
                fields.push_back(line.substr(pos));
                break;
            }
            fields.push_back(line.substr(pos, comma - pos));
            pos = comma + 1;
        }

        if (fields.size() < 10)
            continue;

        if (!first)
            json += ",";
        first = false;

        // fields: 0=M(mode), 1=S(state), 2=Name, 3=Stratum, 4=Poll, 5=Reach,
        //         6=LastRx, 7=Adjusted offset, 8=Measured offset, 9=Margin
        std::string state_char = fields[1];
        std::string state_name;
        if (state_char == "*")
            state_name = "selected";
        else if (state_char == "+")
            state_name = "candidate";
        else if (state_char == "-")
            state_name = "not_combined";
        else if (state_char == "?")
            state_name = "unreachable";
        else if (state_char == "x")
            state_name = "falseticker";
        else if (state_char == "~")
            state_name = "too_variable";
        else
            state_name = state_char;

        std::string mode_char = fields[0];
        std::string mode_name;
        if (mode_char == "#")
            mode_name = "refclock";
        else if (mode_char == "^")
            mode_name = "server";
        else if (mode_char == "=")
            mode_name = "peer";
        else
            mode_name = mode_char;

        json += "{";
        json += json_kv("name", fields[2]) + ",";
        json += json_kv("mode", mode_name) + ",";
        json += json_kv("state", state_name) + ",";
        json += json_kv("state_char", state_char) + ",";
        json += json_kv("stratum", fields[3]) + ",";
        json += json_kv("poll", fields[4]) + ",";
        json += json_kv("reach", fields[5]) + ",";
        json += json_kv("last_rx", fields[6]) + ",";
        json += json_kv("offset", fields[7]) + ",";
        json += json_kv("margin", fields[9]);
        json += "}";
    }

    json += "]";
    return json;
}

// Parse "chronyc -c tracking"
static std::string parse_tracking() {
    const std::string raw = exec_command("chronyc -c tracking 2>/dev/null");
    const auto line = trim(raw);
    if (line.empty())
        return "{}";

    std::vector<std::string> fields;
    std::string::size_type pos = 0;
    while (pos <= line.size()) {
        const auto comma = line.find(',', pos);
        if (comma == std::string::npos) {
            fields.push_back(line.substr(pos));
            break;
        }
        fields.push_back(line.substr(pos, comma - pos));
        pos = comma + 1;
    }

    if (fields.size() < 14)
        return "{}";

    // fields: 0=RefID hex, 1=RefID name, 2=Stratum, 3=Ref time, 4=System time offset,
    //         5=Last offset, 6=RMS offset, 7=Frequency(ppm), 8=Residual freq,
    //         9=Skew(ppm), 10=Root delay, 11=Root dispersion, 12=Update interval,
    //         13=Leap status
    std::string json = "{";
    json += json_kv("ref_id", fields[1]) + ",";
    json += json_kv("stratum", fields[2]) + ",";
    json += json_kv("ref_time", fields[3]) + ",";
    json += json_kv("system_time", fields[4]) + ",";
    json += json_kv("last_offset", fields[5]) + ",";
    json += json_kv("rms_offset", fields[6]) + ",";
    json += json_kv("frequency", fields[7]) + ",";
    json += json_kv("residual_freq", fields[8]) + ",";
    json += json_kv("skew", fields[9]) + ",";
    json += json_kv("root_delay", fields[10]) + ",";
    json += json_kv("root_dispersion", fields[11]) + ",";
    json += json_kv("update_interval", fields[12]) + ",";
    json += json_kv("leap_status", fields[13]);
    json += "}";
    return json;
}

// Parse "chronyc -c sourcestats"
static std::string parse_sourcestats() {
    const std::string raw = exec_command("chronyc -c sourcestats 2>/dev/null");
    const auto lines = split_lines(raw);

    std::string json = "[";
    bool first = true;

    for (auto &line : lines) {
        if (line.empty())
            continue;

        std::vector<std::string> fields;
        std::string::size_type pos = 0;
        while (pos <= line.size()) {
            const auto comma = line.find(',', pos);
            if (comma == std::string::npos) {
                fields.push_back(line.substr(pos));
                break;
            }
            fields.push_back(line.substr(pos, comma - pos));
            pos = comma + 1;
        }

        if (fields.size() < 8)
            continue;

        if (!first)
            json += ",";
        first = false;

        // fields: 0=Name, 1=NP, 2=NR, 3=Span, 4=Frequency, 5=Freq Skew,
        //         6=Offset, 7=Std Dev
        json += "{";
        json += json_kv("name", fields[0]) + ",";
        json += json_kv("samples", fields[1]) + ",";
        json += json_kv("residuals", fields[2]) + ",";
        json += json_kv("span", fields[3]) + ",";
        json += json_kv("frequency", fields[4]) + ",";
        json += json_kv("freq_skew", fields[5]) + ",";
        json += json_kv("offset", fields[6]) + ",";
        json += json_kv("std_dev", fields[7]);
        json += "}";
    }

    json += "]";
    return json;
}

// DCF77 decoder status from systemd journal
static std::string parse_decoder_status() {
    const std::string active = trim(exec_command("systemctl is-active dcf77.service 2>/dev/null"));

    const std::string last_ok =
        trim(exec_command("journalctl -u dcf77 --no-pager -g 'OK DCF77 UTC' -n 1 --output=short-iso 2>/dev/null"));

    const std::string last_line =
        trim(exec_command("journalctl -u dcf77 --no-pager -n 1 --output=short-iso 2>/dev/null"));

    // Count OK frames in last hour
    const std::string ok_count_raw =
        trim(exec_command("journalctl -u dcf77 --no-pager --since '1 hour ago' -g 'OK DCF77 UTC' 2>/dev/null | wc -l"));

    // Count total frames attempted in last hour
    const std::string total_count_raw = trim(
        exec_command("journalctl -u dcf77 --no-pager --since '1 hour ago' -g 'Minute marker' 2>/dev/null | wc -l"));

    // DCF77 minute frames are physically limited to 60 attempts/hour.
    auto parse_nonneg_int = [](const std::string &s) {
        try {
            const int v = std::stoi(trim(s));
            return v < 0 ? 0 : v;
        } catch (...) {
            return 0;
        }
    };
    constexpr int MAX_FRAMES_PER_HOUR = 60;
    const int total_count_num = std::min(parse_nonneg_int(total_count_raw), MAX_FRAMES_PER_HOUR);
    const int ok_count_num = std::min(parse_nonneg_int(ok_count_raw), total_count_num);
    const std::string total_count = std::to_string(total_count_num);
    const std::string ok_count = std::to_string(ok_count_num);

    const std::string uptime =
        trim(exec_command("systemctl show dcf77.service --property=ActiveEnterTimestamp --value 2>/dev/null"));

    std::string json = "{";
    json += json_kv("service_state", active) + ",";
    json += json_kv("uptime_since", uptime) + ",";
    json += json_kv("last_ok_frame", last_ok) + ",";
    json += json_kv("last_log_line", last_line) + ",";
    json += json_kv("ok_frames_1h", ok_count) + ",";
    json += json_kv("total_frames_1h", total_count);
    json += "}";
    return json;
}

// ─── Combined status endpoint (cached) ──────────────────────────────────────

static std::mutex g_cache_mutex;
static std::condition_variable g_cache_cv;
static std::string g_cached_status;
static std::chrono::steady_clock::time_point g_cache_time;
static bool g_cache_refresh_in_progress = false;

static std::string get_full_status() {
    {
        std::unique_lock lock(g_cache_mutex);
        const auto now = std::chrono::steady_clock::now();
        if (const auto age = std::chrono::duration_cast<std::chrono::milliseconds>(now - g_cache_time).count();
            age < CACHE_TTL_MS && !g_cached_status.empty())
            return g_cached_status;

        if (g_cache_refresh_in_progress) {
            g_cache_cv.wait(lock, [] { return !g_cache_refresh_in_progress; });
            const auto now_after_wait = std::chrono::steady_clock::now();
            if (const auto age_after_wait =
                    std::chrono::duration_cast<std::chrono::milliseconds>(now_after_wait - g_cache_time).count();
                age_after_wait < CACHE_TTL_MS && !g_cached_status.empty())
                return g_cached_status;
        }

        g_cache_refresh_in_progress = true;
    }

    // Ensure g_cache_refresh_in_progress is always cleared, even on exception.
    // Without this, a throw would permanently block all threads waiting in the cv.
    struct RefreshGuard {
        ~RefreshGuard() {
            std::lock_guard lock(g_cache_mutex);
            g_cache_refresh_in_progress = false;
            // notify_all inside the lock: condition is already updated before waiters re-check
            g_cache_cv.notify_all();
        }
    } guard;

    std::string json = "{";
    json += "\"sources\":" + parse_sources() + ",";
    json += "\"tracking\":" + parse_tracking() + ",";
    json += "\"sourcestats\":" + parse_sourcestats() + ",";
    json += "\"decoder\":" + parse_decoder_status();
    json += "}";

    {
        std::lock_guard lock(g_cache_mutex);
        g_cached_status = json;
        g_cache_time = std::chrono::steady_clock::now();
        // g_cache_refresh_in_progress and notify_all handled by RefreshGuard
    }
    return json;
}

// Validate shell-safe string: only allow [a-zA-Z0-9_.-]
static bool is_shell_safe(const std::string &s) {
    return std::ranges::all_of(s, [](const char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '.' || c == '-';
    });
}

// ─── Embedded HTML ──────────────────────────────────────────────────────────
// Generated at build time from web/index_head.html and web/index_tail.html.
// To modify the UI, edit those files — CMake rebuilds this header automatically.
#include "generated/html_assets.h"

// ─── Main ───────────────────────────────────────────────────────────────────

int main(const int argc, char *argv[]) {
    CLI::App app{"DCF77 NTP web monitor — chrony status dashboard"};
    app.set_version_flag("--version,-v",
        std::string(TIMESERVER_NAME) + " dcf77_web  v" + TIMESERVER_VERSION_FULL + "\n" +
        TIMESERVER_DESCRIPTION + "\n\n" +
        "Built:  " + TIMESERVER_BUILD_DATE + "\n" +
        (false ? std::string("Author: ") + TIMESERVER_AUTHOR + "\n" : ""));

    int         port      = DEFAULT_PORT;
    std::string bind_addr = DEFAULT_BIND;
    app.add_option("--port,-p", port,      "Listen port")   ->default_val(DEFAULT_PORT);
    app.add_option("--bind,-b", bind_addr, "Bind address")  ->default_val(DEFAULT_BIND);

    CLI11_PARSE(app, argc, argv);

    // Simple console logger
    const auto console = spdlog::stdout_color_mt("web");
    spdlog::set_default_logger(console);
    spdlog::set_pattern("[%Y-%m-%d %H:%M:%S] [%^%-5l%$] %v");

    httplib::Server svr;
    install_signal_handlers();

    std::thread stop_watcher([&svr] {
        while (g_running.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        svr.stop();
    });

    // ── API routes ──────────────────────────────────────────────────────

    svr.Get("/api/status", [](const httplib::Request &, httplib::Response &res) {
        res.set_content(get_full_status(), "application/json");
    });

    svr.Get("/api/sources", [](const httplib::Request &, httplib::Response &res) {
        res.set_content(parse_sources(), "application/json");
    });

    svr.Get("/api/tracking", [](const httplib::Request &, httplib::Response &res) {
        res.set_content(parse_tracking(), "application/json");
    });

    svr.Get("/api/sourcestats", [](const httplib::Request &, httplib::Response &res) {
        res.set_content(parse_sourcestats(), "application/json");
    });

    svr.Get("/api/decoder", [](const httplib::Request &, httplib::Response &res) {
        res.set_content(parse_decoder_status(), "application/json");
    });

    svr.Post("/api/prefer", [](const httplib::Request &req, httplib::Response &res) {
        // Restrict to localhost — this endpoint issues chronyc commands on the host
        if (req.remote_addr != "127.0.0.1" && req.remote_addr != "::1") {
            res.status = 403;
            res.set_content(R"({"error":"forbidden"})", "application/json");
            return;
        }

        // Extract source name from JSON body {"source":"DCF7"}
        std::string source;
        if (const auto pos = req.body.find("\"source\""); pos != std::string::npos) {
            const auto colon = req.body.find(':', pos);
            const auto q1 = req.body.find('"', colon + 1);
            if (const auto q2 = req.body.find('"', q1 + 1); q1 != std::string::npos && q2 != std::string::npos)
                source = req.body.substr(q1 + 1, q2 - q1 - 1);
        }

        // Validate: only allow alphanumeric source names (prevent shell injection)
        if (!source.empty() && !is_shell_safe(source)) {
            res.status = 400;
            res.set_content(R"({"error":"invalid source name"})", "application/json");
            return;
        }

        if (source.empty()) {
            // Remove prefer from all sources
            const std::string raw = exec_command("chronyc -c sources 2>/dev/null");
            for (const auto lines = split_lines(raw); auto &line : lines) {
                const auto comma1 = line.find(',');
                const auto comma2 = line.find(',', comma1 + 1);
                const auto comma3 = line.find(',', comma2 + 1);
                if (comma2 != std::string::npos) {
                    std::string name = line.substr(comma2 + 1, comma3 - comma2 - 1);
                    if (!is_shell_safe(name)) {
                        spdlog::warn("Skipping source with unsafe name: {}", name);
                        continue;
                    }
                    std::string reset = "chronyc noprefer '" + name + "' 2>/dev/null";
                    exec_command(reset.c_str());
                }
            }
            spdlog::info("Cleared all preferred sources");
        } else {
            const std::string cmd = "chronyc prefer '" + source + "' 2>/dev/null";
            const std::string result = exec_command(cmd.c_str());
            spdlog::info("Set preferred source: {} → {}", source, trim(result));
        }

        res.set_content(R"({"ok":true})", "application/json");
    });

    // ── Static HTML ─────────────────────────────────────────────────────

    svr.Get("/", [](const httplib::Request &, httplib::Response &res) {
        // Inline initial data to eliminate fetch chain on first load
        std::string html;
        html.reserve(12000);
        html += INDEX_HTML_HEAD;
        html += "<script>window.__INITIAL_DATA__=";
        html += get_full_status();
        html += ";</script>\n";
        html += INDEX_HTML_TAIL;
        res.set_content(html, "text/html");
    });

    spdlog::info("Starting web server on {}:{}", bind_addr, port);

    const bool listen_ok = svr.listen(bind_addr, port);
    g_running.store(false, std::memory_order_relaxed);
    if (stop_watcher.joinable())
        stop_watcher.join();

    if (!listen_ok) {
        spdlog::error("Failed to listen on {}:{}", bind_addr, port);
        return 1;
    }

    spdlog::info("Server stopped");
    return 0;
}
