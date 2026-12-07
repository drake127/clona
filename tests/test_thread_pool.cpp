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
bool wait_for_stop(const std::stop_token & stop)
{
	for (int i = 0; i < 5000 && !stop.stop_requested(); ++i)
		std::this_thread::sleep_for(1ms);
	return stop.stop_requested();
}

} // namespace

class test_thread_pool : public QObject
{
	Q_OBJECT

private slots:
	void test_value_reaches_callback()
	{
		thread_pool pool(2);
		std::promise<result<int>> done;
		const task task = pool.run([](std::stop_token) { return 42; },
		                           [&done](result<int> result) { done.set_value(std::move(result)); });
		const result<int> result = done.get_future().get();
		QVERIFY(result.has_value());
		QCOMPARE(*result, 42);
	}

	/// A task refers to its operation until it is cancelled, moved from or replaced by an empty one.
	void test_task_refers_to_its_operation()
	{
		thread_pool pool(1);
		task none;
		QVERIFY(!none);
		task running = pool.run([](std::stop_token) { return 0; }, [](result<int>) {});
		QVERIFY(running);
		none = std::move(running);
		QVERIFY(none);
		QVERIFY(!running); // NOLINT(bugprone-use-after-move): moved from on purpose.
		none.cancel();
		QVERIFY(!none);
		task replaced = pool.run([](std::stop_token) { return 0; }, [](result<int>) {});
		replaced = {};
		QVERIFY(!replaced);
	}

	void test_exception_reaches_callback()
	{
		thread_pool pool(1);
		std::promise<result<void>> done;
		const task task = pool.run([](std::stop_token) { throw std::runtime_error("broken"); },
		                           [&done](result<void> result) { done.set_value(std::move(result)); });
		const result<void> result = done.get_future().get();
		QVERIFY(!result.has_value());
		QVERIFY_THROWS_EXCEPTION(std::runtime_error, std::rethrow_exception(result.error()));
	}

	/// An operation cancelled before it starts neither runs nor calls back.
	void test_cancelled_before_start()
	{
		thread_pool pool(1);
		std::latch release(1);
		std::promise<void> first_done;
		const task blocker = pool.run([&release](std::stop_token) { release.wait(); },
		                              [&first_done](result<void>) { first_done.set_value(); });
		std::atomic<bool> ran = false;
		std::atomic<bool> called_back = false;
		{
			const task cancelled =
			    pool.run([&ran](std::stop_token) { ran = true; }, [&called_back](result<void>) { called_back = true; });
		}
		std::promise<void> last_done;
		const task last = pool.run([](std::stop_token) {}, [&last_done](result<void>) { last_done.set_value(); });
		release.count_down();
		first_done.get_future().wait();
		last_done.get_future().wait();
		QVERIFY(!ran);
		QVERIFY(!called_back);
	}

	/// Destroying the task stops a running operation through its stop token, and its callback does not run.
	void test_cancel_stops_running_operation()
	{
		thread_pool pool(1);
		std::latch started(1);
		std::promise<bool> stopped;
		std::atomic<bool> called_back = false;
		{
			const task task = pool.run(
			    [&](std::stop_token stop)
			    {
				    started.count_down();
				    stopped.set_value(wait_for_stop(stop));
			    },
			    [&called_back](result<void>) { called_back = true; });
			started.wait();
		}
		QVERIFY(stopped.get_future().get());
		// The pool runs nothing else, so a callback would have run before this operation ends.
		std::promise<void> next_done;
		const task next = pool.run([](std::stop_token) {}, [&next_done](result<void>) { next_done.set_value(); });
		next_done.get_future().wait();
		QVERIFY(!called_back);
	}

	/// Destroying the task while its callback runs waits until the callback returns.
	void test_cancel_waits_for_running_callback()
	{
		thread_pool pool(1);
		std::latch entered(1);
		std::atomic<bool> finished = false;
		{
			const task task = pool.run([](std::stop_token) {},
			                           [&](result<void>)
			                           {
				                           entered.count_down();
				                           std::this_thread::sleep_for(50ms);
				                           finished = true;
			                           });
			entered.wait();
		}
		QVERIFY(finished);
	}

	void test_callback_may_destroy_its_task()
	{
		thread_pool pool(1);
		std::optional<task> task;
		std::promise<void> assigned;
		std::promise<void> done;
		task = pool.run([future = assigned.get_future()](std::stop_token) { future.wait(); },
		                [&](result<void>)
		                {
			                task.reset();
			                done.set_value();
		                });
		assigned.set_value();
		QCOMPARE(done.get_future().wait_for(5s), std::future_status::ready);
	}

	void test_higher_priority_runs_first()
	{
		thread_pool pool(1);
		std::latch release(1);
		std::mutex mutex;
		std::vector<int> order;
		std::promise<void> low_done;
		std::vector<task> tasks;
		tasks.push_back(pool.run([&release](std::stop_token) { release.wait(); }, [](result<void>) {}));
		const auto record = [&](int priority)
		{
			return pool.run(
			    [&, priority](std::stop_token)
			    {
				    std::scoped_lock lock(mutex);
				    order.push_back(priority);
			    },
			    [&low_done, priority](result<void>)
			    {
				    if (priority == 0)
					    low_done.set_value();
			    },
			    priority);
		};
		tasks.push_back(record(0));
		tasks.push_back(record(2));
		tasks.push_back(record(1));
		release.count_down();
		low_done.get_future().wait();
		QCOMPARE(order, (std::vector<int>{2, 1, 0}));
	}

	/// Destroying the pool stops the running operations and returns.
	void test_pool_destruction_stops_operations()
	{
		std::promise<bool> stopped;
		std::atomic<bool> called_back = false;
		task task; // Outlives the pool, so that only the pool can stop the operation.
		{
			thread_pool pool(1);
			std::latch started(1);
			task = pool.run(
			    [&](std::stop_token stop)
			    {
				    started.count_down();
				    stopped.set_value(wait_for_stop(stop));
			    },
			    [&called_back](result<void>) { called_back = true; });
			started.wait();
		}
		QVERIFY(stopped.get_future().get());
		QVERIFY(!called_back);
	}
};

QTEST_GUILESS_MAIN(test_thread_pool)
#include "test_thread_pool.moc"
