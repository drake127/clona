#include "thread_pool.h"

namespace clona::core
{

task & task::operator=(task && other) noexcept
{
	if (this != &other)
	{
		cancel();
		state_ = std::move(other.state_);
	}
	return *this;
}

task::~task()
{
	cancel();
}

void task::cancel() noexcept
{
	if (!state_)
		return;
	state_->stop.request_stop();
	if (state_->callback_thread == std::this_thread::get_id())
	{
		// Called from the callback, which already holds the lock.
		state_->detached = true;
	}
	else
	{
		std::scoped_lock lock(state_->callback);
		state_->detached = true;
	}
	state_.reset();
}

thread_pool::thread_pool(unsigned threads)
{
	workers_.reserve(threads);
	for (unsigned i = 0; i < threads; ++i)
		workers_.emplace_back([this](std::stop_token shutdown) { work(shutdown); });
}

thread_pool::~thread_pool()
{
	// All workers are asked first, so that they stop together instead of one after another.
	for (std::jthread & worker : workers_)
		worker.request_stop();
	workers_.clear();
}

void thread_pool::submit(int priority, job job)
{
	{
		std::scoped_lock lock(mutex_);
		queue_.emplace(priority, std::move(job));
	}
	queued_.notify_one();
}

void thread_pool::work(std::stop_token shutdown)
{
	for (;;)
	{
		job job;
		{
			std::unique_lock lock(mutex_);
			if (!queued_.wait(lock, shutdown, [this] { return !queue_.empty(); }))
				return;
			const auto next = queue_.begin();
			job = std::move(next->second);
			queue_.erase(next);
		}
		job(shutdown);
	}
}

} // namespace clona::core
