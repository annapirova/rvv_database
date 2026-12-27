#include "../include/Table.h"
#include "../include/FastBPlusTreeIndexAdapter.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <stdexcept>

namespace {

constexpr const char* kCanonicalHeader = "#InMemoryDB.Table v1";

std::string trim(const std::string& text) {
    size_t begin = 0;
    size_t end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin]))) ++begin;
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) --end;
    return text.substr(begin, end - begin);
}

size_t parse_size_t(const std::string& text, const char* what) {
    try {
        size_t pos = 0;
        const size_t value = std::stoull(text, &pos);
        if (trim(text.substr(pos)) != "") {
            throw std::invalid_argument("trailing characters");
        }
        return value;
    } catch (const std::exception&) {
        throw std::runtime_error(std::string("Invalid ") + what + ": '" + text + "'");
    }
}

// Разделитель ';' без кавычек (для заголовков legacy-формата)
std::vector<std::string> split_plain(const std::string& line) {
    std::string clean = line;
    if (!clean.empty() && clean.back() == '\r') clean.pop_back();
    std::vector<std::string> parts;
    std::string part;
    for (char c : clean) {
        if (c == ';') {
            parts.push_back(trim(part));
            part.clear();
        } else {
            part += c;
        }
    }
    if (!part.empty() || !clean.empty()) {
        parts.push_back(trim(part));
    }
    if (!clean.empty() && clean.back() == ';' && !parts.empty() && parts.back().empty()) {
        parts.pop_back();
    }
    return parts;
}

// CSV-строка с кавычками: ";" внутри значения, "" как экранированная кавычка
std::vector<std::string> split_csv_line(const std::string& line) {
    std::vector<std::string> cells;
    std::string cell;
    bool in_quotes = false;
    for (size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (in_quotes) {
            if (c == '"') {
                if (i + 1 < line.size() && line[i + 1] == '"') {
                    cell += '"';
                    ++i;
                } else {
                    in_quotes = false;
                }
            } else {
                cell += c;
            }
        } else if (c == '"' && cell.empty()) {
            in_quotes = true;
        } else if (c == ';') {
            cells.push_back(cell);
            cell.clear();
        } else {
            cell += c;
        }
    }
    if (in_quotes) throw std::runtime_error("Unterminated quoted CSV cell");
    if (!cell.empty() && cell.back() == '\r') cell.pop_back();
    cells.push_back(cell);
    return cells;
}

std::string quote_csv_cell(const std::string& cell) {
    const bool needs_quotes = cell.empty() ||
        cell.find_first_of(";\n\r\"") != std::string::npos ||
        (!cell.empty() && (cell.front() == ' ' || cell.back() == ' '));
    if (!needs_quotes) return cell;
    std::string out = "\"";
    for (char c : cell) {
        out += c;
        if (c == '"') out += '"';
    }
    out += '"';
    return out;
}

std::string join_header(const std::vector<std::string>& fields) {
    std::string out;
    for (size_t i = 0; i < fields.size(); ++i) {
        if (i != 0) out += ';';
        out += fields[i];
    }
    return out;
}

// Потоковое чтение ровно token_count CSV-ячеек колонки.
// Разделитель — ';' или перевод строки; пустая ячейка кодируется как "".
// Поддерживает и построчные, и колоночные значения (legacy + канонический формат).
std::vector<std::string> read_csv_tokens(std::istream& input, size_t token_count, const std::string& context) {
    std::vector<std::string> tokens;
    tokens.reserve(std::min<size_t>(token_count, Column::MAX_ROWS));
    std::string current;
    bool in_quotes = false;
    bool has_token = false;
    char ch = '\0';

    while (tokens.size() < token_count && input.get(ch)) {
        if (in_quotes) {
            if (ch == '"') {
                if (input.peek() == '"') {
                    input.get(ch);
                    current += '"';
                } else {
                    in_quotes = false;
                }
            } else {
                current += ch;
            }
            continue;
        }
        if (ch == '"' && !has_token) {
            in_quotes = true;
            has_token = true;
        } else if (ch == ';') {
            tokens.push_back(std::move(current));
            current.clear();
            has_token = false;
        } else if (ch == '\n' || ch == '\r') {
            if (has_token) {
                tokens.push_back(std::move(current));
                current.clear();
                has_token = false;
            }
        } else if (ch != ' ' && ch != '\t' && ch != '\r') {
            current += ch;
            has_token = true;
        }
    }
    if (in_quotes) throw std::runtime_error(context + ": unterminated quoted CSV cell");
    if (has_token && tokens.size() < token_count) tokens.push_back(std::move(current));
    if (tokens.size() < token_count) {
        throw std::runtime_error(context + ": expected " + std::to_string(token_count) +
                                 " values, got " + std::to_string(tokens.size()));
    }
    return tokens;
}

// Создаёт чанки под num_rows физических строк и помечает все строки живыми
void prepare_chunks(Table& table, size_t num_rows, TypedColumnPools& column_pool) {
    const size_t chunk_count = (num_rows + Column::MAX_ROWS - 1) / Column::MAX_ROWS;
    for (size_t chunk_id = 0; chunk_id < chunk_count; ++chunk_id) {
        table.get_chunks().emplace_back(table.get_column_types());
        Chunk& chunk = table.get_chunks().back();
        chunk.allocate_all_columns(&column_pool);
        const size_t rows_in_chunk = std::min(Column::MAX_ROWS, num_rows - chunk_id * Column::MAX_ROWS);
        for (size_t row_index = 0; row_index < rows_in_chunk; ++row_index) {
            chunk.append_default_row();
        }
    }
}

void load_column_values(Table& table, std::istream& input, size_t num_rows,
                        size_t column_index, const std::string& context) {
    const auto tokens = read_csv_tokens(input, num_rows, context);
    for (size_t row_index = 0; row_index < num_rows; ++row_index) {
        const size_t chunk_id = row_index / Column::MAX_ROWS;
        const size_t row_in_chunk = row_index % Column::MAX_ROWS;
        try {
            table.get_chunks()[chunk_id].set_cell_from_string(row_in_chunk, column_index, tokens[row_index]);
        } catch (const std::exception& error) {
            throw std::runtime_error(context + ", row " + std::to_string(row_index) + ": " + error.what());
        }
    }
}

void load_canonical(Table& table, std::ifstream& file, TypedColumnPools& column_pool) {
    std::string line;
    auto require_line = [&](const char* what) -> std::string {
        if (!std::getline(file, line)) {
            throw std::runtime_error(std::string("Unexpected end of file while reading ") + what);
        }
        if (!line.empty() && line.back() == '\r') line.pop_back();
        return line;
    };

    table.get_name() = require_line("table name");
    const size_t num_columns = parse_size_t(require_line("column count"), "column count");
    const auto names = split_csv_line(require_line("column names"));
    const auto types = split_csv_line(require_line("column types"));
    if (names.size() != num_columns || types.size() != num_columns) {
        throw std::runtime_error("Column count does not match header");
    }
    for (size_t column_index = 0; column_index < num_columns; ++column_index) {
        table.get_column_names().push_back(names[column_index]);
        table.get_column_types().push_back(Table::parse_type(types[column_index]));
    }

    const size_t num_rows = parse_size_t(require_line("row count"), "row count");
    prepare_chunks(table, num_rows, column_pool);
    for (size_t column_index = 0; column_index < num_columns; ++column_index) {
        const std::string context = "Column '" + names[column_index] + "'";
        load_column_values(table, file, num_rows, column_index, context);
    }
}

// Legacy-формат: 1-я строка = число колонок, затем имена, типы, число строк,
// затем для КАЖДОЙ колонки ровно num_rows значений, разделённых ';' или переводами строк.
void load_legacy(Table& table, std::ifstream& file, const std::string& first_line,
                 TypedColumnPools& column_pool) {
    const size_t num_columns = parse_size_t(first_line, "column count");
    std::string line;
    auto require_line = [&](const char* what) -> std::string {
        if (!std::getline(file, line)) {
            throw std::runtime_error(std::string("Unexpected end of file while reading ") + what);
        }
        return line;
    };

    const auto names = split_plain(require_line("column names"));
    const auto types = split_plain(require_line("column types"));
    if (names.size() < num_columns || types.size() < num_columns) {
        throw std::runtime_error("Legacy header has fewer columns than declared");
    }
    for (size_t column_index = 0; column_index < num_columns; ++column_index) {
        table.get_column_names().push_back(names[column_index]);
        table.get_column_types().push_back(Table::parse_type(types[column_index]));
    }

    const size_t num_rows = parse_size_t(require_line("row count"), "row count");
    prepare_chunks(table, num_rows, column_pool);
    for (size_t column_index = 0; column_index < num_columns; ++column_index) {
        const std::string context = "Column '" + names[column_index] + "'";
        load_column_values(table, file, num_rows, column_index, context);
    }
}

}  // namespace

void Table::create_new_chunk() {
    Chunk new_chunk(column_types_);
    new_chunk.allocate_all_columns(column_pool_.get());
    chunks_.push_back(std::move(new_chunk));
}

Table::Table(Table&& other) noexcept
    : table_name_(std::move(other.table_name_)),
      column_names_(std::move(other.column_names_)),
      column_types_(std::move(other.column_types_)),
      column_pool_(std::move(other.column_pool_)),
      chunks_(std::move(other.chunks_)),
      attached_indexes_(std::move(other.attached_indexes_)) {
}

Table& Table::operator=(Table&& other) noexcept {
    if (this != &other) {
        table_name_ = std::move(other.table_name_);
        column_names_ = std::move(other.column_names_);
        column_types_ = std::move(other.column_types_);
        attached_indexes_ = std::move(other.attached_indexes_);
        // Сначала освобождаем старые чанки (они возвращают блоки в старый пул),
        // затем заменяем пул и переносим новые чанки.
        chunks_.clear();
        column_pool_ = std::move(other.column_pool_);
        chunks_ = std::move(other.chunks_);
    }
    return *this;
}

void Table::clear() noexcept {
    chunks_.clear();
    column_names_.clear();
    column_types_.clear();
    attached_indexes_.clear();
}

void Table::check_column_index(size_t column_index) const {
    if (column_index >= column_types_.size()) {
        throw std::out_of_range("Column index out of bounds: " + std::to_string(column_index));
    }
}

void Table::add_column(const std::string& column_name, DataType column_type) {
    if (get_column_index(column_name) != -1) {
        throw std::invalid_argument("Duplicate column name: " + column_name);
    }
    if (column_type == DataType::UNKNOWN) {
        throw std::invalid_argument("Cannot add column with UNKNOWN type");
    }
    column_names_.push_back(column_name);
    column_types_.push_back(column_type);
    const size_t new_column_index = column_types_.size() - 1;
    for (Chunk& chunk : chunks_) {
        chunk.add_column(column_type);
        chunk.allocate_column(new_column_index, column_pool_.get());
        chunk.fill_new_column_defaults(new_column_index, chunk.get_rows_count());
    }
}

void Table::remove_column(const std::string& column_name) {
    const int column_index_signed = get_column_index(column_name);
    if (column_index_signed == -1) throw std::invalid_argument("Column not found: " + column_name);
    const size_t removed_column_index = static_cast<size_t>(column_index_signed);
    column_names_.erase(column_names_.begin() + column_index_signed);
    column_types_.erase(column_types_.begin() + column_index_signed);
    for (Chunk& chunk : chunks_) {
        chunk.remove_column(removed_column_index);
    }

    // Индексы на удалённой колонке отсоединяем, у остальных сдвигаем номер колонки
    std::vector<AttachedIndex> remaining;
    remaining.reserve(attached_indexes_.size());
    for (auto& attached : attached_indexes_) {
        if (attached.column_index == removed_column_index) continue;
        if (attached.column_index > removed_column_index) --attached.column_index;
        remaining.push_back(std::move(attached));
    }
    attached_indexes_ = std::move(remaining);
}

DataType Table::parse_type(const std::string& type_name) {
    return parse_data_type(type_name);
}

std::string Table::type_to_string(DataType column_type) {
    return data_type_name(column_type);
}

int Table::get_column_index(const std::string& column_name) const noexcept {
    for (size_t column_index = 0; column_index < column_names_.size(); ++column_index) {
        if (column_names_[column_index] == column_name) return static_cast<int>(column_index);
    }
    return -1;
}

std::pair<size_t, size_t> Table::locate_physical_row(size_t physical_row) const {
    if (physical_row >= total_rows()) throw std::out_of_range("Physical row index out of bounds");
    size_t chunk_id = 0;
    while (chunk_id < chunks_.size() && physical_row >= chunks_[chunk_id].get_rows_count()) {
        physical_row -= chunks_[chunk_id].get_rows_count();
        ++chunk_id;
    }
    if (chunk_id >= chunks_.size()) throw std::out_of_range("Physical row index out of bounds");
    return {chunk_id, physical_row};
}

std::pair<size_t, size_t> Table::locate_logical_row(size_t logical_row) const {
    for (size_t chunk_id = 0; chunk_id < chunks_.size(); ++chunk_id) {
        const size_t alive = chunks_[chunk_id].alive_count();
        if (logical_row < alive) {
            return {chunk_id, chunks_[chunk_id].logical_to_physical(logical_row)};
        }
        logical_row -= alive;
    }
    throw std::out_of_range("Logical row index out of bounds");
}

void Table::set_physical_cell(size_t physical_row, size_t column_index, const std::string& cell_text) {
    check_column_index(column_index);
    const auto [chunk_id, row_in_chunk] = locate_physical_row(physical_row);
    chunks_[chunk_id].set_cell_from_string(row_in_chunk, column_index, cell_text);
}

std::string Table::get_physical_cell(size_t physical_row, size_t column_index) const {
    check_column_index(column_index);
    const auto [chunk_id, row_in_chunk] = locate_physical_row(physical_row);
    return chunks_[chunk_id].get_cell_as_string(row_in_chunk, column_index);
}

std::string Table::get_logical_cell_text(size_t logical_row, size_t column_index) const {
    const auto [chunk_id, physical_row] = locate_logical_row(logical_row);
    return chunks_[chunk_id].get_cell_as_string(physical_row, column_index);
}

size_t Table::append_row(const std::vector<std::string>& cell_texts) {
    if (cell_texts.size() != column_types_.size()) {
        throw std::invalid_argument("append_row: cell count does not match schema");
    }
    size_t logical_row = 0;
    for (Chunk& chunk : chunks_) {
        if (chunk.has_free_slot()) {
            const size_t physical_row = chunk.append_row(cell_texts);
            logical_row += *chunk.physical_to_logical(physical_row);
            for (const AttachedIndex& attached : attached_indexes_) {
                attached.index->on_row_inserted(logical_row, cell_texts[attached.column_index]);
            }
            return logical_row;
        }
        logical_row += chunk.alive_count();
    }
    create_new_chunk();
    chunks_.back().append_row(cell_texts);
    for (const AttachedIndex& attached : attached_indexes_) {
        attached.index->on_row_inserted(logical_row, cell_texts[attached.column_index]);
    }
    return logical_row;
}

bool Table::erase_row(size_t logical_row) {
    try {
        const auto [chunk_id, physical_row] = locate_logical_row(logical_row);
        if (!chunks_[chunk_id].erase_row(physical_row)) return false;
        for (const AttachedIndex& attached : attached_indexes_) {
            attached.index->on_row_erased(logical_row);
        }
        return true;
    } catch (const std::out_of_range&) {
        return false;
    }
}

void Table::set_cell(size_t logical_row, size_t column_index, const std::string& cell_text) {
    check_column_index(column_index);
    const auto [chunk_id, physical_row] = locate_logical_row(logical_row);
    chunks_[chunk_id].set_cell_from_string(physical_row, column_index, cell_text);
    for (const AttachedIndex& attached : attached_indexes_) {
        if (attached.column_index == column_index) {
            attached.index->on_row_updated(logical_row, cell_text);
        }
    }
}

std::string Table::get_cell(size_t logical_row, size_t column_index) const {
    const auto [chunk_id, physical_row] = locate_logical_row(logical_row);
    return chunks_[chunk_id].get_cell_as_string(physical_row, column_index);
}

std::string_view Table::get_text_view(size_t logical_row, size_t column_index) const {
    check_column_index(column_index);
    const auto [chunk_id, physical_row] = locate_logical_row(logical_row);
    return chunks_[chunk_id].get_text_view(physical_row, column_index);
}

void Table::compact() {
    for (Chunk& chunk : chunks_) {
        chunk.compact();
    }
    // Логическая нумерация не меняется — привязанные индексы остаются валидными
}

std::optional<std::string> Table::min_as_string(size_t column_index) const {
    check_column_index(column_index);
    std::optional<std::string> result;
    visit_data_type(column_types_[column_index], [&](auto type_tag) {
        using ValueType = typename decltype(type_tag)::type;
        const auto value = min<ValueType>(column_index);
        if (value.has_value()) result = format_cell(*value);
    });
    return result;
}

std::optional<std::string> Table::max_as_string(size_t column_index) const {
    check_column_index(column_index);
    std::optional<std::string> result;
    visit_data_type(column_types_[column_index], [&](auto type_tag) {
        using ValueType = typename decltype(type_tag)::type;
        const auto value = max<ValueType>(column_index);
        if (value.has_value()) result = format_cell(*value);
    });
    return result;
}

std::vector<size_t> Table::filter_range(size_t column_index, const std::string& lower_text,
                                        const std::string& upper_text) const {
    check_column_index(column_index);
    std::vector<size_t> matching_rows;
    visit_data_type(column_types_[column_index], [&](auto type_tag) {
        using ValueType = typename decltype(type_tag)::type;
        if constexpr (std::is_same_v<ValueType, TextRef>) {
            const std::string_view lower = lower_text;
            const std::string_view upper = upper_text;
            if (upper < lower) return;  // пустой диапазон
            // TEXT: zone map по строкам не строится, сканируем живые строки чанков
            size_t logical_row = 0;
            for (const Chunk& chunk : chunks_) {
                for (const size_t physical_row : chunk.alive_positions()) {
                    const std::string_view value = chunk.get_text_view(physical_row, column_index);
                    if (!(value < lower) && !(upper < value)) {
                        matching_rows.push_back(logical_row);
                    }
                    ++logical_row;
                }
            }
            return;
        }
        const ValueType lower = parse_cell<ValueType>(lower_text);
        const ValueType upper = parse_cell<ValueType>(upper_text);
        if (upper < lower) return;  // пустой диапазон

        size_t logical_row = 0;
        for (const Chunk& chunk : chunks_) {
            const size_t alive = chunk.alive_count();
            const ColumnZoneMap& zone = chunk.zone_map(column_index);
            if (!zone.may_overlap(lower, upper)) {
                logical_row += alive;  // predicate pushdown: чанк не сканируется
                continue;
            }
            const Column& column = chunk.get_column(column_index);
            for (const size_t physical_row : chunk.alive_positions()) {
                const ValueType& value = column.get<ValueType>(physical_row);
                if (!(value < lower) && !(upper < value)) {
                    matching_rows.push_back(logical_row);
                }
                ++logical_row;
            }
        }
    });
    return matching_rows;
}

size_t Table::attach_index(size_t column_index,
                          std::unique_ptr<TableIndexBase> index,
                          std::function<std::unique_ptr<TableIndexBase>(size_t)> factory) {
    check_column_index(column_index);
    if (!index || !factory) {
        throw std::invalid_argument("attach_index: index and factory must be non-null");
    }
    attached_indexes_.push_back({column_index, std::move(index), std::move(factory)});
    const size_t slot = attached_indexes_.size() - 1;
    rebuild_attached_index(slot);
    return slot;
}

size_t Table::attach_fast_bplustree_index(size_t column_index) {
    check_column_index(column_index);
    const DataType column_type = column_types_[column_index];
    const auto create_index = [column_type](size_t target_column) -> std::unique_ptr<TableIndexBase> {
        return make_fast_bplustree_index(column_type, target_column);
    };
    return attach_index(column_index, create_index(column_index), create_index);
}

void Table::detach_column_index(size_t index_slot) {
    if (index_slot >= attached_indexes_.size()) throw std::out_of_range("Index slot out of bounds");
    attached_indexes_.erase(attached_indexes_.begin() + static_cast<std::ptrdiff_t>(index_slot));
}

void Table::rebuild_attached_index(size_t index_slot) {
    AttachedIndex& attached = attached_indexes_.at(index_slot);
    check_column_index(attached.column_index);
    attached.index->clear();
    size_t logical_row = 0;
    for (const Chunk& chunk : chunks_) {
        for (const size_t physical_row : chunk.alive_positions()) {
            const std::string cell_text = chunk.get_cell_as_string(physical_row, attached.column_index);
            attached.index->on_row_inserted(logical_row++, cell_text);
        }
    }
}

void Table::rebuild_attached_indexes() {
    for (size_t index_slot = 0; index_slot < attached_indexes_.size(); ++index_slot) {
        rebuild_attached_index(index_slot);
    }
}

std::vector<size_t> Table::find_by_index(size_t index_slot, const std::string& cell_text) const {
    return attached_indexes_.at(index_slot).index->find_rows(cell_text);
}

std::vector<size_t> Table::range_by_index(size_t index_slot, const std::string& lower_text,
                                          const std::string& upper_text) const {
    return attached_indexes_.at(index_slot).index->range_rows(lower_text, upper_text);
}

// ---------------------------------------------------------------------------
// Выгрузка: канонический колоночный формат '#InMemoryDB.Table v1'
//   строка 1: тег формата
//   строка 2: имя таблицы
//   строка 3: число колонок
//   строка 4: имена колонок через ';' (CSV-экранирование)
//   строка 5: типы колонок через ';'
//   строка 6: число живых строк
//   далее для КАЖДОЙ колонки: значения её живых строк подряд через ';'
//   (перевод строки каждые Column::MAX_ROWS значений); пустая ячейка = "".
// Данные пишутся в порядке колонок, без transposition в построчный вид.
// Удалённые строки не выгружаются; после загрузки логическая нумерация та же.
// ---------------------------------------------------------------------------
void Table::save_to_file(const std::string& filename) const {
    std::ofstream file(filename);
    if (!file.is_open()) {
        throw std::runtime_error("Cannot open file for writing: " + filename);
    }
    file << kCanonicalHeader << '\n';
    file << table_name_ << '\n';
    file << column_names_.size() << '\n';
    file << join_header(column_names_) << '\n';

    std::vector<std::string> type_names;
    type_names.reserve(column_types_.size());
    for (DataType column_type : column_types_) type_names.push_back(type_to_string(column_type));
    file << join_header(type_names) << '\n';

    const size_t alive = alive_row_count();
    file << alive << '\n';
    for (size_t column_index = 0; column_index < column_types_.size(); ++column_index) {
        size_t written_rows = 0;
        for (const Chunk& chunk : chunks_) {
            for (const size_t physical_row : chunk.alive_positions()) {
                if (written_rows > 0) {
                    file << ((written_rows % Column::MAX_ROWS == 0) ? '\n' : ';');
                }
                file << quote_csv_cell(chunk.get_cell_as_string(physical_row, column_index));
                ++written_rows;
            }
        }
        file << '\n';
    }
    file.flush();
    if (!file) {
        throw std::runtime_error("Failed to write table to file: " + filename);
    }
}

void Table::load_from_file(const std::string& filename) {
    std::ifstream file(filename);
    if (!file.is_open()) {
        throw std::runtime_error("Cannot open file: " + filename);
    }
    std::string first_line;
    if (!std::getline(file, first_line)) {
        throw std::runtime_error("Empty file: " + filename);
    }

    // Сохраняем привязки индексов: clear() сбрасывает схему и данные,
    // но пользовательские индексы должны быть восстановлены после загрузки.
    std::vector<AttachedIndex> saved_bindings;
    saved_bindings.reserve(attached_indexes_.size());
    for (AttachedIndex& attached : attached_indexes_) {
        saved_bindings.push_back({attached.column_index, nullptr, std::move(attached.factory)});
    }

    clear();
    if (trim(first_line) == kCanonicalHeader) {
        load_canonical(*this, file, *column_pool_);
    } else {
        load_legacy(*this, file, first_line, *column_pool_);
    }
    for (AttachedIndex& binding : saved_bindings) {
        attached_indexes_.push_back(
            {binding.column_index, binding.factory(binding.column_index), std::move(binding.factory)});
    }
    rebuild_attached_indexes();
}

