// Standalone Wasm multithreading microbenchmark:
// measures (1) SPURS-style ping-pong handoff latency (futex wrapper vs hybrid spin + inline wait32/notify)
// and (2) concurrent multi-worker malloc/free throughput (dlmalloc vs mimalloc vs emmalloc).
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <emscripten/threading.h>
#include <pthread.h>
#include <vector>

static std::atomic<uint32_t> g_ping{0};
static std::atomic<uint32_t> g_done{0};

struct bench_cfg
{
	uint32_t iterations;
	uint32_t spin_iters;
	bool inline_wait;
	bool inline_notify;
};

static inline void wait_eq(std::atomic<uint32_t>& word, uint32_t expected, const bench_cfg& cfg)
{
	for (uint32_t i = 0; i < cfg.spin_iters; ++i)
	{
		if (word.load(std::memory_order_acquire) != expected)
			return;
		__asm__ volatile("" ::: "memory");
	}
	if (cfg.inline_wait)
	{
		__builtin_wasm_memory_atomic_wait32(reinterpret_cast<int*>(&word), static_cast<int>(expected), 10'000'000LL);
	}
	else
	{
		emscripten_futex_wait(&word, expected, 10.0);
	}
}

static inline void notify_one(std::atomic<uint32_t>& word, const bench_cfg& cfg)
{
	if (cfg.inline_notify)
	{
		__builtin_wasm_memory_atomic_notify(reinterpret_cast<int*>(&word), 1);
	}
	else
	{
		emscripten_futex_wake(&word, 0x7fffffff);
	}
}

static void* ping_worker(void* arg)
{
	const auto* cfg = static_cast<const bench_cfg*>(arg);
	for (uint32_t i = 0; i < cfg->iterations; ++i)
	{
		const uint32_t target = i * 2 + 1;
		while (g_ping.load(std::memory_order_acquire) != target)
		{
			wait_eq(g_ping, i * 2, *cfg);
		}
		g_ping.store(target + 1, std::memory_order_release);
		notify_one(g_ping, *cfg);
	}
	g_done.fetch_add(1, std::memory_order_release);
	return nullptr;
}

static double now_ms()
{
	return emscripten_get_now();
}

static void* ping_leader(void* arg)
{
	const auto* cfg = static_cast<const bench_cfg*>(arg);
	for (uint32_t i = 0; i < cfg->iterations; ++i)
	{
		g_ping.store(i * 2 + 1, std::memory_order_release);
		notify_one(g_ping, *cfg);
		const uint32_t reply = i * 2 + 2;
		while (g_ping.load(std::memory_order_acquire) != reply)
		{
			wait_eq(g_ping, i * 2 + 1, *cfg);
		}
	}
	return nullptr;
}

static void run_handoff(const char* name, uint32_t iterations, uint32_t spin_iters, bool inline_wait, bool inline_notify)
{
	g_ping.store(0, std::memory_order_relaxed);
	g_done.store(0, std::memory_order_relaxed);
	bench_cfg cfg{iterations, spin_iters, inline_wait, inline_notify};
	pthread_t follower{}, leader{};
	pthread_create(&follower, nullptr, ping_worker, &cfg);
	const double t0 = now_ms();
	pthread_create(&leader, nullptr, ping_leader, &cfg);
	pthread_join(leader, nullptr);
	const double dt = now_ms() - t0;
	pthread_join(follower, nullptr);
	const double us_per_rt = (dt * 1000.0) / static_cast<double>(iterations);
	std::printf("handoff %-28s iters=%u total_ms=%.2f us_per_roundtrip=%.2f\n", name, iterations, dt, us_per_rt);
	std::fflush(stdout);
}

struct alloc_cfg
{
	uint32_t iterations;
	uint32_t batch;
};

static void* alloc_worker(void* arg)
{
	const auto* cfg = static_cast<const alloc_cfg*>(arg);
	std::vector<void*> ptrs(cfg->batch, nullptr);
	for (uint32_t r = 0; r < cfg->iterations; ++r)
	{
		for (uint32_t i = 0; i < cfg->batch; ++i)
		{
			const size_t sz = 32u + ((i * 73u + r * 17u) & 511u);
			ptrs[i] = std::malloc(sz);
			if (ptrs[i])
			{
				*static_cast<uint8_t*>(ptrs[i]) = static_cast<uint8_t>(i);
			}
		}
		for (uint32_t i = 0; i < cfg->batch; ++i)
		{
			std::free(ptrs[i]);
		}
	}
	return nullptr;
}

static void run_alloc(const char* label, uint32_t threads, uint32_t iterations, uint32_t batch)
{
	alloc_cfg cfg{iterations, batch};
	std::vector<pthread_t> workers(threads);
	const double t0 = now_ms();
	for (uint32_t i = 0; i < threads; ++i)
	{
		pthread_create(&workers[i], nullptr, alloc_worker, &cfg);
	}
	for (uint32_t i = 0; i < threads; ++i)
	{
		pthread_join(workers[i], nullptr);
	}
	const double dt = now_ms() - t0;
	const double total_ops = static_cast<double>(threads) * iterations * batch;
	const double mops = (total_ops / 1e6) / (dt / 1000.0);
	std::printf("alloc   %-28s threads=%u total_ms=%.2f M_alloc_free_per_s=%.2f\n", label, threads, dt, mops);
	std::fflush(stdout);
}

int main()
{
#ifndef BENCH_ALLOC_LABEL
#define BENCH_ALLOC_LABEL "default"
#endif
	run_handoff("emscripten_futex_no_spin", 20000, 0, false, false);
	run_handoff("inline_wait_notify_no_spin", 20000, 0, true, true);
	run_handoff("inline_wait_notify_spin64", 20000, 64, true, true);
	run_handoff("inline_wait_notify_spin512", 20000, 512, true, true);
	run_alloc(BENCH_ALLOC_LABEL, 6, 400, 256);
	return 0;
}
