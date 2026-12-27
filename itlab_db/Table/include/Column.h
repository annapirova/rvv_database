#pragma once

#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <vector>

#include "ColumnBlockPool.h"
#include "DataTypeTraits.h"

// Типизированное хранилище одной колонки на MAX_ROWS значений.
// Column не знает о CSV, схемах, уважении к живым строкам и не содержит switch:
// вся работа с конкретным типом идёт через шаблоны, а runtime-диспетчеризация
// выполняется вызывающим классом выше (Chunk / Table) через visit_data_type.
// Память берётся из ColumnBlockPool (если задан) либо из ::operator new[].
class Column {
 public:
  static constexpr size_t MAX_ROWS = kColumnCapacity;
  static constexpr size_t ALIGNMENT = kColumnAlignment;

  explicit Column(DataType column_type)
      : raw_data_(nullptr), data_type_(column_type), row_count_(0), block_pool_(nullptr) {}

  template <typename ValueType>
  Column(DataType column_type, std::initializer_list<ValueType> initial_values)
      : raw_data_(nullptr), data_type_(column_type), row_count_(0), block_pool_(nullptr) {
    if (initial_values.size() > MAX_ROWS) {
      throw std::invalid_argument("Initializer list is too large for Column");
    }
    allocate_aligned<ValueType>();
    for (const ValueType& value : initial_values) {
      append<ValueType>(value);
    }
  }

  Column(Column&& other) noexcept
      : raw_data_(nullptr), data_type_(DataType::UNKNOWN), row_count_(0), block_pool_(nullptr) {
    swap(*this, other);
  }

  Column& operator=(Column&& other) noexcept {
    if (this != &other) {
      free_aligned();
      swap(*this, other);
    }
    return *this;
  }

  ~Column() { free_aligned(); }

  // Выделение выровненной памяти под MAX_ROWS значений типа ValueType.
  // Если передан block_pool, блок берётся/возвращается в пул колонок Table.
  template <typename ValueType>
  inline void allocate_aligned(TypedColumnPools* block_pool = nullptr) {
    static_assert(std::is_trivially_copyable<ValueType>::value,
                  "Column requires trivially copyable values (raw aligned storage)");
    static_assert(DataTypeOf<ValueType>::value != DataType::UNKNOWN, "Unsupported column value type");
    if (data_type_ != DataTypeOf<ValueType>::value) {
      throw std::invalid_argument("allocate_aligned: value type does not match column DataType");
    }
    free_aligned();
    raw_data_ = (block_pool != nullptr) ? block_pool->acquire(data_type_)
                                        : ::operator new[](sizeof(ValueType) * MAX_ROWS, ::std::align_val_t(ALIGNMENT));
    block_pool_ = block_pool;
    std::memset(raw_data_, 0, sizeof(ValueType) * MAX_ROWS);
    row_count_ = 0;
  }

  // Освобождение памяти; схема колонки (data_type_) сохраняется.
  inline void free_aligned() noexcept {
    if (raw_data_ != nullptr) {
      if (block_pool_ != nullptr) {
        block_pool_->release(data_type_, raw_data_);
      } else {
        ::operator delete[](raw_data_, ::std::align_val_t(ALIGNMENT));
      }
      raw_data_ = nullptr;
      block_pool_ = nullptr;
      row_count_ = 0;
    }
  }

  template <typename ValueType>
  inline ValueType* getDataT() {
    check_type<ValueType>();
    return static_cast<ValueType*>(raw_data_);
  }

  template <typename ValueType>
  inline const ValueType* getDataT() const {
    check_type<ValueType>();
    return static_cast<const ValueType*>(raw_data_);
  }

  template <typename ValueType>
  inline ValueType& get(size_t row_index) {
    check_allocated();
    check_type<ValueType>();
    if (row_index >= row_count_) throw std::out_of_range("Index is out of range!");
    return static_cast<ValueType*>(raw_data_)[row_index];
  }

  template <typename ValueType>
  inline const ValueType& get(size_t row_index) const {
    check_allocated();
    check_type<ValueType>();
    if (row_index >= row_count_) throw std::out_of_range("Index is out of range!");
    return static_cast<const ValueType*>(raw_data_)[row_index];
  }

  // Добавляет значение в конец колонки, возвращая физический номер слота
  template <typename ValueType>
  size_t append(const ValueType& value) {
    check_allocated();
    check_type<ValueType>();
    if (is_full()) throw std::out_of_range("Column is full!");
    static_cast<ValueType*>(raw_data_)[row_count_] = value;
    return row_count_++;
  }

  // Перезаписывает существующий слот, освобождённый логическим удалением)
  template <typename ValueType>
  void set(size_t row_index, const ValueType& value) {
    check_allocated();
    check_type<ValueType>();
    if (row_index >= row_count_) throw std::out_of_range("Index is out of range!");
    static_cast<ValueType*>(raw_data_)[row_index] = value;
  }

  // Физическое уплотнение: оставляет только слоты из alive_row_indices в заданном порядке.
  void compact_keep(const std::vector<size_t>& alive_row_indices) {
    check_allocated();
    if (alive_row_indices.size() > MAX_ROWS) {
      throw std::invalid_argument("compact_keep: too many rows");
    }
    const size_t value_size = element_size();
    auto* raw_bytes = static_cast<std::byte*>(raw_data_);
    for (size_t destination = 0; destination < alive_row_indices.size(); ++destination) {
      const size_t source = alive_row_indices[destination];
      if (source >= row_count_) throw std::out_of_range("compact_keep: source index out of range");
      if (destination != source) {
        std::memmove(raw_bytes + destination * value_size, raw_bytes + source * value_size, value_size);
      }
    }
    if (alive_row_indices.size() < row_count_) {
      std::memset(raw_bytes + alive_row_indices.size() * value_size, 0,
                  (row_count_ - alive_row_indices.size()) * value_size);
    }
    row_count_ = alive_row_indices.size();
  }

  void* data() { return raw_data_; }
  const void* data() const { return raw_data_; }

  size_t get_row_count() const noexcept { return row_count_; }
  DataType type() const noexcept { return data_type_; }
  size_t element_size() const noexcept { return data_type_size(data_type_); }
  bool is_allocated() const noexcept { return raw_data_ != nullptr; }
  bool is_full() const noexcept { return row_count_ >= MAX_ROWS; }
  bool is_empty() const noexcept { return row_count_ == 0; }

  friend void swap(Column& left, Column& right) noexcept {
    using std::swap;
    swap(left.raw_data_, right.raw_data_);
    swap(left.data_type_, right.data_type_);
    swap(left.row_count_, right.row_count_);
    swap(left.block_pool_, right.block_pool_);
  }

 private:
  void check_allocated() const {
    if (raw_data_ == nullptr) throw std::logic_error("Column memory is not allocated");
  }

  template <typename ValueType>
  void check_type() const {
    if (data_type_ != DataTypeOf<ValueType>::value && data_type_ != DataType::UNKNOWN) {
      throw std::invalid_argument("Column type mismatch");
    }
  }

  void* raw_data_;
  DataType data_type_;
  size_t row_count_;
  TypedColumnPools* block_pool_;
};

