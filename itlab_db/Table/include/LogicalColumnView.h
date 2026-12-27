#pragma once
#include "Chunk.h"
#include <utility>

// Логическое представление одной колонки поверх всех чанков таблицы.
// Индексация идёт по ЛОГИЧЕСКИМ живым строкам (плотный порядок, задаваемый
// std::byte-маской каждого чанка), а не по физическим слотам.
class LogicalColumnView {
    std::vector<Chunk>& chunks_;
    size_t column_index_;
    DataType type_;

    // Преобразование глобального логического номера живой строки в (chunk_id, physical_row)
    std::pair<size_t, size_t> locate(size_t global_logical_row) const {
        for (size_t chunk_id = 0; chunk_id < chunks_.size(); ++chunk_id) {
            const size_t alive_in_chunk = chunks_[chunk_id].alive_count();
            if (global_logical_row < alive_in_chunk) {
                return {chunk_id, chunks_[chunk_id].logical_to_physical(global_logical_row)};
            }
            global_logical_row -= alive_in_chunk;
        }
        throw std::out_of_range("Global logical row id is out of range!");
    }

public:
    LogicalColumnView(std::vector<Chunk>& chunks, size_t column_index, DataType column_type)
        : chunks_(chunks), column_index_(column_index), type_(column_type) {
    }

    template <typename ValueType>
    const ValueType& get(size_t global_logical_row) const {
        const auto [chunk_id, physical_row] = locate(global_logical_row);
        return chunks_.at(chunk_id).get_column(column_index_).get<ValueType>(physical_row);
    }

    template <typename ValueType>
    void set(size_t global_logical_row, const ValueType& value) {
        const auto [chunk_id, physical_row] = locate(global_logical_row);
        chunks_.at(chunk_id).get_column(column_index_).set<ValueType>(physical_row, value);
        chunks_.at(chunk_id).rebuild_zone_maps();
    }

    // Добавляет значение в первый чанк со свободным слотом и поднимает бит в маске.
    // Если слот новый, все колонки чанка синхронно получают строку по умолчанию.
    template <typename ValueType>
    size_t append(const ValueType& value) {
        size_t logical_rows_before = 0;
        for (Chunk& chunk : chunks_) {
            const std::optional<size_t> free_slot = chunk.alive_mask().find_first_unset();
            if (free_slot.has_value()) {
                const size_t physical_row = *free_slot;
                Column& column = chunk.get_column(column_index_);
                if (physical_row == chunk.get_rows_count()) {
                    chunk.append_default_row();
                }
                column.set<ValueType>(physical_row, value);
                // Поднимаем бит живой строки и пересчитываем zone maps.
                // На новом слоте бит уже поднят append_default_row() (он не вызывает observe()
                // для записанных значений), на переиспользуемом — set_alive() поднимает его сам;
                // в обоих случаях явный rebuild гарантирует свежесть zone map для нового значения.
                chunk.set_alive(physical_row, true);
                chunk.rebuild_zone_maps();
                return logical_rows_before + *chunk.physical_to_logical(physical_row);
            }
            logical_rows_before += chunk.alive_count();
        }
        throw std::out_of_range("LogicalColumn is full!");
    }

    // Быстрый последовательный проход по живым строкам: один проход по маскам чанков,
    // без повторного поиска (chunk_id, physical_row) для каждой строки.
    template <typename ValueType, typename Consumer>
    void for_each(Consumer&& consumer) const {
        for (const Chunk& chunk : chunks_) {
            const Column& column = chunk.get_column(column_index_);
            for (const size_t physical_row : chunk.alive_positions()) {
                consumer(column.get<ValueType>(physical_row));
            }
        }
    }

    template <typename ValueType>
    std::pair<const ValueType*, size_t> get_chunk_data(size_t chunk_id) const {
        const Column& column = chunks_.at(chunk_id).get_column(column_index_);
        return std::make_pair(column.getDataT<ValueType>(), column.get_row_count());
    }

    size_t total_rows() const noexcept {
        size_t total = 0;
        for (const Chunk& chunk : chunks_) total += chunk.get_rows_count();
        return total;
    }

    size_t alive_rows() const noexcept {
        size_t total = 0;
        for (const Chunk& chunk : chunks_) total += chunk.alive_count();
        return total;
    }

    DataType type() const noexcept { return type_; }
    size_t column_index() const noexcept { return column_index_; }
    bool is_empty() const noexcept { return alive_rows() == 0; }
    bool is_full() const noexcept { return chunks_.empty() || chunks_.back().is_full(); }
};
