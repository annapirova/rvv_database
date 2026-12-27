# Архитектура InMemoryDB

## 1. Слои и зависимости

```mermaid
flowchart TD
  SQL["SQL / приложение (apps, sql-parser)"] --> Table
  Table["Table<br/>схема, чанки, пул, привязанные индексы"] --> Chunk
  Table --> TypedColumnPools
  Table --> ColumnIndex
  Chunk["Chunk<br/>до 64 физических строк"] --> Column
  Chunk --> AliveMask
  Chunk --> ColumnZoneMap
  Column["Column<br/>плотный массив одного типа"] --> TypedColumnPools
  TypedColumnPools["TypedColumnPools<br/>tuple из AlignedBlockPool"] --> PoolAllocator
  FastBPlusTree["FastBPlusTree&lt;Key&gt;<br/>Key -> uint64_t"] --> PoolAllocator
  ColumnIndex["ColumnIndex&lt;T&gt; / TypedColumnIndexAdapter"] --> DataTypeTraits
  Chunk --> DataTypeTraits
  Table --> DataTypeTraits
```

Зависимости направлены сверху вниз: низкие слои (`DataTypeTraits`, `PoolAllocator`,
`AliveMask`, `FixedString`) не знают о `Table` и не содержат парсинга CSV. Высокие слои
(`Chunk`, `Table`) выполняют runtime-диспетчеризацию по `DataType` ровно один раз на
операцию.

| Слой | Файлы | Назначение | Где используется |
| --- | --- | --- | --- |
| Примитивы типов | `itlab_db/Table/include/DataTypeTraits.h`, `FixedString.h` | `DataType`, `TypeAt`, `DataTypeOf`, `visit_data_type`, `parse_cell`, `format_cell` | везде, где нужно связать runtime-тип с C++-типом |
| Аллокация | `itlab_db/include/PoolAllocator.h` | `PoolAllocator<T>`, `AlignedBlockPool<Bytes>`, LIFO free list | узлы B+ дерева, блоки колонок, бенчмарки |
| Маска живых строк | `itlab_db/Table/include/AliveMask.h` | 1 бит на строку на `std::byte[8]` | `Chunk`, `ColumnIndex`, `LogicalColumnView`, `Table` |
| Колонка | `itlab_db/Table/include/Column.h` | типизированное хранилище до 64 значений | `Chunk`, standalone-тесты `ColumnTest` |
| Пул колонок | `itlab_db/Table/include/ColumnBlockPool.h` | `TypedColumnPools` (набор пулов по размеру значения) | `Table`, `Column::allocate_aligned` |
| Метаданные колонки | `ColumnZoneMap` в `Chunk.h` | min/max живых значений в чанке | `Chunk::min/max`, `Table::filter_range` |
| Чанк | `Chunk.h`, `Chunk.cpp` | горизонтальный срез до 64 строк, синхронизация колонок, CSV-доступ | `Table`, `LogicalColumnView`, тесты |
| Индекс | `ColumnIndex.h` | `ColumnIndex<T>`, `TableIndexBase`, `TypedColumnIndexAdapter<T>` | `Table::build_column_index`, `attach_column_index`, B+ дерево как база |
| Представление колонки | `LogicalColumnView.h` | плотная нумерация по живым строкам поверх всех чанков | `Table::at<T>()`, аналитические проходы |
| Таблица | `Table.h`, `Table.cpp` | схема + чанки + пул + индексы + I/O | приложения, тесты, бенчмарки |
| B+ дерево | `FastBPlusTree.h`, `BPlusNodePoolAllocator.h` | упорядоченный индекс `Key -> uint64_t` | тесты, бенчмарки, основа для вторичных индексов |

## 2. Дерево (`FastBPlusTree<Key>`)

- **Ёмкость узла** `N = 16` (`static constexpr uint64_t N` в `FastBPlusTree.h`).
  Внутренний узел: `uint16_t num_keys`, `Key keys[16]`, `void* children[17]`.
  Лист: `uint16_t num_keys`, `Key keys[16]`, `uint64_t values[16]`,
  `LeafBPlusNode* prev/next` (двойная связь листьев для range-запросов).
- **Поиск внутри узла без ветвлений**: `find_child_index` считает число
  `keys[i] <= target` (upper bound для выбора ребёнка), `find_index` считает число
  `keys[i] < target` (lower bound в листе). Компилятор превращает это в `CMOV`/`SETcc`
  вместо предсказываемых ветвлений.
- **Спуск**: `find_leaf` проходит `height` уровней; при `height = 0` корень — лист.
  При `N = 16` высота 16 покрывает ~16^16 элементов, поэтому стек пути в `insert`
  фиксирован `InternalBPlusNode<Key>* path[16]` на стеке потока (без heap).
- **Вставка**: спуск с запоминанием родителей → быстрый путь `LeafBPlusNode::insert`
  (вставка или обновление существующего ключа) → при переполнении `split_leaf`
  (пополам, поднимается `right_leaf->keys[0]`) → подъём по `path`, при переполнении
  родителя `split_internal` (средний ключ уходит наверх) → при расщеплении корня
  создаётся новый корень, `height++`.
- **Удаление**: `erase` находит лист и вызывает `LeafBPlusNode::erase` (сдвиг
  `memmove`). Ребалансировка/слияние узлов **не реализованы** — это осознанное ограничение,
  задокументированное в [tree_api.md](tree_api.md) и в разделе «Что осталось».
- **Память**: каждый узел allocates через типизированный пул
  `BPlusNodePoolAllocator<NodeType>` (alias на `PoolAllocator<NodeType, 16, alignof(NodeType)>`),
  placement new + явный деструктор. Нет `new/delete` на каждом узле.

## 3. Подсистема хранения (`Table`)

### Физическая и логическая нумерация

- `Chunk` содержит ровно `get_rows_count()` физических слотов в каждой колонке
  (все колонки синхронны). `MAX_ROWS = kColumnCapacity = 64`, выравнивание блока
  `kColumnAlignment = 64` байт (линия кэша / SIMD).
- `AliveMask<64>` хранится как `std::array<std::byte, 8>`: 1 бит = 1 физическая строка.
  Удалённая строка не сдвигает массивы колонок — сбрасывается только бит.
- **Логический номер строки** = порядковый номер установленного бита в конкатенации
  масок чанков. Поэтому `locate_logical_row` / `logical_to_physical` идут по маске,
  а не по физическому индексу. `append_row` ищет первый свободный слот
  (`find_first_unset`) и переиспользует «дыру»; `compact()` физически уплотняет
  колонки (`compact_keep`), сохраняя **плотную логическую нумерацию** — привязанные
  индексы остаются валидными.
- `LogicalColumnView` даёт доступ «как к одной колонке» по логическим номерам;
  `for_each<ValueType>` обходит живые строки через selection vector маски без
  повторного поиска `(chunk_id, physical_row)` на каждую строку.

### Диспетчеризация типов без `switch` и `variant`

`DataTypeTraits.h` — единственный реестр типов:

- `DataType` (uint8_t): `UNKNOWN, INT32, INT64, FLOAT32, FIXED_STRING32/64/128`.
- `DataTypeOf<T>` и `TypeAt<DataType>` / `ValueTypeAt<DataType>` — двустороннее
  compile-time отображение.
- `SupportedValueTypes` = `std::tuple<int32_t, int64_t, float, FixedString32, FixedString64, FixedString128>`.
- `kDataTypeSizes`, `kDataTypeNames`, `parse_data_type`, `data_type_size`, `data_type_name`
  порождаются из значений `TypeAt`, без ручных таблиц соответствия.
- `visit_data_type(DataType, Visitor)` строит `static constexpr` массив указателей на
  функции по `SupportedValueTypes` (`make_visit_handlers`), индексирует его значением enum
  за **O(1)**. visitor получает `TypeTag<ValueType>` (или вызывается как
  `visitor.template operator()<ValueType>()`). Исключение `std::invalid_argument`
  для `UNKNOWN`/невалидного значения.
- `parse_cell<T>` / `format_cell<T>` — единый парсер/форматтер; numeric требует полного
  потребления токена, `FixedString` обрезает по `N - 1`.

### Аллокация блоков колонок

`TypedColumnPools` хранит `std::tuple<AlignedBlockPool<sizeof(V) * 64, 16, 64>...>`,
порождённый из `SupportedValueTypes` через `PoolsTuple`. Абстрактного базового класса
и виртуальной таблицы нет: `Column` и `Chunk` принимают `TypedColumnPools*` напрямую.
`nullptr` означает fallback на `::operator new[]` с выравниванием (для standalone-тестов).
`Table` владеет пулом через `std::unique_ptr<TypedColumnPools>`, объявленный **до**
`chunks_`, чтобы при разрушении таблицы чанки возвращали блоки в ещё живой пул.
Перемещение `Table` переносит `unique_ptr`, поэтому адрес пула не меняется, а
невладеющие указатели в `Column` остаются валидными.

### Zone maps и predicate pushdown

`ColumnZoneMap` (в `Chunk.h`) хранит `min`/`max` живых значений одной колонки чанка
в `std::array<std::byte, 128>` (без heap). Обновление:
- при добавлении новой строки — инкрементально `observe(value)`;
- при `set_cell_from_string` — пересчёт только затронутой колонки (`rebuild_zone_map`);
- при `erase_row`, `compact`, `add_column` — `rebuild_zone_maps()`.

`Table::min<T>(col)` / `max<T>(col)` агрегируют границы чанков; `filter_range(col, lower, upper)`
сначала проверяет `zone.may_overlap(lower, upper)` и полностью пропускает чанки вне
диапазона, не сканируя их строки.

### Индексы

- Автономный индекс: `Table::build_column_index<T>(col)` возвращает `ColumnIndex<T>` —
  `std::map<T, std::vector<RowId>>` плюс `row_values_` для плотных логических номеров.
- Привязанный индекс: `Table::attach_column_index<T>(col)` регистрирует
  `TypedColumnIndexAdapter<T>` за `TableIndexBase`; операции `append_row`, `erase_row`,
  `set_cell`, `remove_column`, `load_from_file` обновляют индекс инкрементально.
  Виртуальный вызов платится один раз на изменение/запрос строки, не на сравнение ключей.
- Фабрика в `AttachedIndex` позволяет индексам пережить `load_from_file` (схема и данные
  перезагружаются, привязки восстанавливаются и перестраиваются).

### Канонический колоночный формат файла

```
#InMemoryDB.Table v1
<table_name>
<column_count>
<col0;col1;...>          # CSV-экранирование
<INT32;FIXED_STRING32;...>
<alive_row_count>
<значения колонки 0: v0;v1;...>   # перевод строки каждые 64 значения
<значения колонки 1: ...>
...
```

Данные пишутся **по колонкам**, без построчной транспозиции: это соответствует
колоночной организации памяти, не требует собирать строку из разных колонок и даёт
последовательный доступ внутри каждой колонки при записи/чтении. Выгружаются только
живые строки; пустая ячейка кодируется как `""`, `;`/кавычки экранируются по CSV.
`load_from_file` принимает и legacy-заголовок (`num_columns`, имена, типы, num_rows,
далее значения по колонкам). Загрузка сохраняет привязанные индексы.

## 4. Известные ограничения и точки роста

- `FastBPlusTree::erase` не выполняет слияние/перебалансировку узлов; при массовом
  удалении дерево может разреживаться.
- `ColumnIndex::shift_rows_from` при вставке/удалении в середине сдвигает плотные
  логические row-id линейно по всем записям индекса.
- `parse_data_type` и поиск чанка (`Table::locate_*`, `LogicalColumnView::locate`) —
  линейные по числу имён типов / числу чанков (не по числу строк).
- SQL NULL на уровне хранения пока не реализован; для него лучше добавить отдельный
  null-bitmap на колонку, а не `std::optional<T>` в каждой ячейке.
- `PoolAllocator` пока не подключён к `open_addr_hash_table.hpp`, хотя применим и там.
