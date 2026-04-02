/**
 * DCF77 decoder for RC8000 module on GPIO17.
 * Designed for 24/7 unattended operation on Raspberry Pi.
 *
 * Requires: libgpiod-dev (v2), spdlog (3dparty/spdlog), C++20
 *
 * Build:
 *   cmake -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build
 *
 * Run:
 *   sudo ./build/dcf77_decoder                     # normal
 *   sudo ./build/dcf77_decoder --debug             # show every pulse
 *   sudo ./build/dcf77_decoder --log /var/log/dcf77/dcf77.log
 *
 * Protocol:
 * - Every second OUT goes HIGH for 100ms (bit 0) or 200ms (bit 1)
 * - Second 59 has no pulse (gap ~1.9s = minute marker)
 * - 59 bits per minute encode time in BCD
 */

#include <array>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <gpiod.h>
#include <sys/ipc.h>
#include <sys/shm.h>

#include <CLI/CLI.hpp>
#include "generated/version.h"

// ─── RAII wrappers for libgpiod C resources ─────────────────────────────────

struct GpiodChipDel {
    void operator()(gpiod_chip *p) const { gpiod_chip_close(p); }
};
struct GpiodSettingsDel {
    void operator()(gpiod_line_settings *p) const { gpiod_line_settings_free(p); }
};
struct GpiodLineCfgDel {
    void operator()(gpiod_line_config *p) const { gpiod_line_config_free(p); }
};
struct GpiodReqCfgDel {
    void operator()(gpiod_request_config *p) const { gpiod_request_config_free(p); }
};
struct GpiodRequestDel {
    void operator()(gpiod_line_request *p) const { gpiod_line_request_release(p); }
};
struct GpiodEventBufDel {
    void operator()(gpiod_edge_event_buffer *p) const { gpiod_edge_event_buffer_free(p); }
};

using ChipPtr = std::unique_ptr<gpiod_chip, GpiodChipDel>;
using SettingsPtr = std::unique_ptr<gpiod_line_settings, GpiodSettingsDel>;
using LineCfgPtr = std::unique_ptr<gpiod_line_config, GpiodLineCfgDel>;
using ReqCfgPtr = std::unique_ptr<gpiod_request_config, GpiodReqCfgDel>;
using RequestPtr = std::unique_ptr<gpiod_line_request, GpiodRequestDel>;
using EventBufPtr = std::unique_ptr<gpiod_edge_event_buffer, GpiodEventBufDel>;

#include "spdlog/async.h"
#include "spdlog/sinks/rotating_file_sink.h"
#include "spdlog/sinks/stdout_color_sinks.h"
#include "spdlog/spdlog.h"

// ─── Configuration ──────────────────────────────────────────────────────────

static std::string GPIO_CHIP = "/dev/gpiochip0";
static unsigned GPIO_LINE = 17;
static bool g_active_low = false;

// Pulse thresholds (nanoseconds)
// DCF77 nominal: 100ms = bit 0, 200ms = bit 1. RC8000 drifts ±30ms.
// Boundary at 150ms (midpoint) eliminates dead zone.
static constexpr int64_t PULSE_MIN_NS = 40'000'000;        // < 40ms  → noise
static constexpr int64_t PULSE_BIT0_MAX_NS = 150'000'000;  // 40–150ms → bit 0
static constexpr int64_t PULSE_BIT1_MAX_NS = 280'000'000;  // 150–280ms → bit 1
static constexpr int64_t SYNC_GAP_MIN_NS = 1'500'000'000;  // > 1.5s → minute marker

static constexpr size_t MAX_BITS = 70;  // safety cap on bits buffer

// Time validation: reject decoded time if it differs from system time by more than this
static constexpr int64_t MAX_TIME_DRIFT_SEC = 365 * 24 * 3600;  // 1 year

// Consecutive good frames required before trusting time for clock_settime
static constexpr int MIN_CONSECUTIVE_FOR_SET = 2;

// NTP SHM unit 2 (units 0,1 reserved for GPS)
static constexpr key_t SHM_KEY = 0x4e545032;
static constexpr size_t SHM_SIZE = 96;

// Log file rotation (used by rotating_file_sink)
static constexpr size_t LOG_MAX_BYTES = 5 * 1024 * 1024;  // 5 MB
static constexpr int LOG_MAX_FILES = 3;

// ─── Signal handling ─────────────────────────────────────────────────────────

static volatile sig_atomic_t g_running = 1;

static void signal_handler(int) { g_running = 0; }

static void install_signal_handlers() {
    struct sigaction sa{};
    sa.sa_handler = signal_handler;
    sa.sa_flags = 0;  // no SA_RESTART — let blocking calls return EINTR so we check g_running
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
}

// ─── Logging setup ───────────────────────────────────────────────────────────

static bool init_logging(const char *log_path, const bool debug) {
    try {
        // Async thread pool: 8192 message queue, 1 background worker
        spdlog::init_thread_pool(8192, 1);

        std::vector<spdlog::sink_ptr> sinks;

        // Console sink — coloured output
        const auto console = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
        console->set_pattern("[%Y-%m-%d %H:%M:%S] [%^%-5l%$] %v");
        sinks.push_back(console);

        // Rotating file sink — only if --log path given (no ANSI colour codes in file)
        if (log_path) {
            const auto file =
                std::make_shared<spdlog::sinks::rotating_file_sink_mt>(log_path, LOG_MAX_BYTES, LOG_MAX_FILES);
            file->set_pattern("[%Y-%m-%d %H:%M:%S] [%-5l] %v");
            sinks.push_back(file);
        }

        // overrun_oldest: if the async queue is full, drop oldest message rather than
        // blocking the GPIO event loop (which would cause missed edges)
        const auto logger = std::make_shared<spdlog::async_logger>(
            "dcf77", sinks.begin(), sinks.end(), spdlog::thread_pool(), spdlog::async_overflow_policy::overrun_oldest);

        logger->set_level(debug ? spdlog::level::debug : spdlog::level::info);
        logger->flush_on(spdlog::level::warn);

        spdlog::set_default_logger(logger);

        // Periodic flush every 5 seconds so INFO messages survive power loss
        spdlog::flush_every(std::chrono::seconds(5));

        return true;
    } catch (const spdlog::spdlog_ex &ex) {
        std::fprintf(stderr, "Log init failed: %s\n", ex.what());
        return false;
    }
}

// ─── BCD decoding ───────────────────────────────────────────────────────────

static constexpr std::array BCD_WEIGHTS = {1, 2, 4, 8, 10, 20, 40, 80};

struct BCDResult {
    int value;
    bool valid;
};

static BCDResult bcd_decode(const std::vector<int> &bits, const int *positions, const size_t count,
                            int parity_pos = -1) {
    int val = 0;
    for (size_t j = 0; j < count; ++j)
        val += bits[static_cast<size_t>(positions[j])] * BCD_WEIGHTS[j];

    if (parity_pos >= 0) {
        int sum = 0;
        for (size_t j = 0; j < count; ++j)
            sum += bits[static_cast<size_t>(positions[j])];
        if (sum % 2 != bits[static_cast<size_t>(parity_pos)]) {
            spdlog::warn("  Parity error at bit {}", parity_pos);
            return {0, false};
        }
    }
    return {val, true};
}

// ─── Frame decoding ─────────────────────────────────────────────────────────

struct DecodedTime {
    int year, month, day, hour, minute;
    int tz_offset_hours;  // 1 = CET, 2 = CEST
    bool leap_pending;    // bit A2 (bit 19) set — leap second at end of this hour
};

static bool validate_calendar_and_weekday(int year, int month, int day, int weekday) {
    tm tm_buf{};
    tm_buf.tm_year = 2000 + year - 1900;
    tm_buf.tm_mon = month - 1;
    tm_buf.tm_mday = day;
    tm_buf.tm_hour = 12;
    tm_buf.tm_isdst = 0;

    const time_t t = timegm(&tm_buf);
    if (t == static_cast<time_t>(-1)) {
        spdlog::warn("Calendar conversion failed for {:02d}.{:02d}.{:02d}", day, month, year);
        return false;
    }

    tm normalized{};
    gmtime_r(&t, &normalized);

    if (normalized.tm_year != tm_buf.tm_year || normalized.tm_mon != tm_buf.tm_mon ||
        normalized.tm_mday != tm_buf.tm_mday) {
        spdlog::warn("Impossible calendar date: {:02d}.{:02d}.{:02d}", day, month, year);
        return false;
    }

    if (int expected_weekday = normalized.tm_wday == 0 ? 7 : normalized.tm_wday; weekday != expected_weekday) {
        spdlog::warn("Weekday mismatch: got {}, expected {} for {:02d}.{:02d}.{:02d}", weekday, expected_weekday, day,
                     month, year);
        return false;
    }

    return true;
}

static std::optional<DecodedTime> decode_frame(const std::vector<int> &bits) {
    bool leap_second_frame = false;
    if (bits.size() == 60) {
        if (bits[19] != 1 || bits[59] != 0) {
            spdlog::warn("Wrong 60-bit frame format");
            return std::nullopt;
        }
        leap_second_frame = true;
    } else if (bits.size() != 59) {
        spdlog::warn("Wrong bit count: {} (expected 59 or 60)", bits.size());
        return std::nullopt;
    }

    if (bits[0] != 0) {
        spdlog::warn("Bit 0 is not 0 — desync");
        return std::nullopt;
    }

    if (bits[20] != 1) {
        spdlog::warn("Bit 20 is not 1 — desync");
        return std::nullopt;
    }

    int cest = bits[17];
    if (int cet = bits[18]; cest == cet) {
        spdlog::warn("DST bits 17/18 not complementary ({}/{})", cest, cet);
        return std::nullopt;
    }

    constexpr int min_pos[] = {21, 22, 23, 24, 25, 26, 27};
    const auto minute = bcd_decode(bits, min_pos, 7, 28);
    if (!minute.valid)
        return std::nullopt;

    constexpr int hour_pos[] = {29, 30, 31, 32, 33, 34};
    const auto hour = bcd_decode(bits, hour_pos, 6, 35);
    if (!hour.valid)
        return std::nullopt;

    constexpr int day_pos[] = {36, 37, 38, 39, 40, 41};
    auto day = bcd_decode(bits, day_pos, 6);

    constexpr int weekday_pos[] = {42, 43, 44};
    auto weekday = bcd_decode(bits, weekday_pos, 3);

    constexpr int month_pos[] = {45, 46, 47, 48, 49};
    auto month = bcd_decode(bits, month_pos, 5);

    constexpr int year_pos[] = {50, 51, 52, 53, 54, 55, 56, 57};
    auto year = bcd_decode(bits, year_pos, 8);

    {
        int sum = 0;
        for (size_t i = 36; i < 58; ++i)
            sum += bits[i];
        if (sum % 2 != bits[58]) {
            spdlog::warn("Date parity error at bit 58");
            return std::nullopt;
        }
    }

    if (minute.value < 0 || minute.value > 59 || hour.value < 0 || hour.value > 23 || day.value < 1 || day.value > 31 ||
        weekday.value < 1 || weekday.value > 7 || month.value < 1 || month.value > 12 || year.value < 0 ||
        year.value > 99) {
        spdlog::warn("Invalid values: {:02d}:{:02d} {:02d}.{:02d}.{:02d}", hour.value, minute.value, day.value,
                     month.value, year.value);
        return std::nullopt;
    }

    if (!validate_calendar_and_weekday(year.value, month.value, day.value, weekday.value))
        return std::nullopt;

    if (leap_second_frame)
        spdlog::info("Leap-second minute detected");
    else if (bits[19] == 1)
        spdlog::info("Leap second announced (A2 bit set)");

    return DecodedTime{
        .year = year.value,
        .month = month.value,
        .day = day.value,
        .hour = hour.value,
        .minute = minute.value,
        .tz_offset_hours = cest ? 2 : 1,
        .leap_pending = (bits[19] == 1),
    };
}

static time_t to_utc_epoch(const DecodedTime &dt) {
    tm tm_buf{};
    tm_buf.tm_year = 2000 + dt.year - 1900;
    tm_buf.tm_mon = dt.month - 1;
    tm_buf.tm_mday = dt.day;
    tm_buf.tm_hour = dt.hour - dt.tz_offset_hours;
    tm_buf.tm_min = dt.minute;
    tm_buf.tm_sec = 0;
    tm_buf.tm_isdst = 0;
    return timegm(&tm_buf);
}

static bool is_time_plausible(const time_t decoded_utc) {
    const time_t sys_now = time(nullptr);
    int64_t diff = decoded_utc - sys_now;
    if (diff < 0)
        diff = -diff;
    if (diff > MAX_TIME_DRIFT_SEC) {
        spdlog::warn("Decoded time differs from system by {} sec — suspicious", diff);
        return false;
    }
    return true;
}

static bool is_bootstrap_plausible(const time_t decoded_utc, const std::optional<time_t> &prev_utc) {
    if (!prev_utc)
        return true;

    if (int64_t step = decoded_utc - static_cast<int64_t>(*prev_utc); step != 60) {
        spdlog::warn("Bootstrap sequence mismatch: expected +60s, got {:+}s", step);
        return false;
    }
    return true;
}

// ─── NTP SHM writer ─────────────────────────────────────────────────────────

struct NtpShmTime {
    int32_t mode;
    int32_t count;
    int64_t clockTimeStampSec;
    int32_t clockTimeStampUSec;
    int32_t _pad;
    int64_t receiveTimeStampSec;
    int32_t receiveTimeStampUSec;
    int32_t leap;
    int32_t precision;
    int32_t nsamples;
    int32_t valid;
};
static_assert(sizeof(NtpShmTime) <= SHM_SIZE, "NtpShmTime exceeds SHM segment size");

class ShmWriter {
public:
    ShmWriter() = default;
    ShmWriter(const ShmWriter &) = delete;
    ShmWriter &operator=(const ShmWriter &) = delete;

    ~ShmWriter() {
        if (shm_) {
            shmdt(const_cast<NtpShmTime *>(shm_));
            shm_ = nullptr;
        }
    }

    bool init() {
        // Try open existing → create new → retry open (handles TOCTOU with chrony)
        int shmid = shmget(SHM_KEY, SHM_SIZE, 0644);
        if (shmid < 0) {
            shmid = shmget(SHM_KEY, SHM_SIZE, IPC_CREAT | IPC_EXCL | 0644);
            if (shmid < 0 && errno == EEXIST)
                shmid = shmget(SHM_KEY, SHM_SIZE, 0644);  // retry: chrony created it
        }
        if (shmid < 0) {
            spdlog::error("shmget failed: {}", strerror(errno));
            return false;
        }
        // Ensure permissions are 0644 so chrony (non-root) can read
        shmid_ds ds{};
        if (shmctl(shmid, IPC_STAT, &ds) == 0) {
            if ((ds.shm_perm.mode & 0777) != 0644) {
                ds.shm_perm.mode = static_cast<unsigned short>((ds.shm_perm.mode & ~static_cast<mode_t>(0777)) | 0644);
                if (shmctl(shmid, IPC_SET, &ds) < 0)
                    spdlog::warn("shmctl IPC_SET failed: {}", strerror(errno));
                else
                    spdlog::info("SHM permissions fixed to 0644");
            }
        }
        void *ptr = shmat(shmid, nullptr, 0);
        if (ptr == reinterpret_cast<void *>(-1)) {
            spdlog::error("shmat failed: {}", strerror(errno));
            shm_ = nullptr;
            return false;
        }
        shm_ = static_cast<volatile NtpShmTime *>(ptr);
        spdlog::info("SHM opened: key=0x{:08x} perms=0644", SHM_KEY);
        return true;
    }

    // edge_realtime_ns: kernel CLOCK_REALTIME timestamp of the sync edge (nanoseconds).
    // Using the kernel timestamp eliminates userspace scheduling jitter (~1-50ms)
    // that clock_gettime() would introduce, reducing SHM StdDev from ~40ms to <5ms.
    void write(const time_t clock_sec, const int64_t edge_realtime_ns, const bool leap_pending = false) {
        if (!shm_)
            return;

        const int64_t recv_sec = edge_realtime_ns / 1'000'000'000LL;
        const auto recv_usec = static_cast<int32_t>(edge_realtime_ns % 1'000'000'000LL / 1000);

        shm_->valid = 0;
        std::atomic_thread_fence(std::memory_order_seq_cst);

        shm_->mode = 0;
        shm_->count = ++count_;
        shm_->clockTimeStampSec = clock_sec;
        shm_->clockTimeStampUSec = 0;
        shm_->receiveTimeStampSec = recv_sec;
        shm_->receiveTimeStampUSec = recv_usec;
        shm_->leap = leap_pending ? 1 : 0;
        shm_->precision = -1;
        shm_->nsamples = 0;

        std::atomic_thread_fence(std::memory_order_seq_cst);
        shm_->valid = 1;

        spdlog::info("SHM updated (count={})", count_);
    }

private:
    volatile NtpShmTime *shm_ = nullptr;
    int count_ = 0;
};

// ─── DCF77 Receiver ─────────────────────────────────────────────────────────

class DCF77Receiver {
public:
    explicit DCF77Receiver(ShmWriter &shm) : shm_(shm) {}

    int run() {
        const unsigned offset = GPIO_LINE;

        const ChipPtr chip(gpiod_chip_open(GPIO_CHIP.c_str()));
        if (!chip) {
            spdlog::error("Cannot open {}: {}", GPIO_CHIP, strerror(errno));
            return 1;
        }

        const SettingsPtr settings(gpiod_line_settings_new());
        if (!settings) {
            spdlog::error("gpiod_line_settings_new failed: {}", strerror(errno));
            return 1;
        }
        if (gpiod_line_settings_set_edge_detection(settings.get(), GPIOD_LINE_EDGE_BOTH) < 0) {
            spdlog::error("set_edge_detection failed: {}", strerror(errno));
            return 1;
        }
        // Use REALTIME clock for event timestamps so they can be used directly
        // as NTP SHM receive timestamps without conversion
        if (gpiod_line_settings_set_event_clock(settings.get(), GPIOD_LINE_CLOCK_REALTIME) < 0)
            spdlog::warn("set_event_clock REALTIME failed (non-fatal): {}", strerror(errno));

        if (gpiod_line_settings_set_bias(settings.get(), GPIOD_LINE_BIAS_PULL_UP) < 0) {
            spdlog::error("set_bias failed: {}", strerror(errno));
            return 1;
        }

        const LineCfgPtr line_cfg(gpiod_line_config_new());
        if (!line_cfg) {
            spdlog::error("gpiod_line_config_new failed: {}", strerror(errno));
            return 1;
        }
        if (gpiod_line_config_add_line_settings(line_cfg.get(), &offset, 1, settings.get()) < 0) {
            spdlog::error("add_line_settings failed: {}", strerror(errno));
            return 1;
        }

        const ReqCfgPtr req_cfg(gpiod_request_config_new());
        if (!req_cfg) {
            spdlog::error("gpiod_request_config_new failed: {}", strerror(errno));
            return 1;
        }
        gpiod_request_config_set_consumer(req_cfg.get(), "dcf77");

        const RequestPtr request(gpiod_chip_request_lines(chip.get(), req_cfg.get(), line_cfg.get()));
        if (!request) {
            spdlog::error("Cannot request GPIO{}: {}", GPIO_LINE, strerror(errno));
            return 1;
        }

        spdlog::info("Receiver started on {} line {} ({})", GPIO_CHIP, GPIO_LINE,
                     g_active_low ? "active LOW" : "active HIGH");
        spdlog::info("First sync in ~2 minutes...");

        const EventBufPtr event_buf(gpiod_edge_event_buffer_new(64));
        if (!event_buf) {
            spdlog::error("gpiod_edge_event_buffer_new failed: {}", strerror(errno));
            return 1;
        }

        while (g_running) {
            const int ret = gpiod_line_request_wait_edge_events(request.get(), 3'000'000'000LL);

            if (ret < 0) {
                if (errno == EINTR)
                    continue;
                spdlog::warn("wait error: {}", strerror(errno));
                continue;
            }

            if (ret == 0) {
                spdlog::warn("No signal for 3s — check antenna");
                reset_state();
                continue;
            }

            const int num = gpiod_line_request_read_edge_events(request.get(), event_buf.get(), 64);
            if (num < 0) {
                if (errno == EINTR)
                    continue;
                spdlog::warn("read error: {}", strerror(errno));
                continue;
            }

            for (int i = 0; i < num; ++i) {
                gpiod_edge_event *ev =
                    gpiod_edge_event_buffer_get_event(event_buf.get(), static_cast<unsigned long>(i));
                if (!ev) {
                    spdlog::warn("edge_event_buffer_get_event({}) failed: {}", i, strerror(errno));
                    continue;
                }
                const auto ts_ns = static_cast<int64_t>(gpiod_edge_event_get_timestamp_ns(ev));
                const auto edge = gpiod_edge_event_get_event_type(ev);

                const bool is_falling = edge == GPIOD_EDGE_EVENT_FALLING_EDGE;
                const bool is_rising = edge == GPIOD_EDGE_EVENT_RISING_EDGE;

                // active LOW:  falling = pulse start, rising = pulse end
                // active HIGH: rising  = pulse start, falling = pulse end
                if (g_active_low) {
                    if (is_falling)
                        handle_pulse_start(ts_ns);
                    else if (is_rising)
                        handle_pulse_end(ts_ns);
                } else {
                    if (is_rising)
                        handle_pulse_start(ts_ns);
                    else if (is_falling)
                        handle_pulse_end(ts_ns);
                }
            }
        }

        return 0;
    }

private:
    void reset_state() {
        bits_.clear();
        pulse_start_ns_ = -1;
        last_rise_ns_ = -1;
        consecutive_ok_ = 0;
        last_bootstrap_utc_.reset();
    }

    void handle_pulse_start(const int64_t ts_ns) {
        if (last_rise_ns_ >= 0) {
            if (const int64_t gap_ns = ts_ns - last_rise_ns_; gap_ns >= SYNC_GAP_MIN_NS) {
                spdlog::info("--- Minute marker (gap {:.2f}s), bits: {} ---", static_cast<double>(gap_ns) / 1e9,
                             bits_.size());
                decode_and_report(ts_ns);
                bits_.clear();
            }
        }
        pulse_start_ns_ = ts_ns;
    }

    void handle_pulse_end(const int64_t ts_ns) {
        if (pulse_start_ns_ < 0) {
            last_rise_ns_ = ts_ns;
            return;
        }

        const int64_t width_ns = ts_ns - pulse_start_ns_;
        pulse_start_ns_ = -1;

        if (width_ns < PULSE_MIN_NS) {
            spdlog::debug("  noise    ({} ms) — ignored (< {} ms threshold)", width_ns / 1'000'000,
                          PULSE_MIN_NS / 1'000'000);
            // Don't update last_rise_ns_ — noise must not reset sync timer
        } else if (width_ns <= PULSE_BIT0_MAX_NS) {
            last_rise_ns_ = ts_ns;
            if (bits_.size() < MAX_BITS)
                bits_.push_back(0);
            else
                spdlog::warn("  bit buffer full ({} bits) — bit 0 dropped", MAX_BITS);
            spdlog::debug("  bit 0    ({} ms)  [total: {}]", width_ns / 1'000'000, bits_.size());
        } else if (width_ns <= PULSE_BIT1_MAX_NS) {
            last_rise_ns_ = ts_ns;
            if (bits_.size() < MAX_BITS)
                bits_.push_back(1);
            else
                spdlog::warn("  bit buffer full ({} bits) — bit 1 dropped", MAX_BITS);
            spdlog::debug("  bit 1    ({} ms)  [total: {}]", width_ns / 1'000'000, bits_.size());
        } else {
            last_rise_ns_ = ts_ns;
            spdlog::warn("  invalid pulse {} ms — ignored", width_ns / 1'000'000);
        }
    }

    void decode_and_report(const int64_t edge_realtime_ns) {
        if (!bits_.empty()) {
            std::string frame;
            frame.reserve(bits_.size());
            for (const int b : bits_)
                frame += static_cast<char>('0' + b);
            spdlog::info("Frame [{} bits]: {}", bits_.size(), frame);
        }

        const auto result = decode_frame(bits_);
        if (!result) {
            consecutive_ok_ = 0;
            last_bootstrap_utc_.reset();
            spdlog::warn("Frame not decoded");
            return;
        }

        time_t utc = to_utc_epoch(*result);

        if (!system_set_) {
            if (!is_bootstrap_plausible(utc, last_bootstrap_utc_)) {
                consecutive_ok_ = 0;
                last_bootstrap_utc_ = utc;
                return;
            }
            last_bootstrap_utc_ = utc;
        } else {
            if (!is_time_plausible(utc)) {
                consecutive_ok_ = 0;
                return;
            }
        }

        ++consecutive_ok_;
        tm tm_buf{};
        gmtime_r(&utc, &tm_buf);
        char buf[32];
        strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm_buf);

        spdlog::info("OK DCF77 UTC: {} (consecutive: {})", buf, consecutive_ok_);

        shm_.write(utc, edge_realtime_ns, result->leap_pending);

        if (!system_set_ && consecutive_ok_ >= MIN_CONSECUTIVE_FOR_SET) {
            set_system_time(utc);
            system_set_ = true;
            last_bootstrap_utc_.reset();
        }
    }

    static void set_system_time(const time_t utc) {
        const timespec ts = {utc, 0};
        if (clock_settime(CLOCK_REALTIME, &ts) == 0) {
            tm tm_buf{};
            gmtime_r(&utc, &tm_buf);
            char buf[32];
            strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm_buf);
            spdlog::info("System time set: {} UTC", buf);
        } else {
            spdlog::error("Failed to set time: {}", strerror(errno));
        }
    }

    ShmWriter &shm_;
    std::vector<int> bits_;
    int64_t pulse_start_ns_ = -1;  // timestamp of current pulse's leading edge
    int64_t last_rise_ns_ = -1;
    int consecutive_ok_ = 0;
    bool system_set_ = false;
    std::optional<time_t> last_bootstrap_utc_;
};

// ─── Main ───────────────────────────────────────────────────────────────────

int main(const int argc, char *argv[]) {
    CLI::App app{"DCF77 decoder — NTP reference clock via RC8000 GPIO module"};
    app.set_version_flag("--version,-v",
        std::string(TIMESERVER_NAME) + " dcf77_decoder  v" + TIMESERVER_VERSION_FULL + "\n" +
        TIMESERVER_DESCRIPTION + "\n\n" +
        "Built:  " + TIMESERVER_BUILD_DATE + "\n" +
        (false ? std::string("Author: ") + TIMESERVER_AUTHOR + "\n" : ""));

    bool        debug = false;
    std::string log_path;
    // --active-low / --active-high are mutually exclusive flags;
    // !--active-high means that flag sets the variable to false.
    app.add_flag("--active-low,!--active-high", g_active_low,
                 "Signal polarity: --active-low (most modules) | --active-high (RC8000, default)");
    app.add_flag  ("--debug,-d",    debug,     "Show every pulse and bit in the log");
    app.add_option("--log,-l",      log_path,  "Append rotating log to file (5 MB × 3)");
    app.add_option("--chip",        GPIO_CHIP, "GPIO chip device")->default_val("/dev/gpiochip0");
    app.add_option("--line",        GPIO_LINE, "GPIO line number") ->default_val(17u);

    CLI11_PARSE(app, argc, argv);

    if (!init_logging(log_path.empty() ? nullptr : log_path.c_str(), debug))
        return 1;

    install_signal_handlers();

    spdlog::info("============================================================");
    spdlog::info("DCF77 decoder started");
    spdlog::info("============================================================");

    ShmWriter shm;
    if (!shm.init())
        spdlog::warn("SHM init failed — will decode without SHM");

    DCF77Receiver receiver(shm);
    const int ret = receiver.run();

    spdlog::info("Decoder stopped");
    spdlog::shutdown();

    return ret;
}
