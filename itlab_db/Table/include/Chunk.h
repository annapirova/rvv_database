#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <initializer_list>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "AliveMask.h"
#include "Column.h"
#include "DataTypeTraits.h"
#include "TextHeap.h"

// Min/max метаданные одной колонки в пределах чанка (zone map).
// Границы лежат в фиксированном буфере на стеке (без heap-аллокаций на колонку);
// сравнение идёт через типизированные методы, без switch и виртуальных вызовов.
class ColumnZoneMap {
public:
    static constexpr size_t kMaxValueBytes = 128;

    void reset(DataType column_type) {
        value_type_ = column_type;
        if (data_type_size(column_type) > kMaxValueBytes) {
            throw std::invalid_argument("ColumnZoneMap: value type is too large");
        }
        min_bytes_.fill(std::byte{0});
        max_bytes_.fill(std::byte{0});
        has_values_ = false;
    }

    DataType type() const noexcept { return value_type_; }
    bool has_values() const noexcept { return has_values_; }

    template <typename ValueType>
    void observe(const ValueType& value) {
        check_type<ValueType>();
        if constexpr (std::is_same_v<ValueType, TextRef>) {
            return;  // TEXT: переменная длина, компактная zone map не строится
        } else {
            const auto* value_bytes = reinterpret_cast<const std::byte*>(&value);
            if (!has_values_) {
                std::memcpy(min_bytes_.data(), value_bytes, sizeof(ValueType));
                std::memcpy(max_bytes_.data(), value_bytes, sizeof(ValueType));
                has_values_ = true;
                return;
            }
            const auto* current_min = reinterpret_cast<const ValueType*>(min_bytes_.data());
            const auto* current_max = reinterpret_cast<const ValueType*>(max_bytes_.data());
            if (value < *current_min) {
                std::memcpy(min_bytes_.data(), value_bytes, sizeof(ValueType));
            }
            if (*current_max < value) {
                std::memcpy(max_bytes_.data(), value_bytes, sizeof(ValueType));
            }
        }
    }

    template <typename ValueType>
    const ValueType& min_value() const {
        check_type<ValueType>();
        if (!has_values_) throw std::logic_error("Zone map has no values");
        return *reinterpret_cast<const ValueType*>(min_bytes_.data());
    }

    template <typename ValueType>
    const ValueType& max_value() const {
        check_type<ValueType>();
        if (!has_values_) throw std::logic_error("Zone map has no values");
        return *reinterpret_cast<const ValueType*>(max_bytes_.data());
    }

    template <typename ValueType>
    bool may_overlap(const ValueType& lower_bound, const ValueType& upper_bound) const {
        check_type<ValueType>();
        if constexpr (std::is_same_v<ValueType, TextRef>) {
            (void)lower_bound;
            (void)upper_bound;
            return true;  // для TEXT отсечение не выполняется, сканируем живые строки
        } else {
            if (!has_values_) return false;
            const ValueType& actual_min = min_value<ValueType>();
            const ValueType& actual_max = max_value<ValueType>();
            return !(upper_bound < actual_min || actual_max < lower_bound);
        }
    }

private:
    template <typename ValueType>
    void check_type() const {
        if (value_type_ != DataTypeOf<ValueType>::value) {
            throw std::invalid_argument("ColumnZoneMap type mismatch");
        }
    }

    DataType value_type_ = DataType::UNKNOWN;
    std::array<std::byte, kMaxValueBytes> min_bytes_{};
    std::array<std::byte, kMaxValueBytes> max_bytes_{};
    bool has_values_ = false;
};

// Чанк = горизонтальный срез таблицы до Column::MAX_ROWS физических строк.
// Все колонки чанка синхронизированы по числу записанных слотов.
// Живые строки определяются std::byte-маской; удаление не сдвигает колонки.
class Chunk {
    std::vector<Column> columns;
    AliveMask<Column::MAX_ROWS> alive_rows_;
    std::vector<ColumnZoneMap> zone_maps_;
    std::vector<TextHeap> text_heaps_;  // параллельно columns; используется только для DataType::TEXT

    void check_column_index(size_t column_index) const {
        if (column_index >= columns.size()) throw std::out_of_range("Column index out of bounds");
    }

    void reset_zone_maps() {
        zone_maps_.clear();
        zone_maps_.reserve(columns.size());
        for (const Column& column : columns) {
            zone_maps_.emplace_back();
            zone_maps_.back().reset(column.type());
        }
    }

    // text_heaps_ параллелен columns: для не-TEXT колонок куча остаётся пустой
    void sync_text_heaps() { text_heaps_.resize(columns.size()); }

public:
    Chunk() = default;
    Chunk(const Chunk&) = delete;
    Chunk& operator=(const Chunk&) = delete;
    Chunk(Chunk&& other) noexcept
        : columns(std::move(other.columns)),
          alive_rows_(std::move(other.alive_rows_)),
          zone_maps_(std::move(other.zone_maps_)),
          text_heaps_(std::move(other.text_heaps_)) {
        other.alive_rows_.clear_all();
    }
    Chunk& operator=(Chunk&& other) noexcept {
        if (this != &other) {
            columns = std::move(other.columns);
            alive_rows_ = std::move(other.alive_rows_);
            zone_maps_ = std::move(other.zone_maps_);
            text_heaps_ = std::move(other.text_heaps_);
            other.alive_rows_.clear_all();
        }
        return *this;
    }

    Chunk(std::initializer_list<DataType> schema_types) {
        for (DataType column_type : schema_types) {
            columns.emplace_back(column_type);
        }
        sync_text_heaps();
        reset_zone_maps();
    }

    Chunk(const std::vector<DataType>& schema_types) {
        for (DataType column_type : schema_types) {
            columns.emplace_back(column_type);
        }
        sync_text_heaps();
        reset_zone_maps();
    }

    size_t get_rows_count() const noexcept {
        return columns.empty() ? 0 : columns.front().get_row_count();
    }
    size_t alive_count() const noexcept { return alive_rows_.count(); }
    size_t dead_count() const noexcept { return get_rows_count() - alive_count(); }
    bool has_dead_rows() const noexcept { return dead_count() > 0; }
    bool is_full() const noexcept { return get_rows_count() >= Column::MAX_ROWS; }
    bool is_empty() const noexcept { return get_rows_count() == 0; }
    bool has_free_slot() const noexcept { return alive_rows_.find_first_unset().has_value(); }

    AliveMask<Column::MAX_ROWS>& alive_mask() noexcept { return alive_rows_; }
    const AliveMask<Column::MAX_ROWS>& alive_mask() const noexcept { return alive_rows_; }
    const std::vector<ColumnZoneMap>& zone_maps() const noexcept { return zone_maps_; }
    const ColumnZoneMap& zone_map(size_t column_index) const {
        check_column_index(column_index);
        return zone_maps_[column_index];
    }

    bool is_alive(size_t physical_row) const {
        return physical_row < get_rows_count() && alive_rows_.test(physical_row);
    }

    bool set_alive(size_t physical_row, bool is_alive_value) {
        if (physical_row >= get_rows_count()) throw std::out_of_range("Row index out of bounds");
        const bool was_alive = alive_rows_.exchange(physical_row, is_alive_value);
        if (was_alive != is_alive_value) rebuild_zone_maps();
        return was_alive;
    }

    std::vector<size_t> alive_positions() const { return alive_rows_.set_positions(); }
    std::vector<size_t> dead_positions() const {
        std::vector<size_t> dead_rows;
        for (size_t physical_row = 0; physical_row < get_rows_count(); ++physical_row) {
            if (!alive_rows_.test(physical_row)) dead_rows.push_back(physical_row);
        }
        return dead_rows;
    }

    size_t logical_to_physical(size_t logical_row) const {
        if (logical_row >= alive_count()) throw std::out_of_range("Logical row index out of bounds");
        size_t seen_alive = 0;
        for (size_t physical_row = 0; physical_row < get_rows_count(); ++physical_row) {
            if (alive_rows_.test(physical_row) && seen_alive++ == logical_row) return physical_row;
        }
        throw std::out_of_range("Logical row index out of bounds");
    }

    std::optional<size_t> physical_to_logical(size_t physical_row) const {
        if (!is_alive(physical_row)) return std::nullopt;
        std::optional<size_t> logical_row = 0;
        for (size_t row_index = 0; row_index < physical_row; ++row_index) {
            if (alive_rows_.test(row_index)) ++(*logical_row);
        }
        return logical_row;
    }

    // Добавляет строку из текстовых ячеек, переиспользуя «дыры» от удалённых строк
    size_t append_row(const std::vector<std::string>& cell_texts);

    // Добавляет строку из значений по умолчанию для типа каждой колонки
    size_t append_default_row();

    // Логическое удаление: сбрасывает бит живой строки и пересчитывает zone maps
    bool erase_row(size_t physical_row) {
        if (physical_row >= get_rows_count()) return false;
        const bool was_alive = alive_rows_.exchange(physical_row, false);
        if (was_alive) rebuild_zone_maps();
        return was_alive;
    }

    // rebuild_zone=true — пересчитать zone map сразу; false — отложить до установки alive-бита
    // (используется при переиспользовании слота удалённой строки в append_row/append_default_row)
    void set_cell_from_string(size_t physical_row, size_t column_index, const std::string& cell_text,
                              bool rebuild_zone = true);
    std::string get_cell_as_string(size_t physical_row, size_t column_index) const;
    // Прямой доступ к тексту TEXT-колонки без копирования (для фильтрации/индексов)
    std::string_view get_text_view(size_t physical_row, size_t column_index) const;
    const TextHeap& text_heap(size_t column_index) const {
        check_column_index(column_index);
        return text_heaps_[column_index];
    }

    // min/max по живым строкам конкретной колонки (zone map, O(1))
    template <typename ValueType>
    std::optional<ValueType> min(size_t column_index = 0) const {
        return boundary_from_zone<ValueType>(column_index, false);
    }
    template <typename ValueType>
    std::optional<ValueType> max(size_t column_index = 0) const {
        return boundary_from_zone<ValueType>(column_index, true);
    }

    std::optional<std::string> min_as_string(size_t column_index) const {
        return boundary_as_string(column_index, false);
    }
    std::optional<std::string> max_as_string(size_t column_index) const {
        return boundary_as_string(column_index, true);
    }

    // Быстрая проверка: может ли чанк содержать строку с значением из [lower_text, upper_text]
    bool may_contain(size_t column_index, const std::string& lower_text, const std::string& upper_text) const;

    // Пересчёт min/max (полный или только для одной колонки) и уплотнение физических слотов
    void rebuild_zone_maps();
    void rebuild_zone_map(size_t column_index);
    void compact();

    std::vector<Column>& get_columns() { return columns; }
    const std::vector<Column>& get_columns() const { return columns; }
    Column& get_column(size_t column_index) {
        check_column_index(column_index);
        return columns[column_index];
    }
    const Column& get_column(size_t column_index) const {
        check_column_index(column_index);
        return columns[column_index];
    }

    void add_column(DataType column_type) {
        columns.emplace_back(column_type);
        zone_maps_.emplace_back();
        zone_maps_.back().reset(column_type);
        text_heaps_.emplace_back();
    }
    void remove_column(size_t column_index) {
        check_column_index(column_index);
        columns.erase(columns.begin() + column_index);
        zone_maps_.erase(zone_maps_.begin() + column_index);
        text_heaps_.erase(text_heaps_.begin() + column_index);
    }
    size_t get_column_count() const noexcept { return columns.size(); }

    void allocate_column(size_t column_index, TypedColumnPools* block_pool = nullptr);
    void allocate_all_columns(TypedColumnPools* block_pool = nullptr);
    // Бэкфилл новой колонки значениями по умолчанию под существующие физические строки
    void fill_new_column_defaults(size_t column_index, size_t expected_rows);

private:
    template <typename ValueType>
    std::optional<ValueType> boundary_from_zone(size_t column_index, bool want_max) const {
        check_column_index(column_index);
        if (columns[column_index].type() != DataTypeOf<ValueType>::value) return std::nullopt;
        const ColumnZoneMap& zone = zone_maps_[column_index];
        if (!zone.has_values()) return std::nullopt;
        return want_max ? zone.max_value<ValueType>() : zone.min_value<ValueType>();
    }

    std::optional<std::string> boundary_as_string(size_t column_index, bool want_max) const {
        check_column_index(column_index);
        if (columns[column_index].type() == DataType::TEXT) {
            return std::nullopt;  // TEXT: zone map по строкам не строится
        }
        std::optional<std::string> result;
        visit_data_type(columns[column_index].type(), [&](auto value_tag) {
            using ValueType = typename decltype(value_tag)::type;
            const ColumnZoneMap& zone = zone_maps_[column_index];
            if (zone.has_values()) {
                result = format_cell(want_max ? zone.max_value<ValueType>() : zone.min_value<ValueType>());
            }
        });
        return result;
    }
};

