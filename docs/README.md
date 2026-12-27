# Документация InMemoryDB

Этот каталог содержит описание устройства, API, результатов бенчмарков и процесса
поддержания документации проекта. Документация рассчитана на разработчиков, которые
впервые открывают код: она объясняет **зачем** существуют классы, **как** они
взаимодействуют и **где** каждый компонент используется.

## Навигация

| Файл | Содержание |
| --- | --- |
| [code_architecture.md](code_architecture.md) | Архитектура реализованного кода: схема слоёв, владение памятью, формат файла, ключевые решения |
| [Architecture.md](Architecture.md) | Исходный проектный дизайн Storage Layer, индексов и SQL-операторов (сохранён без изменений) |
| `DS and algorithms.md` | Заметки по структурам данных и алгоритмам (не включено в Doxygen-справочник) |
| [tree_api.md](tree_api.md) | Полное описание всех методов `FastBPlusTree`, `InternalBPlusNode`, `LeafBPlusNode` и пула узлов |
| [storage_api.md](storage_api.md) | Полное описание классов и методов подсистемы хранения (traits, маска, колонка, чанк, индекс, таблица) |
| [benchmarks.md](benchmarks.md) | Объективные результаты Google Benchmark, сравнение с `std::map`, эффект последних правок |
| [testing_and_docs_process.md](testing_and_docs_process.md) | Инвентарь тестов и бенчмарков, пробелы в покрытии, как обычно документируют готовый код, инструменты |
| [Doxyfile](Doxyfile) | Конфигурация Doxygen для генерации HTML-справочника из комментариев в заголовках |

## Быстрый старт

```powershell
$env:PATH = "C:\Program Files\CMake\bin;C:\msys64\ucrt64\bin;C:\msys64\usr\bin;" + $env:PATH
cmake --preset msys2-gcc-release
cmake --build --preset msys2-gcc-release
ctest --preset msys2-gcc-release --output-on-failure
.\build-release\bin\bplus_benchmarks.exe
.\build-release\bin\table_benchmarks.exe
```

Генерация HTML-документации (Doxygen 1.18.0 установлен через MSYS2 UCRT64):

```powershell
cmake --build --preset msys2-gcc-release --target docs
# либо напрямую: C:\msys64\ucrt64\bin\doxygen.exe docs/Doxyfile  (из корня репозитория)
# результат: build-release/docs/html/index.html (245 страниц, 0 предупреждений)
```

## Главные идеи одной страницей

1. **B+ дерево** (`FastBPlusTree<Key>`) — индекс `Key -> uint64_t` с узлами фиксированной
   ёмкости `N = 16`, безветвящимся поиском внутри узла и пулом узлов. Подключено к
   `Table` через рабочие адаптеры `FastBPlusTreeIndexAdapter` / `FastBPlusTreeTextIndexAdapter`
   (`Table::attach_fast_bplustree_index`) за общим интерфейсом `TableIndexBase`.
2. **Колоночная таблица** (`Table`) — схема + набор `Chunk` по 64 физические строки.
   Внутри чанка каждая колонка хранит плотный массив значений одного C++-типа, а живость
   строк задаётся 8-байтовой `AliveMask` (логическое удаление без сдвига колонок).
3. **Одна точка диспетчеризации типов** (`visit_data_type` в `DataTypeTraits.h`) — таблица
   указателей на функции, индексируемая `DataType` (O(1), без `switch`, без виртуальных
   вызовов, без `std::variant`). Все остальные классы получают конкретный тип через шаблоны.
4. **Большой текст** (`DataType::TEXT`, `TextHeap.h`) — в колонке хранятся только 8-байтовые
   `TextRef` (сдвиг + длина), сами строки лежат в `TextHeap` внутри чанка; `compact()`
   вычищает мёртвые тексты и пересчитывает сдвиги.
5. **Универсальный пул** (`PoolAllocator` / `AlignedBlockPool`) — общий free-list аллокатор
   для узлов дерева и блоков колонок; `TypedColumnPools` порождает набор пулов автоматически
   из `SupportedValueTypes` без дублирования списка типов.
6. **Zone maps** (`ColumnZoneMap`) — min/max живых значений по каждой колонке чанка:
   дают `min`/`max` за O(1) и отсекают чанки до сканирования в `filter_range`.
7. **Универсальный интерфейс индексов** (`TableIndexBase`, `Table::attach_index`) — любая
   поисковая структура (B+ дерево, `std::map`, хэш-таблица, ART) привязывается к колонке
   и синхронизируется с `AliveMask` через `on_row_*`, храня плотные логические номера,
   которые не меняются при `compact()`.
