module;

#include <faio/sync/channel.hpp>
#include <faio/sync/coordination.hpp>
#include <faio/sync/mutex.hpp>

export module faio.sync;
export import faio.coroutine;

export namespace faio::sync {
using ::faio::sync::Barrier;
using ::faio::sync::BasicBarrier;
using ::faio::sync::BasicConditionVariable;
using ::faio::sync::BasicLatch;
using ::faio::sync::BasicMutex;
using ::faio::sync::BasicSemaphore;
using ::faio::sync::ConditionVariable;
using ::faio::sync::Latch;
using ::faio::sync::Mpsc;
using ::faio::sync::Mutex;
using ::faio::sync::Semaphore;
}  // namespace faio::sync
