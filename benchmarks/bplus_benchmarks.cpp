// Бенчмарки FastBPlusTree и BPlusNodePoolAllocator на Google Benchmark.
// Запуск: bplus_benchmarks.exe [--benchmark_filter=...] [--benchmark_min_time=...]
#include "FastBPlusTree.h"
#include "BPlusNodePoolAllocator.h"

#include <benchmark/benchmark.h>

#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <numeric>
#include <random>
#include <vector>

namespace {

struct BenchNode {
  uint64_t key;
  uint64_t value;
  char padding[32];
};

std::vector<int64_t> MakeKeys(size_t count) {
  std::vector<int64_t> keys(count);
  std::iota(keys.begin(), keys.end(), 0);
  std::mt19937 rng(42);
  std::shuffle(keys.begin(), keys.end(), rng);
  return keys;
}

// SetUp/TearDown в Google Benchmark НЕ включаются в измеряемое время.
// Это позволяет подготовить данные до запуска таймера и мерить только саму операцию.
class TreeInsertFixture : public benchmark::Fixture {
 protected:
  void SetUp(const benchmark::State& state) override { keys = MakeKeys(static_cast<size_t>(state.range(0))); }

  std::vector<int64_t> keys;
};

class TreeReadFixture : public benchmark::Fixture {
 protected:
  void SetUp(const benchmark::State& state) override {
    const size_t n = static_cast<size_t>(state.range(0));
    keys = MakeKeys(n);
    tree = std::make_unique<FastBPlusTree<int64_t>>();
    std_map = std::make_unique<std::map<int64_t, uint64_t>>();
    for (size_t i = 0; i < n; ++i) {
      tree->insert(keys[i], static_cast<uint64_t>(keys[i]) * 3);
      (*std_map)[keys[i]] = static_cast<uint64_t>(keys[i]) * 3;
    }
  }

  void TearDown(const benchmark::State&) override {
    tree.reset();
    std_map.reset();
  }

  std::unique_ptr<FastBPlusTree<int64_t>> tree;
  std::unique_ptr<std::map<int64_t, uint64_t>> std_map;
  std::vector<int64_t> keys;
};

}  // namespace

// ---------------------------------------------------------------------------
// Вставка: измеряем построение дерева с нуля на N ключах.
// Порядок ключей: случайный (реалистичная нагрузка) и возрастающий (худший/лучший
// для предсказателя ветвлений и частоты расщеплений в правом листе).
// ---------------------------------------------------------------------------
BENCHMARK_DEFINE_F(TreeInsertFixture, RandomOrder)(benchmark::State& state) {
  for (auto _ : state) {
    FastBPlusTree<int64_t> local_tree;
    for (int64_t key : keys) {
      local_tree.insert(key, static_cast<uint64_t>(key));
    }
    benchmark::DoNotOptimize(local_tree);
  }
  state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(keys.size()));
}
BENCHMARK_REGISTER_F(TreeInsertFixture, RandomOrder)
    ->Arg(1024)
    ->Arg(8192)
    ->Arg(65536)
    ->Unit(benchmark::kMicrosecond);

BENCHMARK_DEFINE_F(TreeInsertFixture, SequentialOrder)(benchmark::State& state) {
  for (auto _ : state) {
    FastBPlusTree<int64_t> local_tree;
    for (size_t i = 0; i < keys.size(); ++i) {
      local_tree.insert(static_cast<int64_t>(i), i);
    }
    benchmark::DoNotOptimize(local_tree);
  }
  state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(keys.size()));
}
BENCHMARK_REGISTER_F(TreeInsertFixture, SequentialOrder)
    ->Arg(1024)
    ->Arg(8192)
    ->Arg(65536)
    ->Unit(benchmark::kMicrosecond);

// Эталон std::map на вставке: те же ключи и порядок, что у FastBPlusTree.
BENCHMARK_DEFINE_F(TreeInsertFixture, StdMapRandomOrder)(benchmark::State& state) {
  for (auto _ : state) {
    std::map<int64_t, uint64_t> local_map;
    for (int64_t key : keys) {
      local_map[key] = static_cast<uint64_t>(key);
    }
    benchmark::DoNotOptimize(local_map.size());
  }
  state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(keys.size()));
}
BENCHMARK_REGISTER_F(TreeInsertFixture, StdMapRandomOrder)
    ->Arg(1024)
    ->Arg(8192)
    ->Arg(65536)
    ->Unit(benchmark::kMicrosecond);

BENCHMARK_DEFINE_F(TreeInsertFixture, StdMapSequentialOrder)(benchmark::State& state) {
  for (auto _ : state) {
    std::map<int64_t, uint64_t> local_map;
    for (size_t i = 0; i < keys.size(); ++i) {
      local_map[static_cast<int64_t>(i)] = i;
    }
    benchmark::DoNotOptimize(local_map.size());
  }
  state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(keys.size()));
}
BENCHMARK_REGISTER_F(TreeInsertFixture, StdMapSequentialOrder)
    ->Arg(1024)
    ->Arg(8192)
    ->Arg(65536)
    ->Unit(benchmark::kMicrosecond);

// ---------------------------------------------------------------------------
// Поиск: comparison hit (ключ есть) / miss (ключа нет) + эталон std::map.
// DoNotOptimize запрещает компилятору выбросить вызов search().
// ---------------------------------------------------------------------------
BENCHMARK_DEFINE_F(TreeReadFixture, SearchHit)(benchmark::State& state) {
  const size_t n = keys.size();
  size_t i = 0;
  for (auto _ : state) {
    uint64_t* value = tree->search(keys[i++ % n]);
    benchmark::DoNotOptimize(value);
  }
  state.SetItemsProcessed(state.iterations());
}
BENCHMARK_REGISTER_F(TreeReadFixture, SearchHit)
    ->Arg(1024)
    ->Arg(8192)
    ->Arg(65536)
    ->Unit(benchmark::kNanosecond);

BENCHMARK_DEFINE_F(TreeReadFixture, SearchMiss)(benchmark::State& state) {
  const int64_t missing_key = static_cast<int64_t>(state.range(0)) + 1000000;
  for (auto _ : state) {
    uint64_t* value = tree->search(missing_key);
    benchmark::DoNotOptimize(value);
  }
  state.SetItemsProcessed(state.iterations());
}
BENCHMARK_REGISTER_F(TreeReadFixture, SearchMiss)
    ->Arg(1024)
    ->Arg(8192)
    ->Arg(65536)
    ->Unit(benchmark::kNanosecond);

BENCHMARK_DEFINE_F(TreeReadFixture, StdMapSearchHitBaseline)(benchmark::State& state) {
  const size_t n = keys.size();
  size_t i = 0;
  for (auto _ : state) {
    auto it = std_map->find(keys[i++ % n]);
    benchmark::DoNotOptimize(it);
  }
  state.SetItemsProcessed(state.iterations());
}
BENCHMARK_REGISTER_F(TreeReadFixture, StdMapSearchHitBaseline)
    ->Arg(1024)
    ->Arg(8192)
    ->Arg(65536)
    ->Unit(benchmark::kNanosecond);

// ---------------------------------------------------------------------------
// Range search: обход 128 последовательных ключей через linked list листьев.
// ---------------------------------------------------------------------------
BENCHMARK_DEFINE_F(TreeReadFixture, RangeSearch128)(benchmark::State& state) {
  for (auto _ : state) {
    auto result = tree->range_search(100, 227);
    benchmark::DoNotOptimize(result);
  }
  state.SetItemsProcessed(state.iterations() * 128);
}
BENCHMARK_REGISTER_F(TreeReadFixture, RangeSearch128)
    ->Arg(1024)
    ->Arg(8192)
    ->Arg(65536)
    ->Unit(benchmark::kMicrosecond);

// Эталон std::map на range: обход 128 последовательных ключей из lower_bound(100).
BENCHMARK_DEFINE_F(TreeReadFixture, StdMapRangeSearch128)(benchmark::State& state) {
  uint64_t checksum = 0;
  for (auto _ : state) {
    checksum = 0;
    for (auto it = std_map->lower_bound(100); it != std_map->end() && it->first <= 227; ++it) {
      checksum += it->second;
    }
    benchmark::DoNotOptimize(checksum);
  }
  state.SetItemsProcessed(state.iterations() * 128);
}
BENCHMARK_REGISTER_F(TreeReadFixture, StdMapRangeSearch128)
    ->Arg(1024)
    ->Arg(8192)
    ->Arg(65536)
    ->Unit(benchmark::kMicrosecond);

// ---------------------------------------------------------------------------
// Аллокатор: пул + free list против оператора new/delete.
// Каждая итерация берёт один узел и сразу возвращает его (горячий free list).
// ---------------------------------------------------------------------------
static void BM_Allocator_AllocateDeallocate(benchmark::State& state) {
  BPlusNodePoolAllocator<BenchNode, 16> pool;
  for (auto _ : state) {
    BenchNode* node = pool.allocate();
    node->key = 1;
    benchmark::DoNotOptimize(node);
    pool.deallocate(node);
  }
  state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_Allocator_AllocateDeallocate)->Unit(benchmark::kNanosecond);

static void BM_NewDelete_AllocateDeallocate(benchmark::State& state) {
  for (auto _ : state) {
    BenchNode* node = new BenchNode{};
    node->key = 1;
    benchmark::DoNotOptimize(node);
    delete node;
  }
  state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_NewDelete_AllocateDeallocate)->Unit(benchmark::kNanosecond);

// Аллокатор на «холодном» пуле: N alloc подряд (рост пулов) + N free подряд.
static void BM_Allocator_BatchAllocFree(benchmark::State& state) {
  const size_t batch = static_cast<size_t>(state.range(0));
  for (auto _ : state) {
    BPlusNodePoolAllocator<BenchNode, 16> pool;
    std::vector<BenchNode*> nodes;
    nodes.reserve(batch);
    for (size_t i = 0; i < batch; ++i) {
      nodes.push_back(pool.allocate());
    }
    benchmark::DoNotOptimize(nodes);
    for (auto* node : nodes) {
      pool.deallocate(node);
    }
  }
  state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(batch));
}
BENCHMARK(BM_Allocator_BatchAllocFree)->Arg(16)->Arg(256)->Arg(4096)->Unit(benchmark::kMicrosecond);
