// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/PowerPC/JitWasm/WasmModuleBuilder.h"

#include <string>
#include <utility>

#include "Common/Assert.h"

namespace WasmGen
{
namespace
{
void WriteU32(std::vector<u8>& out, u32 value)
{
  do
  {
    u8 byte = value & 0x7F;
    value >>= 7;
    if (value != 0)
      byte |= 0x80;
    out.push_back(byte);
  } while (value != 0);
}

void WriteS64(std::vector<u8>& out, s64 value)
{
  while (true)
  {
    const u8 byte = value & 0x7F;
    value >>= 7;  // arithmetic shift
    const bool done = (value == 0 && !(byte & 0x40)) || (value == -1 && (byte & 0x40));
    out.push_back(done ? byte : (byte | 0x80));
    if (done)
      break;
  }
}

void WriteName(std::vector<u8>& out, const std::string& name)
{
  WriteU32(out, static_cast<u32>(name.size()));
  out.insert(out.end(), name.begin(), name.end());
}

void WriteSection(std::vector<u8>& out, u8 id, const std::vector<u8>& contents)
{
  out.push_back(id);
  WriteU32(out, static_cast<u32>(contents.size()));
  out.insert(out.end(), contents.begin(), contents.end());
}
}  // namespace

u32 FunctionBody::AddLocal(ValType type)
{
  m_locals.push_back(type);
  return m_num_params + static_cast<u32>(m_locals.size()) - 1;
}

void FunctionBody::EmitU32(u32 value)
{
  WriteU32(m_code, value);
}

void FunctionBody::EmitS32(s32 value)
{
  WriteS64(m_code, value);
}

void FunctionBody::EmitS64(s64 value)
{
  WriteS64(m_code, value);
}

void FunctionBody::I32Const(s32 value)
{
  Emit(Op::I32Const);
  EmitS32(value);
}

void FunctionBody::I64Const(s64 value)
{
  Emit(Op::I64Const);
  EmitS64(value);
}

void FunctionBody::Call(u32 function_index)
{
  Emit(Op::Call);
  EmitU32(function_index);
}

void FunctionBody::ReturnCallIndirect(u32 type_index)
{
  Emit(Op::ReturnCallIndirect);
  EmitU32(type_index);
  EmitU32(0);  // table index
}

void FunctionBody::LocalGet(u32 index)
{
  Emit(Op::LocalGet);
  EmitU32(index);
}

void FunctionBody::LocalSet(u32 index)
{
  Emit(Op::LocalSet);
  EmitU32(index);
}

void FunctionBody::GlobalGet(u32 index)
{
  Emit(Op::GlobalGet);
  EmitU32(index);
}

void FunctionBody::LocalTee(u32 index)
{
  Emit(Op::LocalTee);
  EmitU32(index);
}

void FunctionBody::Br(u32 depth)
{
  Emit(Op::Br);
  EmitU32(depth);
}

void FunctionBody::BrTable(const std::vector<u32>& depths, u32 default_depth)
{
  Emit(Op::BrTable);
  EmitU32(static_cast<u32>(depths.size()));
  for (const u32 depth : depths)
    EmitU32(depth);
  EmitU32(default_depth);
}

void FunctionBody::BrIf(u32 depth)
{
  Emit(Op::BrIf);
  EmitU32(depth);
}

void FunctionBody::If()
{
  m_depth++;
  Emit(Op::If);
  Emit(0x40);  // no result
}

void FunctionBody::Block()
{
  m_depth++;
  Emit(Op::Block);
  Emit(0x40);
}

void FunctionBody::Loop()
{
  m_depth++;
  Emit(Op::Loop);
  Emit(0x40);
}

void FunctionBody::Load(u8 opcode, u32 offset, u32 log2_align)
{
  Emit(opcode);
  EmitU32(log2_align);
  EmitU32(offset);
}

void FunctionBody::Store(u8 opcode, u32 offset, u32 log2_align)
{
  Emit(opcode);
  EmitU32(log2_align);
  EmitU32(offset);
}

void FunctionBody::LoadAbs32(const void* address)
{
  // i32.const 0; i32.load offset=address. Using the offset immediate keeps the constant small.
  I32Const(0);
  Load(Op::I32Load, static_cast<u32>(reinterpret_cast<uintptr_t>(address)), 2);
}

void FunctionBody::StoreAbs32End(const void* address)
{
  Store(Op::I32Store, static_cast<u32>(reinterpret_cast<uintptr_t>(address)), 2);
}

u32 ModuleBuilder::AddFunctionType(const std::vector<ValType>& params,
                                   const std::vector<ValType>& results)
{
  for (u32 i = 0; i < m_types.size(); i++)
  {
    if (m_types[i].params == params && m_types[i].results == results)
      return i;
  }
  m_types.push_back({params, results});
  return static_cast<u32>(m_types.size() - 1);
}

u32 ModuleBuilder::ImportFunction(u32 type_index)
{
  ASSERT(type_index < m_types.size());
  m_imported_function_types.push_back(type_index);
  return static_cast<u32>(m_imported_function_types.size() - 1);
}

std::vector<u8> ModuleBuilder::Build(const std::vector<DefinedFunction>& functions) const
{
  const u32 num_imports = static_cast<u32>(m_imported_function_types.size());
  const u32 num_functions = static_cast<u32>(functions.size());
  std::vector<u8> out = {0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00};

  // Type section.
  {
    std::vector<u8> s;
    WriteU32(s, static_cast<u32>(m_types.size()));
    for (const FunctionType& type : m_types)
    {
      s.push_back(0x60);
      WriteU32(s, static_cast<u32>(type.params.size()));
      for (ValType t : type.params)
        s.push_back(static_cast<u8>(t));
      WriteU32(s, static_cast<u32>(type.results.size()));
      for (ValType t : type.results)
        s.push_back(static_cast<u8>(t));
    }
    WriteSection(out, 1, s);
  }

  // Import section: the shared memory, the function table, the immutable i32 global "w" (global 0,
  // see BlockCompiler::Compile), then the functions.
  {
    std::vector<u8> s;
    WriteU32(s, 3 + static_cast<u32>(m_imported_function_types.size()));
    WriteName(s, "e");
    WriteName(s, "m");
    s.push_back(0x02);  // memory
    s.push_back(0x03);  // limits: has maximum, shared
    WriteU32(s, 0);
    WriteU32(s, 65536);  // 4 GiB
    WriteName(s, "e");
    WriteName(s, "t");
    s.push_back(0x01);  // table
    s.push_back(0x70);  // funcref
    s.push_back(0x00);  // limits: minimum only
    WriteU32(s, 0);
    WriteName(s, "e");
    WriteName(s, "w");
    s.push_back(0x03);  // global
    s.push_back(static_cast<u8>(ValType::I32));
    s.push_back(0x00);  // immutable
    for (u32 i = 0; i < m_imported_function_types.size(); i++)
    {
      WriteName(s, "e");
      WriteName(s, "f" + std::to_string(i));
      s.push_back(0x00);  // function
      WriteU32(s, m_imported_function_types[i]);
    }
    WriteSection(out, 2, s);
  }

  // Function section.
  {
    std::vector<u8> s;
    WriteU32(s, num_functions);
    for (const DefinedFunction& function : functions)
      WriteU32(s, function.type_index);
    WriteSection(out, 3, s);
  }

  // Export section.
  {
    std::vector<u8> s;
    WriteU32(s, num_functions);
    for (u32 i = 0; i < num_functions; i++)
    {
      WriteName(s, "b" + std::to_string(i));
      s.push_back(0x00);  // function
      WriteU32(s, num_imports + i);
    }
    WriteSection(out, 7, s);
  }

  // Code section, and before it the branch hints, which are relative to the function's locals.
  {
    std::vector<u8> code;
    WriteU32(code, num_functions);
    std::vector<u8> hints;
    u32 functions_with_hints = 0;
    for (u32 i = 0; i < num_functions; i++)
    {
    const FunctionBody& body = *functions[i].body;
    std::vector<u8> func;
    // Locals, run-length encoded.
    std::vector<std::pair<u32, ValType>> groups;
    for (ValType t : body.GetLocals())
    {
      if (!groups.empty() && groups.back().second == t)
        groups.back().first++;
      else
        groups.emplace_back(1, t);
    }
    WriteU32(func, static_cast<u32>(groups.size()));
    for (const auto& [count, type] : groups)
    {
      WriteU32(func, count);
      func.push_back(static_cast<u8>(type));
    }
    if (!body.GetHints().empty())
    {
      functions_with_hints++;
      WriteU32(hints, num_imports + i);
      WriteU32(hints, static_cast<u32>(body.GetHints().size()));
      for (const auto& [offset, likely] : body.GetHints())
      {
        WriteU32(hints, static_cast<u32>(func.size()) + offset);
        hints.push_back(1);
        hints.push_back(likely);
      }
    }
    func.insert(func.end(), body.GetCode().begin(), body.GetCode().end());
    func.push_back(Op::End);

    WriteU32(code, static_cast<u32>(func.size()));
    code.insert(code.end(), func.begin(), func.end());
    }
    if (functions_with_hints != 0)
    {
      std::vector<u8> s;
      WriteName(s, "metadata.code.branch_hint");
      WriteU32(s, functions_with_hints);
      s.insert(s.end(), hints.begin(), hints.end());
      WriteSection(out, 0, s);
    }
    WriteSection(out, 10, code);
  }

  // Custom "name" section, function names subsection.
  {
    std::vector<u8> names;
    WriteU32(names, num_functions);
    for (u32 i = 0; i < num_functions; i++)
    {
      WriteU32(names, num_imports + i);
      WriteName(names, functions[i].name);
    }

    std::vector<u8> s;
    WriteName(s, "name");
    s.push_back(1);
    WriteU32(s, static_cast<u32>(names.size()));
    s.insert(s.end(), names.begin(), names.end());
    WriteSection(out, 0, s);
  }

  return out;
}

}  // namespace WasmGen
