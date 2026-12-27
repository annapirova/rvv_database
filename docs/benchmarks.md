# Бенчмарки и объективные числа

Все числа ниже получены на **Release** (`-O3 -DNDEBUG`, `msys2-gcc-release`,
GCC 16.2.0 MSYS2 UCRT64, C++17), Windows, CPU 16 × 2995 MHz
(L1 Data 48 KiB, L1 Inst 32 KiB, L2 1280 KiB, L3 24576 KiB),
Google Benchmark, `--benchmark_min_time=0.02s --benchmark_repetitions=1`.
Приводится **Wall Time** (`Time`), как наиболее стабильная метрика в этой среде.
Воспроизведение:

```powershell
$env:PATH = "C:\Program Files\CMake\bin;C:\msys64\ucrt64\bin;C:\msys64\usr\bin;" + $env:PATH
cmake --preset msys2-gcc-release
cmake --build --preset msys2-gcc-release
.\build-release\bin\bplus_benchmarks.exe --benchmark_min_time=0.02s --benchmark_repetitions=1
.\build-release\bin\table_benchmarks.exe --benchmark_min_time=0.02s --benchmark_repetitions=1
```

---

## 1. `FastBPlusTree` против `std::map` (`bplus_benchmarks.cpp`)

Ключи `int64_t`, значение `uint64_t`, данные подготовлены в `SetUp` (время подготовки
**не** входит в замер), `DoNotOptimize` запрещает выбросить вызов.

### Точечный поиск (hit / miss)

| Бенчмарк | N = 1024 | N = 8192 | N = 65536 |
| --- | ---: | ---: | ---: |
| `FastBPlusTree::search` (hit) | **10.7 ns** | **29.9 ns** | **48.1 ns** |
| `std::map::find` (hit, baseline) | 24.1 ns | 59.8 ns | 108 ns |
| Ускорение hit | **2.25×** | **2.00×** | **2.25×** |
| `FastBPlusTree::search` (miss) | 9.80 ns | 11.3 ns | 15.6 ns |

Почему быстрее: узлы фиксированной ёмкости `N = 16` хранят ключи непрерывно
(массив `Key[16]` вместо отдельных аллокаций RB-дерева) и блоки памяти берутся из пула;
поиск внутри узла без ветвлений (`CMOV`), меньше промахов кэша и нет `new/delete` на каждый узел.

### Вставка N ключей с нуля

| Порядок | N | `FastBPlusTree` | `std::map` | Ускорение |
| --- | ---: | ---: | ---: | ---: |
| Случайный | 1024 | **17.2 us** | 73.8 us | **4.29×** |
| Случайный | 8192 | **395 us** | 1040 us | **2.63×** |
| Случайный | 65536 | **4590 us** | 12887 us | **2.81×** |
| Возрастающий | 1024 | **14.9 us** | 55.2 us | **3.71×** |
| Возрастающий | 8192 | **307 us** | 505 us | **1.64×** |
| Возрастающий | 65536 | **3400 us** | 5039 us | **1.48×** |

Прирост на вставке объясняется пулом узлов (нет `new/delete` на каждый узел) и
большей ёмкостью узла: расщепления требуются реже, чем перебалансировки RB-дерева.

### Range search: 128 последовательных ключей `[100, 227]`

| N | `FastBPlusTree::range_search` | `std::map` (`lower_bound` + обход) |
| ---: | ---: | ---: |
| 1024 | **0.294 us** | 0.300 us |
| 8192 | **0.299 us** | 0.336 us |
| 65536 | **0.314 us** | 0.423 us |

Честный вывод: на коротком ranged-проходе (128 ключей) `std::map` почти не уступает —
итератор RB-дерева дешёвый. `FastBPlusTree` выигрывает ~1.35× только на большом N
за счёт более локального обхода листьев; заметное преимущество будет на длинных
диапазонах (тысячи ключей), где сказывается linked list листьев и отсутствие прыжков по указателям.

### Пул узлов против `new/delete`

| Бенчмарк | Время | Ускорение |
| --- | ---: | ---: |
| `BM_Allocator_AllocateDeallocate` (горячий free list, `BenchNode` 48 B) | **0.363 ns** | — |
| `BM_NewDelete_AllocateDeallocate` | 25.3 ns | **~70×** |
| `BM_Allocator_BatchAllocFree/16` | 0.060 us | — |
| `BM_Allocator_BatchAllocFree/256` | 1.55 us | — |
| `BM_Allocator_BatchAllocFree/4096` | 20.7 us | — |
| `PoolAllocatorVsOperatorNew/0` (4096 узлов по 24 B, `table_benchmarks`) | 132 us | baseline |
| `PoolAllocatorVsOperatorNew/1` (тот же объём через пул) | **11.0 us** | **~12×** |

---

## 2. Подсистема хранения (`table_benchmarks.cpp`)

| Бенчмарк | Параметры | Wall Time |
| --- | --- | ---: |
| `TableAppend` | 1024 строки × 3 колонки | 538 us |
| `TableAppend` | 8192 строки × 3 колонки | 14671 us |
| `TableLogicalErase` | 1024 / 8192 (удаление каждой 2-й строки) | 409 us / 11076 us |
| `TableScanAliveColumnForEach` | 1024 / 8192 (selection vector маски) | **1.22 us / 9.66 us** |
| `TableScanAliveColumnByLogicalGet` | 1024 / 8192 (поиск чанка на каждую строку) | 418 us / 23948 us |
| `TableFilterRangeWithZoneMaps` | 4096, селективный / полный диапазон | **2.31 us** / 11.3 us |
| `TableFilterRangeWithZoneMaps` | 16384, селективный / полный диапазон | **6.16 us** / 16.0 us |
| `TableRebuildColumnIndex` | 1024 / 8192 | 13.1 us / 108 us |
| `TableIncrementalIndex` | 1024 / 8192 (insert + erase + update) | 1142 us / 36209 us |
| `TableCompact` | 1024 / 8192 | 17.9 us / 163 us |
| `TableSaveAndLoadColumnar` | 1024 / 8192 (_save + load_) | 1751 us / 13090 us |

Ключевые выводы:
- `for_each` быстрее `get(logical_row)` в **~343 раза** на 1024 и **~2479 раз** на 8192:
  один проход по маскам и непрерывный доступ к массиву колонки вместо поиска чанка
  на каждую строку. Для аналитических сканов всегда использовать `for_each`.
- Селективный `filter_range` с zone maps быстрее полного сканирования в **4.9×**
  (4096 строк) и **2.6×** (16384 строки) на кластеризованных данных
  (`group = i / 64`, диапазон `[5, 7]`): отсекаются целые чанки.
- Полное построение индекса на 1024 строки — 13.1 us; инкрементальное обслуживание
  смешанной нагрузки на те же 1024 строки — 1142 us (вставляется/удаляется/обновляется
  каждая строка с пересчётом маски и индекса).

### Изолированная стоимость виртуального вызова `TableIndexBase`

Обе ветки вызывают **один и тот же** метод (`find_rows` / `on_row_updated`) с одинаковым
парсингом ячейки; различается только диспетчеризация: `range(1) = 0` — прямой вызов на
конкретном `TypedColumnIndexAdapter<int32_t>`, `range(1) = 1` — вызов через `TableIndexBase*`
(фабрика `BENCH_NOINLINE` не даёт компилятору девиртуализировать вызов).

| Бенчмарк | 1024, прямой | 1024, vtable | 8192, прямой | 8192, vtable |
| --- | ---: | ---: | ---: | ---: |
| `VirtualTableIndexBaseFind` | 109 ns | 107 ns | 108 ns | 114 ns |
| `VirtualTableIndexBaseUpdate` | 204 ns | 213 ns | 265 ns | 261 ns |

Вывод: накладные расходы виртуального вызова (~1–9 ns) теряются на фоне
`parse_cell` + `std::map` (~100–260 ns). Решение оставить полиморфизм только на границе
«таблица ↔ индекс» подтверждено замером.

---

## 3. Ограничения интерпретации

- Google Benchmark на Windows измеряет `Time` (wall) с квантованием таймера; для
  точных выводов на наносекундных операциях запускайте
  `--benchmark_repetitions=5 --benchmark_report_aggregates_only`.
- Замеры `TableFilterRangeWithZoneMaps` используют кластеризованные значения; на
  случайно распределённых данных zone map каждого чанка покрывает почти весь
  диапазон и выигрыш от predicate pushdown будет меньше.
- `std::map` — эталон «просто и надёжно», а не лучший возможный конкурент:
  для читаемых сценариев с параллельным поиском и sorted vector / hash table
  сравнение было бы другим. `FastBPlusTree` выигрывает именно при упорядоченном
  доступе и range-запросах.
