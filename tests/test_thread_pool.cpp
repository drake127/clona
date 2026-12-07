#include "thread_pool.h"

#include <QtTest/QtTest>

#include <atomic>
#include <chrono>
#include <future>
#include <latch>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace
{

using namespace clona::core;
using namespace std::chrono_literals;

/// Waits for @p stop with a bound, so that a broken cancellation fails the test instead of hanging it.
bool waitForStop(const std::stop_token & stop)
{
	for (int i = 0; i < 5000 && !stop.stop_requested(); ++i)
		std::this_thread::sleep_for(1ms);
	return stop.stop_requested();
}

} // namespace

class TestThreadPool : public QObject
{
	Q_OBJECT

private slots:
	void testValueReachesCallback()
	{
		ThreadPool pool(2);
		std::promise<Result<int>> done;
		const Task task = pool.run([](std::stop_token) { return 42; },
		                           [&done](Result<int> result) { done.set_value(std::move(result)); });
		const Result<int> result = done.get_future().get();
		QVERIFY(result.has_value());
		QCOMPARE(*result, 42);
	}

	void testExceptionReachesCallback()
	{
		ThreadPool pool(1);
		std::promise<Result<void>> done;
		const Task task = pool.run([](std::stop_token) { throw std::runtime_error("broken"); },
		                           [&done](Result<void> result) { done.set_value(std::move(result)); });
		const Result<void> result = done.get_future().get();
		QVERIFY(!result.has_value());
		QVERIFY_THROWS_EXCEPTION(std::runtime_error, std::rethrow_exception(result.error()));
	}

	/// An operation cancelled before it starts neither runs nor calls back.
	void testCancelledBeforeStart()
	{
		ThreadPool pool(1);
		std::latch release(1);
		std::promise<void> firstDone;
		const Task blocker = pool.run([&release](std::stop_token) { release.wait(); },
		                              [&firstDone](Result<void>) { firstDone.set_value(); });
		std::atomic<bool> ran = false;
		std::atomic<bool> calledBack = false;
		{
			const Task cancelled =
			    pool.run([&ran](std::stop_token) { ran = true; }, [&calledBack](Result<void>) { calledBack = true; });
		}
		std::promise<void> lastDone;
		const Task last = pool.run([](std::stop_token) {}, [&lastDone](Result<void>) { lastDone.set_value(); });
		release.count_down();
		firstDone.get_future().wait();
		lastDone.get_future().wait();
		QVERIFY(!ran);
		QVERIFY(!calledBack);
	}

	/// Destroying the task stops a running operation through its stop token, and its callback does not run.
	void testCancelStopsRunningOperation()
	{
		ThreadPool pool(1);
		std::latch started(1);
		std::promise<bool> stopped;
		std::atomic<bool> calledBack = false;
		{
			const Task task = pool.run(
			    [&](std::stop_token stop)
			    {
				    started.count_down();
				    stopped.set_value(waitForStop(stop));
			    },
			    [&calledBack](Result<void>) { calledBack = true; });
			started.wait();
		}
		QVERIFY(stopped.get_future().get());
		// The pool runs nothing else, so a callback would have run before this operation ends.
		std::promise<void> nextDone;
		const Task next = pool.run([](std::stop_token) {}, [&nextDone](Result<void>) { nextDone.set_value(); });
		nextDone.get_future().wait();
		QVERIFY(!calledBack);
	}

	/// Destroying the task while its callback runs waits until the callback returns.
	void testCancelWaitsForRunningCallback()
	{
		ThreadPool pool(1);
		std::latch entered(1);
		std::atomic<bool> finished = false;
		{
			const Task task = pool.run([](std::stop_token) {},
			                           [&](Result<void>)
			                           {
				                           entered.count_down();
				                           std::this_thread::sleep_for(50ms);
				                           finished = true;
			                           });
			entered.wait();
		}
		QVERIFY(finished);
	}

	void testCallbackMayDestroyItsTask()
	{
		ThreadPool pool(1);
		std::optional<Task> task;
		std::promise<void> assigned;
		std::promise<void> done;
		task = pool.run([future = assigned.get_future()](std::stop_token) { future.wait(); },
		                [&](Result<void>)
		                {
			                task.reset();
			                done.set_value();
		                });
		assigned.set_value();
		QCOMPARE(done.get_future().wait_for(5s), std::future_status::ready);
	}

	void testHigherPriorityRunsFirst()
	{
		ThreadPool pool(1);
		std::latch release(1);
		std::mutex mutex;
		std::vector<int> order;
		std::promise<void> lowDone;
		std::vector<Task> tasks;
		tasks.push_back(pool.run([&release](std::stop_token) { release.wait(); }, [](Result<void>) {}));
		const auto record = [&](int priority)
		{
			return pool.run(
			    [&, priority](std::stop_token)
			    {
				    std::scoped_lock lock(mutex);
				    order.push_back(priority);
			    },
			    [&lowDone, priority](Result<void>)
			    {
				    if (priority == 0)
					    lowDone.set_value();
			    },
			    priority);
		};
		tasks.push_back(record(0));
		tasks.push_back(record(2));
		tasks.push_back(record(1));
		release.count_down();
		lowDone.get_future().wait();
		QCOMPARE(order, (std::vector<int>{2, 1, 0}));
	}

	/// Destroying the pool stops the running operations and returns.
	void testPoolDestructionStopsOperations()
	{
		std::promise<bool> stopped;
		std::atomic<bool> calledBack = false;
		Task task; // Outlives the pool, so that only the pool can stop the operation.
		{
			ThreadPool pool(1);
			std::latch started(1);
			task = pool.run(
			    [&](std::stop_token stop)
			    {
				    started.count_down();
				    stopped.set_value(waitForStop(stop));
			    },
			    [&calledBack](Result<void>) { calledBack = true; });
			started.wait();
		}
		QVERIFY(stopped.get_future().get());
		QVERIFY(!calledBack);
	}
};

QTEST_GUILESS_MAIN(TestThreadPool)
#include "test_thread_pool.moc"
