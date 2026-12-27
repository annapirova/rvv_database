#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <vector>

#if defined(_MSC_VER)
#include <intrin.h>
#endif

namespace detail {
inline unsigned ctz32(unsigned value) noexcept {
#if defined(_MSC_VER)
  unsigned long index = 0;
  _BitScanForward(&index, value);
  return static_cast<unsigned>(index);
#else
  return static_cast<unsigned>(__builtin_ctz(value));
#endif
}
}  // namespace detail

/// @brief Битовая маска живых строк: 1 бит на строку, 8 строк на std::byte.
/// @details Для 64 строк занимает 8 байт. Используется Chunk для логического удаления
/// без физического сдвига данных колонок (сохраняет выравнивание и SIMD-доступ).
template <size_t Capacity>
class AliveMask {
 public:
  static constexpr size_t kCapacity = Capacity;
  static constexpr size_t kBitsPerByte = 8;
  static constexpr size_t kByteCount = (Capacity + kBitsPerByte - 1) / kBitsPerByte;

  using Storage = std::array<std::byte, kByteCount>;

  constexpr AliveMask() noexcept : bits_{} {}

  static constexpr size_t byte_index(size_t row) noexcept { return row / kBitsPerByte; }
  static constexpr std::byte bit_mask(size_t row) noexcept {
    return std::byte{1} << static_cast<unsigned>(row % kBitsPerByte);
  }

  void set(size_t row) {
    check_index(row);
    bits_[byte_index(row)] |= bit_mask(row);
  }

  void clear(size_t row) {
    check_index(row);
    bits_[byte_index(row)] &= ~bit_mask(row);
  }

  bool test(size_t row) const {
    check_index(row);
    return (bits_[byte_index(row)] & bit_mask(row)) != std::byte{0};
  }

  // Устанавливает/снимает бит, возвращает предыдущее состояние
  bool exchange(size_t row, bool alive) {
    const bool was = test(row);
    if (alive) {
      set(row);
    } else {
      clear(row);
    }
    return was;
  }

  void clear_all() noexcept {
    for (auto& b : bits_) b = std::byte{0};
  }

  // Помечаем живыми первые count строк (после загрузки/добавления)
  void set_range(size_t count) {
    if (count > Capacity) throw std::out_of_range("AliveMask::set_range out of bounds");
    bits_.fill(std::byte{0});
    for (size_t bi = 0; bi < byte_index(count); ++bi) bits_[bi] = std::byte{0xFF};
    const unsigned tail_bits = count % kBitsPerByte;
    if (tail_bits != 0) {
      bits_[byte_index(count)] = static_cast<std::byte>((1u << tail_bits) - 1u);
    }
  }

  size_t count() const noexcept {
    size_t total = 0;
    for (std::byte b : bits_) {
      unsigned v = std::to_integer<unsigned>(b);
      while (v != 0) {
        v &= (v - 1);  // сбрасываем младший установленный бит
        ++total;
      }
    }
    return total;
  }

  bool none() const noexcept {
    for (std::byte b : bits_) {
      if (b != std::byte{0}) return false;
    }
    return true;
  }

  bool any() const noexcept { return !none(); }
  bool all() const noexcept { return count() == Capacity; }

  // Первый живой (или первый свободный) индекс >= from
  std::optional<size_t> find_first_set(size_t from = 0) const { return find_first(from, true); }
  std::optional<size_t> find_first_unset(size_t from = 0) const { return find_first(from, false); }

  // Список индексов установленных битов в возрастающем порядке — компактный
  // индекс живых строк: позиция i в этом списке есть i-я логическая строка.
  std::vector<size_t> set_positions() const {
    std::vector<size_t> result;
    result.reserve(count());
    for (size_t bi = 0; bi < kByteCount; ++bi) {
      unsigned v = std::to_integer<unsigned>(bits_[bi]);
      while (v != 0) {
        result.push_back(bi * kBitsPerByte + detail::ctz32(v));
        v &= (v - 1);
      }
    }
    while (!result.empty() && result.back() >= Capacity) result.pop_back();
    return result;
  }

  const Storage& bytes() const noexcept { return bits_; }
  const std::byte* data() const noexcept { return bits_.data(); }
  static constexpr size_t byte_count() noexcept { return kByteCount; }

 private:
  static void check_index(size_t row) {
    if (row >= Capacity) throw std::out_of_range("AliveMask row index out of bounds");
  }

  std::optional<size_t> find_first(size_t from, bool want_set) const {
    if (from >= Capacity) return std::nullopt;
    for (size_t bi = byte_index(from); bi < kByteCount; ++bi) {
      const unsigned v = std::to_integer<unsigned>(bits_[bi]);
      unsigned mask = 0xFFu;
      if (bi == byte_index(from)) {
        mask &= (~0u << static_cast<unsigned>(from % kBitsPerByte));
      }
      if (bi == kByteCount - 1 && (Capacity % kBitsPerByte) != 0) {
        mask &= ((1u << (Capacity % kBitsPerByte)) - 1u);
      }
      const unsigned target = want_set ? (v & mask) : ((~v) & mask);
      if (target != 0) {
        const size_t row = bi * kBitsPerByte + detail::ctz32(target);
        if (row < Capacity) return row;
      }
    }
    return std::nullopt;
  }

  Storage bits_;
};
