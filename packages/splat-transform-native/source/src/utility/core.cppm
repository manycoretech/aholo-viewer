export module splat_transform.utility.core;

import std;

export namespace splat_transform {
using std::int16_t;
using std::int32_t;
using std::int64_t;
using std::int8_t;
using std::intptr_t;
using std::ptrdiff_t;
using std::size_t;
using std::uint16_t;
using std::uint32_t;
using std::uint64_t;
using std::uint8_t;
using std::uintptr_t;
} // namespace splat_transform

namespace splat_transform::utility {

template<typename Char>
constexpr Char ascii_lower(Char ch) noexcept {
    using Unsigned = std::make_unsigned_t<Char>;
    const auto code = static_cast<Unsigned>(ch);
    if (code >= static_cast<Unsigned>('A') && code <= static_cast<Unsigned>('Z')) {
        return static_cast<Char>(code + static_cast<Unsigned>('a' - 'A'));
    }
    return ch;
}

// File formats and option names use ASCII case; preserve every other code unit.
export template<typename Char, typename Traits, typename Allocator>
constexpr auto& lower(std::basic_string<Char, Traits, Allocator>& value) noexcept {
    for (auto& ch : value) {
        ch = ascii_lower(ch);
    }
    return value;
}

export template<typename Char, typename Traits, typename Allocator>
constexpr auto lower(const std::basic_string<Char, Traits, Allocator>& value) {
    auto copy = value;
    lower(copy);
    return copy;
}

export template<typename Char, typename Traits, typename Allocator>
constexpr auto lower(std::basic_string<Char, Traits, Allocator>&& value) noexcept {
    lower(value);
    return std::move(value);
}

export template<typename Char, typename Traits>
constexpr std::basic_string<Char, Traits> lower(std::basic_string_view<Char, Traits> value) {
    return value | std::views::transform([](Char ch) noexcept { return ascii_lower(ch); }) |
           std::ranges::to<std::basic_string<Char, Traits>>();
}

// Each thread seeds its engine on first use and reuses it for subsequent draws.
export std::mt19937& default_random() {
    thread_local std::mt19937 engine(std::random_device {}());
    return engine;
}

export std::string fixed(float value, int32_t precision = 2) {
    if (std::isnan(value)) {
        return "NaN";
    }
    if (std::isinf(value)) {
        return value < 0 ? "-Infinity" : "Infinity";
    }
    return std::format("{:.{}f}", value, std::max(0, precision));
}

export std::string format_size(size_t bytes) {
    if (bytes < 1024 * 1024) {
        return fixed(static_cast<float>(bytes) / 1024, 1) + " KB";
    }
    return fixed(static_cast<float>(bytes) / (1024 * 1024), 1) + " MB";
}

std::string duration_text(float milliseconds) {
    if (milliseconds < 1000) {
        auto text = fixed(milliseconds, 3);
        text.erase(text.find_last_not_of('0') + 1);
        if (text.back() == '.') {
            text.pop_back();
        }
        return text + "ms";
    }
    if (milliseconds < 60000) {
        return fixed(milliseconds / 1000, 3) + 's';
    }
    const auto hours = static_cast<uint64_t>(milliseconds / 3600000);
    const auto minutes = static_cast<uint64_t>(milliseconds / 60000) % 60;
    const auto seconds = std::fmod(milliseconds, 60000.0f) / 1000.0f;
    if (hours > 0) {
        return std::format("{}:{:02}:{:06.3f} (h:mm:ss.mmm)", hours, minutes, seconds);
    }
    return std::format("{}:{:06.3f} (m:ss.mmm)", minutes, seconds);
}

std::mutex stream_mutex;

export class Logger {
    enum class Stream {
        Stdout,
        Stderr,
    };

    struct State {
        std::string prefix;
        bool silent = false;
    };

    State exchange(State state) {
        std::lock_guard lock(this->mutex_);
        return std::exchange(this->state_, std::move(state));
    }

    bool enabled() {
        std::lock_guard lock(this->mutex_);
        return !this->state_.silent;
    }

    void write(Stream stream, const std::string& message, bool force) {
        std::string prefix;
        {
            std::lock_guard lock(this->mutex_);
            if (this->state_.silent && !force) {
                return;
            }
            prefix = this->state_.prefix;
        }
        const std::string line = !prefix.empty() ? prefix + ' ' + message + '\n' : message + '\n';
        std::lock_guard lock(stream_mutex);
        auto& output = stream == Stream::Stdout ? std::cout : std::cerr;
        output.write(line.data(), static_cast<std::streamsize>(line.size()));
        output.flush();
    }

    template<typename... Args>
    void emit(Stream stream, bool force, Args&&... args) {
        if (!force && !this->enabled()) {
            return;
        }
        std::ostringstream message;
        message << std::boolalpha;
        (message << ... << std::forward<Args>(args));
        this->write(stream, message.str(), force);
    }

public:
    template<typename... Args>
    void info(Args&&... args) { this->emit(Stream::Stdout, false, std::forward<Args>(args)...); }
    template<typename... Args>
    void warn(Args&&... args) { this->emit(Stream::Stderr, false, std::forward<Args>(args)...); }
    template<typename... Args>
    void error(Args&&... args) { this->emit(Stream::Stderr, true, std::forward<Args>(args)...); }
    template<typename... Args>
    void progress(Args&&... args) {
        this->emit(Stream::Stdout, true, std::forward<Args>(args)...);
    }

    class Scope {
    public:
        ~Scope() { this->logger_.exchange(std::move(this->previous_)); }
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;

    private:
        friend class Logger;
        Scope(Logger& logger, State state) : logger_(logger), previous_(logger.exchange(std::move(state))) {}
        Logger& logger_;
        State previous_;
    };

    class Timer {
    public:
        ~Timer() {
            if (std::uncaught_exceptions() == this->exceptions_) {
                try {
                    this->finish();
                } catch (...) {
                    // Logging from a destructor must not interrupt resource cleanup.
                }
            }
        }
        Timer(const Timer&) = delete;
        Timer& operator=(const Timer&) = delete;

        void finish() {
            if (!std::exchange(this->enabled_, false)) {
                return;
            }
            const auto elapsed =
                std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - this->start_).count();
            this->logger_.info(this->label_, ": ", duration_text(elapsed));
        }

    private:
        friend class Logger;
        Timer(Logger& logger, std::string label)
            : logger_(logger), label_(std::move(label)), start_(std::chrono::steady_clock::now()),
              exceptions_(std::uncaught_exceptions()), enabled_(logger.enabled()) {}
        Logger& logger_;
        std::string label_;
        std::chrono::steady_clock::time_point start_;
        int32_t exceptions_;
        bool enabled_;
    };

    Scope scope(std::string prefix) { return Scope(*this, { std::move(prefix), false }); }

    Scope silence() {
        State state;
        {
            std::lock_guard lock(this->mutex_);
            state = this->state_;
        }
        state.silent = true;
        return Scope(*this, std::move(state));
    }

    Timer time(std::string label) { return Timer(*this, std::move(label)); }

private:
    std::mutex mutex_;
    State state_;
};

export Logger& logger() {
    static Logger instance;
    return instance;
}

} // namespace splat_transform::utility
