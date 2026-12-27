# Справочник API: B+ дерево и пул узлов

Исходники: `itlab_db/FastBPlusTree/include/FastBPlusTree.h`,
`itlab_db/FastBPlusTree/include/BPlusNodePoolAllocator.h`,
`itlab_db/include/PoolAllocator.h`.

Константа: `static constexpr uint64_t N = 16` — максимальное число ключей в одном узле.
Требование к `Key`: поддержка `operator<`, `operator==`, `operator<=`, копирование и
`std::memcpy` (trivially copyable); в тестах и бенчмарках используется `int64_t`.
Значения привязаны к ключу как `uint64_t` (обычно логический/физический номер строки).

---

## 1. `InternalBPlusNode<Key>` — внутренний узел

| Поле | Тип | Назначение |
| --- | --- | --- |
| `num_keys` | `uint16_t` | число ключей (детей на 1 больше) |
| `keys` | `Key[16]` | разделительные ключи; `keys[i]` — минимальный ключ поддерева `children[i + 1]` |
| `children` | `void*[17]` | указатели на `InternalBPlusNode<Key>` или `LeafBPlusNode<Key>` (уровень дерева известен из `height`) |

| Метод | Назначение, параметры, возврат, сложность |
| --- | --- |
| `InternalBPlusNode()` | Инициализирует `num_keys = 0`. Массивы не заполняются (память обнуляется пулом/конструктором узла). O(1). Вызывается из `FastBPlusTree::create_node`. |
| `~InternalBPlusNode() = default` | Тривиальное разрушение; память возвращается в пул отдельно через `destroy_node`. |
| `bool insert(const Key& key, void* child)` | Вставляет разделитель `(key, child)` в отсортированный узел: `find_child_index` даёт позицию, `memmove` сдвигает ключи и детей. Возвращает `true` при успехе, **`false` если узел полон** (`num_keys >= N`) — сигнал дереву вызвать `split_internal`. O(N). Вызывается из `FastBPlusTree::insert` при подъёме расщепления. |
| `size_t find_child_index(const Key& target_key) const noexcept` | Безветвящийся upper-bound: суммирует `(keys[i] <= target_key)` для `i < num_keys`. Возвращает индекс ребёнка, в поддерево которого нужно спускаться для `target_key`. O(N), `noexcept`. Вызывается из `find_leaf`, `insert`, `split_internal`. |
| `friend class FastBPlusTree<Key>` | Даёт дереву доступ к приватным полям `num_keys`, `keys`, `children`. |

---

## 2. `LeafBPlusNode<Key>` — листовой узел

| Поле | Тип | Назначение |
| --- | --- | --- |
| `num_keys` | `uint16_t` | число пар ключ/значение в листе |
| `keys` | `Key[16]` | отсортированные ключи |
| `values` | `uint64_t[16]` | значения, параллельны `keys` |
| `prev`, `next` | `LeafBPlusNode<Key>*` | двусвязный список листьев для `range_search` |

| Метод | Назначение, параметры, возврат, сложность |
| --- | --- |
| `LeafBPlusNode()` | `num_keys = 0`, `prev = next = nullptr`. O(1). Вызывается из `create_node`. |
| `~LeafBPlusNode() = default` | Тривиальное разрушение; блок возвращается в `leaf_pool`. |
| `bool insert(const Key& key, uint64_t value)` | Если `key` уже есть — **обновляет** `values[idx]` и возвращает `true`. Если лист полон (`num_keys >= N`) — возвращает `false` (сигнал к `split_leaf`). Иначе `memmove` сдвигает пары вправо и вставляет новую пару. O(N). Вызывается из `FastBPlusTree::insert`. |
| `bool erase(const Key& key)` | Находит `idx = find_index(key)`; если ключа нет — `false`. Иначе `memmove` сдвигает пары влево, `num_keys--`, возвращает `true`. O(N). Вызывается из `FastBPlusTree::erase`. **Не** выполняет слияние листьев. |
| `size_t find_index(const Key& target_key) const noexcept` | Безветвящийся lower-bound: суммирует `(keys[i] < target_key)`. Возвращает первый индекс, где `keys[i] >= target_key` (или `num_keys`). O(N), `noexcept`. Вызывается из `insert`, `erase`, `split_leaf`, `search`, `range_search`. |
| `friend class FastBPlusTree<Key>` | Доступ к приватным полям листа. |

---

## 3. `FastBPlusTree<Key>` — дерево

| Поле | Тип | Назначение |
| --- | --- | --- |
| `root` | `void*` | указатель на корень (`LeafBPlusNode*` при `height == 0`, иначе `InternalBPlusNode*`); `nullptr` для пустого дерева |
| `height` | `uint8_t` | число внутренних уровней над листьями |
| `internal_pool` | `BPlusNodePoolAllocator<InternalBPlusNode<Key>>` | пул внутренних узлов |
| `leaf_pool` | `BPlusNodePoolAllocator<LeafBPlusNode<Key>>` | пул листьев |

### Публичные методы

| Метод | Назначение, параметры, возврат, сложность, где используется |
| --- | --- |
| `FastBPlusTree()` | `root = nullptr`, `height = 0`. O(1). Тесты, бенчмарки, встроенные индексы. |
| `~FastBPlusTree() = default` | Разрушает пулы, которые освобождают все выделенные блоки узлов. О(число блоков пула). |
| `FastBPlusTree(const FastBPlusTree&) = delete` | Копирование запрещено: узлы связаны указателями и принадлежат пулам дерева. |
| `void insert(const Key& key, uint64_t value)` | Вставляет пару или обновляет значение существующего ключа. Спуск с фиксированным стеком `path[16]` → быстрый `leaf->insert` → `split_leaf` + подъём по `path` (`parent->insert` / `split_internal`) → при расщеплении корня новый корень и `height++`. O(height · N). Тесты `FastBPlusTreeTest.*`, `bplus_benchmarks`. |
| `const uint64_t* search(const Key& key) const noexcept` | Возвращает указатель на значение ключа или `nullptr`, если ключа нет. Не бросает исключений: `find_leaf` и `find_index` `noexcept`, сравнение `Key` presumed `noexcept`. O(height · N). Используется в константных контекстах и бенчмарках `SearchHit/SearchMiss`. |
| `uint64_t* search(const Key& key) noexcept` | Неконстантная перегрузка: делегирует в `const`-версию через `const_cast`. Сохранена ради существующих тестов, которые читают/изменяют `*tree.search(key)`. O(height · N). |
| `bool erase(const Key& key)` | Находит лист и вызывает `leaf->erase(key)`. Возвращает `true`, если ключ удалён, `false` если дерево пусто или ключа нет. O(height · N). **Без слияния/перебалансировки.** Тесты `EraseExistingAndMissingKeys`, `EraseAllThenReinsert`, `InterleavedInsertEraseStressMatchesStdMap` (20000 чередующихся операций со сверкой с `std::map`). |
| `std::vector<uint64_t> range_search(const Key& start, const Key& end) const` | Возвращает значения всех ключей из замкнутого диапазона `[start, end]` в порядке возрастания ключей. Спуск к `start`, затем линейный обход по `leaf->next` до первого ключа `> end`. O(height · N + K), где K — число элементов в диапазоне. Тест `RangeSearchAcrossMultipleLeavesAndBoundaries`, бенчмарк `RangeSearch128`. |

### Приватные методы

| Метод | Назначение, параметры, возврат, где используется |
| --- | --- |
| `LeafBPlusNode<Key>* find_leaf(const Key& key) const noexcept` | Спуск от `root` на `height` уровней через `InternalBPlusNode::find_child_index`. Возвращает `nullptr` для пустого дерева. `const noexcept`, но возвращает неконстантный указатель (историческое хранение `void* root`) — точка для будущего разделения const/non-const обхода. Используется `search`, `erase`, `range_search`. |
| `std::pair<Key, LeafBPlusNode<Key>*> split_leaf(LeafBPlusNode<Key>* left_leaf, const Key& key, uint64_t value)` | Создаёт правый лист, связывает `prev/next`, собирает `N + 1` пар во временных массивах, делит пополам (`left = (N+1)/2 = 8`, `right = 9`), возвращает `{right_leaf->keys[0], right_leaf}` как разделитель и нового ребёнка. Вызывается из `insert`. |
| `std::pair<Key, InternalBPlusNode<Key>*> split_internal(InternalBPlusNode<Key>* left_node, const Key& key, void* child)` | Создаёт правый внутренний узел, вставляет `(key, child)` во временные массивы, средний ключ `temp_keys[mid]` (`mid = 8`) поднимает наверх, остатки делят между узлами. Возвращает `{up_key, right_node}`. Вызывается из `insert` при переполнении родителя. |
| `template <typename NodeType> auto& get_pool() noexcept` | Compile-time выбор `leaf_pool` или `internal_pool` через `if constexpr` + `static_assert`. O(1). Вызывается `create_node`, `destroy_node`. |
| `template <typename NodeType> NodeType* create_node()` | Берёт сырой блок из пула и вызывает конструктор через placement `new`. O(1) на горячем free list. Вызывается `insert`, `split_leaf`, `split_internal`. |
| `template <typename NodeType> void destroy_node(NodeType* node)` | Если `node != nullptr`: явный вызов деструктора + возврат блока в пул. O(1). (Сейчас используется при разрушении пулов; при `erase` узлы не удаляются.) |

---

## 4. `BPlusNodePoolAllocator<NodeType, NodesPerPool>` и `PoolAllocator`

`itlab_db/FastBPlusTree/include/BPlusNodePoolAllocator.h`:

```cpp
template <typename NodeType, size_t NodesPerPool = 16>
using BPlusNodePoolAllocator = PoolAllocator<NodeType, NodesPerPool, alignof(NodeType)>;
```

Это **alias** на универсальный пул из `itlab_db/include/PoolAllocator.h` — отдельной логики
аллокатора дерева больше нет.

### `pool_detail::FreeListBlockPool<BlockBytes, BlocksPerBlock, Alignment>`

Внутренний механизм: `Pool` = заголовок `next_pool` + `alignas(Alignment) std::byte storage[kSlotBytes * BlocksPerBlock]`;
свободные слоты образуют LIFO-список внутри самих слотов (`union Slot { payload; next_free; }`) —
дополнительной памяти под free list нет. Операции `allocate_raw` / `deallocate_raw` — O(1).

| Метод | Назначение |
| --- | --- |
| `allocate_raw()` | Берёт слот из `free_list_head_`, либо из текущего пула (`next_fresh_slot_++`), либо выделяет новый `Pool` через выровненный `::operator new`. O(1) амортизированно. |
| `deallocate_raw(void*) noexcept` | `nullptr`-безопасен; ставит слот в начало free list. O(1). |
| `block_bytes()`, `blocks_per_pool()`, `alignment()` | `constexpr` параметры геометрии пула. |
| `allocated_blocks() const noexcept`, `pool_count() const noexcept` | Диагностика: число выданных блоков и число выделенных страниц пула. |

### `PoolAllocator<SlotType, SlotsPerBlock, Alignment>` (публичный API)

| Метод | Назначение, где используется |
| --- | --- |
| `SlotType* allocate()` | Сырой выровненный слот без вызова конструктора. `FastBPlusTree::create_node`, `table_benchmarks`. |
| `void deallocate(SlotType*) noexcept` | Возврат слота в free list без вызова деструктора. `FastBPlusTree::destroy_node`. |
| `template <typename... Args> SlotType* create(Args&&... args)` | `allocate()` + placement new с аргументами. Тест `PoolAllocatorTest.GenericPoolConstructsAndDestroysObjects`. |
| `void destroy(SlotType*) noexcept` | `nullptr`-безопасен: деструктор + `deallocate`. Тест выше. |
| `allocated_blocks()`, `pool_count()`, `block_bytes()`, `blocks_per_pool()`, `alignment()` | Наследование диагностики от `FreeListBlockPool`. |

### `AlignedBlockPool<BlockBytes, BlocksPerBlock, Alignment>`

Тот же free-list механизм для **сырых** выровненных блоков (используется колонками
`Table`: `sizeof(ValueType) * 64` байт, `Alignment = 64`). Методы: `void* allocate()`,
`void deallocate(void*) noexcept` и те же диагностические/getter-методы.

### Где всё это используется

- `FastBPlusTree` — `internal_pool` и `leaf_pool` (типизированные узлы).
- `TypedColumnPools` — `AlignedBlockPool` по одному на поддерживаемый размер значения колонки.
- `tests/test_bplus_node_pool_allocator.cpp` — LIFO-переиспользование free list, выравнивание, `deallocate(nullptr)`.
- `tests/test_storage_improvements.cpp` — `PoolAllocator::create/destroy`, `AlignedBlockPool`, `TypedColumnPools`.
- `benchmarks/bplus_benchmarks.cpp` — `BM_Allocator_AllocateDeallocate`, `BM_Allocator_BatchAllocFree` против `new/delete`.
- `benchmarks/table_benchmarks.cpp` — `PoolAllocatorVsOperatorNew`.
