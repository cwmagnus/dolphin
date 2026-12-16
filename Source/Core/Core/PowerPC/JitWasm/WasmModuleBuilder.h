// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"

// Minimal WebAssembly binary encoder for the WebAssembly JIT (JitWasm).
//
// A module built here has exactly one defined function, exported as "b". Everything else is
// imported from module "e": the (shared) linear memory as "m", the main module's function table
// as "t", and functions as "f0", "f1", ...
// The JIT supplies those functions from the main module's function table (see
// Source/Web/library_dolphin.js), so generated code can call C++ code directly.
namespace WasmGen
{
enum class ValType : u8
{
  I32 = 0x7F,
  I64 = 0x7E,
  F32 = 0x7D,
  F64 = 0x7C,
  V128 = 0x7B,
};

namespace Op
{
enum : u8
{
  Unreachable = 0x00,
  Nop = 0x01,
  Block = 0x02,
  Loop = 0x03,
  If = 0x04,
  Else = 0x05,
  End = 0x0B,
  Br = 0x0C,
  BrIf = 0x0D,
  BrTable = 0x0E,
  Return = 0x0F,
  Call = 0x10,
  ReturnCallIndirect = 0x13,  // tail call extension
  Drop = 0x1A,
  Select = 0x1B,
  LocalGet = 0x20,
  LocalSet = 0x21,
  LocalTee = 0x22,
  GlobalGet = 0x23,
  I32Load = 0x28,
  I64Load = 0x29,
  F32Load = 0x2A,
  F64Load = 0x2B,
  I32Load8S = 0x2C,
  I32Load8U = 0x2D,
  I32Load16S = 0x2E,
  I32Load16U = 0x2F,
  I32Store = 0x36,
  I64Store = 0x37,
  F32Store = 0x38,
  F64Store = 0x39,
  I32Store8 = 0x3A,
  I32Store16 = 0x3B,
  I32Const = 0x41,
  I64Const = 0x42,
  I32Eqz = 0x45,
  I32Eq = 0x46,
  I32Ne = 0x47,
  I32LtS = 0x48,
  I32LtU = 0x49,
  I32GtS = 0x4A,
  I32GtU = 0x4B,
  I32LeS = 0x4C,
  I32LeU = 0x4D,
  I32GeS = 0x4E,
  I32GeU = 0x4F,
  I64Eqz = 0x50,
  I64Eq = 0x51,
  I64Ne = 0x52,
  I64LtS = 0x53,
  I64LtU = 0x54,
  I64GtS = 0x55,
  I64GtU = 0x56,
  I64LeS = 0x57,
  I64LeU = 0x58,
  I64GeS = 0x59,
  I64GeU = 0x5A,
  F64Eq = 0x61,
  F64Ne = 0x62,
  F64Lt = 0x63,
  F64Gt = 0x64,
  F64Le = 0x65,
  F64Ge = 0x66,
  I32Clz = 0x67,
  I32Ctz = 0x68,
  I32Add = 0x6A,
  I32Sub = 0x6B,
  I32Mul = 0x6C,
  I32DivS = 0x6D,
  I32DivU = 0x6E,
  I32And = 0x71,
  I32Or = 0x72,
  I32Xor = 0x73,
  I32Shl = 0x74,
  I32ShrS = 0x75,
  I32ShrU = 0x76,
  I32Rotl = 0x77,
  I32Rotr = 0x78,
  I64Add = 0x7C,
  I64Sub = 0x7D,
  I64Mul = 0x7E,
  I64And = 0x83,
  I64Or = 0x84,
  I64Xor = 0x85,
  I64Shl = 0x86,
  I64ShrS = 0x87,
  I64ShrU = 0x88,
  I64Rotl = 0x89,
  I64Rotr = 0x8A,
  F64Abs = 0x99,
  F64Neg = 0x9A,
  F64Add = 0xA0,
  F64Sub = 0xA1,
  F64Mul = 0xA2,
  F64Div = 0xA3,
  F32Mul = 0x94,
  F32Min = 0x96,
  F32Max = 0x97,
  I32WrapI64 = 0xA7,
  I32TruncF64S = 0xAA,
  I64ExtendI32S = 0xAC,
  I64ExtendI32U = 0xAD,
  F32ConvertI32S = 0xB2,
  F32DemoteF64 = 0xB6,
  F32Eq = 0x5B,
  F64PromoteF32 = 0xBB,
  I32ReinterpretF32 = 0xBC,
  I64ReinterpretF64 = 0xBD,
  F32ReinterpretI32 = 0xBE,
  F64ReinterpretI64 = 0xBF,
};
}  // namespace Op

// Instructions of one function body.
class FunctionBody
{
public:
  explicit FunctionBody(u32 num_params) : m_num_params(num_params) {}

  // Declares a new local and returns its index.
  u32 AddLocal(ValType type);

  void Emit(u8 opcode) { m_code.push_back(opcode); }
  void EmitU32(u32 value);
  void EmitS32(s32 value);
  void EmitS64(s64 value);

  void I32Const(s32 value);
  void I32Const(u32 value) { I32Const(static_cast<s32>(value)); }
  void I64Const(s64 value);
  void Call(u32 function_index);
  // Tail call through the imported function table (table 0); the callee index is on the stack.
  void ReturnCallIndirect(u32 type_index);
  void LocalGet(u32 index);
  void LocalSet(u32 index);
  void LocalTee(u32 index);
  void GlobalGet(u32 index);
  void Br(u32 depth);
  void BrIf(u32 depth);
  // Branches to depths[index] (the index is on the stack), or to default_depth if out of range.
  void BrTable(const std::vector<u32>& depths, u32 default_depth);
  // Structured control without a result value.
  void If();
  // Branch hints (the "metadata.code.branch_hint" custom section): the If or BrIf emitted next is
  // usually taken (the If's first arm runs), or usually not. Engines that know the section keep
  // the unlikely side out of the way: out of line, and with its register spills.
  void Likely() { m_hints.emplace_back(static_cast<u32>(m_code.size()), u8(1)); }
  void Unlikely() { m_hints.emplace_back(static_cast<u32>(m_code.size()), u8(0)); }
  void IfLikely()
  {
    Likely();
    If();
  }
  void IfUnlikely()
  {
    Unlikely();
    If();
  }
  void Block();
  void Loop();
  void Else() { Emit(Op::Else); }
  void End()
  {
    Emit(Op::End);
    m_depth--;
  }
  // Number of enclosing blocks (If/Block/Loop) at this point. A block opened at depth d is the
  // branch target Depth() - (d + 1) from inside it.
  u32 Depth() const { return m_depth; }
  void Return() { Emit(Op::Return); }

  // Memory access with the address on the stack. log2_align is a hint only.
  void Load(u8 opcode, u32 offset, u32 log2_align);
  void Store(u8 opcode, u32 offset, u32 log2_align);

  // Loads the 32-bit value at a fixed address in linear memory.
  void LoadAbs32(const void* address);
  // Stores a 32-bit value at a fixed address: call StoreAbs32Begin(), push the value, then
  // StoreAbs32End(address).
  void StoreAbs32Begin() { I32Const(0); }
  void StoreAbs32End(const void* address);

  const std::vector<u8>& GetCode() const { return m_code; }
  const std::vector<ValType>& GetLocals() const { return m_locals; }
  // (offset in GetCode(), 1 = likely) in emission order.
  const std::vector<std::pair<u32, u8>>& GetHints() const { return m_hints; }

private:
  u32 m_num_params;
  u32 m_depth = 0;
  std::vector<ValType> m_locals;
  std::vector<u8> m_code;
  std::vector<std::pair<u32, u8>> m_hints;
};

class ModuleBuilder
{
public:
  // Returns the index of a function type, adding it if needed.
  u32 AddFunctionType(const std::vector<ValType>& params, const std::vector<ValType>& results);

  // Adds an imported function ("e"."f<N>") and returns its function index. Imports must all be
  // added before the module is built; the defined function's index comes after them.
  u32 ImportFunction(u32 type_index);
  u32 GetNumImportedFunctions() const { return static_cast<u32>(m_imported_function_types.size()); }

  // A function the module defines. A non-empty name goes in the "name" section, where browser
  // and Node profilers show it.
  struct DefinedFunction
  {
    const FunctionBody* body;
    u32 type_index;
    std::string name;
  };
  // Builds the module with the given functions, exported as "b0", "b1"...
  std::vector<u8> Build(const std::vector<DefinedFunction>& functions) const;

private:
  struct FunctionType
  {
    std::vector<ValType> params;
    std::vector<ValType> results;
  };
  std::vector<FunctionType> m_types;
  std::vector<u32> m_imported_function_types;
};

}  // namespace WasmGen
