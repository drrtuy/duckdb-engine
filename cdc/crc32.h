#pragma once

#include <array>
#include <cstdint>
#include <string_view>

namespace myduck::cdc
{

inline uint32_t Crc32(std::string_view data)
{
  static const auto table = [] {
    std::array<uint32_t, 256> result{};
    for (uint32_t i = 0; i < 256; ++i)
    {
      uint32_t c = i;
      for (int bit = 0; bit < 8; ++bit) c = (c >> 1) ^ (0xedb88320U & (0U - (c & 1)));
      result[i] = c;
    }
    return result;
  }();
  uint32_t crc = ~0U;
  for (unsigned char c : data) crc = table[(crc ^ c) & 255] ^ (crc >> 8);
  return ~crc;
}

}
