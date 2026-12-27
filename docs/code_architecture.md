# Архитектура InMemoryDB

## 1. Слои и зависимости

```mermaid
flowchart TD
  SQL["SQL / приложение (apps, sql-parser)"] --> Table
  Table["Table<br/>схема, чанки, пул, привязанные индексы"] --> Chunk
  Table --> TypedColumnPools
  Table --> TableIndexBase
  Chunk["Chunk<br/>до 64 физических строк"] --> Column
  Chunk --> AliveMask
  Chunk --> ColumnZoneMap
  Column["Column<br/>плотный массив одного типа"] --> TypedColumnPools
  TypedColumnPools["TypedColumnPools<br/>tuple из AlignedBlockPool"] --> PoolAllocator
  FastBPlusTree["FastBPlusTree&lt;Key&gt;<br/>Key -> uint64_t"] --> PoolAllocator
  TableIndexBase["TableIndexBase<br/>универсальный интерфейс индекса"] --> MapColumnIndex
  TableIndexBase --> FastBPlusTreeIndexAdapter
  FastBPlusTreeIndexAdapter["FastBPlusTreeIndexAdapter /<br/>FastBPlusTreeTextIndexAdapter"] --> FastBPlusTree
  MapColumnIndex["MapColumnIndex&lt;T&gt;<br/>+ TypedColumnIndexAdapter"] --> DataTypeTraits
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
| Маска живых строк | `itlab_db/Table/include/AliveMask.h` | 1 бит на строку на `std::byte[8]` | `Chunk`, `MapColumnIndex`, `LogicalColumnView`, `Table` |
| Колонка | `itlab_db/Table/include/Column.h` | типизированное хранилище до 64 значений | `Chunk`, standalone-тесты `ColumnTest` |
| Пул колонок | `itlab_db/Table/include/ColumnBlockPool.h` | `TypedColumnPools` (набор пулов по размеру значения) | `Table`, `Column::allocate_aligned` |
| Метаданные колонки | `ColumnZoneMap` в `Chunk.h` | min/max живых значений в чанке | `Chunk::min/max`, `Table::filter_range` |
| Чанк | `Chunk.h`, `Chunk.cpp` | горизонтальный срез до 64 строк, синхронизация колонок, CSV-доступ | `Table`, `LogicalColumnView`, тесты |
| Индекс (интерфейс + map) | `ColumnIndex.h` | `TableIndexBase`, `MapColumnIndex<T>`, `TypedColumnIndexAdapter<T>` | `Table::attach_index`, `attach_column_index`, `find_by_index`, `range_by_index` |
| Индекс на B+ дереве | `FastBPlusTreeIndexAdapter.h` | `FastBPlusTreeIndexAdapter<T>` и `FastBPlusTreeTextIndexAdapter` | `Table::attach_fast_bplustree_index`, `attach_index` |
| Представление колонки | `LogicalColumnView.h` | плотная нумерация по живым строкам поверх всех чанков | `Table::at<T>()`, аналитические проходы |
| Таблица | `Table.h`, `Table.cpp` | схема + чанки + пул + индексы + I/O | приложения, тесты, бенчмарки |
| B+ дерево | `FastBPlusTree.h`, `BPlusNodePoolAllocator.h` | упорядоченный индекс `Key -> uint64_t` | адаптеры индексов, тесты, бенчмарки |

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

- `DataType` (uint8_t): `UNKNOWN, INT32, INT64, FLOAT32, FIXED_STRING32/64/128, TEXT`.
- `DataTypeOf<T>` и `TypeAt<DataType>` / `ValueTypeAt<DataType>` — двустороннее
  compile-time отображение.
- `SupportedValueTypes` = `std::tuple<int32_t, int64_t, float, FixedString32, FixedString64,
  FixedString128, TextRef>`.
- `kDataTypeSizes`, `kDataTypeNames`, `parse_data_type`, `data_type_size`, `data_type_name`
  порождаются из значений `TypeAt`, без ручных таблиц соответствия.
- `visit_data_type(DataType, Visitor)` строит `static constexpr` массив указателей на
  функции по `SupportedValueTypes` (`make_visit_handlers`), индексирует его значением enum
  за **O(1)**. visitor получает `TypeTag<ValueType>` (или вызывается как
  `visitor.template operator()<ValueType>()`). Исключение `std::invalid_argument`
  для `UNKNOWN`/невалидного значения.
- `parse_cell<T>` / `format_cell<T>` — единый парсер/форматтер; numeric требует полного
  потребления токена, `FixedString` обрезает по `N - 1`; `parse_cell<std::string>` возвращает
  всю ячейку целиком (для строковых индексов по TEXT), а `parse_cell<TextRef>` /
  `format_cell<TextRef>` бросают `logic_error` — дескриптор имеет смысл только внутри чанка.

### Большой текст (`DataType::TEXT`)

TEXT не ломает колоночную модель: **в колонке лежат не символы, а 8-байтовые `TextRef`**
(`offset`, `length`), то есть обычный trivially copyable `ValueType` для `Column`,
`TypedColumnPools` и `visit_data_type`. Сам текст лежит в `TextHeap` — по одному на
TEXT-колонку внутри каждого `Chunk` (`std::vector<TextHeap> text_heaps_` параллелен
`columns`), а не в `Table`. Формат записи кучи: `[uint32_t длина][байты]`, поэтому
допустимы `;`, кавычки, `\n` и любые байты, включая `\0`; адресация выполняется сдвигом
`uint32_t`, а не сырым указателем, чтобы буфер мог расти без инвалидации `TextRef`.

- `append_row` / `set_cell`: текст кладётся в `TextHeap::put`, в колонку пишется `TextRef`;
  при перезаписи старый текст остаётся «мусором» до `compact()`.
- `get_cell_as_string` / `get_text_view`: читают текст по `TextRef` из кучи
  (`string_view` без копирования).
- zone map для TEXT **не строится** (`observe(TextRef)` — no-op, `min_as_string` /
  `max_as_string` → `nullopt`): `filter_range` сканирует живые строки и сравнивает
  `string_view` лексикографически; `may_contain` всегда `true`.
- `compact()` копирует в новую кучу только тексты живых строк (с дедупликацией по сдвигу;
  «пустой» `{0,0}` не копируется и остаётся корректным без записи), пересчитывает `offset`
  в `TextRef` и лишь затем уплотняет колонку.
- Канонический формат `#InMemoryDB.Table v1` сохраняет TEXT как CSV-ячейку в кавычках,
  поэтому переносы строк и `;` переживают save/load. Для индекса по TEXT используйте
  `attach_column_index<std::string>(col)`.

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
- при `set_cell_from_string` (флаг `rebuild_zone=true`) — пересчёт только затронутой
  колонки (`rebuild_zone_map`) после установки alive-бита, чтобы значение переиспользованного
  слота сразу попало в min/max;
- при `erase_row`, `compact`, `add_column` — `rebuild_zone_maps()`.

`Chunk::append_row` при переиспользовании «дыры» (слота удалённой строки) вызывает
`set_cell_from_string` с `rebuild_zone=true`, поэтому устаревшие границы zone map не
остаются после erase + повторной записи слота.

`Table::min<T>(col)` / `max<T>(col)` агрегируют границы чанков; `filter_range(col, lower, upper)`
сначала проверяет `zone.may_overlap(lower, upper)` и полностью пропускает чанки вне
диапазона, не сканируя их строки.

### Индексы

`TableIndexBase` (`ColumnIndex.h`) — **универсальный контракт любой поисковой структуры**
колонки: `find_rows`, `range_rows`, `on_row_inserted/erased/updated`, `column_index`,
`size`, `clear`. Все индексы хранят **плотные логические номера живых строк**, а не
физические слоты чанков, поэтому `compact()` не ломает ни один из них.

| Способ подключения | Реализация | Комментарий |
| --- | --- | --- |
| `Table::attach_index<IndexType>(col)` / `attach_index(col, index, factory)` | любая `TableIndexBase` | общий шов для map, B+ дерева, хэш-таблицы, ART |
| `Table::attach_fast_bplustree_index(col)` | `FastBPlusTreeIndexAdapter<T>` / `FastBPlusTreeTextIndexAdapter` | **рабочий индекс на `FastBPlusTree`**, не заглушка |
| `Table::attach_column_index<T>(col)` | `TypedColumnIndexAdapter<T>` над `MapColumnIndex<T>` | эталонная реализация на `std::map<T, vector<RowId>>` + `row_values_` |
| `Table::build_column_index<T>(col)` | автономный `MapColumnIndex<T>` | не привязан к таблице, для разовых построений |

Ключ B+ дерева — составной `(значение_колонки, логический_номер_строки)`, поэтому
`find_rows(v)` это `range_search[(v,0), (v,UINT64_MAX)]`, а `range_rows(a,b)` —
`range_search[(a,0), (b,UINT64_MAX)]` в порядке `(значение, строка)`. Для `DataType::TEXT`
(переменная длина, ключ обязан быть trivially copyable) используется 64-битный хэш FNV-1a
в ключе + сверка полного текста с `row_values_`: точечный поиск устойчив к коллизиям,
`range_rows` делает полный проход с сортировкой (дерево упорядочено по хэшу).
При вставке/удалении в середину адаптер сдвигает затронутые ключи дерева, так как
плотные логические номера последующих строк меняются.

Виртуальный вызов платится один раз на изменение/запрос строки, не на сравнение ключей.
Фабрика в `AttachedIndex` позволяет индексам пережить `load_from_file` (схема и данные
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
- `MapColumnIndex::shift_rows_from` и сдвиг ключей в `FastBPlusTreeIndexAdapter` при
  вставке/удалении в середине линейны по числу последующих строк (общее следствие плотной
  логической нумерации). `FastBPlusTree::erase` к тому же не ребалансирует узлы.
- `parse_data_type` и поиск чанка (`Table::locate_*`, `LogicalColumnView::locate`) —
  линейные по числу имён типов / числу чанков (не по числу строк).
- SQL NULL на уровне хранения пока не реализован; для него лучше добавить отдельный
  null-bitmap на колонку, а не `std::optional<T>` в каждой ячейке.
- `PoolAllocator` пока не подключён к `open_addr_hash_table.hpp`, хотя применим и там.
