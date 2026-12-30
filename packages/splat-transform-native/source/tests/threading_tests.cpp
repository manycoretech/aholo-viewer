#include <codec/codec.h>
#include <io/file.h>
#include <pipeline/runner.h>
#include <utility/parallel.h>
#include <utility/radix_sort.h>
#include <utility/random.h>
#include <utility/thread_pool.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <latch>
#include <limits>
#include <random>
#include <string_view>

using namespace splat_transform;

namespace {
template<typename T, typename F, typename... Args>
concept AcceptsGroupTask = requires(utility::threading::TaskGroup<T>& group, F&& function, Args&&... args) {
    group.submit(std::forward<F>(function), std::forward<Args>(args)...);
};
static_assert(AcceptsGroupTask<int32_t, decltype([](int32_t value) { return value; }), int32_t>);
static_assert(AcceptsGroupTask<void, decltype([] {})>);
static_assert(!AcceptsGroupTask<int32_t, int32_t>);
static_assert(!AcceptsGroupTask<void, decltype([] { return 1; })>);
static_assert(!AcceptsGroupTask<int32_t, decltype([] {})>);
static_assert(!AcceptsGroupTask<int32_t, decltype([](int32_t value) { return value; }), std::string>);

void test_radix_sort() {
    // 1) Key bijections (constexpr & total order including -0.0 / negatives / extremes)
    static_assert(utility::float_to_sortable_key(-0.0f) == utility::float_to_sortable_key(+0.0f));
    static_assert(utility::float_to_sortable_key(-2.0f) < utility::float_to_sortable_key(-1.0f));
    static_assert(utility::float_to_sortable_key(-1.0f) < utility::float_to_sortable_key(0.0f));
    static_assert(utility::float_to_sortable_key(0.0f) < utility::float_to_sortable_key(1.0f));
    static_assert(utility::double_to_sortable_key(-0.0) == utility::double_to_sortable_key(+0.0));
    static_assert(utility::double_to_sortable_key(-1e100) < utility::double_to_sortable_key(-1e-100));
    static_assert(utility::double_to_sortable_key(-1e-100) < utility::double_to_sortable_key(0.0));
    static_assert(utility::double_to_sortable_key(0.0) < utility::double_to_sortable_key(1e100));
    static_assert(
        utility::int32_to_sortable_key(std::numeric_limits<int32_t>::min()) < utility::int32_to_sortable_key(-1)
    );
    static_assert(utility::int32_to_sortable_key(-1) < utility::int32_to_sortable_key(0));
    static_assert(
        utility::int32_to_sortable_key(0) < utility::int32_to_sortable_key(std::numeric_limits<int32_t>::max())
    );
    static_assert(
        utility::int64_to_sortable_key(std::numeric_limits<int64_t>::min()) < utility::int64_to_sortable_key(-1)
    );
    static_assert(utility::int64_to_sortable_key(-1) < utility::int64_to_sortable_key(0));
    static_assert(
        utility::int64_to_sortable_key(0) < utility::int64_to_sortable_key(std::numeric_limits<int64_t>::max())
    );

    // 2) 30-bit Morton-style pairs: stability on duplicate keys + serial vs parallel bit-exact identity.
    {
        struct Pair30 {
            uint32_t code;
            uint32_t idx;
            bool operator==(const Pair30&) const = default;
        };
        constexpr size_t N = 80000;
        std::mt19937 rng(12345u);
        std::vector<Pair30> base(N);
        for (size_t i = 0; i < N; ++i) {
            // Mix low-entropy duplicate buckets and full 30-bit keys to exercise stability & all 3 passes.
            const uint32_t code = (i % 5 == 0) ? (rng() & 0xFFu) : (rng() & 0x3FFFFFFFu);
            base[i] = { code, static_cast<uint32_t>(i) };
        }
        auto expected = base;
        std::ranges::stable_sort(expected, {}, &Pair30::code);

        auto serial_a = base;
        std::vector<Pair30> serial_b(N);
        const auto serial_out =
            utility::radix_sort<30>(std::span(serial_a), std::span(serial_b), &Pair30::code, 1);
        if (!std::ranges::equal(serial_out, expected)) {
            throw std::runtime_error("30-bit serial radix_sort differed from stable_sort");
        }

        auto par_a = base;
        std::vector<Pair30> par_b(N);
        const auto par_out = utility::radix_sort<30>(std::span(par_a), std::span(par_b), &Pair30::code, 4);
        if (!std::ranges::equal(par_out, expected)) {
            throw std::runtime_error("30-bit parallel radix_sort differed from stable_sort");
        }
    }

    // 3) 32-bit float_to_sortable_key (including -0.0f, +0.0f, negatives, infinities) + inplace parallel.
    {
        std::vector<float> values {
            std::numeric_limits<float>::infinity(), 42.5f, 0.0f, -0.0f, -1.5f,
            -std::numeric_limits<float>::infinity(), 1e-30f, -1e-30f, 3.14f, -3.14f
        };
        std::mt19937 rng(99u);
        std::uniform_real_distribution<float> dist(-1000.0f, 1000.0f);
        values.reserve(70000);
        while (values.size() < 70000) {
            values.push_back(dist(rng));
        }
        auto expected = values;
        std::ranges::sort(expected);

        auto sorted_serial = values;
        utility::radix_sort_inplace<32>(std::span(sorted_serial), utility::float_to_sortable_key, 1);
        auto sorted_parallel = values;
        utility::radix_sort_inplace<32>(std::span(sorted_parallel), utility::float_to_sortable_key, 0);

        for (size_t i = 0; i < expected.size(); ++i) {
            if (sorted_serial[i] != expected[i] || sorted_parallel[i] != expected[i]) {
                throw std::runtime_error("32-bit float radix_sort_inplace mismatch");
            }
        }
    }

    // 4) 64-bit double_to_sortable_key + stability + constant-digit skip + serial vs parallel identity.
    {
        struct Entry64 {
            uint64_t key;
            uint32_t order;
            bool operator==(const Entry64&) const = default;
        };
        constexpr size_t N = 50000;
        std::mt19937_64 rng(0xDEADBEEFULL);
        std::vector<Entry64> input(N);
        for (size_t i = 0; i < N; ++i) {
            double val = 0.0;
            if (i % 7 == 0) {
                val = (i % 14 == 0) ? -0.0 : +0.0;
            } else {
                val = static_cast<double>(static_cast<int64_t>(rng() % 20001) - 10000) * 0.125;
            }
            input[i] = { utility::double_to_sortable_key(val), static_cast<uint32_t>(i) };
        }
        auto expected = input;
        std::ranges::stable_sort(expected, {}, &Entry64::key);

        auto s_in = input;
        std::vector<Entry64> s_tmp(N);
        const auto s_res = utility::radix_sort<64>(
            std::span(s_in), std::span(s_tmp), [](const Entry64& e) noexcept { return e.key; }, 1
        );
        auto p_in = input;
        std::vector<Entry64> p_tmp(N);
        const auto p_res = utility::radix_sort<64>(
            std::span(p_in), std::span(p_tmp), [](const Entry64& e) noexcept { return e.key; }, 4
        );
        if (!std::ranges::equal(s_res, expected) || !std::ranges::equal(p_res, expected)) {
            throw std::runtime_error("64-bit double radix_sort differed from stable_sort");
        }

        // Constant-digit skip: all elements share identical key (both serial & parallel must preserve order).
        std::vector<Entry64> constant(4096);
        for (size_t i = 0; i < constant.size(); ++i) {
            constant[i] = { 0x123456789ABCDEF0ULL, static_cast<uint32_t>(i) };
        }
        auto c_serial = constant;
        utility::radix_sort_inplace<64>(std::span(c_serial), &Entry64::key, 1);
        auto c_par = constant;
        utility::radix_sort_inplace<64>(std::span(c_par), &Entry64::key, 4);
        if (c_serial != constant || c_par != constant) {
            throw std::runtime_error("Constant-digit radix_sort altered element order");
        }

        // Empty and single-element edge cases.
        std::vector<uint32_t> empty;
        utility::radix_sort_inplace(std::span(empty), [](uint32_t v) { return v; });
        std::vector<uint32_t> single { 7u };
        utility::radix_sort_inplace(std::span(single), [](uint32_t v) { return v; });
        if (single[0] != 7u) {
            throw std::runtime_error("Single-element radix_sort_inplace corrupted element");
        }
    }
}
} // namespace

int main(int argc, char** argv) {
    try {
        const size_t hardware = utility::threading::effective_hardware_concurrency();
        const size_t worker_limit = hardware > 1 ? hardware - 1 : 1;
        size_t expected_workers = utility::threading::automatic_thread_count();
        if (hardware < 1 || expected_workers < 1 || expected_workers > 256 ||
            utility::threading::default_thread_count() != expected_workers) {
            throw std::runtime_error("Automatic CPU worker count changed");
        }
        // Reject malformed values before any task starts or the shared pool is created.
        for (const auto& value :
            io::Json::array({ 0, -1, 1.5, true, false, nullptr, "4", io::Json::array(), io::Json::object() })) {
            bool rejected = false;
            try {
                pipeline::run(
                    { { "version", 1 }, { "cpuWorkers", value },
                        { "tasks", io::Json::array({ { { "type", "Read" }, { "config", io::Json::object() } } }) } }
                );
            } catch (const std::runtime_error& error) {
                rejected = std::string_view(error.what()) == "cpuWorkers must be a positive integer";
            }
            if (!rejected) {
                throw std::runtime_error("Invalid cpuWorkers reached task execution");
            }
        }
        if (argc == 2) {
            const auto requested = io::Json::parse(argv[1]);
            expected_workers = static_cast<size_t>(std::min<uint64_t>(requested.get<uint64_t>(), worker_limit));
            pipeline::run({ { "version", 1 }, { "cpuWorkers", requested }, { "tasks", io::Json::array() } });
        }
        std::array<utility::threading::ThreadPool*, 8> instances {};
        std::barrier first_access(instances.size());
        std::atomic<bool> random_isolated { true };
        std::vector<std::thread> callers;
        for (size_t i = 0; i < instances.size(); ++i) {
            callers.emplace_back([&, i] {
                first_access.arrive_and_wait();
                instances[i] = &utility::threading::default_pool();
                auto& engine = utility::default_random();
                auto expected = engine;
                if (&engine != &utility::default_random()) {
                    random_isolated = false;
                }
                first_access.arrive_and_wait();
                for (size_t draw = 0; draw < 1024; ++draw) {
                    if (engine() != expected()) {
                        random_isolated = false;
                    }
                }
            });
        }
        for (auto& caller : callers) {
            caller.join();
        }
        auto& pool = utility::threading::default_pool();
        if (!random_isolated) {
            throw std::runtime_error("Default random engines were reseeded or shared across threads");
        }
        for (const auto* instance : instances) {
            if (instance != &pool) {
                throw std::runtime_error("Concurrent first access created different default pools");
            }
        }
        if (pool.thread_count() != expected_workers || utility::threading::default_thread_count() != expected_workers) {
            throw std::runtime_error("Pipeline cpuWorkers did not configure the shared pool");
        }
        auto owned_task = pool.submit_task([value = std::make_unique<int32_t>(41)]() mutable { return ++*value; });
        if (pool.get(owned_task) != 42) {
            throw std::runtime_error("Move-only task ownership was lost");
        }
        {
            utility::threading::TaskGroup<int32_t> tasks(pool);
            tasks.submit([](std::unique_ptr<int32_t> value) { return *value; }, std::make_unique<int32_t>(42));
            if (tasks.get(0) != 42) {
                throw std::runtime_error("TaskGroup rejected or lost a move-only argument");
            }
        }

        {
            utility::threading::ThreadPool source(1);
            auto pending = source.submit_task([] { return 42; });
            utility::threading::ThreadPool moved(std::move(source));
            if (source.thread_count() || moved.thread_count() != 1 || moved.get(pending) != 42) {
                throw std::runtime_error("Moving a pool lost its worker state or pending result");
            }
            utility::threading::ThreadPool assigned(2);
            assigned = std::move(moved);
            auto result = assigned.submit_task([&] { return assigned.owns_current_thread(); });
            if (moved.thread_count() || assigned.thread_count() != 1 || !assigned.get(result)) {
                throw std::runtime_error("Pool move assignment lost worker ownership");
            }
        }
        {
            utility::threading::ThreadPool stopped_pool(1);
            std::latch started(1), release(1);
            auto running = stopped_pool.submit_task([&] {
                started.count_down();
                release.wait();
                return 7;
            });
            started.wait();
            auto cancelled = stopped_pool.submit_task([] { return 8; });
            std::promise<void> stopped;
            auto stop_completed = stopped.get_future();
            std::jthread stopping([&] {
                stopped_pool.stop();
                stopped.set_value();
            });
            const auto status = cancelled.wait_for(std::chrono::seconds(5));
            const bool returned_early =
                stop_completed.wait_for(std::chrono::milliseconds(20)) == std::future_status::ready;
            release.count_down();
            stopping.join();
            if (returned_early || status != std::future_status::ready ||
                running.wait_for(std::chrono::seconds(0)) != std::future_status::ready || running.get() != 7) {
                throw std::runtime_error("Stopping did not cancel queued work before joining active tasks");
            }
            bool broken_promise = false;
            try {
                (void)cancelled.get();
            } catch (const std::future_error& error) {
                broken_promise = error.code() == std::make_error_code(std::future_errc::broken_promise);
            }
            if (!broken_promise) {
                throw std::runtime_error("Cancelled task did not report a broken promise");
            }
            bool rejected = false;
            try {
                stopped_pool.submit_task([] {});
            } catch (const std::runtime_error&) {
                rejected = true;
            }
            if (!rejected) {
                throw std::runtime_error("Stopped pool accepted another task");
            }
            stopped_pool.stop();
        }

        {
            utility::threading::ThreadPool nested_pool(2);
            std::barrier occupied(2);
            utility::threading::TaskGroup<int32_t> parents(nested_pool, 2);
            for (int32_t parent = 0; parent < 2; ++parent) {
                parents.submit([&] {
                    occupied.arrive_and_wait();
                    utility::threading::TaskGroup<int32_t> children(nested_pool, 8);
                    for (int32_t value = 0; value < 8; ++value) {
                        children.submit([value] { return value; });
                    }
                    int32_t sum = 0;
                    for (size_t i = 0; i < children.size(); ++i) {
                        sum += children.get(i);
                    }
                    return sum;
                });
            }
            for (size_t i = 0; i < parents.size(); ++i) {
                if (parents.get(i) != 28) {
                    throw std::runtime_error("Nested tasks lost work while the pool was saturated");
                }
            }
        }
        {
            utility::threading::ThreadPool exception_pool(2);
            std::promise<void> release;
            auto released = release.get_future();
            std::atomic<bool> finished = false;
            bool rejected = false;
            try {
                utility::threading::TaskGroup<void> tasks(exception_pool, 2);
                tasks.submit([&] {
                    released.wait();
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    finished = true;
                });
                tasks.submit([&] {
                    release.set_value();
                    throw std::runtime_error("Task failure");
                });
                tasks.get(1);
            } catch (const std::runtime_error&) {
                rejected = true;
            }
            if (!rejected || !finished) {
                throw std::runtime_error("Task-group failure outlived its captured state");
            }
        }

        // Occupy every default worker with a file-level compression call. gzip
        // submits child jobs to this same pool; zstd shares its native pool.
        const io::Bytes payload(9 * 1024 * 1024 + 117, std::byte { 42 });
        std::barrier compression_started(pool.thread_count());
        utility::threading::TaskGroup<void> files(pool, pool.thread_count());
        for (size_t i = 0; i < pool.thread_count(); ++i) {
            files.submit([&, i] {
                compression_started.arrive_and_wait();
                const auto encoded = i % 2 ? codec::gzip(payload, 6) : codec::zstd_compress(payload, 7);
                const auto decoded = i % 2 ? codec::gunzip(encoded) : codec::zstd_decompress(encoded);
                if (decoded != payload) {
                    throw std::runtime_error("Nested parallel compression changed data");
                }
            });
        }
        for (size_t i = 0; i < files.size(); ++i) {
            files.get(i);
        }
        bool compression_failed = false;
        try {
            codec::gzip(payload, 100);
        } catch (const std::runtime_error&) {
            compression_failed = true;
        }
        if (!compression_failed) {
            throw std::runtime_error("Parallel compression swallowed a worker failure");
        }
        if (&utility::threading::default_pool() != &pool) {
            throw std::runtime_error("Default pool was replaced between operations");
        }

        test_radix_sort();

        // Multi-run reconfiguration: resizing an already-initialized default pool and resetting via 0.
        if (worker_limit >= 2) {
            utility::threading::configure_default_pool(1);
            if (&utility::threading::default_pool() != &pool || pool.thread_count() != 1 ||
                utility::threading::default_thread_count() != 1) {
                throw std::runtime_error("configure_default_pool(1) did not resize the initialized default pool");
            }
            auto f1 = pool.submit_task([] { return 123; });
            if (pool.get(f1) != 123) {
                throw std::runtime_error("Resized default pool failed to execute work");
            }
            utility::threading::configure_default_pool(0);
            const size_t auto_workers = utility::threading::automatic_thread_count();
            if (&utility::threading::default_pool() != &pool || pool.thread_count() != auto_workers ||
                utility::threading::default_thread_count() != auto_workers) {
                throw std::runtime_error("configure_default_pool(0) did not reset to automatic_thread_count()");
            }
            std::atomic<size_t> total { 0 };
            utility::threading::parallel_chunks(4096, 256, [&](size_t begin, size_t end) {
                total.fetch_add(end - begin, std::memory_order_relaxed);
            });
            if (total.load() != 4096) {
                throw std::runtime_error("parallel_chunks failed after resetting default pool");
            }
        }

        std::cout << "Global lazy pool, reconfiguration, nested scheduling, exception lifetime, radix sort, and parallel compression passed with "
                  << pool.thread_count() << " workers\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
