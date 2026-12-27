# Тесты, бенчмарки и процесс документирования готового кода

## 1. Инвентарь тестов (`tests/`, авто-подхват через `file(GLOB ...)`)

Итого **88 тестов в 20 suite** внутри одного CTest-таргета `db_tests`, все проходят в `msys2-gcc-debug` и `msys2-gcc-release`
(`ctest --preset ... --output-on-failure`; `db_tests.exe --gtest_brief=1`).

| Файл | Suite / число тестов | Что проверяет |
| --- | --- | --- |
| `test_test.cpp` | `db_storage_test` (2) | базовый smoke-тест инфраструктуры |
| `test_alive_mask.cpp` | `AliveMaskTest` (6) | байтовое хранение, границы байтов, `set_range`, `find_first_*`, невыравненная ёмкость, `out_of_range` |
| `test_bplus_node_pool_allocator.cpp` | `BPlusNodePoolAllocatorTest` (5) | выравнивание, рост пулов, LIFO free list, `deallocate(nullptr)` |
| `test_fast_bplustree.cpp` | `FastBPlusTreeTest` (12) | пустое дерево, одиночная вставка, обновление ключа (в т.ч. в полном листе), расщепления листьев/внутренних узлов, прямой/обратный/случайный порядок, отрицательные ключи, сравнение со `std::map`, range search через листья, erase + повторная вставка, стресс-тест 20000 чередующихся вставок/удалений со сверкой после каждой операции |
| `test_column.cpp` | `ColumnTest` (12) | состояние по умолчанию, `allocate_aligned`, append/set для всех типов, переполнение, move-семантика, выравнивание, `FixedString` |
| `test_chunk.cpp` | `ChunkTest` (5) | пустой чанк, добавление колонок, `out_of_range`, `is_full`, move |
| `test_column_index.cpp` | `ColumnIndexTest` (3) | `insert/find/range`, `update/erase/clear`, упорядочивание `FixedString` |
| `test_table.cpp` | `TableTest` (6) | legacy `LoadFromFile`, проверка данных, несколько чанков, `get_column_index`, отсутствие файла, `parse_type` |
| `test_table_mask_and_io.cpp` | `ChunkAliveMaskTest`, `TableIndexTest`, `LogicalColumnViewTest`, `TableIOTest` (8) | логическое удаление + переиспользование слотов + compact, индекс по маске, `LogicalColumnView`, round-trip I/O с CSV-экранированием, compact→save→load, add/remove колонок, legacy-ошибки |
| `test_storage_improvements.cpp` | `DataTypeTraitsTest`, `PoolAllocatorTest`, `TablePoolTest`, `ChunkZoneMapTest`×2, `TableMinMaxAndFilterTest`, `AttachedIndexTest`×2, `CanonicalFormatTest` (13) | `DataTypeOf`/`TypeAt`/`visit_data_type`, universal pool, владение пулом при move, независимые min/max колонок одного типа, zone maps + `filter_range`, инкрементальные индексы vs полный rebuild, индексы после save/load, колоночный формат + пустые/`;`-ячейки |
| `test_hash_table.cpp` | `HashTableTest` (20) | `open_addr_hash_table.hpp`: insert/get/update/contains/remove/tombstones/rehash/probing |

## 2. Инвентарь бенчмарков (`benchmarks/`, включается `WITH_BENCHMARK=ON`)

| Файл | Что измеряет |
| --- | --- |
| `bplus_benchmarks.cpp` | `FastBPlusTree` vs `std::map`: random/sequential insert, search hit/miss, `range_search` (128 ключей) на 1024/8192/65536; `BPlusNodePoolAllocator` vs `new/delete` (горячий free list и пакетная аллокация) |
| `table_benchmarks.cpp` | `Table`: append, логическое удаление, `for_each` vs `get(logical_row)`, `filter_range` с zone maps (селективный/полный), rebuild индекса, инкрементальный индекс, compact, save/load колоночного формата; `PoolAllocator` vs `operator new`; изолированный виртуальный вызов `TableIndexBase` (`find_rows`, `on_row_updated` против прямого вызова) |

### Чего в тестах/бенчмарках пока нет (пробелы)

- Для `FastBPlusTree` нет отдельного теста `const`-перегрузки `search` (вызывается
  только неконстантная), нет проверки инвариантов заполнения узлов после серии удалений
  (сейчас `erase` не ребалансирует узлы; стресс-тест проверяет только соответствие
  `std::map` по search/range).
- Нет бенчмарка на очень длинный `range_search` (тысячи ключей), где разница с `std::map`
  должна быть заметнее, чем на 128 ключах.
- Нет теста на `load_from_file` с битым/неполным каноническим файлом (поведение
  «cleanup при исключении»), нет теста на `detach_column_index` и `rebuild_attached_indexes`.
- Нет интеграционного теста с `sql-parser` / `apps` на новой колоночной таблице.

## 3. Как обычно пишут документацию по уже готовому коду

Стандартная практика в C++-проектах (docs-as-code) не требует переписывать код:
1. **Инвентаризация**: собрать список публичных заголовков, классов, методов и связей
   (что ещё можно сделать скриптом/IDE).
2. **Комментарии в исходниках (Doxygen / XML-док-комментарии)**: `/** @brief ... @param ... @return ... */`
   рядом с объявлениями. Это «живой» источник: при изменении сигнатуры комментарий
   рядом трудно проигнорировать, а Doxygen строит HTML/PDF/Man напрямую из кода.
3. **Архитектурные страницы в Markdown** (`docs/*.md`): для вещей, которые не выражены
   в сигнатуре метода — владение памятью, потоки данных, формат файла, почему выбран
   один алгоритм, ограничения, компромиссы. Хранятся рядом с кодом в git, ревьюятся
   вместе с PR.
4. **Измеримые подтверждения**: бенчмарки с зафиксированной командой запуска,
   железом/компилятором и таблицей результатов.
5. **Интеграция в сборку**: `find_package(Doxygen)` + опциональная цель `docs`,
   чтобы документация не устаревала и собиралась одной командой; CI может публиковать
   HTML (GitHub Pages / artifact).
6. **Правило «документация = контракт»**: для каждого метода фиксируются предусловия,
   владение указателями, исключения, сложность и `const/noexcept`, а для классов —
   кто владеет ресурсом и где класс используется.

### Инструменты

| Инструмент | Статус в этой среде | Применение |
| --- | --- | --- |
| **Doxygen 1.18.0** (`mingw-w64-ucrt-x86_64-doxygen`, MSYS2 UCRT64) | **установлен и запущен** | сгенерировано 221 HTML-страница в `build-release/docs/html`, 0 предупреждений; главная страница — `docs/README.md`, справочник классов из `@brief` комментариев и `docs/*.md`; цель `docs` подключена опционально в `CMakeLists.txt` |
| **Google Benchmark** (`thirdparty/benchmark`) | установлен, включён в `msys2-gcc-release` | объективные замеры, JSON-вывод `--benchmark_format=json` для графиков/таблиц |
| **Google Test** (`thirdparty/googletest`) | установлен, `WITH_TESTS=ON` | `--gtest_list_tests` как автоматический инвентарь тестов |
| **Python + Markdown** | Python 3.14, `Markdown 3.11.4` | проверка/рендер Markdown, генерация индексов API при желании |

Установка и запуск:

```powershell
& "C:\msys64\usr\bin\pacman.exe" -S --noconfirm mingw-w64-ucrt-x86_64-doxygen
$env:PATH = "C:\Program Files\CMake\bin;C:\msys64\ucrt64\bin;C:\msys64\usr\bin;" + $env:PATH
cmake --preset msys2-gcc-release
cmake --build --preset msys2-gcc-release --target docs
# результат: build-release/docs/html/index.html (221 страница, 0 предупреждений)
```

## 4. Что сделано в этой итерации

- Дополнен каталог `docs/`: `README.md`, `code_architecture.md`, `tree_api.md`,
  `storage_api.md`, `benchmarks.md`, `testing_and_docs_process.md`, `Doxyfile`, `Doxyfile.in`.
  Существующие `Architecture.md` и `DS and algorithms.md` оставлены без изменений.
- В `CMakeLists.txt` добавлена **опциональная** цель `docs` (через `find_package(Doxygen QUIET)`):
  она не влияет на обычную сборку и тесты, но позволяет сгенерировать HTML, когда
  Doxygen доступен.
- В заголовки дерева и ключевые заголовки хранения добавлены Doxygen-комментарии
  (`@brief`, `@param`, `@return`) для публичных классов/методов, чтобы сгенерированный
  справочник совпадал с Markdown-описанием.
- Добавлены бенчмарки `std::map` на вставку и range, изолированный бенчмарк виртуального вызова `TableIndexBase`, стресс-тест `FastBPlusTree` на чередование вставок/удалений.
- Установлен Doxygen 1.18.0, сгенерирован и проверен HTML-справочник (0 предупреждений).
- Зафиксированы актуальные результаты бенчмарков и сравнение «до/после» правок.

