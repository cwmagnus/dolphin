// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoBackends/OGL/OGLVertexManager.h"

#include <algorithm>
#include <memory>

#include "Common/Align.h"
#include "Common/WebStats.h"
#include "Common/CommonTypes.h"
#include "Common/GL/GLExtensions/GLExtensions.h"
#include "Common/GL/GLUtil.h"
#include "Common/MathUtil.h"

#include "VideoBackends/OGL/OGLGfx.h"
#include "VideoBackends/OGL/OGLStreamBuffer.h"
#include "VideoBackends/OGL/OGLTexture.h"
#include "VideoBackends/OGL/ProgramShaderCache.h"

#include "VideoCommon/IndexGenerator.h"
#include "VideoCommon/Statistics.h"
#include "VideoCommon/VertexLoaderManager.h"
#include "VideoCommon/VideoConfig.h"

namespace OGL
{
static void CheckBufferBinding()
{
  // The index buffer is part of the VAO state, therefore we need to bind it first.
  if (!ProgramShaderCache::IsValidVertexFormatBound())
  {
    ProgramShaderCache::BindVertexFormat(
        static_cast<GLVertexFormat*>(VertexLoaderManager::GetCurrentVertexFormat()));
  }
}

VertexManager::VertexManager() = default;

VertexManager::~VertexManager()
{
#ifdef __EMSCRIPTEN__
  if (m_palette_texture)
    glDeleteTextures(1, &m_palette_texture);
  if (m_fb_copy_texture)
    glDeleteTextures(1, &m_fb_copy_texture);
  if (m_expand_texture)
    glDeleteTextures(1, &m_expand_texture);
  if (false)
#else
  if (g_backend_info.bSupportsPaletteConversion)
#endif
  {
    glDeleteTextures(static_cast<GLsizei>(m_texel_buffer_views.size()),
                     m_texel_buffer_views.data());
  }

  // VAO must be found when destroying the index buffer.
  CheckBufferBinding();
  m_texel_buffer.reset();
  m_index_buffer.reset();
  m_vertex_buffer.reset();
}

bool VertexManager::Initialize()
{
  if (!VertexManagerBase::Initialize())
    return false;

  m_vertex_buffer = StreamBuffer::Create(GL_ARRAY_BUFFER, VERTEX_STREAM_BUFFER_SIZE);
  m_index_buffer = StreamBuffer::Create(GL_ELEMENT_ARRAY_BUFFER, INDEX_STREAM_BUFFER_SIZE);
#ifndef __EMSCRIPTEN__
  if (g_ActiveConfig.UseVSForLinePointExpand() || g_backend_info.bSupportsDynamicVertexLoader)
#else
  if (g_backend_info.bSupportsDynamicVertexLoader)
#endif
  {
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, m_vertex_buffer->GetGLBufferId());
  }

#ifdef __EMSCRIPTEN__
  if (false)
#else
  if (g_backend_info.bSupportsPaletteConversion)
#endif
  {
    // The minimum MAX_TEXTURE_BUFFER_SIZE that the spec mandates is 65KB, we are asking for a 1MB
    // buffer here. This buffer is also used as storage for undecoded textures when compute shader
    // texture decoding is enabled, in which case the requested size is 32MB.
    GLint max_buffer_size;
    glGetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &max_buffer_size);
    m_texel_buffer = StreamBuffer::Create(
        GL_TEXTURE_BUFFER, std::min(max_buffer_size, static_cast<GLint>(TEXEL_STREAM_BUFFER_SIZE)));

    // Allocate texture views backed by buffer.
    static constexpr std::array<std::pair<TexelBufferFormat, GLenum>, NUM_TEXEL_BUFFER_FORMATS>
        format_mapping = {{
            {TEXEL_BUFFER_FORMAT_R8_UINT, GL_R8UI},
            {TEXEL_BUFFER_FORMAT_R16_UINT, GL_R16UI},
            {TEXEL_BUFFER_FORMAT_RGBA8_UINT, GL_RGBA8UI},
            {TEXEL_BUFFER_FORMAT_R32G32_UINT, GL_RG32UI},
        }};
    glGenTextures(static_cast<GLsizei>(m_texel_buffer_views.size()), m_texel_buffer_views.data());
    glActiveTexture(GL_MUTABLE_TEXTURE_INDEX);
    for (const auto& it : format_mapping)
    {
      glBindTexture(GL_TEXTURE_BUFFER, m_texel_buffer_views[it.first]);
      glTexBuffer(GL_TEXTURE_BUFFER, it.second, m_texel_buffer->GetGLBufferId());
    }
  }

  return true;
}

void VertexManager::UploadUtilityUniforms(const void* uniforms, u32 uniforms_size)
{
  InvalidateConstants();
  ProgramShaderCache::UploadConstants(uniforms, uniforms_size);
}

#ifdef __EMSCRIPTEN__
void VertexManager::CopyFramebufferForFetch()
{
  const auto* framebuffer = static_cast<const OGLFramebuffer*>(g_gfx->GetCurrentFramebuffer());
  const u32 width = framebuffer->GetWidth();
  const u32 height = framebuffer->GetHeight();
  glActiveTexture(GL_TEXTURE13);
  if (!m_fb_copy_texture || m_fb_copy_width != width || m_fb_copy_height != height)
  {
    if (m_fb_copy_texture)
      glDeleteTextures(1, &m_fb_copy_texture);
    glGenTextures(1, &m_fb_copy_texture);
    glBindTexture(GL_TEXTURE_2D, m_fb_copy_texture);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, width, height);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    m_fb_copy_width = width;
    m_fb_copy_height = height;
  }
  else
  {
    glBindTexture(GL_TEXTURE_2D, m_fb_copy_texture);
  }
  glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffer->GetFBO());
  glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, width, height);
  GetOGLGfx()->RestoreFramebufferBinding();
  glActiveTexture(GL_MUTABLE_TEXTURE_INDEX);
}
#endif

bool VertexManager::UploadTexelBuffer(const void* data, u32 data_size, TexelBufferFormat format,
                                      u32* out_offset)
{
#ifdef __EMSCRIPTEN__
  // Only palettes (TextureCacheBase::CreatePaletteEntryWithOffset) come here on WebGL: GPU texture
  // decoding needs compute shaders. They go to an R16UI texture on unit 12 (TextureConversionShader).
  WEB_FEATURE("palette-conversion");
  constexpr u32 ROW_TEXELS = 4096;
  if (format != TEXEL_BUFFER_FORMAT_R16_UINT || data_size > ROW_TEXELS * 2)
    return false;
  glActiveTexture(GL_TEXTURE12);
  if (!m_palette_texture)
  {
    glGenTextures(1, &m_palette_texture);
    glBindTexture(GL_TEXTURE_2D, m_palette_texture);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_R16UI, ROW_TEXELS, 1);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  }
  else
  {
    glBindTexture(GL_TEXTURE_2D, m_palette_texture);
  }
  glPixelStorei(GL_UNPACK_ALIGNMENT, 2);
  glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, data_size / 2, 1, GL_RED_INTEGER, GL_UNSIGNED_SHORT,
                  data);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
  glActiveTexture(GL_MUTABLE_TEXTURE_INDEX);
  ADDSTAT(g_stats.this_frame.bytes_uniform_streamed, data_size);
  *out_offset = 0;
  return true;
#endif
  if (data_size > m_texel_buffer->GetSize())
    return false;

  const u32 elem_size = GetTexelBufferElementSize(format);
  const auto dst = m_texel_buffer->Map(data_size, elem_size);
  std::memcpy(dst.first, data, data_size);
  ADDSTAT(g_stats.this_frame.bytes_uniform_streamed, data_size);
  *out_offset = dst.second / elem_size;
  m_texel_buffer->Unmap(data_size);

  // Bind the correct view to the texel buffer slot.
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_BUFFER, m_texel_buffer_views[static_cast<u32>(format)]);
  GetOGLGfx()->InvalidateTextureBinding(0);
  return true;
}

bool VertexManager::UploadTexelBuffer(const void* data, u32 data_size, TexelBufferFormat format,
                                      u32* out_offset, const void* palette_data, u32 palette_size,
                                      TexelBufferFormat palette_format, u32* out_palette_offset)
{
#ifdef __EMSCRIPTEN__
  return false;
#endif
  const u32 elem_size = GetTexelBufferElementSize(format);
  const u32 palette_elem_size = GetTexelBufferElementSize(palette_format);
  const u32 reserve_size = data_size + palette_size + palette_elem_size;
  if (reserve_size > m_texel_buffer->GetSize())
    return false;

  const auto dst = m_texel_buffer->Map(reserve_size, elem_size);
  const u32 palette_byte_offset = Common::AlignUp(data_size, palette_elem_size);
  std::memcpy(dst.first, data, data_size);
  std::memcpy(dst.first + palette_byte_offset, palette_data, palette_size);
  ADDSTAT(g_stats.this_frame.bytes_uniform_streamed, palette_byte_offset + palette_size);
  *out_offset = dst.second / elem_size;
  *out_palette_offset = (dst.second + palette_byte_offset) / palette_elem_size;
  m_texel_buffer->Unmap(palette_byte_offset + palette_size);

  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_BUFFER, m_texel_buffer_views[static_cast<u32>(format)]);
  GetOGLGfx()->InvalidateTextureBinding(0);

  glActiveTexture(GL_TEXTURE1);
  glBindTexture(GL_TEXTURE_BUFFER, m_texel_buffer_views[static_cast<u32>(palette_format)]);
  GetOGLGfx()->InvalidateTextureBinding(1);

  return true;
}

GLuint VertexManager::GetVertexBufferHandle() const
{
  return m_vertex_buffer->m_buffer;
}

GLuint VertexManager::GetIndexBufferHandle() const
{
  return m_index_buffer->m_buffer;
}

void VertexManager::ResetBuffer(u32 vertex_stride)
{
  CheckBufferBinding();

  auto buffer = m_vertex_buffer->Map(MAXVBUFFERSIZE, vertex_stride);
  m_cur_buffer_pointer = m_base_buffer_pointer = buffer.first;
  m_end_buffer_pointer = buffer.first + MAXVBUFFERSIZE;

  buffer = m_index_buffer->Map(MAXIBUFFERSIZE * sizeof(u16));
  m_index_generator.Start(reinterpret_cast<u16*>(buffer.first));
}

void VertexManager::CommitBuffer(u32 num_vertices, u32 vertex_stride, u32 num_indices,
                                 u32* out_base_vertex, u32* out_base_index)
{
  u32 vertex_data_size = num_vertices * vertex_stride;
  u32 index_data_size = num_indices * sizeof(u16);
  u32 vertex_upload_size = vertex_data_size;

  *out_base_vertex = vertex_stride > 0 ? (m_vertex_buffer->GetCurrentOffset() / vertex_stride) : 0;
  *out_base_index = m_index_buffer->GetCurrentOffset() / sizeof(u16);

#ifdef __EMSCRIPTEN__
  // The vertex buffer is always filled from offset 0 on WebGL (StreamBuffer::Create), so vertex 0
  // of the texture is base vertex 0.
  const PrimitiveType primitive = GetCurrentPrimitiveType();
  if ((primitive == PrimitiveType::Points || primitive == PrimitiveType::Lines) &&
      g_ActiveConfig.UseVSForLinePointExpand())
  {
    UploadExpandInput(m_base_buffer_pointer, vertex_data_size);
    // The indices are vertex * 4 + corner. The vertex ubershader still has vertex attributes, and
    // WebGL refuses draws whose indices go past the end of an attribute's buffer, so make the
    // buffer that long (the attributes aren't used in these draws).
    vertex_upload_size = std::min<u32>((num_vertices * 4 + 1) * vertex_stride,
                                       m_vertex_buffer->GetSize());
  }
#endif

  m_vertex_buffer->Unmap(vertex_upload_size);
  m_index_buffer->Unmap(index_data_size);

  ADDSTAT(g_stats.this_frame.bytes_vertex_streamed, vertex_data_size);
  ADDSTAT(g_stats.this_frame.bytes_index_streamed, index_data_size);
}

#ifdef __EMSCRIPTEN__
void VertexManager::UploadExpandInput(const u8* data, u32 size)
{
  WEB_FEATURE("line-point-expand");
  constexpr u32 ROW_WORDS = 4096;
  const u32 words = (size + 3) / 4;
  const u32 rows = (words + ROW_WORDS - 1) / ROW_WORDS;
  if (rows == 0)
    return;

  glActiveTexture(GL_TEXTURE11);
  if (rows > m_expand_texture_rows)
  {
    if (m_expand_texture)
      glDeleteTextures(1, &m_expand_texture);
    m_expand_texture_rows = std::max<u32>(MathUtil::NextPowerOf2(rows), 16);
    glGenTextures(1, &m_expand_texture);
    glBindTexture(GL_TEXTURE_2D, m_expand_texture);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_R32UI, ROW_WORDS, m_expand_texture_rows);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  }
  else
  {
    glBindTexture(GL_TEXTURE_2D, m_expand_texture);
  }

  const u32 full_rows = words / ROW_WORDS;
  const u32 rest = words % ROW_WORDS;
  if (full_rows != 0)
  {
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, ROW_WORDS, full_rows, GL_RED_INTEGER, GL_UNSIGNED_INT,
                    data);
  }
  if (rest != 0)
  {
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, full_rows, rest, 1, GL_RED_INTEGER, GL_UNSIGNED_INT,
                    data + full_rows * ROW_WORDS * 4);
  }
  glActiveTexture(GL_MUTABLE_TEXTURE_INDEX);
}
#endif

void VertexManager::BindCommittedBuffer(u32 /*vertex_stride*/)
{
  CheckBufferBinding();
}

void VertexManager::UploadUniforms()
{
  ProgramShaderCache::UploadConstants();
}
}  // namespace OGL
