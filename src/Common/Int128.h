// Copyright (c) 2024 Fuego Developers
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

#include <cstdint>
#include <cstring>
#include <stdexcept>

#if !defined(FUEGO_EMULATED_INT128) && (defined(__SIZEOF_INT128__) || defined(__GNUC__) || defined(__clang__))

#ifndef FUEGO_INT128_T_DEFINED
#define FUEGO_INT128_T_DEFINED
typedef          __int128  int128_t;
typedef unsigned __int128 uint128_t;
#endif

#elif defined(FUEGO_EMULATED_INT128) || (defined(_MSC_VER) && defined(_M_X64))

#include "Int128Emulated.h"

#ifndef FUEGO_UINT128_T_DEFINED
#define FUEGO_UINT128_T_DEFINED
typedef Fuego::EmulatedUint128 uint128_t;
typedef Fuego::EmulatedInt128 int128_t;
#endif

#else
#error "128-bit integer type not available on this platform"
#endif
