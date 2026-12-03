module;

#include <faio/detail/coroutine/composition/task_group.hpp>

export module faio_test.coroutine_merge;
import faio.coroutine;

export int coroutine_merge_result() {
  static_assert(sizeof(faio::ScopedJoinHandle<int>) > 0);
  return 42;
}
