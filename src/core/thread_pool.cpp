#include "thread_pool.h"

namespace clona::core
{

Task & Task::operator=(Task && other) noexcept
{
	if (this != &other)
	{
		cancel();
		m_state = std::move(other.m_state);
	}
	return *this;
}

Task::~Task()
{
	cancel();
}

void Task::cancel() noexcept
{
	if (!m_state)
		return;
	m_state->stop.request_stop();
	if (m_state->callbackThread == std::this_thread::get_id())
	{
		// Called from the callback, which already holds the lock.
		m_state->detached = true;
	}
	else
	{
		std::scoped_lock lock(m_state->callback);
		m_state->detached = true;
	}
	m_state.reset();
}

ThreadPool::ThreadPool(unsigned threads)
{
	m_workers.reserve(threads);
	for (unsigned i = 0; i < threads; ++i)
		m_workers.emplace_back([this](std::stop_token shutdown) { work(shutdown); });
}

ThreadPool::~ThreadPool()
{
	// All workers are asked first, so that they stop together instead of one after another.
	for (std::jthread & worker : m_workers)
		worker.request_stop();
	m_workers.clear();
}

void ThreadPool::submit(int priority, Job job)
{
	{
		std::scoped_lock lock(m_mutex);
		m_queue.emplace(priority, std::move(job));
	}
	m_queued.notify_one();
}

void ThreadPool::work(std::stop_token shutdown)
{
	for (;;)
	{
		Job job;
		{
			std::unique_lock lock(m_mutex);
			if (!m_queued.wait(lock, shutdown, [this] { return !m_queue.empty(); }))
				return;
			const auto next = m_queue.begin();
			job = std::move(next->second);
			m_queue.erase(next);
		}
		job(shutdown);
	}
}

} // namespace clona::core
