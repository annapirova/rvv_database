#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "AliveMask.h"
#include "Chunk.h"
#include "Column.h"
#include "ColumnBlockPool.h"
#include "ColumnIndex.h"
#include "DataTypeTraits.h"
#include "FixedString.h"
#include "LogicalColumnView.h"

// Колоночная таблица: схема (имена + типы колонок), набор чанков до MAX_ROWS строк
// и пул выровненных блоков памяти для колонок.
// Живость строк задаётся std::byte-маской в каждом Chunk; удаление логическое,
// новая вставка переиспользует освободившиеся слоты.
class Table {
    struct AttachedIndex {
        size_t column_index;
        std::unique_ptr<TableIndexBase> index;
        // Фабрика сохраняется, чтобы привязки индексов переживали load_from_file
        std::function<std::unique_ptr<TableIndexBase>(size_t)> factory;
    };

    std::string table_name_;
    std::vector<std::string> column_names_;
    std::vector<DataType> column_types_;
    // Пул объявлен ДО chunks_: при разрушении Table чанки освобождают блоки
    // в ещё живой пул. unique_ptr позволяет перемещать Table без смены адреса пула
    // (Column хранит невладеющий указатель на него).
    std::unique_ptr<TypedColumnPools> column_pool_;
    std::vector<Chunk> chunks_;
    std::vector<AttachedIndex> attached_indexes_;

    void create_new_chunk();
    void check_column_index(size_t column_index) const;
    std::pair<size_t, size_t> locate_physical_row(size_t global_physical_row) const;
    void set_physical_cell(size_t global_physical_row, size_t column_index, const std::string& cell_text);
    std::string get_physical_cell(size_t global_physical_row, size_t column_index) const;

    std::string get_logical_cell_text(size_t logical_row, size_t column_index) const;

public:
    explicit Table(std::string name)
        : table_name_(std::move(name)), column_pool_(std::make_unique<TypedColumnPools>()) {}
    Table(const Table&) = delete;
    Table& operator=(const Table&) = delete;
    Table(Table&& other) noexcept;
    Table& operator=(Table&& other) noexcept;

    void clear() noexcept;

    void add_column(const std::string& column_name, DataType column_type);
    void remove_column(const std::string& column_name);

    static DataType parse_type(const std::string& type_name);
    static std::string type_to_string(DataType column_type);

    // Загрузка канонического колоночного формата save_to_file или legacy-псевдо-CSV
    void load_from_file(const std::string& filename);
    // Выгрузка живых строк в канонический колоночный формат
    void save_to_file(const std::string& filename) const;

    int get_column_index(const std::string& column_name) const noexcept;

    Column& get_column(size_t chunk_id, size_t column_id) {
        return chunks_.at(chunk_id).get_column(column_id);
    }
    const Column& get_column(size_t chunk_id, size_t column_id) const {
        return chunks_.at(chunk_id).get_column(column_id);
    }

    size_t total_rows() const noexcept {
        size_t total_physical_rows = 0;
        for (const Chunk& chunk : chunks_) total_physical_rows += chunk.get_rows_count();
        return total_physical_rows;
    }

    size_t alive_row_count() const noexcept {
        size_t total_alive_rows = 0;
        for (const Chunk& chunk : chunks_) total_alive_rows += chunk.alive_count();
        return total_alive_rows;
    }

    std::pair<size_t, size_t> locate_logical_row(size_t logical_row) const;
    size_t append_row(const std::vector<std::string>& cell_texts);
    bool erase_row(size_t logical_row);
    void set_cell(size_t logical_row, size_t column_index, const std::string& cell_text);
    std::string get_cell(size_t logical_row, size_t column_index) const;
    // Доступ к TEXT-значению без копирования (только для DataType::TEXT)
    std::string_view get_text_view(size_t logical_row, size_t column_index) const;
    void compact();

    // min/max по всем живым строкам конкретной колонки (агрегация zone maps чанков).
    // Если ValueType не совпадает с типом колонки, возвращается std::nullopt.
    template <typename ValueType>
    std::optional<ValueType> min(size_t column_index) const {
        check_column_index(column_index);
        if (DataTypeOf<ValueType>::value != column_types_[column_index]) return std::nullopt;
        std::optional<ValueType> global_min;
        for (const Chunk& chunk : chunks_) {
            const std::optional<ValueType> chunk_min = chunk.min<ValueType>(column_index);
            if (!chunk_min.has_value()) continue;
            if (!global_min.has_value() || *chunk_min < *global_min) global_min = chunk_min;
        }
        return global_min;
    }

    template <typename ValueType>
    std::optional<ValueType> max(size_t column_index) const {
        check_column_index(column_index);
        if (DataTypeOf<ValueType>::value != column_types_[column_index]) return std::nullopt;
        std::optional<ValueType> global_max;
        for (const Chunk& chunk : chunks_) {
            const std::optional<ValueType> chunk_max = chunk.max<ValueType>(column_index);
            if (!chunk_max.has_value()) continue;
            if (!global_max.has_value() || *global_max < *chunk_max) global_max = chunk_max;
        }
        return global_max;
    }

    std::optional<std::string> min_as_string(size_t column_index) const;
    std::optional<std::string> max_as_string(size_t column_index) const;

    // Выборка живых логических строк с значением колонки в [lower_text, upper_text].
    // Чанки, отсечённые по zone map (min/max), не сканируются вообще.
    std::vector<size_t> filter_range(size_t column_index, const std::string& lower_text,
                                     const std::string& upper_text) const;

    // Полное построение автономного индекса на std::map по живым строкам (через std::byte-маску)
    template <typename ValueType>
    MapColumnIndex<ValueType> build_column_index(size_t column_index) const {
        MapColumnIndex<ValueType> index_data;
        rebuild_column_index(index_data, column_index);
        return index_data;
    }

    template <typename ValueType>
    void rebuild_column_index(MapColumnIndex<ValueType>& index_data, size_t column_index) const {
        check_column_index(column_index);
        index_data.clear();
        size_t logical_row = 0;
        for (const Chunk& chunk : chunks_) {
            const Column& target_column = chunk.get_column(column_index);
            for (size_t physical_row : chunk.alive_positions()) {
                index_data.append(target_column.get<ValueType>(physical_row), logical_row++);
            }
        }
    }

    // Универсальная привязка ЛЮБОЙ реализации TableIndexBase (std::map, FastBPlusTree,
    // хэш-таблица, ART). factory воссоздаёт индекс того же типа после load_from_file.
    // Возвращает слот привязанного индекса для запросов find_by_index / range_by_index.
    size_t attach_index(size_t column_index,
                        std::unique_ptr<TableIndexBase> index,
                        std::function<std::unique_ptr<TableIndexBase>(size_t)> factory);

    template <typename IndexType>
    size_t attach_index(size_t column_index) {
        const auto create_index = [](size_t target_column) -> std::unique_ptr<TableIndexBase> {
            return std::make_unique<IndexType>(target_column);
        };
        return attach_index(column_index, create_index(column_index), create_index);
    }

    // Привязка эталонного индекса на std::map для колонки типа ValueType.
    // Дальнейшие append_row/erase_row/set_cell обновляют его инкрементально.
    template <typename ValueType>
    size_t attach_column_index(size_t column_index) {
        return attach_index<TypedColumnIndexAdapter<ValueType>>(column_index);
    }

    // Привязка индекса на FastBPlusTree к колонке любого типа (включая TEXT).
    // Реализация и ограничения — в FastBPlusTreeIndexAdapter.h.
    size_t attach_fast_bplustree_index(size_t column_index);

    size_t attached_index_count() const noexcept { return attached_indexes_.size(); }
    size_t attached_index_column(size_t index_slot) const { return attached_indexes_.at(index_slot).column_index; }
    size_t attached_index_size(size_t index_slot) const { return attached_indexes_.at(index_slot).index->size(); }
    void detach_column_index(size_t index_slot);
    void rebuild_attached_indexes();
    void rebuild_attached_index(size_t index_slot);
    std::vector<size_t> find_by_index(size_t index_slot, const std::string& cell_text) const;
    std::vector<size_t> range_by_index(size_t index_slot, const std::string& lower_text,
                                       const std::string& upper_text) const;

    template <typename ValueType>
    LogicalColumnView at(size_t column_id) {
        check_column_index(column_id);
        return LogicalColumnView(chunks_, column_id, column_types_[column_id]);
    }

    std::vector<Chunk>& get_chunks() { return chunks_; }
    const std::vector<Chunk>& get_chunks() const { return chunks_; }
    std::vector<std::string>& get_column_names() { return column_names_; }
    const std::vector<std::string>& get_column_names() const { return column_names_; }
    std::vector<DataType>& get_column_types() { return column_types_; }
    const std::vector<DataType>& get_column_types() const { return column_types_; }
    size_t get_chunk_size() const noexcept { return chunks_.size(); }
    std::string& get_name() { return table_name_; }
    const std::string& get_name() const { return table_name_; }
    const TypedColumnPools& column_pools() const noexcept { return *column_pool_; }
};
