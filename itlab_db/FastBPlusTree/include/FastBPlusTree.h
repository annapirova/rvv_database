#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <stdexcept>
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

  bool insert(const Key& key, uint64_t value);
  bool remove(const Key& key);

  // Безветвящийся линейный поиск
  // Возвращает первый индекс i, где keys[i] >= target (аналог std::lower_bound)
  size_t find_index(const Key& target) const noexcept {
    size_t idx = 0;
    for (size_t i = 0; i < num_keys; ++i) {
      // Нет ветвления if/else — компилятор использует инструкцию CMOV или SIMD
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
  ~LeafBPlusNode() {
    if (prev) {
      prev->next = next;
    }
    if (next) {
      next->prev = prev;
    }
  }

  bool insert(const Key& key, uint64_t value);
  bool remove(const Key& key);

  // Безветвящийся линейный поиск
  // Возвращает первый индекс i, где keys[i] >= target (аналог std::lower_bound)
  size_t find_index(const Key& target) const noexcept {
    size_t idx = 0;
    for (size_t i = 0; i < num_keys; ++i) {
      // Нет ветвления if/else — компилятор использует инструкцию CMOV или SIMD
      idx += (keys[i] <= target);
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
  void split_internal(InternalBPlusNode<Key>* left_node, const Key& key, void* right_node);
  void insert_into_parent(void* left_node, void* right_node);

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
  void remove(const Key& key);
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
    size_t idx = internal_node->find_index(key);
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
    size_t idx = internal->find_index(key);
    curr = internal->children[idx];
  }

  auto* left_leaf = static_cast<LeafBPlusNode<Key>*>(curr);

  // 2. Быстрый путь (95%+ случаев): в листе есть место
  if (left_leaf->insert(key, value)) {
    return;
  }

  // 3. Лист переполнен: расщепляем его и получаем новый правый лист
  auto [up_key, right_leaf] = split_leaf(left_leaf, key, value);

  // insert_into_parent(left_leaf, right_leaf);

  // 4. Поднимаемся вверх по стеку родителей (от листа к корню)
  while (path_len > 0) {
    InternalBPlusNode<Key>* parent = path[--path_len];

    // Пытаемся вставить (up_key, right_leaf) в родителя
    if (parent->insert(right_leaf->keys[0], right_leaf)) {
      return;  // В родителе хватило места — расщепление остановлено!
    }

    // Родитель тоже переполнен — расщепляем его и идем на уровень выше
    auto split_res = split_internal(parent, up_key, right_leaf);
    up_key = split_res.first;
    right_child = split_res.second;
  }

  // 5. Если мы вышли из цикла while — значит расщепился сам корень!
  // Создаем новый корень на уровень выше
  auto* new_root = create_node<InternalBPlusNode<Key>>();
  new_root->keys[0] = up_key;
  new_root->children[0] = root;         // Левый ребенок (старый корень)
  new_root->children[1] = right_child;  // Правый ребенок (новый узел)
  new_root->num_keys = 1;

  root = new_root;
  height++;  // Высота дерева выросла на 1
}

template <typename Key>
inline uint64_t* FastBPlusTree<Key>::search(const Key& key) {
  auto* leaf = find_leaf(key);
  if (!leaf) {
    return nullptr;
  }
  return &leaf->values[leaf->find_index(key)];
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
  if (num_keys >= N) {
    return false;  // Лист переполнен
  }

  size_t idx = find_index(key);
  if (idx < num_keys && keys[idx] == key) {
    values[idx] = value;  // Обновляем существующий ключ
    return true;
  }

  // Сдвигаем ключи и values вправо, чтобы освободить место для нового элемента
  std::memmove(&keys[idx + 1], &keys[idx], sizeof(Key) * (num_keys - idx));
  std::memmove(&values[idx + 1], &values[idx], sizeof(uint64_t) * (num_keys - idx));

  keys[idx] = key;
  values[idx] = value;
  num_keys++;
  return true;
}
