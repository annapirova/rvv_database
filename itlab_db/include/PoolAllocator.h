#pragma once

#include <cstddef>
#include <cstdint>
#include <new>
#include <type_traits>
#include <utility>

namespace pool_detail {

inline constexpr size_t align_up(size_t value, size_t alignment) noexcept {
    return (value + alignment - 1) / alignment * alignment;
}

// Универсальный пул выровненных блоков фиксированного размера.
// Свободные блоки объединяются в LIFO free list внутри самих блоков (без доп. памяти).
// Используется и для узлов B+ дерева, и для сырых массивов колонок, и для любых
// других объектов/буферов storage-подсистемы одинакового размера.
template <size_t BlockBytes, size_t BlocksPerBlock = 16, size_t Alignment = 64>
class FreeListBlockPool {
    static_assert(BlockBytes > 0, "BlockBytes must be positive");
    static_assert(BlocksPerBlock > 0, "BlocksPerBlock must be positive");
    static_assert(Alignment > 0 && (Alignment & (Alignment - 1)) == 0, "Alignment must be a power of two");

    static constexpr size_t kSlotBytes = align_up(BlockBytes > sizeof(void*) ? BlockBytes : sizeof(void*), Alignment);

    struct Pool {
        Pool* next_pool;
        alignas(Alignment) std::byte storage[kSlotBytes * BlocksPerBlock];
    };

    union Slot {
        alignas(Alignment) std::byte payload[kSlotBytes];
        Slot* next_free;

        Slot() noexcept {}
        ~Slot() noexcept {}
    };

    static_assert(alignof(Pool) >= Alignment, "Pool alignment must satisfy requested Alignment");
    static_assert(sizeof(Slot) == kSlotBytes || sizeof(Slot) >= kSlotBytes, "Slot must fit a full block");

    Pool* head_pool_ = nullptr;
    Slot* free_list_head_ = nullptr;
    size_t next_fresh_slot_ = BlocksPerBlock;
    size_t allocated_blocks_ = 0;

    void allocate_new_pool() {
        Pool* new_pool = static_cast<Pool*>(::operator new(sizeof(Pool), std::align_val_t{alignof(Pool)}));
        new_pool->next_pool = head_pool_;
        head_pool_ = new_pool;
        next_fresh_slot_ = 0;
    }

public:
    static constexpr size_t block_bytes() noexcept { return BlockBytes; }
    static constexpr size_t blocks_per_pool() noexcept { return BlocksPerBlock; }
    static constexpr size_t alignment() noexcept { return Alignment; }

    FreeListBlockPool() noexcept = default;

    ~FreeListBlockPool() {
        Pool* current = head_pool_;
        while (current != nullptr) {
            Pool* next = current->next_pool;
            ::operator delete(current, std::align_val_t{alignof(Pool)});
            current = next;
        }
    }

    FreeListBlockPool(const FreeListBlockPool&) = delete;
    FreeListBlockPool& operator=(const FreeListBlockPool&) = delete;
    FreeListBlockPool(FreeListBlockPool&&) = delete;
    FreeListBlockPool& operator=(FreeListBlockPool&&) = delete;

    void* allocate_raw() {
        if (free_list_head_ != nullptr) {
            Slot* recycled = free_list_head_;
            free_list_head_ = recycled->next_free;
            ++allocated_blocks_;
            return recycled->payload;
        }
        if (next_fresh_slot_ >= BlocksPerBlock) {
            allocate_new_pool();
        }
        Slot* slots = reinterpret_cast<Slot*>(head_pool_->storage);
        Slot* fresh = &slots[next_fresh_slot_++];
        ++allocated_blocks_;
        return fresh->payload;
    }

    void deallocate_raw(void* block_ptr) noexcept {
        if (block_ptr == nullptr) return;
        Slot* slot = reinterpret_cast<Slot*>(block_ptr);
        slot->next_free = free_list_head_;
        free_list_head_ = slot;
        --allocated_blocks_;
    }

    size_t allocated_blocks() const noexcept { return allocated_blocks_; }
    size_t pool_count() const noexcept {
        size_t count = 0;
        for (const Pool* current = head_pool_; current != nullptr; current = current->next_pool) ++count;
        return count;
    }
};

}  // namespace pool_detail

// Типизированный пул объектов: сырая память + placement new / явный деструктор.
// Полная замена BPlusNodePoolAllocator; применим к узлам дерева, записям хэш-таблицы,
// метаданным индексов и любым другим мелким объектам storage-слоя.
template <typename SlotType, size_t SlotsPerBlock = 16, size_t Alignment = alignof(SlotType)>
class PoolAllocator
    : private pool_detail::FreeListBlockPool<sizeof(SlotType), SlotsPerBlock, Alignment> {
    using Base = pool_detail::FreeListBlockPool<sizeof(SlotType), SlotsPerBlock, Alignment>;

public:
    using Base::allocated_blocks;
    using Base::alignment;
    using Base::block_bytes;
    using Base::blocks_per_pool;
    using Base::pool_count;

    SlotType* allocate() { return static_cast<SlotType*>(Base::allocate_raw()); }

    void deallocate(SlotType* slot_ptr) noexcept { Base::deallocate_raw(slot_ptr); }

    template <typename... Args>
    SlotType* create(Args&&... args) {
        return new (allocate()) SlotType(std::forward<Args>(args)...);
    }

    void destroy(SlotType* slot_ptr) noexcept {
        if (slot_ptr == nullptr) return;
        slot_ptr->~SlotType();
        deallocate(slot_ptr);
    }
};

// Пул сырых выровненных блоков (например, 64 байта выравнивания для SIMD-колонок).
template <size_t BlockBytes, size_t BlocksPerBlock = 16, size_t Alignment = 64>
class AlignedBlockPool : private pool_detail::FreeListBlockPool<BlockBytes, BlocksPerBlock, Alignment> {
    using Base = pool_detail::FreeListBlockPool<BlockBytes, BlocksPerBlock, Alignment>;

public:
    using Base::allocated_blocks;
    using Base::alignment;
    using Base::block_bytes;
    using Base::blocks_per_pool;
    using Base::pool_count;

    void* allocate() { return Base::allocate_raw(); }
    void deallocate(void* block_ptr) noexcept { Base::deallocate_raw(block_ptr); }
};
