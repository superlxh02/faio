import faio_test.coroutine_merge;

int main() {
  return coroutine_merge_result() == 42 ? 0 : 1;
}
