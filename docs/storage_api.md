# Справочник API: подсистема хранения

Исходники: `itlab_db/Table/include/*.h`, `itlab_db/Table/src/*.cpp`,
`itlab_db/include/PoolAllocator.h`. Взаимосвязи см. в [code_architecture.md](code_architecture.md),
API дерева и пулов — в [tree_api.md](tree_api.md).

---

## 1. `DataTypeTraits.h` — реестр типов и диспетчеризация

| Сущность | Назначение |
| --- | --- |
| `enum class DataType : uint8_t` | `UNKNOWN, INT32, INT64, FLOAT32, FIXED_STRING32, FIXED_STRING64, FIXED_STRING128, TEXT` |
| `DataTypeOf<T>::value` | compile-time `T -> DataType` (7 специализаций, включая `TextRef -> TEXT`) |
| `TypeAt<DataType>::type`, `ValueTypeAt<DataType>` | compile-time `DataType -> T` (обратное отображение; для `UNKNOWN` специализации нет) |
| `SupportedValueTypes` | `std::tuple` всех поддерживаемых типов — единственный источник истины |
| `kColumnCapacity = 64`, `kColumnAlignment = 64` | число физических строк в блоке колонки и выравнивание блока |
| `kValueSize<DataType>`, `kDataTypeSizes`, `kDataTypeNames` | таблицы размеров/имён, порождённые из `TypeAt` |
| `TypeTag<ValueType>` | тег compile-time типа для visitor |
| `is_fixed_string_v<T>` | признак `FixedString<N>` |

| Функция | Назначение, параметры, возврат, сложность |
| --- | --- |
| `data_type_size(DataType) noexcept` | Размер значения в байтах по таблице `kDataTypeSizes`; `0` для `UNKNOWN`. O(1). Используется `Column::element_size`, `ColumnZoneMap::reset`. |
| `data_type_name(DataType) noexcept` | Имя типа (`"INT32"`, …) или `"UNKNOWN"`. O(1). `Table::type_to_string`, сообщения об ошибках. |
| `parse_data_type(const std::string&)` | Имя типа → `DataType`; обрезает пробелы; при неизвестном имени бросает `runtime_error`. O(число типов = 7), только при чтении заголовка файла. |
| `make_type_size_table(std::integral_constant<DataType, ColumnTypes>...)` | `constexpr` построение `kDataTypeSizes` без дублирования размеров. Compile-time. |
| `make_visit_handlers<Visitor>(std::index_sequence<...>)` | `constexpr` построение `std::array` указателей на `invoke_typed_visitor<V, Visitor>` по `SupportedValueTypes`, с `nullptr` для `UNKNOWN`. Compile-time. |
| `invoke_typed_visitor<ValueType>(Visitor&)` | Вызывает `visitor.template operator()<ValueType>()` или `visitor(TypeTag<ValueType>{})` в зависимости от того, что поддерживает visitor. Compile-time `if constexpr`. |
| `visit_data_type(DataType, Visitor&&)` | **Единственная точка runtime-диспетчеризации**: `kHandlers[static_cast<size_t>(column_type)](visitor)` — O(1). При `UNKNOWN`/невалидном значении бросает `std::invalid_argument`. Используется в `Chunk.cpp`, `Table.cpp`, `TypedColumnPools`. |
| `parse_cell<T>(const std::string&)` | `T` из текстовой ячейки: `FixedString` — `c_str()` с обрезкой; числа — `istringstream` с проверкой полного потребления токена. Специализация `parse_cell<std::string>` возвращает ячейку целиком (индексы по TEXT). `parse_cell<TextRef>` бросает `logic_error`: дескриптор создаётся только `TextHeap::put`. `Chunk::set_cell_from_string`, `TypedColumnIndexAdapter`, `Table::filter_range`. |
| `format_cell<T>(const T&)` | Текстовое представление через `ostringstream`; `format_cell<TextRef>` бросает `logic_error` (используйте `TextHeap::get`). `Chunk::get_cell_as_string`, `Table::min_as_string/max_as_string`. |

---

## 2. `FixedString<N>` (`FixedString.h`)

Плотная нуль-терминированная строка `char data[N]` (`FixedString32/64/128`), trivially copyable,
без heap. `assign` обрезает по `N - 1` и заполняет хвост нулями.

## 2a. `TextRef` и `TextHeap<N>` (`TextHeap.h`) — колонка `DataType::TEXT`

| Сущность | Назначение |
| --- | --- |
| `struct TextRef` | 8 байт: `uint32_t offset` (сдвиг в `TextHeap` до 4-байтного префикса длины) + `uint32_t length`; trivially copyable, хранится в `Column` как обычное значение `DataType::TEXT`. `operator<` сравнивает дескрипторы (нужно только для компиляции шаблонов). |
| `TextHeap::put(std::string_view)` | Добавляет `[uint32_t длина][байты]` в конец кучи и возвращает `TextRef`. Допускаются любые байты, включая `\0`, `;`, `\n`. Лимит — 4 GiB на чанк. |
| `TextHeap::get(const TextRef&) const` | Возвращает `std::string_view` без копирования; проверяет границы и совпадение длины. `{0, 0}` — универсальный «пустой/по умолчанию» дескриптор: всегда возвращает пустой view, независимо от содержимого кучи. |
| `TextHeap::compact(alive_refs) const` | Строит план уплотнения: копирует только живые тексты (дедупликация по сдвигу). Живые `{0, 0}` пропускаются как пустой default — в `offset_map` не попадают. Возвращает `{bytes, offset_map}` — новый буфер и пары `старый сдвиг → новый сдвиг`, отсортированные по старому сдвигу. |
| `TextHeap::assign_bytes(std::string)` | Заменяет содержимое кучи результатом `compact()`. |

Владение: `TextHeap` живёт в `Chunk` (`std::vector<TextHeap> text_heaps_` параллелен
`columns`), **не** в `Table`. В `Column` лежат только `TextRef`, поэтому `Column`,
`TypedColumnPools` и `visit_data_type` не требуют изменений. `Chunk` при `compact()`
пересчитывает `offset` в живых `TextRef` по `offset_map` (binary search) до
`Column::compact_keep`; при `set_cell` старый текст остаётся в куче до `compact()`.
Zone map для TEXT не ведётся (`min_as_string`/`max_as_string` → `nullopt`), `filter_range`
сравнивает тексты через `Chunk::get_text_view` лексикографически. Для индекса по TEXT
используйте `Table::attach_column_index<std::string>(column_index)`.

| Метод | Назначение |
| --- | --- |
| `FixedString()`, `FixedString(const char*)`, `FixedString(const std::string&)` | Пустая строка / копирование C-строки или `std::string` с обрезкой. |
| `operator=(const char*)`, `operator=(const std::string&)` | Присваивание через `assign`. |
| `operator char*()`, `operator const char*() const`, `c_str() const noexcept` | Доступ к буферу (в т.ч. для форматирования). |
| `size() const noexcept`, `length() const noexcept`, `empty() const noexcept`, `static capacity() noexcept` | Длина до первого `'\0'`, признак пустоты, ёмкость. |
| `operator==`, `operator!=`, `operator<` | `memcmp` по всем `N` байтам; `operator<` нужен для упорядочивания ключей в `std::map<T, ...>` индекса. |
| `friend operator>>(std::istringstream&, FixedString&)` | Чтение строки до `';'` (legacy-совместимость). |
| `friend operator<<(std::ostream&, const FixedString&)` | Вывод `data`. |

---

## 3. `AliveMask<Capacity>` (`AliveMask.h`)

Маска живых строк на `std::array<std::byte, (Capacity + 7) / 8>`: 1 бит на строку,
8 строк на байт. Для `Capacity = 64` — ровно 8 байт. Используется в `Chunk`,
`LogicalColumnView`, `Table` и тестах `AliveMaskTest`, `ChunkAliveMaskTest`.

| Метод | Назначение, сложность |
| --- | --- |
| `constexpr AliveMask() noexcept` | Все биты сброшены. O(1). |
| `static byte_index(row)`, `static bit_mask(row)` | Вычисление байта и бита для строки. O(1). |
| `set(row)`, `clear(row)`, `test(row) const` | Установка/сброс/проверка бита; `check_index` бросает `out_of_range`. O(1). |
| `exchange(row, bool alive)` | Устанавливает/сбрасывает бит, возвращает предыдущее состояние. O(1). `Chunk::erase_row`, `set_alive`. |
| `clear_all() noexcept` | Обнуление всех байт. O(8). |
| `set_range(count)` | Помечает живыми первые `count` строк: заполняет полные байты `0xFF` + хвост. O(8). Используется `Chunk::compact`. |
| `count() const noexcept` | Число установленных битов (popcount по байтам). O(8). |
| `none()`, `any()`, `all()` | Проверки пустоты/полноты. O(8). |
| `find_first_set(from = 0)`, `find_first_unset(from = 0)` | Первый установленный/сброшенный бит >= `from` через `ctz`; `std::optional<size_t>`. O(8). `Chunk::append_row`, `has_free_slot`. |
| `set_positions() const` | Вектор индексов установленных битов в возрастающем порядке (selection vector); обход по байтам через `ctz`, пустые байты пропускаются. O(8 + K). `Chunk::alive_positions`, `logical_to_physical`, `rebuild_zone_map`. |
| `bytes()`, `data()`, `byte_count()` | Доступ кraw-байтам для диагностики/тестов. |

---

## 4. `Column` (`Column.h`)

Типизированное хранилище **одной** колонки на `MAX_ROWS = 64` значений. Не знает о CSV,
схемах и живых строках; не содержит `switch`. Память: выровненный блок из
`TypedColumnPools*` (если передан) либо `::operator new[]` с `align_val_t(64)`.
`data_type_` задаёт тип; `row_count_` — число записанных физических слотов.

| Метод | Назначение |
| --- | --- |
| `explicit Column(DataType)` | Создаёт колонку без выделения памяти. |
| `Column(DataType, std::initializer_list<ValueType>)` | Выделяет память и добавляет значения (проверка `size <= MAX_ROWS`). Тесты `ColumnTest`. |
| `Column(Column&&) noexcept`, `operator=(Column&&) noexcept`, `~Column()` | Перемещение через `swap`; разрушение возвращает блок в пул/free-память. |
| `allocate_aligned<ValueType>(TypedColumnPools* = nullptr)` | Проверяет `DataTypeOf<ValueType>`, выделяет блок (`acquire` или `::operator new[]`), `memset(0)`, `row_count_ = 0`. Вызывается `Chunk::allocate_column/allocate_all_columns`. |
| `free_aligned() noexcept` | Возвращает блок (`release` или `::operator delete[]`), сбрасывает указатели; схема сохраняется. |
| `getDataT<ValueType>()`, `const getDataT<ValueType>() const` | Typed указатель на начало массива с проверкой типа. `LogicalColumnView::get_chunk_data`. |
| `get<ValueType>(row_index)` (+ const) | Ссылка на элемент с проверкой выделения, типа и границ. `Chunk::rebuild_zone_map`, `LogicalColumnView::get`. |
| `append<ValueType>(const ValueType&)` | Записывает в позицию `row_count_`, инкрементирует её; `out_of_range` при полноте. Возвращает физический индекс. `Chunk::append_row`, `fill_new_column_defaults`. |
| `set<ValueType>(row_index, const ValueType&)` | Перезаписывает существующий физический слот (включая «дыру» после логического удаления). |
| `compact_keep(const std::vector<size_t>& alive_row_indices)` | Физическое уплотнение: `memmove` живых слотов в начало, зачистка хвоста, `row_count_ = alive.size()`. `Chunk::compact`. |
| `data()`, `const data() const`, `get_row_count()`, `type()`, `element_size()`, `is_allocated()`, `is_full()`, `is_empty()` | Доступ к состоянию (все O(1), `noexcept`). |
| `friend swap(Column&, Column&)` | Обмен полей, включая невладеющий указатель на пул. |

---

## 5. `TypedColumnPools` (`ColumnBlockPool.h`)

Набор `AlignedBlockPool<sizeof(ValueType) * 64, 16, 64>`, порождённый из
`SupportedValueTypes` через `PoolsTuple` (одна точка истины, без виртуального базового
класса). `Table` владеет им через `std::unique_ptr`; `Column`/`Chunk` хранят невладеющий
`TypedColumnPools*`. Реальные блоки выделяются лениво при первом `acquire()`.

| Метод | Назначение |
| --- | --- |
| `void* acquire(DataType)` | `visit_data_type` → compile-time индекс `DataTypeOf<V>::value - 1` → `pool_by_index<idx>().allocate()`. O(1) + стоимость диспетчеризации `visit_data_type`. |
| `void release(DataType, void*) noexcept` | `nullptr`-безопасный возврат блока в соответствующий пул. |
| `size_t allocated_blocks() const noexcept` | Сумма `allocated_blocks()` всех пулов через `std::apply` + fold. Тесты, диагностика. |
| `TypedColumnPools() = default`, `~ = default`, копирование/перемещение `= delete` | Пул не перемещается: `Column` хранит указатель на него; `Table` переносит `unique_ptr`. |

---

## 6. `ColumnZoneMap` (в `Chunk.h`)

Минимум и максимум живых значений одной колонки в пределах чанка. Хранятся в
`std::array<std::byte, 128>` (без heap-аллокаций на колонку), сравнение — через
типизированные шаблоны, без `switch` и виртуальных вызовов.

| Метод | Назначение |
| --- | --- |
| `reset(DataType)` | Устанавливает тип, сбрасывает `has_values_`, проверяет `data_type_size <= 128`. |
| `type()`, `has_values()` | Состояние zone map. |
| `observe<ValueType>(const ValueType&)` | Включить значение в min/max (первое значение инициализирует обе границы). O(1). `Chunk::append_row`, `append_default_row`. |
| `min_value<ValueType>() const`, `max_value<ValueType>() const` | Константная ссылка на границу; `logic_error`, если нет значений; `invalid_argument` при несовпадении типа. |
| `may_overlap<ValueType>(lower, upper) const` | `!(upper < actual_min || actual_max < lower)` — может ли чанк содержать значение из диапазона. O(1). `Table::filter_range`, `Chunk::may_contain`. |

---

## 7. `Chunk` (`Chunk.h`, `Chunk.cpp`)

Горизонтальный срез таблицы до `MAX_ROWS = 64` физических строк: `std::vector<Column> columns`,
`AliveMask<64> alive_rows_`, `std::vector<ColumnZoneMap> zone_maps_`. Все колонки
синхронизированы по `get_rows_count()`. Живость задаёт маска; удаление не сдвигает колонки.

| Метод | Назначение, где используется |
| --- | --- |
| `Chunk()`, `Chunk(std::initializer_list<DataType>)`, `Chunk(const std::vector<DataType>&)` | Пустой чанк / чанк по схеме типов (создаёт `Column` и сбрасывает zone maps). `Table::create_new_chunk`, `prepare_chunks`, тесты. |
| `Chunk(Chunk&&) noexcept`, `operator=(Chunk&&) noexcept` | Перемещение векторов и маски; у источника маска очищается. |
| `get_rows_count()`, `alive_count()`, `dead_count()`, `has_dead_rows()`, `is_full()`, `is_empty()`, `has_free_slot()` | Метрики состояния (O(1) / O(8)). |
| `alive_mask()` (+ const), `is_alive(row)`, `set_alive(row, bool)` | Доступ к маске и изменение отдельного бита (`set_alive` пересчитывает zone maps при изменении). `LogicalColumnView`, `Table`. |
| `alive_positions()`, `dead_positions()` | Selection vector живых/мёртвых физических строк. `rebuild_zone_map`, `Table::filter_range`, `LogicalColumnView::for_each`. |
| `logical_to_physical(logical_row)`, `physical_to_logical(physical_row)` | Преобразование в пределах чанка; `std::optional` для мёртвого слота. `Table::locate_logical_row`, `LogicalColumnView::locate`. |
| `allocate_column(col, TypedColumnPools*)`, `allocate_all_columns(pool)` | Выделяет память под колонки через `visit_data_type` и сбрасывает zone maps. |
| `fill_new_column_defaults(col, expected_rows)` | Бэкфилл добавленной колонки нулями/пустыми строками под уже существующие физические строки. `Table::add_column`. |
| `append_row(const std::vector<std::string>& cell_texts)` | Находит первый свободный слот (`find_first_unset`); если слот новый — парсит и `append` в каждую колонку + `zone.observe`, если «дыра» — `set_cell_from_string`. Возвращает физический номер. `Table::append_row`. |
| `append_default_row()` | То же, но значения по умолчанию `ValueType{}`. `LogicalColumnView::append`. |
| `erase_row(physical_row)` | Логическое удаление: сбрасывает бит и пересчитывает zone maps. `Table::erase_row`. |
| `set_cell_from_string(physical_row, col, cell_text, rebuild_zone = true)` | `visit_data_type` → `parse_cell` → установка alive-бита → `Column::set` → при `rebuild_zone` пересчёт только этой колонки (`rebuild_zone_map`). Пересчёт после alive-бита гарантирует корректные min/max при переиспользовании удалённого слота. `Chunk::append_row`, `Table::set_cell`, `load_column_values`. |
| `get_cell_as_string(physical_row, col) const` | `visit_data_type` → `format_cell(Column::get)`; для TEXT — `text_heaps_[col].get(TextRef)`. `Table::get_cell`, `save_to_file`. |
| `get_text_view(physical_row, col) const`, `text_heap(col) const` | Прямой доступ к TEXT-без копирования / к куче колонки; для не-TEXT бросает `invalid_argument`. |
| `min<ValueType>(col = 0)`, `max<ValueType>(col = 0)` | O(1) из zone map конкретной колонки; `std::nullopt` при несовпадении типа или пустой чанк. `Table::min/max`. |
| `min_as_string(col)`, `max_as_string(col)` | Строковые границы через `visit_data_type`. |
| `may_contain(col, lower_text, upper_text)` | Проверка пересечения zone map с диапазоном; для TEXT всегда `true` (отсечение не выполняется). |
| `rebuild_zone_map(col)`, `rebuild_zone_maps()` | Пересчёт границ по живым строкам одной/всех колонок. |
| `compact()` | Уплотняет все колонки (`compact_keep(alive_positions())`), `alive_rows_.set_range(...)`, пересчёт zone maps. `Table::compact`. |
| `zone_maps()`, `zone_map(col)`, `get_column/col`, `get_columns()`, `add_column`, `remove_column`, `get_column_count()` | Доступ и изменение схемы чанка. `Table`, `LogicalColumnView`. |

---

## 8. `LogicalColumnView` (`LogicalColumnView.h`)

Представление одной колонки поверх всех чанков с **плотной логической нумерацией живых
строк**. Создаётся `Table::at<ValueType>(column_id)`.

| Метод | Назначение |
| --- | --- |
| `locate(global_logical_row) const` (private) | Идёт по чанкам, вычитая `alive_count()`, затем `logical_to_physical`. O(число чанков + 64). |
| `get<ValueType>(global_logical_row) const` | Константная ссылка на значение живой строки. |
| `set<ValueType>(global_logical_row, value)` | Запись + `rebuild_zone_maps()` чанка. |
| `append<ValueType>(value)` | Вставка в первый чанк со свободным слотом; если слот новый — `chunk.append_default_row()`, затем `column.set` и установка бита. Возвращает логический номер. |
| `for_each<ValueType>(consumer) const` | Последовательный проход по живым строкам всех чанков без повторного поиска `(chunk_id, physical_row)` на строку. Используется в бенчмарке `TableScanAliveColumnForEach`. |
| `get_chunk_data<ValueType>(chunk_id) const` | `std::pair<const ValueType*, size_t>` — указатель на массив и число физических строк чанка. |
| `total_rows()`, `alive_rows()`, `type()`, `column_index()`, `is_empty()`, `is_full()` | Метрики представления. |

---

## 9. Индексы колонки: `TableIndexBase`, `MapColumnIndex<T>`, адаптеры

`TableIndexBase` (`ColumnIndex.h`) — **универсальный полиморфный интерфейс любой поисковой
структуры** на границе «таблица ↔ индекс»: `column_index()`, `size()`, `clear()`,
`find_rows(text)`, `range_rows(low, high)`, `on_row_inserted(logical_row, cell_text)`,
`on_row_erased(logical_row)`, `on_row_updated(logical_row, new_cell_text)`.
Все реализации хранят плотные логические номера живых строк (`RowId`) и синхронизируются
с `AliveMask` через `on_*`; `compact()` их не затрагивает.

`MapColumnIndex<T>` (`ColumnIndex.h`) — эталонная реализация на `std::map<T, std::vector<RowId>>`
`entries_` плюс `std::vector<T> row_values_` (значение для каждого плотного логического номера).

| Метод `MapColumnIndex<T>` | Назначение |
| --- | --- |
| `insert(value, row)` | Добавить `row` в отсортированный список для `value` (`lower_bound`), `total_++`. Низкоуровневый, без сдвига номеров. |
| `append(value, expected_row)` | Последовательное построение по плотным строкам `0, 1, ...`; проверяет `expected_row == row_values_.size()`. `Table::rebuild_column_index`. |
| `insert_at(logical_row, value)` | Вставка живой строки в середину: `shift_rows_from(row, +1)`, `insert`, вставка в `row_values_`. |
| `erase(value, row)`, `erase_at(logical_row)` | Удаление пары / удаление строки по логическому номеру + сдвиг `-1`. |
| `update(old_value, new_value, row)`, `update_at(logical_row, new_value)` | Изменение значения строки без перестроения индекса. |
| `find(value)`, `range(lower, upper)`, `contains`, `count(value)` | Точный поиск, диапазон `[lower, upper]`, проверка наличия, число строк для значения. |
| `distinct_values()`, `size()`, `empty()`, `dense_rows()`, `value_at(row)`, `entries()`, `clear()` | Диагностика и доступ к отображению. |

`TypedColumnIndexAdapter<ValueType>` реализует `TableIndexBase`, парся ячейку один раз
через `parse_cell<ValueType>` (без `switch`) и вызывая соответствующий метод
`MapColumnIndex<ValueType>`. Доступ к типизированному индексу — `typed_index()`.
Один виртуальный вызов приходится на изменение/запрос строки, а не на сравнение ключей.

`FastBPlusTreeIndexAdapter.h` — **рабочие индексы на `FastBPlusTree`** (не заглушки):

| Класс | Ключ дерева | Особенности |
| --- | --- | --- |
| `FastBPlusTreeIndexAdapter<ValueType>` | `FastBPlusTreeKey{ValueType value, uint64_t row}` | точный порядок для `INT32`/`INT64`/`FLOAT32`/`FixedString32/64/128`; `find_rows(v)` = `range_search[(v,0),(v,MAX)]` |
| `FastBPlusTreeTextIndexAdapter` | `TextHashKey{uint64_t fnv1a_hash, uint64_t row}` | для `DataType::TEXT`: точная сверка полного текста с `row_values_` (коллизии отсекаются); `range_rows` делает полный проход с сортировкой, т.к. дерево упорядочено по хэшу |
| `make_fast_bplustree_index(DataType, col)` | — | фабрика по runtime-типу колонки, используется при `attach` и `load_from_file` |

Ограничения: ключ дерева обязан быть trivially copyable; при вставке/удалении в середину
плотные row-id сдвигаются, поэтому адаптер переставляет затронутые ключи (`O(N log N)`);
`FastBPlusTree::erase` не ребалансирует узлы.

---

## 10. `Table` (`Table.h`, `Table.cpp`)

Владеет `table_name_`, `column_names_`, `column_types_`, `std::unique_ptr<TypedColumnPools> column_pool_`,
`std::vector<Chunk> chunks_`, `std::vector<AttachedIndex> attached_indexes_`.
Порядок полей важен: пул объявлен до `chunks_` (безопасное разрушение), `unique_ptr`
гарантирует стабильность адреса при перемещении `Table`.

| Метод | Назначение, где используется |
| --- | --- |
| `explicit Table(std::string name)`, `Table(Table&&) noexcept`, `operator=(Table&&) noexcept` | Создание с пулом; перемещение переносит пул и сначала освобождает старые чанки. |
| `clear() noexcept` | Очистка чанков, схемы и привязанных индексов. |
| `add_column(name, DataType)` / `remove_column(name)` | Изменение схемы + синхронизация всех чанков (`fill_new_column_defaults` / `remove_column`); `remove_column` также отсоединяет индекс удалённой колонки и сдвигает номера остальных. |
| `static parse_type(name)` / `type_to_string(DataType)` | Обёртки над `parse_data_type` / `data_type_name`. |
| `load_from_file(filename)`, `save_to_file(filename) const` | Канонический колоночный формат `#InMemoryDB.Table v1` + legacy-загрузка; привязки индексов сохраняются через фабрику и перестраиваются. |
| `get_column_index(name) const noexcept` | Индекс колонки по имени или `-1`. |
| `get_column(chunk_id, column_id)` (+ const) | Прямой доступ к `Column` внутри чанка. |
| `total_rows()`, `alive_row_count()`, `get_chunk_size()`, `get_name()`, `get_chunks()`, `get_column_names()`, `get_column_types()`, `column_pools()` | Метрики и доступ к внутренним контейнерам (для тестов и бенчмарков). |
| `locate_logical_row(logical_row) const` | `(chunk_id, physical_row)` по плотному логическому номеру живой строки. |
| `append_row(cell_texts)` | Вставка в первый чанк со свободным слотом или создание нового чанка; инкрементальное обновление всех привязанных индексов. Возвращает логический номер. |
| `erase_row(logical_row)`, `set_cell(logical_row, col, cell_text)`, `get_cell(logical_row, col)` | Операции над живой строкой с обновлением привязанных индексов. |
| `get_text_view(logical_row, col) const` | `string_view` TEXT-ячейки без копирования (только для `DataType::TEXT`). |
| `compact()` | Физическое уплотнение чанков; логические номера и индексы остаются валидными. |
| `min<ValueType>(col)`, `max<ValueType>(col)` | Агрегация `Chunk::min/max` через zone maps; `std::nullopt` при несовпадении типа/пустой таблице. |
| `min_as_string(col)`, `max_as_string(col)` | Строковые границы через `visit_data_type`. |
| `filter_range(col, lower_text, upper_text)` | Логические номера живых строк со значением в `[lower, upper]`; чанки вне zone map не сканируются. |
| `build_column_index<T>(col)`, `rebuild_column_index(index, col)` | Полное построение автономного `MapColumnIndex<T>` по живым строкам. |
| `attach_index<IndexType>(col)` / `attach_index(col, index, factory)` → `size_t` | Универсальная привязка **любой** `TableIndexBase`; factory воссоздаёт индекс после `load_from_file`. |
| `attach_fast_bplustree_index(col)` → `size_t` | Привязка рабочего индекса на `FastBPlusTree` для любого типа колонки, включая TEXT. |
| `attach_column_index<T>(col)` → `size_t` | Привязка эталонного индекса на `std::map` (`TypedColumnIndexAdapter<T>`); возвращает слот для `find_by_index`/`range_by_index`. |
| `attached_index_count()`, `attached_index_column(slot)`, `attached_index_size(slot)`, `detach_column_index(slot)`, `rebuild_attached_index(slot)`, `rebuild_attached_indexes()` | Управление привязанными индексами. |
| `find_by_index(slot, cell_text)`, `range_by_index(slot, low, high)` | Запросы к привязанному индексу (через `TableIndexBase`). |
| `at<ValueType>(column_id)` | Создаёт `LogicalColumnView` для плотного прохода по живым строкам колонки. |
