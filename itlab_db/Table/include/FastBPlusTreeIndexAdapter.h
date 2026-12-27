#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "ColumnIndex.h"       // TableIndexBase
#include "DataTypeTraits.h"    // parse_cell, visit_data_type
#include "FastBPlusTree.h"

// ---------------------------------------------------------------------------
// Рабочие адаптеры FastBPlusTree к универсальному интерфейсу TableIndexBase.
//
// Идея: FastBPlusTree<Key> отображает уникальный ключ в один uint64_t и не умеет
// хранить несколько строк с одним значением, поэтому ключом служит пара
// (значение_колонки, логический_номер_строки), а значением — тот же логический номер.
// Тогда:
//   find_rows(v)    = range_search[(v, 0), (v, UINT64_MAX)]
//   range_rows(a, b)= range_search[(a, 0), (b, UINT64_MAX)]  // порядок (значение, строка)
//
// Ограничения:
//   1. FastBPlusTree требует trivially copyable ключа фиксированного размера.
//      Для числовых колонок и FixedString32/64/128 ключ точный; для TEXT (переменная
//      длина) используется 64-битный хэш + точная проверка текста по row_values_,
//      поэтому find_rows устойчив к коллизиям, а range_rows для TEXT делает полный
//      проход с сортировкой (B+ дерево упорядочено по хэшу, не лексикографически).
//   2. Индекс хранит ПЛОТНЫЕ логические номера живых строк (как и AliveMask/Table).
//      При вставке/удалении в середине эти номера сдвигаются, поэтому адаптер
//      переставляет затронутые ключи дерева: O(N log N) на такую операцию.
//      Это общее ограничение плотной нумерации (см. MapColumnIndex::shift_rows_from),
//      а не дефект дерева; compact() номера не меняет и индекс не затрагивает.
//   3. FastBPlusTree::erase не ребалансирует/не сливает узлы (см. FastBPlusTree.h).
// ---------------------------------------------------------------------------

namespace fast_bplustree_index_detail {

inline constexpr uint64_t kMaxRow = std::numeric_limits<uint64_t>::max();

/// @brief Составной ключ дерева: (значение колонки, плотный логический номер строки).
template <typename ValueType>
struct FastBPlusTreeKey {
    static_assert(std::is_trivially_copyable_v<ValueType>,
                  "FastBPlusTree key must be trivially copyable");
    ValueType value{};
    uint64_t row = 0;

    friend bool operator<(const FastBPlusTreeKey& left, const FastBPlusTreeKey& right) noexcept {
        return left.value < right.value || (!(right.value < left.value) && left.row < right.row);
    }
    friend bool operator<=(const FastBPlusTreeKey& left, const FastBPlusTreeKey& right) noexcept {
        return !(right < left);
    }
    friend bool operator>(const FastBPlusTreeKey& left, const FastBPlusTreeKey& right) noexcept {
        return right < left;
    }
    friend bool operator==(const FastBPlusTreeKey& left, const FastBPlusTreeKey& right) noexcept {
        return left.value == right.value && left.row == right.row;
    }
    friend bool operator!=(const FastBPlusTreeKey& left, const FastBPlusTreeKey& right) noexcept {
        return !(left == right);
    }
};

// Ключ для TEXT: FNV-1a 64 + логический номер строки. Точность обеспечивается
// сверкой с полным текстом в row_values_ (коллизии хэша не дают ложных строк).
/// @brief Ключ дерева для TEXT: (FNV-1a 64 хэш текста, плотный логический номер строки).
struct TextHashKey {
    uint64_t hash = 0;
    uint64_t row = 0;

    friend bool operator<(const TextHashKey& left, const TextHashKey& right) noexcept {
        return left.hash < right.hash || (left.hash == right.hash && left.row < right.row);
    }
    friend bool operator<=(const TextHashKey& left, const TextHashKey& right) noexcept {
        return !(right < left);
    }
    friend bool operator>(const TextHashKey& left, const TextHashKey& right) noexcept {
        return right < left;
    }
    friend bool operator==(const TextHashKey& left, const TextHashKey& right) noexcept {
        return left.hash == right.hash && left.row == right.row;
    }
    friend bool operator!=(const TextHashKey& left, const TextHashKey& right) noexcept {
        return !(left == right);
    }
};

inline uint64_t hash_text(std::string_view text) noexcept {
    uint64_t hash = 14695981039346656037ULL;  // FNV-1a 64 offset basis
    for (unsigned char byte_value : text) {
        hash ^= static_cast<uint64_t>(byte_value);
        hash *= 1099511628211ULL;              // FNV prime
    }
    return hash;
}

}  // namespace fast_bplustree_index_detail

// Адаптер B+ дерева для колонок фиксированного типа:
// int32_t, int64_t, float, FixedString32/64/128.
/// @brief Рабочий вторичный индекс на FastBPlusTree для колонок фиксированного типа.
template <typename ValueType>
class FastBPlusTreeIndexAdapter final : public TableIndexBase {
    using Key = fast_bplustree_index_detail::FastBPlusTreeKey<ValueType>;

public:
    explicit FastBPlusTreeIndexAdapter(size_t target_column_index) noexcept
        : column_index_(target_column_index) {}

    size_t column_index() const noexcept override { return column_index_; }
    size_t size() const noexcept override { return row_values_.size(); }

    void clear() noexcept override {
        for (size_t row = 0; row < row_values_.size(); ++row) {
            tree_.erase(make_key(row_values_[row], row));
        }
        row_values_.clear();
    }

    std::vector<size_t> find_rows(const std::string& cell_text) const override {
        const ValueType value = parse_cell<ValueType>(cell_text);
        const std::vector<uint64_t> rows =
            tree_.range_search(make_key(value, 0), make_key(value, fast_bplustree_index_detail::kMaxRow));
        return std::vector<size_t>(rows.begin(), rows.end());
    }

    std::vector<size_t> range_rows(const std::string& lower_text,
                                   const std::string& upper_text) const override {
        const ValueType lower = parse_cell<ValueType>(lower_text);
        const ValueType upper = parse_cell<ValueType>(upper_text);
        if (upper < lower) return {};
        const std::vector<uint64_t> rows =
            tree_.range_search(make_key(lower, 0), make_key(upper, fast_bplustree_index_detail::kMaxRow));
        return std::vector<size_t>(rows.begin(), rows.end());
    }

    void on_row_inserted(size_t logical_row, const std::string& cell_text) override {
        if (logical_row > row_values_.size()) {
            throw std::out_of_range("FastBPlusTreeIndexAdapter::on_row_inserted out of range");
        }
        const ValueType value = parse_cell<ValueType>(cell_text);
        shift_tree_rows_up_from(logical_row);
        row_values_.insert(row_values_.begin() + static_cast<std::ptrdiff_t>(logical_row), value);
        tree_.insert(make_key(value, logical_row), logical_row);
    }

    void on_row_erased(size_t logical_row) override {
        if (logical_row >= row_values_.size()) return;
        tree_.erase(make_key(row_values_[logical_row], logical_row));
        row_values_.erase(row_values_.begin() + static_cast<std::ptrdiff_t>(logical_row));
        shift_tree_rows_down_after_erase(logical_row);
    }

    void on_row_updated(size_t logical_row, const std::string& new_cell_text) override {
        if (logical_row >= row_values_.size()) return;
        const ValueType new_value = parse_cell<ValueType>(new_cell_text);
        if (row_values_[logical_row] == new_value) return;
        tree_.erase(make_key(row_values_[logical_row], logical_row));
        row_values_[logical_row] = new_value;
        tree_.insert(make_key(new_value, logical_row), logical_row);
    }

    const FastBPlusTree<Key>& tree() const noexcept { return tree_; }

private:
    static Key make_key(const ValueType& value, size_t row) noexcept {
        return Key{value, static_cast<uint64_t>(row)};
    }

    // До вставки в row_values_: сдвигаем существующие ключи от конца к from,
    // чтобы освободить logical_row без перезаписи ещё не сдвинутых ключей.
    void shift_tree_rows_up_from(size_t from) {
        for (size_t row = row_values_.size(); row > from; --row) {
            const size_t old_row = row - 1;
            const ValueType value = row_values_[old_row];
            tree_.erase(make_key(value, old_row));
            tree_.insert(make_key(value, old_row + 1), old_row + 1);
        }
    }

    // После удаления из row_values_: индекс row хранит значение бывшей строки row + 1.
    // Сдвигаем ключи (row + 1) -> row от from вверх по свободным позициям.
    void shift_tree_rows_down_after_erase(size_t from) {
        for (size_t row = from; row < row_values_.size(); ++row) {
            const ValueType value = row_values_[row];
            tree_.erase(make_key(value, row + 1));
            tree_.insert(make_key(value, row), row);
        }
    }

    size_t column_index_;
    FastBPlusTree<Key> tree_;
    std::vector<ValueType> row_values_;  // плотный логический номер -> значение колонки
};

// Адаптер B+ дерева для DataType::TEXT (хэш-ключ + точная проверка текста).
// Не заглушка: все методы рабочие; range_rows использует полный проход с сортировкой,
// потому что дерево упорядочено по хэшу, а не по тексту.
class FastBPlusTreeTextIndexAdapter final : public TableIndexBase {
    using Key = fast_bplustree_index_detail::TextHashKey;

public:
    explicit FastBPlusTreeTextIndexAdapter(size_t target_column_index) noexcept
        : column_index_(target_column_index) {}

    size_t column_index() const noexcept override { return column_index_; }
    size_t size() const noexcept override { return row_values_.size(); }

    void clear() noexcept override {
        for (size_t row = 0; row < row_values_.size(); ++row) {
            tree_.erase(make_key(row_values_[row], row));
        }
        row_values_.clear();
    }

    std::vector<size_t> find_rows(const std::string& cell_text) const override {
        const uint64_t hash = fast_bplustree_index_detail::hash_text(cell_text);
        const std::vector<uint64_t> candidates =
            tree_.range_search(Key{hash, 0}, Key{hash, fast_bplustree_index_detail::kMaxRow});
        std::vector<size_t> rows;
        for (uint64_t row : candidates) {
            if (row < row_values_.size() && row_values_[static_cast<size_t>(row)] == cell_text) {
                rows.push_back(static_cast<size_t>(row));
            }
        }
        return rows;  // уже отсортированы по возрастанию логического номера
    }

    std::vector<size_t> range_rows(const std::string& lower_text,
                                   const std::string& upper_text) const override {
        if (upper_text < lower_text) return {};
        std::vector<std::pair<std::string, size_t>> matches;
        for (size_t row = 0; row < row_values_.size(); ++row) {
            if (!(row_values_[row] < lower_text) && !(upper_text < row_values_[row])) {
                matches.emplace_back(row_values_[row], row);
            }
        }
        std::sort(matches.begin(), matches.end());  // порядок (текст, строка), как в MapColumnIndex
        std::vector<size_t> rows;
        rows.reserve(matches.size());
        for (const auto& entry : matches) rows.push_back(entry.second);
        return rows;
    }

    void on_row_inserted(size_t logical_row, const std::string& cell_text) override {
        if (logical_row > row_values_.size()) {
            throw std::out_of_range("FastBPlusTreeTextIndexAdapter::on_row_inserted out of range");
        }
        shift_tree_rows_up_from(logical_row);
        row_values_.insert(row_values_.begin() + static_cast<std::ptrdiff_t>(logical_row), cell_text);
        tree_.insert(make_key(cell_text, logical_row), logical_row);
    }

    void on_row_erased(size_t logical_row) override {
        if (logical_row >= row_values_.size()) return;
        tree_.erase(make_key(row_values_[logical_row], logical_row));
        row_values_.erase(row_values_.begin() + static_cast<std::ptrdiff_t>(logical_row));
        shift_tree_rows_down_after_erase(logical_row);
    }

    void on_row_updated(size_t logical_row, const std::string& new_cell_text) override {
        if (logical_row >= row_values_.size()) return;
        if (row_values_[logical_row] == new_cell_text) return;
        tree_.erase(make_key(row_values_[logical_row], logical_row));
        row_values_[logical_row] = new_cell_text;
        tree_.insert(make_key(new_cell_text, logical_row), logical_row);
    }

private:
    static Key make_key(std::string_view text, size_t row) noexcept {
        return Key{fast_bplustree_index_detail::hash_text(text), static_cast<uint64_t>(row)};
    }

    void shift_tree_rows_up_from(size_t from) {
        for (size_t row = row_values_.size(); row > from; --row) {
            const size_t old_row = row - 1;
            const std::string& value = row_values_[old_row];
            tree_.erase(make_key(value, old_row));
            tree_.insert(make_key(value, old_row + 1), old_row + 1);
        }
    }

    void shift_tree_rows_down_after_erase(size_t from) {
        for (size_t row = from; row < row_values_.size(); ++row) {
            const std::string& value = row_values_[row];
            tree_.erase(make_key(value, row + 1));
            tree_.insert(make_key(value, row), row);
        }
    }

    size_t column_index_;
    FastBPlusTree<Key> tree_;
    std::vector<std::string> row_values_;  // плотный логический номер -> полный текст
};

// Фабрика по runtime-типу колонки: вызывается при attach и при load_from_file.
inline std::unique_ptr<TableIndexBase> make_fast_bplustree_index(DataType column_type,
                                                                  size_t target_column_index) {
    if (column_type == DataType::TEXT) {
        return std::make_unique<FastBPlusTreeTextIndexAdapter>(target_column_index);
    }
    std::unique_ptr<TableIndexBase> result;
    visit_data_type(column_type, [&](auto type_tag) {
        using ValueType = typename decltype(type_tag)::type;
        if constexpr (std::is_same_v<ValueType, TextRef>) {
            throw std::logic_error("make_fast_bplustree_index: TEXT must be handled before visit_data_type");
        } else {
            result = std::make_unique<FastBPlusTreeIndexAdapter<ValueType>>(target_column_index);
        }
    });
    return result;
}
