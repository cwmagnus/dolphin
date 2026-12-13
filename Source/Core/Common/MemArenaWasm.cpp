// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// MemArena for WebAssembly (Emscripten).
//
// WebAssembly linear memory is a single flat buffer with no mmap, page protection or aliasing,
// so the arena can't mirror memory. That's fine for the interpreters: MemoryManager::Init creates
// exactly one view per physical region at distinct offsets, and the fastmem arena (the only user of
// ReserveMemoryRegion/MapInMemoryRegion) is only created by native JITs.

#include "Common/MemArena.h"

#include <cstdlib>
#include <cstring>

#include "Common/Assert.h"
#include "Common/CommonTypes.h"
#include "Common/Logging/Log.h"
#include "Common/MsgHandler.h"

namespace Common
{
MemArena::MemArena() = default;

MemArena::~MemArena()
{
  ReleaseSHMSegment();
}

void MemArena::GrabSHMSegment(size_t size, std::string_view)
{
  ASSERT(!m_memory);
  // JitWasm's inline loads and stores don't check for page ends: an access in the last bytes of
  // the last view (MEM2) would reach up to 7 bytes past it. Pad so that stays in this allocation.
  constexpr size_t PADDING = 16;
  m_memory = static_cast<u8*>(std::calloc(size + PADDING, 1));
  if (!m_memory)
  {
    ERROR_LOG_FMT(MEMMAP, "Failed to allocate {} bytes of emulated memory", size);
    return;
  }
  m_memory_size = size;
}

void MemArena::ReleaseSHMSegment()
{
  std::free(m_memory);
  m_memory = nullptr;
  m_memory_size = 0;
}

void* MemArena::CreateView(s64 offset, size_t size)
{
  if (!m_memory || offset < 0 || static_cast<size_t>(offset) + size > m_memory_size)
  {
    ERROR_LOG_FMT(MEMMAP, "CreateView out of range: offset {:#x}, size {:#x}", offset, size);
    return nullptr;
  }
  return m_memory + offset;
}

void MemArena::ReleaseView(void*, size_t)
{
}

u8* MemArena::ReserveMemoryRegion(size_t)
{
  // No virtual address space to reserve. Callers treat nullptr as "fastmem unavailable".
  return nullptr;
}

void MemArena::ReleaseMemoryRegion()
{
}

void* MemArena::MapInMemoryRegion(s64, size_t, void*, bool)
{
  return nullptr;
}

bool MemArena::ChangeMappingProtection(void*, size_t, bool)
{
  return false;
}

void MemArena::UnmapFromMemoryRegion(void*, size_t)
{
}

size_t MemArena::GetPageSize() const
{
  // Emulated memory is managed at 4 KiB granularity; WebAssembly pages are 64 KiB but that
  // doesn't matter since nothing is mapped.
  return 0x1000;
}

LazyMemoryRegion::LazyMemoryRegion() = default;

LazyMemoryRegion::~LazyMemoryRegion()
{
  Release();
}

// TODO: WebAssembly can't lazily commit pages, so this is a real (zeroed) allocation. The JIT
// bit sets that use this cover the whole 32-bit address space; shrink them for wasm if memory use
// becomes a problem.
void* LazyMemoryRegion::Create(size_t size)
{
  ASSERT(!m_memory);

  if (size == 0)
    return nullptr;

  void* memory = std::calloc(size, 1);
  if (!memory)
  {
    NOTICE_LOG_FMT(MEMMAP, "Memory allocation of {} bytes failed.", size);
    return nullptr;
  }

  m_memory = memory;
  m_size = size;
  return memory;
}

void LazyMemoryRegion::Clear()
{
  ASSERT(m_memory);
  std::memset(m_memory, 0, m_size);
}

void LazyMemoryRegion::Release()
{
  std::free(m_memory);
  m_memory = nullptr;
  m_size = 0;
}

}  // namespace Common
