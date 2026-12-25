#pragma once
#include <iostream>
#include <cstdlib>
#include <new>

template <typename NodeType, size_t NodesPerPool = 16>
class BPlusNodePoolAllocator {
  // Структура pool (большого блока памяти)
  struct Pool {
    Pool* next_pool;
    alignas(NodeType) char data[sizeof(NodeType) * NodesPerPool];
  };

  // Объединение для реализации Free List без лишних затрат памяти
  union Slot {
    NodeType node;
    Slot* next_free;

    Slot() {}
    ~Slot() {}
  };

  Pool* head_pool;     // Указатель на первый выделенный чанк
  Slot* free_list_head;  // Голова списка свободных узлов
  size_t current_index;  // Индекс следующего свободного слота в текущем чанке

  // Выделение нового чанка памяти
  void allocate_new_pool() {
    // Выделяем сырую память с учетом строгого выравнивания (например, 64 байта)
    Pool* new_pool = static_cast<Pool*>(::operator new(sizeof(Pool), std::align_val_t{alignof(Pool)}));
    if (!new_pool) throw std::bad_alloc();

    new_pool->next_pool = head_pool;
    head_pool = new_pool;
    current_index = 0;
  }

public:
  BPlusNodePoolAllocator()
      : head_pool(nullptr),
        free_list_head(nullptr),
        current_index(NodesPerPool) {}

  ~BPlusNodePoolAllocator() {
    // Освобождение всех чанков
    Pool* current = head_pool;
    while (current) {
      Pool* next = current->next_pool;
      // Освобождаем с тем же выравниванием
      ::operator delete(current, std::align_val_t{alignof(Pool)});
      current = next;
    }
  }

  // Запрет копирования
  BPlusNodePoolAllocator<NodeType, NodesPerPool>(
      const BPlusNodePoolAllocator<NodeType, NodesPerPool>&) = delete;
  BPlusNodePoolAllocator<NodeType, NodesPerPool>& operator=(
      const BPlusNodePoolAllocator<NodeType, NodesPerPool>&) = delete;

  // Выделение памяти под один узел
  NodeType* allocate() {
    // 1. Сначала проверяем Free List (освобождённые ранее узлы)
    if (free_list_head) {
      Slot* free_slot = free_list_head;
      free_list_head = free_list_head->next_free;
      return &(free_slot->node);
    }

    // 2. Если Free List пуст, выделяем новый pool
    if (current_index >= NodesPerPool) {
      allocate_new_pool();
    }

    Slot* slots = reinterpret_cast<Slot*>(head_pool->data);
    NodeType* allocated_node = &(slots[current_index].node);
    current_index++;

    return allocated_node;
  }

  // Освобождение памяти узла (возврат в Free List)
  void deallocate(NodeType* node_ptr) {
    if (!node_ptr) return;

    // Преобразуем указатель на узел обратно в указатель на слот
    Slot* slot_ptr = reinterpret_cast<Slot*>(node_ptr);

    // Вставляем в начало Free List
    slot_ptr->next_free = free_list_head;
    free_list_head = slot_ptr;
  }
};
