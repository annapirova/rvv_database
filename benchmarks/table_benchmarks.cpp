// Бенчмарки подсистемы хранения Table (AliveMask, Column, Chunk, MapColumnIndex,
// TypedColumnPools, zone maps) и универсального PoolAllocator.
// Запуск: table_benchmarks.exe [--benchmark_filter=...] [--benchmark_min_time=...]
#include "AliveMask.h"
#include "Chunk.h"
#include "Column.h"
#include "ColumnIndex.h"
#include "PoolAllocator.h"
#include "Table.h"

#include <benchmark/benchmark.h>

#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <new>
#include <string>
#include <vector>

namespace {

struct BenchmarkRow {
  int32_t group;
  int64_t payload;
  FixedString64 label;
};

std::vector<BenchmarkRow> MakeRows(size_t count) {
  std::vector<BenchmarkRow> rows(count);
  for (size_t i = 0; i < count; ++i) {
    // Кластеризованные значения: zone map каждого чанка покрывает узкий диапазон
    rows[i].group = static_cast<int32_t>(i / 64);
    rows[i].payload = static_cast<int64_t>(i) * 17;
    rows[i].label = ("item_" + std::to_string(i)).c_str();
  }
  return rows;
}

std::vector<std::string> ToCells(const BenchmarkRow& row) {
  return {std::to_string(row.group), std::to_string(row.payload), std::string(row.label.c_str())};
}

std::unique_ptr<Table> MakePopulatedTable(size_t count) {
  auto table = std::make_unique<Table>("bench");
  table->add_column("group", DataType::INT32);
  table->add_column("payload", DataType::INT64);
  table->add_column("label", DataType::FIXED_STRING64);
  const auto rows = MakeRows(count);
  for (const BenchmarkRow& row : rows) {
    table->append_row(ToCells(row));
  }
  return table;
}

class StorageFixture : public benchmark::Fixture {};

// Фабрика без inline: скрывает конкретный тип от оптимизатора, чтобы вызов через
// TableIndexBase* оставался настоящим виртуальным вызовом (а не девиртуализировался).
#if defined(_MSC_VER)
#define BENCH_NOINLINE __declspec(noinline)
#else
#define BENCH_NOINLINE __attribute__((noinline))
#endif

BENCH_NOINLINE std::unique_ptr<TableIndexBase> MakeVirtualIndex(size_t count) {
  auto adapter = std::make_unique<TypedColumnIndexAdapter<int32_t>>(0);
  for (size_t row = 0; row < count; ++row) {
    adapter->on_row_inserted(row, std::to_string(static_cast<int32_t>(row / 64)));
  }
  return adapter;
}

}  // namespace

// Вставка N строк: парсинг ячеек + AliveMask + TypedColumnPools + пересчёт zone maps
BENCHMARK_DEFINE_F(StorageFixture, TableAppend)(benchmark::State& state) {
  const size_t count = static_cast<size_t>(state.range(0));
  const auto rows = MakeRows(count);
  for (auto _ : state) {
    Table table("append_bench");
    table.add_column("group", DataType::INT32);
    table.add_column("payload", DataType::INT64);
    table.add_column("label", DataType::FIXED_STRING64);
    for (const BenchmarkRow& row : rows) {
      table.append_row(ToCells(row));
    }
    benchmark::DoNotOptimize(table.alive_row_count());
  }
  state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(count));
}
BENCHMARK_REGISTER_F(StorageFixture, TableAppend)
    ->Arg(1024)
    ->Arg(8192)
    ->Unit(benchmark::kMicrosecond);

// Логическое удаление каждой второй строки через std::byte-маску (O(1) на чанк)
BENCHMARK_DEFINE_F(StorageFixture, TableLogicalErase)(benchmark::State& state) {
  const size_t count = static_cast<size_t>(state.range(0));
  for (auto _ : state) {
    state.PauseTiming();
    auto table = MakePopulatedTable(count);
    state.ResumeTiming();
    for (size_t row = 0; row < table->alive_row_count(); row += 2) {
      table->erase_row(row);
    }
    benchmark::DoNotOptimize(table->alive_row_count());
  }
  state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(count / 2));
}
BENCHMARK_REGISTER_F(StorageFixture, TableLogicalErase)
    ->Arg(1024)
    ->Arg(8192)
    ->Unit(benchmark::kMicrosecond);

// Последовательный проход по живым строкам через selection vector маски (for_each)
BENCHMARK_DEFINE_F(StorageFixture, TableScanAliveColumnForEach)(benchmark::State& state) {
  const size_t count = static_cast<size_t>(state.range(0));
  auto table = MakePopulatedTable(count);
  for (size_t row = 0; row < table->alive_row_count(); row += 3) {
    table->erase_row(row);
  }
  int64_t checksum = 0;
  for (auto _ : state) {
    checksum = 0;
    table->at<int32_t>(0).for_each<int32_t>([&](int32_t value) { checksum += value; });
    benchmark::DoNotOptimize(checksum);
  }
  state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(table->alive_row_count()));
}
BENCHMARK_REGISTER_F(StorageFixture, TableScanAliveColumnForEach)
    ->Arg(1024)
    ->Arg(8192)
    ->Unit(benchmark::kMicrosecond);

// Случайный/логический доступ по номеру живой строки (поиск чанка на каждую строку)
BENCHMARK_DEFINE_F(StorageFixture, TableScanAliveColumnByLogicalGet)(benchmark::State& state) {
  const size_t count = static_cast<size_t>(state.range(0));
  auto table = MakePopulatedTable(count);
  for (size_t row = 0; row < table->alive_row_count(); row += 3) {
    table->erase_row(row);
  }
  int64_t checksum = 0;
  for (auto _ : state) {
    auto view = table->at<int32_t>(0);
    for (size_t logical_row = 0; logical_row < view.alive_rows(); ++logical_row) {
      checksum += view.get<int32_t>(logical_row);
    }
    benchmark::DoNotOptimize(checksum);
  }
  state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(table->alive_row_count()));
}
BENCHMARK_REGISTER_F(StorageFixture, TableScanAliveColumnByLogicalGet)
    ->Arg(1024)
    ->Arg(8192)
    ->Unit(benchmark::kMicrosecond);

// Predicate pushdown: zone map (min/max) отсекает чанки до сканирования строк
BENCHMARK_DEFINE_F(StorageFixture, TableFilterRangeWithZoneMaps)(benchmark::State& state) {
  const size_t count = static_cast<size_t>(state.range(0));
  auto table = MakePopulatedTable(count);
  const bool selective = state.range(1) != 0;
  const std::string low = selective ? "5" : "0";
  const std::string high = selective ? "7" : "63";
  for (auto _ : state) {
    const auto matched = table->filter_range(0, low, high);
    benchmark::DoNotOptimize(matched.size());
  }
  state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(count));
}
BENCHMARK_REGISTER_F(StorageFixture, TableFilterRangeWithZoneMaps)
    ->Args({4096, 1})
    ->Args({4096, 0})
    ->Args({16384, 1})
    ->Args({16384, 0})
    ->Unit(benchmark::kMicrosecond);

// Полное построение вторичного индекса по живым строкам (AliveMask -> MapColumnIndex)
BENCHMARK_DEFINE_F(StorageFixture, TableRebuildColumnIndex)(benchmark::State& state) {
  const size_t count = static_cast<size_t>(state.range(0));
  auto table = MakePopulatedTable(count);
  for (auto _ : state) {
    auto index = table->build_column_index<int32_t>(0);
    benchmark::DoNotOptimize(index.size());
  }
  state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(count));
}
BENCHMARK_REGISTER_F(StorageFixture, TableRebuildColumnIndex)
    ->Arg(1024)
    ->Arg(8192)
    ->Unit(benchmark::kMicrosecond);

// Инкрементальное обслуживание привязанного индекса на смешанной нагрузке
BENCHMARK_DEFINE_F(StorageFixture, TableIncrementalIndex)(benchmark::State& state) {
  const size_t count = static_cast<size_t>(state.range(0));
  const auto rows = MakeRows(count);
  for (auto _ : state) {
    state.PauseTiming();
    auto table = std::make_unique<Table>("indexed_bench");
    table->add_column("group", DataType::INT32);
    table->add_column("payload", DataType::INT64);
    table->add_column("label", DataType::FIXED_STRING64);
    const size_t index_slot = table->attach_column_index<int32_t>(0);
    state.ResumeTiming();
    for (size_t i = 0; i < count; ++i) {
      table->append_row(ToCells(rows[i]));
    }
    for (size_t row = 0; row < table->alive_row_count(); row += 4) {
      table->erase_row(row);
    }
    for (size_t row = 0; row < table->alive_row_count(); row += 8) {
      table->set_cell(row, 0, "42");
    }
    benchmark::DoNotOptimize(table->find_by_index(index_slot, "42").size());
  }
  state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(count));
}
BENCHMARK_REGISTER_F(StorageFixture, TableIncrementalIndex)
    ->Arg(1024)
    ->Arg(8192)
    ->Unit(benchmark::kMicrosecond);

// Физическое уплотнение колонок после удалений
BENCHMARK_DEFINE_F(StorageFixture, TableCompact)(benchmark::State& state) {
  const size_t count = static_cast<size_t>(state.range(0));
  for (auto _ : state) {
    state.PauseTiming();
    auto table = MakePopulatedTable(count);
    for (size_t row = 0; row < table->alive_row_count(); row += 3) {
      table->erase_row(row);
    }
    state.ResumeTiming();
    table->compact();
    benchmark::DoNotOptimize(table->total_rows());
  }
  state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(count));
}
BENCHMARK_REGISTER_F(StorageFixture, TableCompact)
    ->Arg(1024)
    ->Arg(8192)
    ->Unit(benchmark::kMicrosecond);

// Колоночная сериализация / десериализация (#InMemoryDB.Table v1)
BENCHMARK_DEFINE_F(StorageFixture, TableSaveAndLoadColumnar)(benchmark::State& state) {
  const size_t count = static_cast<size_t>(state.range(0));
  auto table = MakePopulatedTable(count);
  const std::string path = "bench_table_columnar.csv";
  for (auto _ : state) {
    table->save_to_file(path);
    Table loaded("loaded");
    loaded.load_from_file(path);
    benchmark::DoNotOptimize(loaded.alive_row_count());
  }
  std::remove(path.c_str());
  state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(count));
}
BENCHMARK_REGISTER_F(StorageFixture, TableSaveAndLoadColumnar)
    ->Arg(1024)
    ->Arg(8192)
    ->Unit(benchmark::kMicrosecond);

// Универсальный пул против ::operator new для мелких узлов/записей
struct BenchmarkNode {
  int64_t key;
  uint64_t value;
  void* next;
};

BENCHMARK_DEFINE_F(StorageFixture, PoolAllocatorVsOperatorNew)(benchmark::State& state) {
  constexpr size_t kNodeCount = 4096;
  const bool use_pool = state.range(0) != 0;
  for (auto _ : state) {
    std::vector<BenchmarkNode*> nodes;
    nodes.reserve(kNodeCount);
    if (use_pool) {
      PoolAllocator<BenchmarkNode, 64> pool;
      for (size_t i = 0; i < kNodeCount; ++i) nodes.push_back(pool.allocate());
      for (BenchmarkNode* node : nodes) pool.deallocate(node);
    } else {
      for (size_t i = 0; i < kNodeCount; ++i) {
        nodes.push_back(static_cast<BenchmarkNode*>(
            ::operator new(sizeof(BenchmarkNode), std::align_val_t{alignof(BenchmarkNode)})));
      }
      for (BenchmarkNode* node : nodes) {
        ::operator delete(node, std::align_val_t{alignof(BenchmarkNode)});
      }
    }
    benchmark::DoNotOptimize(nodes.data());
  }
  state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(kNodeCount));
}
BENCHMARK_REGISTER_F(StorageFixture, PoolAllocatorVsOperatorNew)
    ->Arg(0)
    ->Arg(1)
    ->Unit(benchmark::kMicrosecond);

// Изолированная стоимость виртуального вызова на границе «Table ↔ индекс».
// Обе ветки вызывают один и тот же метод find_rows с тем же парсингом ячейки;
// отличается только косвенная диспетчеризация через vtable (range(1) == 1).
BENCHMARK_DEFINE_F(StorageFixture, VirtualTableIndexBaseFind)(benchmark::State& state) {
  const size_t count = static_cast<size_t>(state.range(0));
  const bool via_base = state.range(1) != 0;
  auto holder = MakeVirtualIndex(count);
  TableIndexBase* base = holder.get();
  benchmark::DoNotOptimize(base);
  auto* concrete = static_cast<TypedColumnIndexAdapter<int32_t>*>(base);
  size_t i = 0;
  for (auto _ : state) {
    const std::string text = std::to_string(static_cast<int32_t>((i++ % (count / 64)) * 64));
    std::vector<size_t> rows = via_base ? base->find_rows(text) : concrete->find_rows(text);
    benchmark::DoNotOptimize(rows.size());
  }
  state.SetItemsProcessed(state.iterations());
}
BENCHMARK_REGISTER_F(StorageFixture, VirtualTableIndexBaseFind)
    ->Args({1024, 0})
    ->Args({1024, 1})
    ->Args({8192, 0})
    ->Args({8192, 1})
    ->Unit(benchmark::kNanosecond);

// То же для мутации индекса: on_row_updated через vtable против прямого вызова.
BENCHMARK_DEFINE_F(StorageFixture, VirtualTableIndexBaseUpdate)(benchmark::State& state) {
  const size_t count = static_cast<size_t>(state.range(0));
  const bool via_base = state.range(1) != 0;
  auto holder = MakeVirtualIndex(count);
  TableIndexBase* base = holder.get();
  benchmark::DoNotOptimize(base);
  auto* concrete = static_cast<TypedColumnIndexAdapter<int32_t>*>(base);
  size_t i = 0;
  for (auto _ : state) {
    const std::string text = std::to_string(static_cast<int32_t>(i++ % 97));
    if (via_base) {
      base->on_row_updated(0, text);
    } else {
      concrete->on_row_updated(0, text);
    }
  }
  state.SetItemsProcessed(state.iterations());
}
BENCHMARK_REGISTER_F(StorageFixture, VirtualTableIndexBaseUpdate)
    ->Args({1024, 0})
    ->Args({1024, 1})
    ->Args({8192, 0})
    ->Args({8192, 1})
    ->Unit(benchmark::kNanosecond);
