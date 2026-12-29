#include "kernel/kernel.h"
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>

namespace kernel {
uint8_t* g_base = nullptr;
thread_local Thread* current;
Thread* Current() { return current; }
ThreadRef CurrentRef() { return {}; }
void SuspendPoint() {}
static unsigned deliveries;
bool RunApcs(Thread& t) {
    std::lock_guard lock(t.apc_lock);
    if (t.apcs.size() != 1 || t.apcs.front()[0] != 42) std::abort();
    t.apcs.clear();
    ++deliveries;
    return true;
}
}

static void Check(bool ok) {
    if (!ok) std::abort();
}

int main() {
    using namespace kernel;
    auto sem = std::make_shared<Object>(ObjType::Semaphore);
    sem->limit = INT32_MAX;
    uint32_t status;
    Check(ReleaseSemaphore(*sem, 1, status) == 0 && status == kSuccess);
    Check(ReleaseSemaphore(*sem, INT32_MAX, status) == 1 && status == kSemaphoreLimitExceeded);
    Check(ReleaseSemaphore(*sem, -1, status) == 1 && status == kInvalidParameter);
    Check(ReleaseSemaphore(*sem, 0, status) == 1 && status == kInvalidParameter);
    auto event = std::make_shared<Object>(ObjType::Event);
    event->notification = false;
    auto h = NewHandle(event);
    auto copy = DuplicateHandle(h);
    Check(CloseHandle(h) && !FromHandle(h) && FromHandle(copy) == event);
    Check(Wait({sem, event}, true, 0, false) == kTimeout && sem->signal == 1);
    std::thread producer([event] { SetEvent(*event); });
    Check(Wait({sem, event}, true, -20000000, false) == kWait0);
    producer.join();
    Check(Wait({sem, event}, false, 0, false) == kTimeout);
    Thread caller;
    current = &caller;
    caller.apcs.push_back({42, 1, 2, 3});
    Check(Wait({event}, false, 0, false) == kTimeout && !deliveries);
    Check(Wait({event}, false, 0, true) == kUserApc && deliveries == 1);
    Check(Wait({event}, false, 0, true) == kTimeout && deliveries == 1);
    current = nullptr;
    Check(CloseHandle(copy) && !CloseHandle(copy));

    // f9bbc3e: FIFO longest-waiter ordering on auto-reset events
    {
        auto fifo = std::make_shared<Object>(ObjType::Event);
        fifo->notification = false;
        std::mutex order_lock;
        std::vector<int> woken;
        std::atomic<int> entered{0};
        auto waiter = [&](int id) {
            entered.fetch_add(1);
            Check(Wait({fifo}, false, -50000000, false) == kWait0);
            std::lock_guard lk(order_lock);
            woken.push_back(id);
        };
        std::vector<std::thread> threads;
        for (int id = 0; id < 3; ++id) {
            threads.emplace_back(waiter, id);
            while (entered.load() <= id) std::this_thread::yield();
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        // Confirm all 3 are queued in Waiter list before releasing one by one
        for (;;) {
            std::lock_guard lk(DispatchLock());
            if (fifo->waiters.size() == 3) break;
        }
        for (int expected = 0; expected < 3; ++expected) {
            SetEvent(*fifo);
            for (;;) {
                std::lock_guard lk(order_lock);
                if (int(woken.size()) > expected) break;
            }
        }
        for (auto& th : threads) th.join();
        Check(woken == (std::vector<int>{0, 1, 2}));
    }

    // f9bbc3e + IOCP non-regression: SignalChanged wakes Queue waiter without consuming signal
    {
        auto queue = std::make_shared<Object>(ObjType::Queue);
        std::atomic<uint32_t> qres{UINT32_MAX};
        std::thread consumer([&] { qres.store(Wait({queue}, false, -50000000, false)); });
        for (;;) {
            std::lock_guard lk(DispatchLock());
            if (queue->waiters.size() == 1) break;
        }
        {
            std::lock_guard lk(DispatchLock());
            SetSignal(*queue, 1);
            SignalChanged();
        }
        consumer.join();
        Check(qres.load() == kWait0 && queue->signal == 1);
    }
}
