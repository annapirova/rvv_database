#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

#include "BPlusNodePoolAllocator.h"

static constexpr uint64_t N = 16;

template <typename T>
class FastBPlusTree;

template <typename Key>
class InternalBPlusNode {
  uint16_t num_keys;
  Key keys[N];
  void* children[N + 1];

 public:
  InternalBPlusNode() : num_keys(0) {}
  ~InternalBPlusNode() = default;

  bool insert(const Key& key, void* child);

  // Безветвящийся линейный поиск: число ключей <= target (upper-bound позиция для спуска).
  // Возвращает индекс ребёнка, по которому нужно идти для target.
  size_t find_child_index(const Key& target) const noexcept {
    size_t idx = 0;
    for (size_t i = 0; i < num_keys; ++i) {
      // Нет ветвления if/else — компилятор использует CMOV/SETcc
      idx += (keys[i] <= target);
    }
    return idx;
  }

  friend class FastBPlusTree<Key>;
};

template <typename Key>
class LeafBPlusNode {
  uint16_t num_keys;
  Key keys[N];
  uint64_t values[N];
  LeafBPlusNode<Key>* prev;
  LeafBPlusNode<Key>* next;

 public:
  LeafBPlusNode() : num_keys(0), prev(nullptr), next(nullptr) {}
  ~LeafBPlusNode() = default;

  bool insert(const Key& key, uint64_t value);
  bool erase(const Key& key);

  // Безветвящийся линейный поиск: lower_bound (первый индекс, где keys[i] >= target).
  size_t find_index(const Key& target) const noexcept {
    size_t idx = 0;
    for (size_t i = 0; i < num_keys; ++i) {
      // Нет ветвления if/else — компилятор использует CMOV/SETcc
      idx += (keys[i] < target);
    }
    return idx;
  }

  friend class FastBPlusTree<Key>;
};

template <typename Key>
class FastBPlusTree {
  void* root;
  uint8_t height;
  BPlusNodePoolAllocator<InternalBPlusNode<Key>> internal_pool;
  BPlusNodePoolAllocator<LeafBPlusNode<Key>> leaf_pool;

  // Вспомогательные функции обхода и разделения
  LeafBPlusNode<Key>* find_leaf(const Key& key) const noexcept;
  std::pair<Key, LeafBPlusNode<Key>*> split_leaf(LeafBPlusNode<Key>* left_leaf, const Key& key, uint64_t value);
  std::pair<Key, InternalBPlusNode<Key>*> split_internal(InternalBPlusNode<Key>* left_node, const Key& key,
                                                         void* child);

  // Вспомогательный метод для выбора нужного пула на этапе компиляции
  template <typename NodeType>
  auto& get_pool() noexcept;

  // Создание нового узла (листового или внутреннего) с использованием аллокатора
  template <typename NodeType>
  NodeType* create_node();

  // Удаление пустого узла (листового или внутреннего) с использованием аллокатора
  template <typename NodeType>
  void destroy_node(NodeType* node);

 public:
  FastBPlusTree() : root(nullptr), height(0) {}
  ~FastBPlusTree() = default;
  FastBPlusTree(const FastBPlusTree&) = delete;

  void insert(const Key& key, uint64_t value);
  uint64_t* search(const Key& key);
  bool erase(const Key& key);
  std::vector<uint64_t> range_search(const Key& start, const Key& end);
};

template <typename Key>
inline LeafBPlusNode<Key>* FastBPlusTree<Key>::find_leaf(const Key& key) const noexcept {
  if (!root) [[unlikely]] {
    return nullptr;
  }

  void* current_node = root;

  for (uint8_t level = 0; level < height; ++level) {
    auto* internal_node = static_cast<InternalBPlusNode<Key>*>(current_node);
    size_t idx = internal_node->find_child_index(key);
    current_node = internal_node->children[idx];
  }
  return static_cast<LeafBPlusNode<Key>*>(current_node);
}

template <typename Key>
inline std::pair<Key, LeafBPlusNode<Key>*> FastBPlusTree<Key>::split_leaf(LeafBPlusNode<Key>* left_leaf, const Key& key,
                                                                          uint64_t value) {
  auto* right_leaf = create_node<LeafBPlusNode<Key>>();
  right_leaf->prev = left_leaf;
  right_leaf->next = left_leaf->next;
  left_leaf->next = right_leaf;
  if (right_leaf->next) {
    right_leaf->next->prev = right_leaf;
  }

  Key temp_keys[N + 1];
  uint64_t temp_values[N + 1];

  size_t idx = left_leaf->find_index(key);

  std::memcpy(temp_keys, left_leaf->keys, sizeof(Key) * idx);
  std::memcpy(temp_values, left_leaf->values, sizeof(uint64_t) * idx);

  temp_keys[idx] = key;
  temp_values[idx] = value;

  size_t right = left_leaf->num_keys - idx;
  std::memcpy(temp_values + idx + 1, left_leaf->values + idx, sizeof(uint64_t) * right);
  std::memcpy(temp_keys + idx + 1, left_leaf->keys + idx, sizeof(Key) * right);

  left_leaf->num_keys = (N + 1) / 2;
  right_leaf->num_keys = (N + 1) - left_leaf->num_keys;

  std::memcpy(left_leaf->keys, temp_keys, sizeof(Key) * left_leaf->num_keys);
  std::memcpy(left_leaf->values, temp_values, sizeof(uint64_t) * left_leaf->num_keys);
  std::memcpy(right_leaf->keys, temp_keys + left_leaf->num_keys, sizeof(Key) * right_leaf->num_keys);
  std::memcpy(right_leaf->values, temp_values + left_leaf->num_keys, sizeof(uint64_t) * right_leaf->num_keys);

  return {right_leaf->keys[0], right_leaf};
}

template <typename Key>
inline std::pair<Key, InternalBPlusNode<Key>*> FastBPlusTree<Key>::split_internal(InternalBPlusNode<Key>* left_node,
                                                                                  const Key& key, void* child) {
  auto* right_node = create_node<InternalBPlusNode<Key>>();

  Key temp_keys[N + 1];
  void* temp_children[N + 2];

  size_t idx = left_node->find_child_index(key);

  // 1. Ключи: до idx, новый ключ, после idx
  std::memcpy(temp_keys, left_node->keys, sizeof(Key) * idx);
  temp_keys[idx] = key;
  std::memcpy(temp_keys + idx + 1, left_node->keys + idx, sizeof(Key) * (left_node->num_keys - idx));

  // 2. Дети: до idx + 1, новый правый ребёнок, остальные дети
  std::memcpy(temp_children, left_node->children, sizeof(void*) * (idx + 1));
  temp_children[idx + 1] = child;
  std::memcpy(temp_children + idx + 2, left_node->children + idx + 1, sizeof(void*) * (left_node->num_keys - idx));

  // 3. Делим пополам: средний ключ temp_keys[mid] уходит наверх
  size_t mid = (N + 1) / 2;
  Key up_key = temp_keys[mid];

  left_node->num_keys = static_cast<uint16_t>(mid);
  right_node->num_keys = static_cast<uint16_t>(N - mid);  // На 1 меньше, так как mid ушёл наверх

  std::memcpy(left_node->keys, temp_keys, sizeof(Key) * left_node->num_keys);
  std::memcpy(left_node->children, temp_children, sizeof(void*) * (left_node->num_keys + 1));

  // В правый узел копируем ключи строго ПОСЛЕ mid (mid + 1)
  std::memcpy(right_node->keys, temp_keys + mid + 1, sizeof(Key) * right_node->num_keys);
  std::memcpy(right_node->children, temp_children + mid + 1, sizeof(void*) * (right_node->num_keys + 1));

  return {up_key, right_node};
}

template <typename Key>
inline void FastBPlusTree<Key>::insert(const Key& key, uint64_t value) {
  if (!root) [[unlikely]] {
    auto* new_leaf = create_node<LeafBPlusNode<Key>>();
    new_leaf->insert(key, value);
    root = new_leaf;
    return;
  }

  // Стек пути на стеке потока (макс. высота 16 легко покроет триллионы элементов)
  InternalBPlusNode<Key>* path[16];
  uint8_t path_len = 0;

  // 1. Спускаемся до листа, запоминая всех родителей
  void* curr = root;
  for (uint8_t level = 0; level < height; ++level) {
    auto* internal = static_cast<InternalBPlusNode<Key>*>(curr);
    path[path_len++] = internal;  // Сохраняем родителя на уровне
    size_t idx = internal->find_child_index(key);
    curr = internal->children[idx];
  }

  auto* left_leaf = static_cast<LeafBPlusNode<Key>*>(curr);

  // 2. Быстрый путь (болшинство случаев): в листе есть место
  if (left_leaf->insert(key, value)) {
    return;
  }

  // 3. Лист переполнен: расщепляем его и получаем новый правый лист
  auto [up_key, right_leaf] = split_leaf(left_leaf, key, value);

  void* right_child = right_leaf;  // Для вставки в родителя

  // 4. Поднимаемся вверх по стеку родителей (от листа к корню)
  while (path_len > 0) {
    InternalBPlusNode<Key>* parent = path[--path_len];

    // Пытаемся вставить (up_key, right_child) в родителя
    if (parent->insert(up_key, right_child)) {
      return;  // В родителе хватило места — расщепление остановлено
    }

    // Родитель тоже переполнен — расщепляем его и идем на уровень выше
    auto [new_up_key, new_right_internal] = split_internal(parent, up_key, right_child);
    up_key = new_up_key;
    right_child = new_right_internal;
  }

  // 5. Если мы вышли из цикла while — значит расщепился сам корень
  // Создаем новый корень на уровень выше
  auto* new_root = create_node<InternalBPlusNode<Key>>();
  new_root->keys[0] = up_key;
  new_root->children[0] = root;         // Левый ребенок (старый корень)
  new_root->children[1] = right_child;  // Правый ребенок (новый узел)
  new_root->num_keys = 1;

  root = new_root;
  height++;  // Высота дерева выросла
}

template <typename Key>
inline uint64_t* FastBPlusTree<Key>::search(const Key& key) {
  auto* leaf = find_leaf(key);
  if (!leaf) {
    return nullptr;
  }
  size_t idx = leaf->find_index(key);
  if (idx < leaf->num_keys && leaf->keys[idx] == key) {
    return &leaf->values[idx];
  }
  return nullptr;
}

template <typename Key>
inline bool FastBPlusTree<Key>::erase(const Key& key) {
  auto* leaf = find_leaf(key);
  if (!leaf) return false;

  return leaf->erase(key);
}

template <typename Key>
inline std::vector<uint64_t> FastBPlusTree<Key>::range_search(const Key& start, const Key& end) {
  std::vector<uint64_t> res;
  auto* leaf = find_leaf(start);
  if (!leaf) {
    return res;
  }
  size_t idx = leaf->find_index(start);
  while (leaf) {
    for (; idx < leaf->num_keys && leaf->keys[idx] <= end; ++idx) {
      res.push_back(leaf->values[idx]);
    }
    if (idx < leaf->num_keys && leaf->keys[idx] > end) {
      break;  // Достигнут конец диапазона
    }
    leaf = leaf->next;
    idx = 0;  // Начинаем с начала следующего листа
  }
  return res;
}

template <typename Key>
template <typename NodeType>
inline auto& FastBPlusTree<Key>::get_pool() noexcept {
  if constexpr (std::is_same_v<NodeType, LeafBPlusNode<Key>>) {
    return leaf_pool;
  } else {
    static_assert(std::is_same_v<NodeType, InternalBPlusNode<Key>>, "Unknown node type");
    return internal_pool;
  }
}

template <typename Key>
template <typename NodeType>
inline NodeType* FastBPlusTree<Key>::create_node() {
  NodeType* raw_node = get_pool<NodeType>().allocate();  // 1. Взяли сырую память
  return new (raw_node) NodeType();                      // 2. Вызвали конструктор (placement new)
}

template <typename Key>
template <typename NodeType>
inline void FastBPlusTree<Key>::destroy_node(NodeType* node) {
  if (!node) return;
  node->~NodeType();                      // 1. Явно вызвали деструктор
  get_pool<NodeType>().deallocate(node);  // 2. Вернули память в free_list аллокатора
}

template <typename Key>
inline bool LeafBPlusNode<Key>::insert(const Key& key, uint64_t value) {
  size_t idx = find_index(key);
  if (idx < num_keys && keys[idx] == key) {
    values[idx] = value;  // Обновляем существующий ключ
    return true;
  }

  if (num_keys >= N) {
    return false;  // Лист переполнен
  }

  // Сдвигаем ключи и values вправо, чтобы освободить место для нового элемента
  std::memmove(&keys[idx + 1], &keys[idx], sizeof(Key) * (num_keys - idx));
  std::memmove(&values[idx + 1], &values[idx], sizeof(uint64_t) * (num_keys - idx));

  keys[idx] = key;
  values[idx] = value;
  num_keys++;
  return true;
}

template <typename Key>
inline bool LeafBPlusNode<Key>::erase(const Key& key) {
  size_t idx = find_index(key);

  // Ключ не найден
  if (idx >= num_keys || keys[idx] != key) {
    return false;
  }

  size_t elements_to_move = num_keys - idx - 1;
  if (elements_to_move > 0) {
    std::memmove(&keys[idx], &keys[idx + 1], elements_to_move * sizeof(Key));
    std::memmove(&values[idx], &values[idx + 1], elements_to_move * sizeof(uint64_t));
  }

  num_keys--;
  return true;
}

template <typename Key>
inline bool InternalBPlusNode<Key>::insert(const Key& key, void* child) {
  // Если узел полон, сигнализируем дереву, что нужен split_internal
  if (num_keys >= N) {
    return false;
  }

  size_t idx = find_child_index(key);
  size_t elements_to_move = num_keys - idx;

  if (elements_to_move > 0) {
    // 1. Сдвигаем ключи начиная с idx
    std::memmove(&keys[idx + 1], &keys[idx], elements_to_move * sizeof(Key));
    // 2. Сдвигаем детей начиная с idx + 1
    std::memmove(&children[idx + 2], &children[idx + 1], elements_to_move * sizeof(void*));
  }

  keys[idx] = key;
  children[idx + 1] = child;
  num_keys++;

  return true;
}
