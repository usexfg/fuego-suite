// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.
//
// Fuego is free & open source software distributed in the hope
// it will be useful, but WITHOUT ANY WARRANTY; without even an
// implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
// PURPOSE. You may redistribute it and/or modify it under the terms
// of the GNU General Public License v3 or later versions as published
// by the Free Software Foundation.

#pragma once

#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <type_traits>

// Portable 128-bit integers for compilers without __int128 (MSVC).
// Every operation must give the bit-for-bit result GCC/Clang give with
// unsigned __int128 / __int128: consensus arithmetic runs on both.
// tests/Int128Differential checks that against the native types.

namespace Fuego {

template <typename T>
using EnableIfInteger =
    typename std::enable_if<std::is_integral<T>::value && !std::is_same<T, bool>::value, int>::type;

template <typename T>
using EnableIfFloating = typename std::enable_if<std::is_same<T, double>::value || std::is_same<T, float>::value, int>::type;

template <typename T>
constexpr uint64_t signExtensionWord(T value) {
  if constexpr (std::is_signed<T>::value) {
    return value < 0 ? ~uint64_t(0) : uint64_t(0);
  } else {
    return uint64_t(0);
  }
}

template <typename T>
constexpr bool shiftCountOutOfRange(T count) {
  if constexpr (std::is_signed<T>::value) {
    if (count < 0) return true;
  }
  return static_cast<uint64_t>(count) >= 128;
}

struct EmulatedUint128 {
  uint64_t lo;
  uint64_t hi;

  constexpr EmulatedUint128() : lo(0), hi(0) {}

  template <typename T, EnableIfInteger<T> = 0>
  constexpr EmulatedUint128(T value) : lo(static_cast<uint64_t>(value)), hi(signExtensionWord(value)) {}

  static constexpr EmulatedUint128 fromWords(uint64_t high, uint64_t low) {
    EmulatedUint128 result;
    result.hi = high;
    result.lo = low;
    return result;
  }

  template <typename T, EnableIfInteger<T> = 0>
  constexpr operator T() const { return static_cast<T>(lo); }

  constexpr explicit operator bool() const { return lo != 0 || hi != 0; }

  template <typename T, EnableIfFloating<T> = 0>
  operator T() const {
    if (hi == 0) return static_cast<T>(lo);
    const int topBit = 127 - countLeadingZeros();
    const int dropped = topBit - 63;
    const bool stickyBits = !(*this & ((EmulatedUint128(1) << dropped) - EmulatedUint128(1))).isZero();
    const uint64_t roundedSource = static_cast<uint64_t>((*this >> dropped).lo) | (stickyBits ? 1 : 0);
    return std::ldexp(static_cast<T>(roundedSource), dropped);
  }

  constexpr int countLeadingZeros() const {
    int zeros = 0;
    for (int bit = 127; bit >= 0 && !bitAt(bit); --bit) ++zeros;
    return zeros;
  }

  constexpr bool isZero() const { return lo == 0 && hi == 0; }
  constexpr bool bitAt(int index) const {
    return index >= 64 ? ((hi >> (index - 64)) & 1) != 0 : ((lo >> index) & 1) != 0;
  }

  friend constexpr EmulatedUint128 operator+(const EmulatedUint128& a, const EmulatedUint128& b) {
    const uint64_t low = a.lo + b.lo;
    const uint64_t carry = low < a.lo ? 1 : 0;
    return fromWords(a.hi + b.hi + carry, low);
  }

  friend constexpr EmulatedUint128 operator-(const EmulatedUint128& a, const EmulatedUint128& b) {
    const uint64_t borrow = a.lo < b.lo ? 1 : 0;
    return fromWords(a.hi - b.hi - borrow, a.lo - b.lo);
  }

  static constexpr EmulatedUint128 multiplyWords(uint64_t a, uint64_t b) {
    const uint64_t mask32 = 0xffffffffULL;
    const uint64_t aLow = a & mask32, aHigh = a >> 32;
    const uint64_t bLow = b & mask32, bHigh = b >> 32;
    const uint64_t lowLow = aLow * bLow;
    const uint64_t lowHigh = aLow * bHigh;
    const uint64_t highLow = aHigh * bLow;
    const uint64_t highHigh = aHigh * bHigh;
    const uint64_t middle = (lowLow >> 32) + (lowHigh & mask32) + (highLow & mask32);
    const uint64_t low = (lowLow & mask32) | (middle << 32);
    const uint64_t high = highHigh + (lowHigh >> 32) + (highLow >> 32) + (middle >> 32);
    return fromWords(high, low);
  }

  friend constexpr EmulatedUint128 operator*(const EmulatedUint128& a, const EmulatedUint128& b) {
    EmulatedUint128 result = multiplyWords(a.lo, b.lo);
    result.hi += a.hi * b.lo + a.lo * b.hi;
    return result;
  }

  static void divideWithRemainder(const EmulatedUint128& dividend, const EmulatedUint128& divisor,
                                  EmulatedUint128& quotient, EmulatedUint128& remainder) {
    if (divisor.isZero()) throw std::domain_error("uint128 division by zero");
    if (dividend.hi == 0 && divisor.hi == 0) {
      quotient = EmulatedUint128(dividend.lo / divisor.lo);
      remainder = EmulatedUint128(dividend.lo % divisor.lo);
      return;
    }
    quotient = EmulatedUint128();
    remainder = EmulatedUint128();
    for (int bit = 127; bit >= 0; --bit) {
      remainder = remainder << 1;
      if (dividend.bitAt(bit)) remainder.lo |= 1;
      if (remainder >= divisor) {
        remainder = remainder - divisor;
        if (bit >= 64) quotient.hi |= uint64_t(1) << (bit - 64);
        else quotient.lo |= uint64_t(1) << bit;
      }
    }
  }

  friend EmulatedUint128 operator/(const EmulatedUint128& a, const EmulatedUint128& b) {
    EmulatedUint128 quotient, remainder;
    divideWithRemainder(a, b, quotient, remainder);
    return quotient;
  }

  friend EmulatedUint128 operator%(const EmulatedUint128& a, const EmulatedUint128& b) {
    EmulatedUint128 quotient, remainder;
    divideWithRemainder(a, b, quotient, remainder);
    return remainder;
  }

  friend constexpr EmulatedUint128 operator&(const EmulatedUint128& a, const EmulatedUint128& b) {
    return fromWords(a.hi & b.hi, a.lo & b.lo);
  }
  friend constexpr EmulatedUint128 operator|(const EmulatedUint128& a, const EmulatedUint128& b) {
    return fromWords(a.hi | b.hi, a.lo | b.lo);
  }
  friend constexpr EmulatedUint128 operator^(const EmulatedUint128& a, const EmulatedUint128& b) {
    return fromWords(a.hi ^ b.hi, a.lo ^ b.lo);
  }

  template <typename T, EnableIfInteger<T> = 0>
  constexpr EmulatedUint128 operator<<(T count) const {
    if (shiftCountOutOfRange(count)) return EmulatedUint128();
    const unsigned shift = static_cast<unsigned>(count);
    if (shift == 0) return *this;
    if (shift >= 64) return fromWords(lo << (shift - 64), 0);
    return fromWords((hi << shift) | (lo >> (64 - shift)), lo << shift);
  }

  template <typename T, EnableIfInteger<T> = 0>
  constexpr EmulatedUint128 operator>>(T count) const {
    if (shiftCountOutOfRange(count)) return EmulatedUint128();
    const unsigned shift = static_cast<unsigned>(count);
    if (shift == 0) return *this;
    if (shift >= 64) return fromWords(0, hi >> (shift - 64));
    return fromWords(hi >> shift, (hi << (64 - shift)) | (lo >> shift));
  }

  friend constexpr bool operator==(const EmulatedUint128& a, const EmulatedUint128& b) {
    return a.hi == b.hi && a.lo == b.lo;
  }
  friend constexpr bool operator!=(const EmulatedUint128& a, const EmulatedUint128& b) { return !(a == b); }
  friend constexpr bool operator<(const EmulatedUint128& a, const EmulatedUint128& b) {
    return a.hi < b.hi || (a.hi == b.hi && a.lo < b.lo);
  }
  friend constexpr bool operator>(const EmulatedUint128& a, const EmulatedUint128& b) { return b < a; }
  friend constexpr bool operator<=(const EmulatedUint128& a, const EmulatedUint128& b) { return !(b < a); }
  friend constexpr bool operator>=(const EmulatedUint128& a, const EmulatedUint128& b) { return !(a < b); }

  constexpr EmulatedUint128 operator~() const { return fromWords(~hi, ~lo); }
  constexpr EmulatedUint128 operator-() const { return EmulatedUint128() - *this; }
  constexpr EmulatedUint128 operator+() const { return *this; }
  constexpr bool operator!() const { return isZero(); }

  EmulatedUint128& operator++() { return *this = *this + EmulatedUint128(1); }
  EmulatedUint128& operator--() { return *this = *this - EmulatedUint128(1); }
  EmulatedUint128 operator++(int) { EmulatedUint128 before = *this; ++*this; return before; }
  EmulatedUint128 operator--(int) { EmulatedUint128 before = *this; --*this; return before; }

  template <typename T, EnableIfInteger<T> = 0>
  EmulatedUint128& operator<<=(T count) { return *this = *this << count; }
  template <typename T, EnableIfInteger<T> = 0>
  EmulatedUint128& operator>>=(T count) { return *this = *this >> count; }
};

#define FUEGO_UINT128_MIXED_OPERATOR(op)                                                        \
  template <typename T, EnableIfInteger<T> = 0>                                                  \
  inline auto operator op(const EmulatedUint128& a, T b) { return a op EmulatedUint128(b); }     \
  template <typename T, EnableIfInteger<T> = 0>                                                  \
  inline auto operator op(T a, const EmulatedUint128& b) { return EmulatedUint128(a) op b; }

FUEGO_UINT128_MIXED_OPERATOR(+)
FUEGO_UINT128_MIXED_OPERATOR(-)
FUEGO_UINT128_MIXED_OPERATOR(*)
FUEGO_UINT128_MIXED_OPERATOR(/)
FUEGO_UINT128_MIXED_OPERATOR(%)
FUEGO_UINT128_MIXED_OPERATOR(&)
FUEGO_UINT128_MIXED_OPERATOR(|)
FUEGO_UINT128_MIXED_OPERATOR(^)
FUEGO_UINT128_MIXED_OPERATOR(==)
FUEGO_UINT128_MIXED_OPERATOR(!=)
FUEGO_UINT128_MIXED_OPERATOR(<)
FUEGO_UINT128_MIXED_OPERATOR(>)
FUEGO_UINT128_MIXED_OPERATOR(<=)
FUEGO_UINT128_MIXED_OPERATOR(>=)

#undef FUEGO_UINT128_MIXED_OPERATOR

struct EmulatedInt128 {
  EmulatedUint128 bits;

  constexpr EmulatedInt128() : bits() {}

  template <typename T, EnableIfInteger<T> = 0>
  constexpr EmulatedInt128(T value) : bits(value) {}

  constexpr EmulatedInt128(const EmulatedUint128& value) : bits(value) {}

  constexpr operator EmulatedUint128() const { return bits; }

  template <typename T, EnableIfInteger<T> = 0>
  constexpr operator T() const { return static_cast<T>(bits.lo); }

  constexpr explicit operator bool() const { return !bits.isZero(); }

  template <typename T, EnableIfFloating<T> = 0>
  operator T() const {
    return isNegative() ? -static_cast<T>(magnitude()) : static_cast<T>(bits);
  }

  constexpr bool isNegative() const { return (bits.hi >> 63) != 0; }
  constexpr EmulatedUint128 magnitude() const { return isNegative() ? -bits : bits; }

  friend constexpr EmulatedInt128 operator+(const EmulatedInt128& a, const EmulatedInt128& b) {
    return EmulatedInt128(a.bits + b.bits);
  }
  friend constexpr EmulatedInt128 operator-(const EmulatedInt128& a, const EmulatedInt128& b) {
    return EmulatedInt128(a.bits - b.bits);
  }
  friend constexpr EmulatedInt128 operator*(const EmulatedInt128& a, const EmulatedInt128& b) {
    return EmulatedInt128(a.bits * b.bits);
  }

  friend EmulatedInt128 operator/(const EmulatedInt128& a, const EmulatedInt128& b) {
    const EmulatedUint128 quotient = a.magnitude() / b.magnitude();
    return EmulatedInt128(a.isNegative() != b.isNegative() ? -quotient : quotient);
  }

  friend EmulatedInt128 operator%(const EmulatedInt128& a, const EmulatedInt128& b) {
    const EmulatedUint128 remainder = a.magnitude() % b.magnitude();
    return EmulatedInt128(a.isNegative() ? -remainder : remainder);
  }

  friend constexpr EmulatedInt128 operator&(const EmulatedInt128& a, const EmulatedInt128& b) {
    return EmulatedInt128(a.bits & b.bits);
  }
  friend constexpr EmulatedInt128 operator|(const EmulatedInt128& a, const EmulatedInt128& b) {
    return EmulatedInt128(a.bits | b.bits);
  }
  friend constexpr EmulatedInt128 operator^(const EmulatedInt128& a, const EmulatedInt128& b) {
    return EmulatedInt128(a.bits ^ b.bits);
  }

  template <typename T, EnableIfInteger<T> = 0>
  constexpr EmulatedInt128 operator<<(T count) const { return EmulatedInt128(bits << count); }

  template <typename T, EnableIfInteger<T> = 0>
  constexpr EmulatedInt128 operator>>(T count) const {
    if (!isNegative()) return EmulatedInt128(bits >> count);
    if (shiftCountOutOfRange(count)) return EmulatedInt128(-1);
    return EmulatedInt128(~((~bits) >> count));
  }

  friend constexpr bool operator==(const EmulatedInt128& a, const EmulatedInt128& b) { return a.bits == b.bits; }
  friend constexpr bool operator!=(const EmulatedInt128& a, const EmulatedInt128& b) { return a.bits != b.bits; }
  friend constexpr bool operator<(const EmulatedInt128& a, const EmulatedInt128& b) {
    if (a.isNegative() != b.isNegative()) return a.isNegative();
    return a.bits < b.bits;
  }
  friend constexpr bool operator>(const EmulatedInt128& a, const EmulatedInt128& b) { return b < a; }
  friend constexpr bool operator<=(const EmulatedInt128& a, const EmulatedInt128& b) { return !(b < a); }
  friend constexpr bool operator>=(const EmulatedInt128& a, const EmulatedInt128& b) { return !(a < b); }

  constexpr EmulatedInt128 operator~() const { return EmulatedInt128(~bits); }
  constexpr EmulatedInt128 operator-() const { return EmulatedInt128(-bits); }
  constexpr EmulatedInt128 operator+() const { return *this; }
  constexpr bool operator!() const { return bits.isZero(); }

  EmulatedInt128& operator++() { bits = bits + EmulatedUint128(1); return *this; }
  EmulatedInt128& operator--() { bits = bits - EmulatedUint128(1); return *this; }
  EmulatedInt128 operator++(int) { EmulatedInt128 before = *this; ++*this; return before; }
  EmulatedInt128 operator--(int) { EmulatedInt128 before = *this; --*this; return before; }

  template <typename T, EnableIfInteger<T> = 0>
  EmulatedInt128& operator<<=(T count) { return *this = *this << count; }
  template <typename T, EnableIfInteger<T> = 0>
  EmulatedInt128& operator>>=(T count) { return *this = *this >> count; }
};

#define FUEGO_INT128_MIXED_OPERATOR(op)                                                                     \
  template <typename T, EnableIfInteger<T> = 0>                                                              \
  inline auto operator op(const EmulatedInt128& a, T b) { return a op EmulatedInt128(b); }                   \
  template <typename T, EnableIfInteger<T> = 0>                                                              \
  inline auto operator op(T a, const EmulatedInt128& b) { return EmulatedInt128(a) op b; }                   \
  inline auto operator op(const EmulatedInt128& a, const EmulatedUint128& b) { return a.bits op b; }        \
  inline auto operator op(const EmulatedUint128& a, const EmulatedInt128& b) { return a op b.bits; }

FUEGO_INT128_MIXED_OPERATOR(+)
FUEGO_INT128_MIXED_OPERATOR(-)
FUEGO_INT128_MIXED_OPERATOR(*)
FUEGO_INT128_MIXED_OPERATOR(/)
FUEGO_INT128_MIXED_OPERATOR(%)
FUEGO_INT128_MIXED_OPERATOR(&)
FUEGO_INT128_MIXED_OPERATOR(|)
FUEGO_INT128_MIXED_OPERATOR(^)
FUEGO_INT128_MIXED_OPERATOR(==)
FUEGO_INT128_MIXED_OPERATOR(!=)
FUEGO_INT128_MIXED_OPERATOR(<)
FUEGO_INT128_MIXED_OPERATOR(>)
FUEGO_INT128_MIXED_OPERATOR(<=)
FUEGO_INT128_MIXED_OPERATOR(>=)

#undef FUEGO_INT128_MIXED_OPERATOR

#define FUEGO_INT128_COMPOUND_ASSIGNMENT(Type, op)                     \
  template <typename R>                                                \
  inline Type& operator op##=(Type& target, const R& operand) {        \
    target = Type(target op operand);                                  \
    return target;                                                     \
  }

FUEGO_INT128_COMPOUND_ASSIGNMENT(EmulatedUint128, +)
FUEGO_INT128_COMPOUND_ASSIGNMENT(EmulatedUint128, -)
FUEGO_INT128_COMPOUND_ASSIGNMENT(EmulatedUint128, *)
FUEGO_INT128_COMPOUND_ASSIGNMENT(EmulatedUint128, /)
FUEGO_INT128_COMPOUND_ASSIGNMENT(EmulatedUint128, %)
FUEGO_INT128_COMPOUND_ASSIGNMENT(EmulatedUint128, &)
FUEGO_INT128_COMPOUND_ASSIGNMENT(EmulatedUint128, |)
FUEGO_INT128_COMPOUND_ASSIGNMENT(EmulatedUint128, ^)
FUEGO_INT128_COMPOUND_ASSIGNMENT(EmulatedInt128, +)
FUEGO_INT128_COMPOUND_ASSIGNMENT(EmulatedInt128, -)
FUEGO_INT128_COMPOUND_ASSIGNMENT(EmulatedInt128, *)
FUEGO_INT128_COMPOUND_ASSIGNMENT(EmulatedInt128, /)
FUEGO_INT128_COMPOUND_ASSIGNMENT(EmulatedInt128, %)
FUEGO_INT128_COMPOUND_ASSIGNMENT(EmulatedInt128, &)
FUEGO_INT128_COMPOUND_ASSIGNMENT(EmulatedInt128, |)
FUEGO_INT128_COMPOUND_ASSIGNMENT(EmulatedInt128, ^)

#undef FUEGO_INT128_COMPOUND_ASSIGNMENT

}  // namespace Fuego
