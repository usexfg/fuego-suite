// Copyright (c) 2017-2026 Fuego Developers
// Copyright (c) 2018-2019 Conceal Network & Conceal Devs
// Copyright (c) 2016-2019 The Karbowanec developers
// Copyright (c) 2012-2018 The CryptoNote developers
//
// This file is part of Fuego.
//
// Fuego is free software distributed in the hope that it
// will be useful, but WITHOUT ANY WARRANTY; without even the
// implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
// PURPOSE. You can redistribute it and/or modify it under the terms
// of the GNU General Public License v3 or later versions as published
// by the Free Software Foundation. Fuego includes elements written
// by third parties. See file labeled LICENSE for more details.
// You should have received a copy of the GNU General Public License
// along with Fuego. If not, see <https://www.gnu.org/licenses/>.

#pragma once

#include "ISerializer.h"
#include "../Common/CapacityGrowth.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <list>
#include <map>
#include <string>
#include <set>
#include <type_traits>
#include <vector>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <stdexcept>
#include "../../external/parallel_hashmap/phmap.h"

using phmap::flat_hash_map;
using phmap::parallel_flat_hash_map;
namespace CryptoNote
{

template <typename T>
typename std::enable_if<std::is_pod<T>::value>::type
serializeAsBinary(std::vector<T> &value, Common::StringView name, CryptoNote::ISerializer &serializer)
{
  std::string blob;
  if (serializer.type() == ISerializer::INPUT)
  {
    serializer.binary(blob, name);

    const size_t blobSize = blob.size();

    value.resize(blobSize / sizeof(T));

    if (blobSize % sizeof(T) != 0)
    {
      throw std::runtime_error("Invalid blob size given!");
    }

    if (blobSize > 0)
    {
      memcpy(&value[0], blob.data(), blobSize);
    }
  }
else
{
  if (!value.empty())
  {
    blob.assign(reinterpret_cast<const char *>(&value[0]), value.size() * sizeof(T));
  }
  serializer.binary(blob, name);
}
} // namespace CryptoNote

template <typename T>
typename std::enable_if<std::is_pod<T>::value>::type
serializeAsBinary(std::list<T> &value, Common::StringView name, CryptoNote::ISerializer &serializer)
{
  std::string blob;
  if (serializer.type() == ISerializer::INPUT)
  {
    serializer.binary(blob, name);

    uint64_t count = blob.size() / sizeof(T);

    if (blob.size() % sizeof(T) != 0)
    {
      throw std::runtime_error("Invalid blob size given!");
    }

    const T *ptr = reinterpret_cast<const T *>(blob.data());

    while (count--)
    {
      value.push_back(*ptr++);
    }
  }
  else
  {
    if (!value.empty())
    {
      blob.resize(value.size() * sizeof(T));
      T *ptr = reinterpret_cast<T *>(&blob[0]);

      for (const auto &item : value)
      {
        *ptr++ = item;
      }
    }
    serializer.binary(blob, name);
  }
}

constexpr size_t MAX_PREALLOCATED_BYTES = 1024 * 1024;
constexpr size_t MAX_PREALLOCATED_MAP_ENTRIES = 16 * 1024;

template <typename T>
constexpr size_t preallocatedElements()
{
  return std::max<size_t>(1, MAX_PREALLOCATED_BYTES / sizeof(T));
}

template <typename Cont>
void growContainerCapacity(Cont &, size_t)
{
}

template <typename T, typename Alloc>
void growContainerCapacity(std::vector<T, Alloc> &value, size_t declaredCount)
{
  Common::growCapacityTowards(value, declaredCount, preallocatedElements<T>());
}

template <typename Cont>
void reserveDeclaredCount(Cont &, size_t)
{
}

template <typename T, typename Alloc>
void reserveDeclaredCount(std::vector<T, Alloc> &value, size_t declaredCount)
{
  value.reserve(std::min(declaredCount, preallocatedElements<T>()));
}

template <typename Cont>
void serializeArrayItems(Cont &value, size_t size, CryptoNote::ISerializer &serializer)
{
  if (serializer.type() == CryptoNote::ISerializer::INPUT)
  {
    if (value.size() > size)
    {
      value.resize(size);
    }
    reserveDeclaredCount(value, size);
  }

  size_t index = 0;
  for (auto &item : value)
  {
    serializer(const_cast<typename Cont::value_type &>(item), "");
    ++index;
  }

  for (; index < size; ++index)
  {
    growContainerCapacity(value, size);
    value.emplace_back();
    serializer(value.back(), "");
  }
}

template <typename Cont>
bool serializeContainer(Cont &value, Common::StringView name, CryptoNote::ISerializer &serializer)
{
  size_t size = value.size();
  if (!serializer.beginArray(size, name))
  {
    value.clear();
    return false;
  }

  serializeArrayItems(value, size, serializer);

  serializer.endArray();
  return true;
}

template <typename E>
bool serializeEnumClass(E &value, Common::StringView name, CryptoNote::ISerializer &serializer)
{
  static_assert(std::is_enum<E>::value, "E must be an enum class");

  typedef typename std::underlying_type<E>::type EType;

  if (serializer.type() == CryptoNote::ISerializer::INPUT)
  {
    EType numericValue;
    serializer(numericValue, name);
    value = static_cast<E>(numericValue);
  }
  else
  {
    auto numericValue = static_cast<EType>(value);
    serializer(numericValue, name);
  }

  return true;
}

template <typename T>
bool serialize(std::vector<T> &value, Common::StringView name, CryptoNote::ISerializer &serializer)
{
  return serializeContainer(value, name, serializer);
}

template <typename T>
bool serialize(std::list<T> &value, Common::StringView name, CryptoNote::ISerializer &serializer)
{
  return serializeContainer(value, name, serializer);
}

template <typename MapT, typename ReserveOp>
bool serializeMap(MapT &value, Common::StringView name, CryptoNote::ISerializer &serializer, ReserveOp reserve)
{
  size_t size = value.size();

  if (!serializer.beginArray(size, name))
  {
    value.clear();
    return false;
  }

  if (serializer.type() == CryptoNote::ISerializer::INPUT)
  {
    reserve(std::min(size, MAX_PREALLOCATED_MAP_ENTRIES));

    for (size_t i = 0; i < size; ++i)
    {
      typename MapT::key_type key;
      typename MapT::mapped_type v;

      serializer.beginObject("");
      serializer(key, "key");
      serializer(v, "value");
      serializer.endObject();

      value.insert(std::make_pair(std::move(key), std::move(v)));
    }
  }
  else
  {
    for (auto &kv : value)
    {
      serializer.beginObject("");
      serializer(const_cast<typename MapT::key_type &>(kv.first), "key");
      serializer(kv.second, "value");
      serializer.endObject();
    }
  }

  serializer.endArray();
  return true;
}

template <typename SetT>
bool serializeSet(SetT &value, Common::StringView name, CryptoNote::ISerializer &serializer)
{
  size_t size = value.size();

  if (!serializer.beginArray(size, name))
  {
    value.clear();
    return false;
  }

  if (serializer.type() == CryptoNote::ISerializer::INPUT)
  {
    for (size_t i = 0; i < size; ++i)
    {
      typename SetT::value_type key;
      serializer(key, "");
      value.insert(std::move(key));
    }
  }
  else
  {
    for (auto &key : value)
    {
      serializer(const_cast<typename SetT::value_type &>(key), "");
    }
  }

  serializer.endArray();
  return true;
}

template <typename K, typename Hash>
bool serialize(std::unordered_set<K, Hash> &value, Common::StringView name, CryptoNote::ISerializer &serializer)
{
  return serializeSet(value, name, serializer);
}

template <typename K, typename Cmp>
bool serialize(std::set<K, Cmp> &value, Common::StringView name, CryptoNote::ISerializer &serializer)
{
  return serializeSet(value, name, serializer);
}

template <typename K, typename V, typename Hash>
bool serialize(std::unordered_map<K, V, Hash> &value, Common::StringView name, CryptoNote::ISerializer &serializer)
{
  return serializeMap(value, name, serializer, [&value](size_t size) { value.reserve(size); });
}

template <typename K, typename V, typename Hash>
bool serialize(flat_hash_map<K, V, Hash> &value, Common::StringView name, CryptoNote::ISerializer &serializer)
{
  return serializeMap(value, name, serializer, [](size_t size) {});
}

template <typename K, typename V, typename Hash>
bool serialize(parallel_flat_hash_map<K, V, Hash> &value, Common::StringView name, CryptoNote::ISerializer &serializer)
{
  return serializeMap(value, name, serializer, [](size_t size) {});
}

  template <typename K, typename V, typename Hash>
  bool serialize(std::unordered_multimap<K, V, Hash> & value, Common::StringView name, CryptoNote::ISerializer & serializer)
  {
    return serializeMap(value, name, serializer, [&value](size_t size) { value.reserve(size); });
  }

  template <typename K, typename V, typename Hash>
  bool serialize(std::map<K, V, Hash> & value, Common::StringView name, CryptoNote::ISerializer & serializer)
  {
    return serializeMap(value, name, serializer, [](size_t size) {});
  }

  template <typename K, typename V, typename Hash>
  bool serialize(std::multimap<K, V, Hash> & value, Common::StringView name, CryptoNote::ISerializer & serializer)
  {
    return serializeMap(value, name, serializer, [](size_t size) {});
  }

  template <size_t size>
  bool serialize(std::array<uint8_t, size> & value, Common::StringView name, CryptoNote::ISerializer & s)
  {
    return s.binary(value.data(), value.size(), name);
  }

  template <typename T1, typename T2>
  void serialize(std::pair<T1, T2> & value, ISerializer & s)
  {
    s(value.first, "first");
    s(value.second, "second");
  }

  template <typename Element, typename Iterator>
  void writeSequence(Iterator begin, Iterator end, Common::StringView name, ISerializer & s)
  {
    size_t size = std::distance(begin, end);
    s.beginArray(size, name);
    for (Iterator i = begin; i != end; ++i)
    {
      s(const_cast<Element &>(*i), "");
    }
    s.endArray();
  }

  template <typename Element, typename Iterator>
  void readSequence(Iterator outputIterator, Common::StringView name, ISerializer & s)
  {
    size_t size = 0;
    s.beginArray(size, name);

    while (size--)
    {
      Element e;
      s(e, "");
      *outputIterator++ = std::move(e);
    }

    s.endArray();
  }

  //convinience function since we change block height type
  void serializeBlockHeight(ISerializer & s, uint32_t & blockHeight, Common::StringView name);

  //convinience function since we change global output index type
  void serializeGlobalOutputIndex(ISerializer & s, uint32_t & globalOutputIndex, Common::StringView name);

} // namespace CryptoNote
