#pragma once

#include <cstddef>
#include <cstdint>
#include <tuple>
#include <type_traits>
#include <utility>

#include "DataTypeTraits.h"
#include "PoolAllocator.h"

/// @brief Набор выровненных пулов блоков колонок Table без виртуального базового класса.
/// @details Tuple пулов порождается из SupportedValueTypes; Blocks выделяются лениво при acquire().
class TypedColumnPools {
    template <typename ValueType>
    using PoolFor = AlignedBlockPool<sizeof(ValueType) * kColumnCapacity, 16, kColumnAlignment>;

    template <typename ValueTypesTuple>
    struct PoolsTuple;

    template <typename... ValueTypes>
    struct PoolsTuple<std::tuple<ValueTypes...>> {
        using type = std::tuple<PoolFor<ValueTypes>...>;
    };

    using Pools = typename PoolsTuple<SupportedValueTypes>::type;
    Pools pools_{};

    template <size_t TypeIndex>
    auto& pool_by_index() noexcept {
        return std::get<TypeIndex>(pools_);
    }

    template <size_t TypeIndex>
    const auto& pool_by_index() const noexcept {
        return std::get<TypeIndex>(pools_);
    }

public:
    TypedColumnPools() = default;
    ~TypedColumnPools() = default;
    TypedColumnPools(const TypedColumnPools&) = delete;
    TypedColumnPools& operator=(const TypedColumnPools&) = delete;
    TypedColumnPools(TypedColumnPools&&) = delete;
    TypedColumnPools& operator=(TypedColumnPools&&) = delete;

    void* acquire(DataType column_type) {
        void* allocated_block = nullptr;
        visit_data_type(column_type, [&](auto type_tag) {
            using ValueType = typename decltype(type_tag)::type;
            constexpr size_t kTypeIndex = static_cast<size_t>(DataTypeOf<ValueType>::value) - 1;
            allocated_block = pool_by_index<kTypeIndex>().allocate();
        });
        return allocated_block;
    }

    void release(DataType column_type, void* block) noexcept {
        if (block == nullptr) return;
        visit_data_type(column_type, [&](auto type_tag) {
            using ValueType = typename decltype(type_tag)::type;
            constexpr size_t kTypeIndex = static_cast<size_t>(DataTypeOf<ValueType>::value) - 1;
            pool_by_index<kTypeIndex>().deallocate(block);
        });
    }

    size_t allocated_blocks() const noexcept {
        return std::apply(
            [](const auto&... pools) noexcept { return (pools.allocated_blocks() + ... + size_t{0}); },
            pools_);
    }
};
