#include "kernel/kernel.h"
#include <cstdlib>
#include <thread>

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
}
