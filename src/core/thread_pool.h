#pragma once

#include <atomic>
#include <condition_variable>
#include <exception>
#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <stop_token>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace clona::core
{

/// The value of an operation, or the exception it failed with.
template <typename T> using result = std::expected<T, std::exception_ptr>;

/// Handle of an operation submitted to a thread_pool. Destroying or cancelling it asks the operation to stop and
/// guarantees that its callback does not run afterwards. It waits only for a callback that is running at that
/// moment, never for the operation, which may still finish on its worker.
class task
{
public:
	task() noexcept = default;
	task(task && other) noexcept = default;
	task & operator=(task && other) noexcept;
	task(const task &) = delete;
	task & operator=(const task &) = delete;
	~task();

	/// Asks the operation to stop and detaches its callback. Does nothing for an empty or cancelled task.
	void cancel() noexcept;

	/// Whether the task refers to an operation: it does from thread_pool::run() until it is cancelled, moved from or
	/// replaced by an empty one, also when the operation finished.
	[[nodiscard]] explicit operator bool() const noexcept { return state_ != nullptr; }

private:
	friend class thread_pool;

	struct state
	{
		std::stop_source stop;
		std::mutex callback;                          ///< Held while the callback runs.
		std::atomic<std::thread::id> callback_thread; ///< The worker running the callback.
		bool detached = false;
	};

	explicit task(std::shared_ptr<state> state) noexcept : state_(std::move(state)) {}

	std::shared_ptr<state> state_;
};

/// Worker threads that run operations by priority, higher first and in order of submission among equals.
/// Destroying the pool asks the running operations to stop, waits for them and drops the queued ones; their
/// callbacks do not run.
class thread_pool
{
public:
	explicit thread_pool(unsigned threads);
	~thread_pool();
	thread_pool(const thread_pool &) = delete;
	thread_pool & operator=(const thread_pool &) = delete;

	/// Runs @p work(std::stop_token) on a worker and passes its value, or the exception it throws, to
	/// @p on_done(result<value_type>) on the same worker. @p on_done must not throw. It may destroy its own task.
	template <typename Work, typename Done> [[nodiscard]] task run(Work work, Done on_done, int priority = 0)
	{
		using value_type = std::invoke_result_t<Work &, std::stop_token>;
		auto state = std::make_shared<task::state>();
		submit(priority,
		       [state, work = std::move(work), on_done = std::move(on_done)](std::stop_token shutdown) mutable
		       {
			       const std::stop_callback on_shutdown(shutdown, [&state] { state->stop.request_stop(); });
			       const std::stop_token stop = state->stop.get_token();
			       if (stop.stop_requested())
				       return;
			       result<value_type> result = invoke(work, stop);
			       std::scoped_lock lock(state->callback);
			       if (state->detached || shutdown.stop_requested())
				       return;
			       state->callback_thread = std::this_thread::get_id();
			       on_done(std::move(result));
			       state->callback_thread = std::thread::id();
		       });
		return task(std::move(state));
	}

private:
	using job = std::move_only_function<void(std::stop_token shutdown)>;

	template <typename Work>
	static auto invoke(Work & work, std::stop_token stop) -> result<std::invoke_result_t<Work &, std::stop_token>>
	{
		try
		{
			if constexpr (std::is_void_v<std::invoke_result_t<Work &, std::stop_token>>)
			{
				work(stop);
				return {};
			}
			else
			{
				return work(stop);
			}
		}
		catch (...) // Not handled, only passed to the callback, as std::promise does.
		{
			return std::unexpected(std::current_exception());
		}
	}

	void submit(int priority, job job);
	void work(std::stop_token shutdown);

	std::mutex mutex_;
	std::condition_variable_any queued_;
	std::multimap<int, job, std::greater<>> queue_;
	std::vector<std::jthread> workers_; ///< Last, so that the workers stop before the queue goes away.
};

} // namespace clona::core
