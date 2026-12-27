#pragma once

#include <algorithm>
#include <cstddef>
#include <map>
#include <string>
#include <vector>

#include "DataTypeTraits.h"

// Универсальный интерфейс вторичного индекса колонки Table + эталонная реализация
// на std::map. TableIndexBase — это шов для ЛЮБОЙ поисковой структуры (map, B+ дерево,
// хэш-таблица, ART); MapColumnIndex<T> — лишь одна конкретная реализация.
// Реализация на FastBPlusTree лежит в FastBPlusTreeIndexAdapter.h.
// Полиморфизм платится один раз на изменение/запрос строки, а не на сравнение ключей.
// Методы on_* поддерживают инкрементальное обслуживание при плотной логической
// нумерации живых строк (которую задаёт std::byte-маска AliveMask).
class TableIndexBase {
public:
    virtual ~TableIndexBase() = default;

    virtual size_t column_index() const noexcept = 0;
    virtual size_t size() const noexcept = 0;
    virtual void clear() noexcept = 0;

    virtual std::vector<size_t> find_rows(const std::string& cell_text) const = 0;
    virtual std::vector<size_t> range_rows(const std::string& lower_text,
                                           const std::string& upper_text) const = 0;

    virtual void on_row_inserted(size_t logical_row, const std::string& cell_text) = 0;
    virtual void on_row_erased(size_t logical_row) = 0;
    virtual void on_row_updated(size_t logical_row, const std::string& new_cell_text) = 0;
};

// Вторичный индекс по значениям одной колонки.
// Ключ — значение колонки T, значение — отсортированный список глобальных логических
// номеров живых строк Table (плотная нумерация, формируемая по std::byte-маске живых строк).
// Индекс можно строить целиком через Table::build_column_index<T>() или привязать
// к таблице через Table::attach_column_index<T>() для инкрементального обновления.
template <typename T, typename Compare = std::less<T>>
class MapColumnIndex {
public:
    using RowId = size_t;
    using Entry = std::pair<T, std::vector<RowId>>;

    // Низкоуровневая вставка без сдвига логических номеров (используется при ручном построении)
    void insert(const T& value, RowId row) {
        auto& rows = entries_[value];
        const auto it = std::lower_bound(rows.begin(), rows.end(), row);
        rows.insert(it, row);
        ++total_;
    }

    // Последовательное добавление при полной перестройке по живым строкам 0, 1, 2, ...
    void append(const T& value, RowId expected_row) {
        if (expected_row != row_values_.size()) {
            throw std::logic_error("MapColumnIndex::append expects the next dense logical row");
        }
        insert(value, expected_row);
        row_values_.push_back(value);
    }

    // Вставка живой строки в позицию logical_row: все последующие логические номера сдвигаются на +1
    void insert_at(RowId logical_row, const T& value) {
        if (logical_row > row_values_.size()) throw std::out_of_range("MapColumnIndex::insert_at out of range");
        shift_rows_from(logical_row, 1);
        insert(value, logical_row);
        row_values_.insert(row_values_.begin() + static_cast<std::ptrdiff_t>(logical_row), value);
    }

    bool erase(const T& value, RowId row) {
        auto it = entries_.find(value);
        if (it == entries_.end()) return false;
        auto& rows = it->second;
        const auto pos = std::lower_bound(rows.begin(), rows.end(), row);
        if (pos == rows.end() || *pos != row) return false;
        rows.erase(pos);
        --total_;
        if (rows.empty()) entries_.erase(it);
        return true;
    }

    // Логическое удаление строки: удаляем запись и сдвигаем все последующие номера на -1
    bool erase_at(RowId logical_row) {
        if (logical_row >= row_values_.size()) return false;
        const T old_value = row_values_[logical_row];
        const bool erased = erase(old_value, logical_row);
        row_values_.erase(row_values_.begin() + static_cast<std::ptrdiff_t>(logical_row));
        shift_rows_from(logical_row, -1);
        return erased;
    }

    bool update(const T& old_value, const T& new_value, RowId row) {
        if (old_value == new_value) return false;
        const auto old_rows = find(old_value);
        if (std::find(old_rows.begin(), old_rows.end(), row) == old_rows.end()) return false;
        insert(new_value, row);
        return erase(old_value, row);
    }

    // Обновление значения по логическому номеру без перестроения индекса
    bool update_at(RowId logical_row, const T& new_value) {
        if (logical_row >= row_values_.size()) return false;
        const T old_value = row_values_[logical_row];
        if (!update(old_value, new_value, logical_row)) return false;
        row_values_[logical_row] = new_value;
        return true;
    }

    // Точный поиск: все живые строки с заданным значением
    std::vector<RowId> find(const T& value) const {
        auto it = entries_.find(value);
        return (it == entries_.end()) ? std::vector<RowId>{} : it->second;
    }

    // Диапазон [lower, upper] в порядке возрастания значений и номеров строк
    std::vector<RowId> range(const T& lower, const T& upper) const {
        std::vector<RowId> result;
        if (comp_(upper, lower)) return result;
        for (auto it = entries_.lower_bound(lower); it != entries_.end() && !comp_(upper, it->first); ++it) {
            result.insert(result.end(), it->second.begin(), it->second.end());
        }
        return result;
    }

    bool contains(const T& value) const { return entries_.find(value) != entries_.end(); }
    size_t count(const T& value) const {
        auto it = entries_.find(value);
        return (it == entries_.end()) ? 0u : it->second.size();
    }
    size_t distinct_values() const noexcept { return entries_.size(); }
    size_t size() const noexcept { return total_; }
    bool empty() const noexcept { return total_ == 0; }
    size_t dense_rows() const noexcept { return row_values_.size(); }
    const T& value_at(RowId logical_row) const { return row_values_.at(logical_row); }

    void clear() noexcept {
        entries_.clear();
        row_values_.clear();
        total_ = 0;
    }

    const std::map<T, std::vector<RowId>, Compare>& entries() const noexcept { return entries_; }

private:
    void shift_rows_from(RowId from, int64_t delta) {
        for (auto& [value, rows] : entries_) {
            (void)value;
            for (RowId& row : rows) {
                if (delta > 0 && row >= from) {
                    row += static_cast<RowId>(delta);
                } else if (delta < 0 && row > from) {
                    row -= static_cast<RowId>(-delta);
                }
            }
        }
    }

    std::map<T, std::vector<RowId>, Compare> entries_;
    std::vector<T> row_values_;  // значение для каждого плотного логического номера строки
    size_t total_ = 0;
    Compare comp_{};
};

// Адаптер типизированного индекса к полиморфному интерфейсу TableIndexBase.
// Парсинг текстовой ячейки происходит один раз на изменение/запрос через
// шаблонную функцию parse_cell<T> (без switch по типам).
template <typename ValueType>
class TypedColumnIndexAdapter final : public TableIndexBase {
public:
    explicit TypedColumnIndexAdapter(size_t target_column_index) noexcept
        : column_index_(target_column_index) {}

    size_t column_index() const noexcept override { return column_index_; }
    size_t size() const noexcept override { return index_.size(); }
    void clear() noexcept override { index_.clear(); }

    std::vector<size_t> find_rows(const std::string& cell_text) const override {
        return index_.find(parse_cell<ValueType>(cell_text));
    }

    std::vector<size_t> range_rows(const std::string& lower_text,
                                   const std::string& upper_text) const override {
        return index_.range(parse_cell<ValueType>(lower_text), parse_cell<ValueType>(upper_text));
    }

    void on_row_inserted(size_t logical_row, const std::string& cell_text) override {
        const ValueType value = parse_cell<ValueType>(cell_text);
        if (logical_row == index_.dense_rows()) {
            index_.append(value, logical_row);
        } else {
            index_.insert_at(logical_row, value);
        }
    }

    void on_row_erased(size_t logical_row) override { index_.erase_at(logical_row); }

    void on_row_updated(size_t logical_row, const std::string& new_cell_text) override {
        index_.update_at(logical_row, parse_cell<ValueType>(new_cell_text));
    }

    const MapColumnIndex<ValueType>& typed_index() const noexcept { return index_; }

private:
    size_t column_index_;
    MapColumnIndex<ValueType> index_;
};
