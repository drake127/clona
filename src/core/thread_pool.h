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
template <typename T> using Result = std::expected<T, std::exception_ptr>;

/// Handle of an operation submitted to a ThreadPool. Destroying or cancelling it asks the operation to stop and
/// guarantees that its callback does not run afterwards. It waits only for a callback that is running at that
/// moment, never for the operation, which may still finish on its worker.
class Task
{
public:
	Task() noexcept = default;
	Task(Task && other) noexcept = default;
	Task & operator=(Task && other) noexcept;
	Task(const Task &) = delete;
	Task & operator=(const Task &) = delete;
	~Task();

	/// Asks the operation to stop and detaches its callback. Does nothing for an empty or cancelled task.
	void cancel() noexcept;

private:
	friend class ThreadPool;

	struct State
	{
		std::stop_source stop;
		std::mutex callback;                         ///< Held while the callback runs.
		std::atomic<std::thread::id> callbackThread; ///< The worker running the callback.
		bool detached = false;
	};

	explicit Task(std::shared_ptr<State> state) noexcept : m_state(std::move(state)) {}

	std::shared_ptr<State> m_state;
};

/// Worker threads that run operations by priority, higher first and in order of submission among equals.
/// Destroying the pool asks the running operations to stop, waits for them and drops the queued ones; their
/// callbacks do not run.
class ThreadPool
{
public:
	explicit ThreadPool(unsigned threads);
	~ThreadPool();
	ThreadPool(const ThreadPool &) = delete;
	ThreadPool & operator=(const ThreadPool &) = delete;

	/// Runs @p work(std::stop_token) on a worker and passes its value, or the exception it throws, to
	/// @p onDone(Result<T>) on the same worker. @p onDone must not throw. It may destroy its own Task.
	template <typename Work, typename Done> [[nodiscard]] Task run(Work work, Done onDone, int priority = 0)
	{
		using T = std::invoke_result_t<Work &, std::stop_token>;
		auto state = std::make_shared<Task::State>();
		submit(priority,
		       [state, work = std::move(work), onDone = std::move(onDone)](std::stop_token shutdown) mutable
		       {
			       const std::stop_callback onShutdown(shutdown, [&state] { state->stop.request_stop(); });
			       const std::stop_token stop = state->stop.get_token();
			       if (stop.stop_requested())
				       return;
			       Result<T> result = invoke(work, stop);
			       std::scoped_lock lock(state->callback);
			       if (state->detached || shutdown.stop_requested())
				       return;
			       state->callbackThread = std::this_thread::get_id();
			       onDone(std::move(result));
			       state->callbackThread = std::thread::id();
		       });
		return Task(std::move(state));
	}

private:
	using Job = std::move_only_function<void(std::stop_token shutdown)>;

	template <typename Work>
	static auto invoke(Work & work, std::stop_token stop) -> Result<std::invoke_result_t<Work &, std::stop_token>>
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
		catch (...)
		{
			return std::unexpected(std::current_exception());
		}
	}

	void submit(int priority, Job job);
	void work(std::stop_token shutdown);

	std::mutex m_mutex;
	std::condition_variable_any m_queued;
	std::multimap<int, Job, std::greater<>> m_queue;
	std::vector<std::jthread> m_workers; ///< Last, so that the workers stop before the queue goes away.
};

} // namespace clona::core
