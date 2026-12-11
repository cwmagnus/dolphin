// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#ifdef __EMSCRIPTEN__
#include <memory>
#include <vector>
#endif

#include "Common/Assert.h"
#include "Common/CommonTypes.h"
#include "Common/MemArena.h"

namespace Common
{
// A bit set backed by a LazyMemoryRegion.
class LazyMemoryRegionBitSet final
{
public:
  // Allocates backing memory and creates a bit set.
  // Allocating backing memory may fail; use IsValid to check for success.
  LazyMemoryRegionBitSet(size_t bits);

  bool IsValid() const { return m_valid; }

  void Clear();

  bool TestBit(size_t bit) const
  {
    CheckBitIndexReadable(bit);
#ifdef __EMSCRIPTEN__
    if (!m_pointer)
    {
      const u32* const chunk = m_chunks[bit / CHUNK_BITS].get();
      bit %= CHUNK_BITS;
      return chunk && (chunk[bit / 32] & (1 << (bit % 32))) != 0;
    }
#endif
    return (m_pointer[bit / 32] & (1 << (bit % 32))) != 0;
  }

  void SetBit(size_t bit)
  {
    CheckBitIndexWriteable(bit);
#ifdef __EMSCRIPTEN__
    if (!m_pointer)
    {
      u32* const chunk = GetChunk(bit / CHUNK_BITS);
      bit %= CHUNK_BITS;
      chunk[bit / 32] |= (1 << (bit % 32));
      return;
    }
#endif
    m_region.EnsureMemoryPageWritable(bit / 8);
    m_pointer[bit / 32] |= (1 << (bit % 32));
  }

  void ClearBit(size_t bit)
  {
    CheckBitIndexWriteable(bit);
#ifdef __EMSCRIPTEN__
    if (!m_pointer)
    {
      u32* const chunk = m_chunks[bit / CHUNK_BITS].get();
      bit %= CHUNK_BITS;
      if (chunk)
        chunk[bit / 32] &= ~(1 << (bit % 32));
      return;
    }
#endif
    m_region.EnsureMemoryPageWritable(bit / 8);
    m_pointer[bit / 32] &= ~(1 << (bit % 32));
  }

  void SetBits(size_t bits_start, size_t bits_end);

  void ClearBits(size_t bits_start, size_t bits_end);

  // On WebAssembly this is null for a set of more than CONTIGUOUS_BITS bits.
  const u32* GetRawMemory() const { return m_pointer; }

private:
#ifdef __EMSCRIPTEN__
  // Before m_valid, whose initializer fills it.
  std::vector<std::unique_ptr<u32[]>> m_chunks;
#endif
  LazyMemoryRegion m_region;
  u32* m_pointer;
  size_t m_bits;
  bool m_valid;

  bool Create(size_t bits);

#ifdef __EMSCRIPTEN__
  // WebAssembly can't reserve memory without committing it, and the sets with a bit for every
  // instruction in the address space are 128 MiB each. Those are kept as chunks that are
  // allocated when a bit in them is first set (m_pointer is null then).
  static constexpr size_t CONTIGUOUS_BITS = size_t(1) << 27;
  static constexpr size_t CHUNK_BITS = size_t(1) << 19;

  u32* GetChunk(size_t index)
  {
    if (!m_chunks[index])
      m_chunks[index] = std::make_unique<u32[]>(CHUNK_BITS / 32);
    return m_chunks[index].get();
  }
#endif

  void CheckBitIndexReadable(size_t bit) const
  {
    DEBUG_ASSERT_MSG(COMMON, m_valid, "LazyMemoryRegionBitSet isn't valid");
    DEBUG_ASSERT_MSG(COMMON, bit < m_bits,
                     "Tried to access bit {} in a LazyMemoryRegionBitSet with only {} bits", bit,
                     m_bits);
  }

  void CheckBitIndexWriteable(size_t bit)
  {
    CheckBitIndexReadable(bit);
    m_region.EnsureMemoryPageWritable(bit / 8);
  }

  void CheckBitIndicesWriteable(size_t bits_start, size_t bits_end);
};

}  // namespace Common
