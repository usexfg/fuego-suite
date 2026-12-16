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

#include "Common/Int128Emulated.h"

#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

using NativeUint = unsigned __int128;
using NativeInt = __int128;
using Fuego::EmulatedInt128;
using Fuego::EmulatedUint128;

size_t g_comparisons = 0;

struct SplitMix64 {
  uint64_t state;
  uint64_t next() {
    uint64_t z = (state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
  }
};

NativeUint nativeFrom(const EmulatedUint128& value) { return (NativeUint(value.hi) << 64) | value.lo; }
NativeUint nativeFrom(const EmulatedInt128& value) { return nativeFrom(value.bits); }
EmulatedUint128 emulatedFrom(NativeUint value) {
  return EmulatedUint128::fromWords(uint64_t(value >> 64), uint64_t(value));
}

std::string hex(NativeUint value) {
  char text[40];
  std::snprintf(text, sizeof(text), "%016" PRIx64 "%016" PRIx64, uint64_t(value >> 64), uint64_t(value));
  return text;
}

[[noreturn]] void reportMismatch(const char* operation, NativeUint a, NativeUint b, NativeUint expected, NativeUint actual) {
  std::fprintf(stderr, "MISMATCH %s a=%s b=%s native=%s emulated=%s\n", operation, hex(a).c_str(), hex(b).c_str(),
               hex(expected).c_str(), hex(actual).c_str());
  std::exit(1);
}

void expectSame(const char* operation, NativeUint a, NativeUint b, NativeUint expected, NativeUint actual) {
  ++g_comparisons;
  if (expected != actual) reportMismatch(operation, a, b, expected, actual);
}

NativeUint randomOfWidth(SplitMix64& rng, unsigned width) {
  if (width == 0) return 0;
  const NativeUint full = (NativeUint(rng.next()) << 64) | rng.next();
  return width >= 128 ? full : full & ((NativeUint(1) << width) - 1);
}

std::vector<NativeUint> edgeValues() {
  std::vector<NativeUint> values = {0, 1, 2, 3, 7, 10, 100, 1000000000000ULL};
  for (unsigned bit = 0; bit < 128; ++bit) {
    const NativeUint power = NativeUint(1) << bit;
    values.push_back(power);
    values.push_back(power - 1);
    values.push_back(power + 1);
    values.push_back(~power);
    values.push_back(-power);
  }
  values.push_back(~NativeUint(0));
  return values;
}

void compareUnsignedPair(NativeUint a, NativeUint b) {
  const EmulatedUint128 ea = emulatedFrom(a), eb = emulatedFrom(b);
  expectSame("u+", a, b, a + b, nativeFrom(ea + eb));
  expectSame("u-", a, b, a - b, nativeFrom(ea - eb));
  expectSame("u*", a, b, a * b, nativeFrom(ea * eb));
  expectSame("u&", a, b, a & b, nativeFrom(ea & eb));
  expectSame("u|", a, b, a | b, nativeFrom(ea | eb));
  expectSame("u^", a, b, a ^ b, nativeFrom(ea ^ eb));
  expectSame("u<", a, b, a < b, ea < eb);
  expectSame("u<=", a, b, a <= b, ea <= eb);
  expectSame("u>", a, b, a > b, ea > eb);
  expectSame("u>=", a, b, a >= b, ea >= eb);
  expectSame("u==", a, b, a == b, ea == eb);
  expectSame("u!=", a, b, a != b, ea != eb);
  if (b != 0) {
    expectSame("u/", a, b, a / b, nativeFrom(ea / eb));
    expectSame("u%", a, b, a % b, nativeFrom(ea % eb));
    EmulatedUint128 compound = ea;
    compound /= eb;
    expectSame("u/=", a, b, a / b, nativeFrom(compound));
  }
  const unsigned shift = unsigned(b % 128);
  expectSame("u<<", a, shift, a << shift, nativeFrom(ea << shift));
  expectSame("u>>", a, shift, a >> shift, nativeFrom(ea >> shift));
  EmulatedUint128 compound = ea;
  compound += eb;
  compound *= uint64_t(b);
  compound -= int(b);
  NativeUint expected = a;
  expected += b;
  expected *= uint64_t(b);
  expected -= int(b);
  expectSame("u compound", a, b, expected, nativeFrom(compound));
}

void compareUnsignedWithBuiltins(NativeUint a, uint64_t word, int smallSigned, uint32_t word32) {
  const EmulatedUint128 ea = emulatedFrom(a);
  expectSame("u+u64", a, word, a + word, nativeFrom(ea + word));
  expectSame("u64-u", word, a, word - a, nativeFrom(word - ea));
  expectSame("u*u64", a, word, a * word, nativeFrom(ea * word));
  expectSame("u+int", a, NativeUint(smallSigned), a + smallSigned, nativeFrom(ea + smallSigned));
  expectSame("int-u", NativeUint(smallSigned), a, smallSigned - a, nativeFrom(smallSigned - ea));
  expectSame("u*u32", a, word32, a * word32, nativeFrom(ea * word32));
  expectSame("u<int", a, NativeUint(smallSigned), a < NativeUint(smallSigned), ea < smallSigned);
  expectSame("u>=u64", a, word, a >= word, ea >= word);
  expectSame("u==u64", a, word, a == word, ea == word);
  if (word != 0) {
    expectSame("u/u64", a, word, a / word, nativeFrom(ea / word));
    expectSame("u%u64", a, word, a % word, nativeFrom(ea % word));
  }
  if (a != 0) expectSame("u64/u", word, a, word / a, nativeFrom(word / ea));
  expectSame("->u64", a, 0, uint64_t(a), uint64_t(ea));
  expectSame("->u32", a, 0, uint32_t(a), uint32_t(ea));
  expectSame("->u8", a, 0, uint8_t(a), uint8_t(ea));
  expectSame("->i64", a, 0, NativeUint(int64_t(a)), NativeUint(int64_t(ea)));
  expectSame("->bool", a, 0, bool(a), bool(ea));
  expectSame("!u", a, 0, !a, !ea);
  expectSame("~u", a, 0, ~a, nativeFrom(~ea));
  expectSame("-u", a, 0, -a, nativeFrom(-ea));
  const double nativeDouble = double(a), emulatedDouble = double(ea);
  ++g_comparisons;
  if (nativeDouble != emulatedDouble) reportMismatch("->double", a, 0, NativeUint(nativeDouble), NativeUint(emulatedDouble));
  EmulatedUint128 counter = ea;
  NativeUint nativeCounter = a;
  ++counter;
  ++nativeCounter;
  counter--;
  nativeCounter--;
  --counter;
  --nativeCounter;
  expectSame("u++--", a, 0, nativeCounter, nativeFrom(counter));
  expectSame("u from int", NativeUint(smallSigned), 0, NativeUint(smallSigned), nativeFrom(EmulatedUint128(smallSigned)));
  expectSame("u from i64", NativeUint(int64_t(word)), 0, NativeUint(int64_t(word)), nativeFrom(EmulatedUint128(int64_t(word))));
}

void compareSignedPair(NativeUint aBits, NativeUint bBits) {
  const NativeInt a = NativeInt(aBits), b = NativeInt(bBits);
  const EmulatedInt128 ea(emulatedFrom(aBits)), eb(emulatedFrom(bBits));
  const NativeInt minimum = NativeInt(NativeUint(1) << 127);
  expectSame("i+", aBits, bBits, NativeUint(NativeInt(aBits + bBits)), nativeFrom(ea + eb));
  expectSame("i-", aBits, bBits, NativeUint(NativeInt(aBits - bBits)), nativeFrom(ea - eb));
  expectSame("i*", aBits, bBits, aBits * bBits, nativeFrom(ea * eb));
  expectSame("i<", aBits, bBits, a < b, ea < eb);
  expectSame("i<=", aBits, bBits, a <= b, ea <= eb);
  expectSame("i>", aBits, bBits, a > b, ea > eb);
  expectSame("i>=", aBits, bBits, a >= b, ea >= eb);
  expectSame("i==", aBits, bBits, a == b, ea == eb);
  if (b != 0 && !(a == minimum && b == -1)) {
    expectSame("i/", aBits, bBits, NativeUint(a / b), nativeFrom(ea / eb));
    expectSame("i%", aBits, bBits, NativeUint(a % b), nativeFrom(ea % eb));
  }
  const unsigned shift = unsigned(bBits % 128);
  expectSame("i>>", aBits, shift, NativeUint(a >> shift), nativeFrom(ea >> shift));
  expectSame("i<<", aBits, shift, aBits << shift, nativeFrom(ea << shift));
  expectSame("i&", aBits, bBits, NativeUint(a & b), nativeFrom(ea & eb));
  expectSame("i+u", aBits, bBits, aBits + bBits, nativeFrom(ea + emulatedFrom(bBits)));
  expectSame("i<u", aBits, bBits, NativeUint(a) < bBits, ea < emulatedFrom(bBits));
  expectSame("-i", aBits, 0, NativeUint(-aBits), nativeFrom(-ea));
  expectSame("->i64", aBits, 0, NativeUint(int64_t(a)), NativeUint(int64_t(ea)));
  expectSame("->u64", aBits, 0, uint64_t(a), uint64_t(ea));
  expectSame("->bool", aBits, 0, bool(a), bool(ea));
  const double nativeDouble = double(a), emulatedDouble = double(ea);
  ++g_comparisons;
  if (nativeDouble != emulatedDouble) reportMismatch("i->double", aBits, 0, NativeUint(nativeDouble), NativeUint(emulatedDouble));
}

void compareSignedWithBuiltins(NativeUint aBits, int64_t word, uint64_t unsignedWord) {
  const NativeInt a = NativeInt(aBits);
  const EmulatedInt128 ea(emulatedFrom(aBits));
  expectSame("i+i64", aBits, NativeUint(word), NativeUint(a + word), nativeFrom(ea + word));
  expectSame("i*i64", aBits, NativeUint(word), NativeUint(a * word), nativeFrom(ea * word));
  expectSame("i-u64", aBits, unsignedWord, NativeUint(a - unsignedWord), nativeFrom(ea - unsignedWord));
  expectSame("i<i64", aBits, NativeUint(word), a < word, ea < word);
  expectSame("i>int0", aBits, 0, a > 0, ea > 0);
  expectSame("i<=int0", aBits, 0, a <= 0, ea <= 0);
  if (word != 0 && !(word == -1 && a == NativeInt(NativeUint(1) << 127))) {
    expectSame("i/i64", aBits, NativeUint(word), NativeUint(a / word), nativeFrom(ea / word));
    expectSame("i%i64", aBits, NativeUint(word), NativeUint(a % word), nativeFrom(ea % word));
  }
  expectSame("i from i64", NativeUint(word), 0, NativeUint(NativeInt(word)), nativeFrom(EmulatedInt128(word)));
  expectSame("i from u64", unsignedWord, 0, NativeUint(NativeInt(unsignedWord)), nativeFrom(EmulatedInt128(unsignedWord)));
  EmulatedInt128 compound = ea;
  NativeInt expected = a;
  compound += word;
  expected += word;
  compound >>= 3;
  expected >>= 3;
  compound -= EmulatedInt128(unsignedWord);
  expected -= NativeInt(unsignedWord);
  expectSame("i compound", aBits, NativeUint(word), NativeUint(expected), nativeFrom(compound));
}

}  // namespace

int main() {
  const std::vector<NativeUint> edges = edgeValues();
  for (NativeUint a : edges) {
    for (NativeUint b : edges) {
      compareUnsignedPair(a, b);
      compareSignedPair(a, b);
    }
  }

  SplitMix64 rng{0x464755474f313238ULL};
  for (int round = 0; round < 2000000; ++round) {
    const NativeUint a = randomOfWidth(rng, unsigned(rng.next() % 129));
    const NativeUint b = randomOfWidth(rng, unsigned(rng.next() % 129));
    compareUnsignedPair(a, b);
    compareSignedPair(a, b);
    const uint64_t word = rng.next() >> (rng.next() % 64);
    const int smallSigned = int(int32_t(rng.next()));
    compareUnsignedWithBuiltins(a, word, smallSigned, uint32_t(word));
    compareSignedWithBuiltins(a, int64_t(word) * ((rng.next() & 1) ? -1 : 1), word);
  }

  std::printf("int128 differential: %zu comparisons, 0 mismatches\n", g_comparisons);
  return 0;
}
