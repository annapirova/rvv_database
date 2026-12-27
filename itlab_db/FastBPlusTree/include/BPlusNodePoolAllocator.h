#pragma once

#include "PoolAllocator.h"

// Историческое имя универсального пула для узлов B+ дерева.
// Вся логика allocate/deallocate/free-list вынесена в PoolAllocator,
// который переиспользуется колонками и другими структурами хранения.
template <typename NodeType, size_t NodesPerPool = 16>
using BPlusNodePoolAllocator = PoolAllocator<NodeType, NodesPerPool, alignof(NodeType)>;
