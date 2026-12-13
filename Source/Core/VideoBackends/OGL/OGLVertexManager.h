// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <memory>

#include "Common/CommonTypes.h"
#include "Common/GL/GLExtensions/GLExtensions.h"
#include "VideoCommon/NativeVertexFormat.h"
#include "VideoCommon/VertexManagerBase.h"

namespace OGL
{
class StreamBuffer;
class GLVertexFormat : public NativeVertexFormat
{
public:
  GLVertexFormat(const PortableVertexDeclaration& vtx_decl);
  ~GLVertexFormat() override;

  GLuint VAO;
};

// Handles the OpenGL details of drawing lots of vertices quickly.
// Other functionality is moving out.
class VertexManager final : public VertexManagerBase
{
public:
  VertexManager();
  ~VertexManager() override;

  bool Initialize() override;

  void UploadUtilityUniforms(const void* uniforms, u32 uniforms_size) override;
  bool UploadTexelBuffer(const void* data, u32 data_size, TexelBufferFormat format,
                         u32* out_offset) override;
  bool UploadTexelBuffer(const void* data, u32 data_size, TexelBufferFormat format, u32* out_offset,
                         const void* palette_data, u32 palette_size,
                         TexelBufferFormat palette_format, u32* out_palette_offset) override;

  GLuint GetVertexBufferHandle() const;
  GLuint GetIndexBufferHandle() const;

protected:
  void ResetBuffer(u32 vertex_stride) override;
  void CommitBuffer(u32 num_vertices, u32 vertex_stride, u32 num_indices, u32* out_base_vertex,
                    u32* out_base_index) override;
  void BindCommittedBuffer(u32 vertex_stride) override;
  void UploadUniforms() override;
#ifdef __EMSCRIPTEN__
  void CopyFramebufferForFetch() override;
#endif

private:
#ifdef __EMSCRIPTEN__
  void UploadExpandInput(const u8* data, u32 size);

  // Vertices of line and point draws for expansion in the vertex shader (VertexShaderGen), which
  // can't read the vertex buffer on WebGL: an R32UI texture of 4096-word rows on unit 11.
  GLuint m_expand_texture = 0;
  u32 m_expand_texture_rows = 0;
  // Palettes for palette conversion (UploadTexelBuffer): an R16UI texture on unit 12.
  GLuint m_palette_texture = 0;
  // Copy of the framebuffer's colour for logic ops in the pixel shader (CopyFramebufferForFetch):
  // an RGBA8 texture on unit 13.
  GLuint m_fb_copy_texture = 0;
  u32 m_fb_copy_width = 0;
  u32 m_fb_copy_height = 0;
#endif
  std::unique_ptr<StreamBuffer> m_vertex_buffer;
  std::unique_ptr<StreamBuffer> m_index_buffer;
  std::unique_ptr<StreamBuffer> m_texel_buffer;
  std::array<GLuint, NUM_TEXEL_BUFFER_FORMATS> m_texel_buffer_views{};
};
}  // namespace OGL
