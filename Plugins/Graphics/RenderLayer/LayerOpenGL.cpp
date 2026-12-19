// OpenGL: the layer on RendererOpenGL's context, through RendererCore's native world callbacks (RendererCore/NativeWorld.h,
// as LayerVulkan.cpp). They are found by name in RendererCore.dll (C exports), so this plugin depends on neither
// RendererCore nor RendererOpenGL. reshade::opengl::device_impl and device_context_impl wrap RendererOpenGL's HGLRC,
// which is current on the thread running the callbacks: a callback's GL calls land in the frame in order.
//
// Contract (RendererOpenGL's): the scene is a GL_RGBA8 texture and the depth a GL_DEPTH32F_STENCIL8 one, both
// top-down (texel row 0 is the top of the screen) and drawn with GL_LOWER_LEFT; depth holds Direct3D's 0..1 z.
// Effects are written for Direct3D (NDC y = +1 at the top, z from 0 to 1): Program.cpp generates GLSL with the
// vertical flip (as ReShade's runtime does), so NDC y = -1, row 0, is the top, and BoundPipeline sets a 0..1 clip depth
// after every pipeline bind (ReShade's bind_pipeline sets GL's -1..1). gl_FragCoord then counts rows from the top too.
// The renderer binds all its own state again after each callback (EndWorldCallback), so End restores nothing.
//
// Transient vertices go to one stream buffer, written at increasing offsets without synchronization and orphaned when
// full (GL keeps the old storage alive for the draws that use it). Kept buffers are replaced by new ones: GL keeps a
// deleted buffer alive until the GPU is done with it.
//
// GL hands out texture names, not objects with a lifetime callback: framebuffers ReShade made on the scene and depth
// are dropped whenever those names or the frame size change, so a reused name never draws into a stale attachment.
#include "Layer.h"

#include "RoPlugin.h"

#include "../RendererCore/NativeWorld.h"

#include <opengl/opengl_impl_device.hpp>
#include <opengl/opengl_impl_device_context.hpp>
#include <opengl/opengl_impl_type_convert.hpp>

#include <algorithm>
#include <cstring>
#include <memory>

namespace renderlayer {
  namespace {
    using namespace reshade::api;
    using reshade::opengl::make_resource_handle;
    using reshade::opengl::make_resource_view_handle;

    const RoHostApi* g_host;
    using NativeApiFn = unsigned (*)();
    using SequenceFn = unsigned (*)();
    using TextureFn = bool (*)(const void*, std::uint64_t*, std::uint64_t*, unsigned*, unsigned*);
    NativeApiFn g_nativeApi;
    SequenceFn g_sequence;  // RendererCore_DrawingSequence
    TextureFn g_texture;    // RendererCore_NativeTexture

    std::unique_ptr<reshade::opengl::device_impl> g_device;
    std::unique_ptr<reshade::opengl::device_context_impl> g_list;
    HGLRC g_context = nullptr;
    bool g_unsupported;  // the context lacks what ReShade needs: logged once, nothing drawn
    HGLRC g_unsupportedContext = nullptr;

    resource g_nullTexture = {};
    resource_view g_nullView = {};

    // What the framebuffers ReShade made were built on.
    struct Scene {
      std::uint64_t scene = 0, depth = 0;
      unsigned width = 0, height = 0;
    } g_scene;

    struct Stream {
      GLuint name = 0;
      GLsizeiptr size = 0, head = 0;
    } g_stream;
    constexpr GLsizeiptr kStreamSize = 4 * 1024 * 1024;

    const NativeWorldContext* g_world;

    const GladGLContext& Gl() { return g_device->_dispatch_table; }

    GLADapiproc Load(void*, const char* name) {
      // wglGetProcAddress answers extensions and core functions past 1.1; opengl32.dll exports 1.1's.
      const PROC proc = wglGetProcAddress(name);
      const auto value = reinterpret_cast<std::intptr_t>(proc);
      if (value != 0 && value != 1 && value != 2 && value != 3 && value != -1) return reinterpret_cast<GLADapiproc>(proc);
      static const HMODULE opengl = GetModuleHandleW(L"opengl32.dll");
      return opengl ? reinterpret_cast<GLADapiproc>(GetProcAddress(opengl, name)) : nullptr;
    }

    void ReleaseAll() {
      if (!g_device) return;
      ReleaseDevice(g_device.get());
      if (g_nullView != 0) g_device->destroy_resource_view(g_nullView);
      if (g_nullTexture != 0) g_device->destroy_resource(g_nullTexture);
      g_nullView = {};
      g_nullTexture = {};
      if (g_stream.name) Gl().DeleteBuffers(1, &g_stream.name);
      g_stream = {};
      g_scene = {};
      g_list.reset();
      g_device.reset();
      g_context = nullptr;
    }

    constexpr uint32_t kZero = 0;

    // A 1x1 texture reading 0 (transparent black), for unset texture slots.
    bool CreateNull() {
      const subresource_data zero = {const_cast<uint32_t*>(&kZero), 4, 4};
      if (!g_device->create_resource(resource_desc(1, 1, 1, 1, format::r8g8b8a8_unorm, 1, memory_heap::default_, resource_usage::shader_resource),
                                     &zero, resource_usage::shader_resource, &g_nullTexture))
        return false;
      return g_device->create_resource_view(g_nullTexture, resource_usage::shader_resource, resource_view_desc(format::r8g8b8a8_unorm), &g_nullView);
    }

    bool Attach(const NativeWorldContext& context) {
      const auto hglrc = reinterpret_cast<HGLRC>(static_cast<std::uintptr_t>(context.device));
      if (g_unsupported && g_unsupportedContext == hglrc) return false;
      if (g_context != hglrc) {
        // A context comes after the previous one's release (NativeWorldLayer::release), so nothing is left here.
        ReleaseAll();
        g_unsupported = false;
        GladGLContext gl = {};
        const int version = gladLoadGLContextUserPtr(&gl, &Load, nullptr);
        if (!version || !gl.VERSION_4_5) {
          g_unsupported = true;
          g_unsupportedContext = hglrc;
          g_host->Log("%s: RendererOpenGL's context is not OpenGL 4.5; no effects", kName);
          return false;
        }
        const auto hdc = reinterpret_cast<HDC>(static_cast<std::uintptr_t>(context.instance));
        g_device = std::make_unique<reshade::opengl::device_impl>(hdc, hglrc, gl);
        g_list = std::make_unique<reshade::opengl::device_context_impl>(g_device.get(), hglrc);
        g_context = hglrc;
        if (!CreateNull()) {
          g_host->Log("%s: cannot set up the OpenGL layer on RendererOpenGL's context; no effects", kName);
          ReleaseAll();
          g_unsupported = true;
          g_unsupportedContext = hglrc;
          return false;
        }
        g_host->Log("%s: OpenGL layer on RendererOpenGL's context (OpenGL %d.%d)", kName, GLAD_VERSION_MAJOR(version), GLAD_VERSION_MINOR(version));
      }
      if (g_scene.scene != context.scene || g_scene.depth != context.depth || g_scene.width != context.width || g_scene.height != context.height) {
        // Destroying a null view only makes the context drop its framebuffers (opengl_impl_device.cpp).
        g_device->destroy_resource_view({0});
        g_scene = {context.scene, context.depth, context.width, context.height};
      }
      g_list->update_default_framebuffer(context.width, context.height);
      g_world = &context;
      return true;
    }

    // ---- Backend ----

    resource_view TextureView(std::uint64_t name) { return make_resource_view_handle(GL_TEXTURE_2D, static_cast<GLuint>(name)); }

    bool Begin(const RenderLayerFrame&) { return true; }
    void End(const RenderLayerFrame&) {}

    // After bind_pipeline: Direct3D's 0..1 clip depth, as the depth buffer holds (ReShade's bind sets -1..1).
    void BoundPipeline(const RenderLayerFrame&) { Gl().ClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE); }

    resource_view ReadDepth(const RenderLayerFrame&) {
      const auto depth = static_cast<GLuint>(g_world->depth);
      // A depth-stencil texture samples its depth in this mode (the default, set in case it was changed).
      Gl().TextureParameteri(depth, GL_DEPTH_STENCIL_TEXTURE_MODE, GL_DEPTH_COMPONENT);
      return TextureView(depth);
    }

    resource_view WorldDepth(const RenderLayerFrame&, format& depthFormat) {
      depthFormat = reshade::opengl::convert_format(static_cast<GLenum>(g_world->depthFormat));
      return TextureView(g_world->depth);
    }

    // Writes `bytes` into the stream buffer; `offset` is where.
    bool Stage(const void* data, size_t bytes, GLintptr& offset) {
      const GladGLContext& gl = Gl();
      const auto size = static_cast<GLsizeiptr>(bytes);
      GLsizeiptr start = (g_stream.head + 15) & ~GLsizeiptr(15);
      if (!g_stream.name || start + size > g_stream.size) {
        if (!g_stream.name || size > g_stream.size) {
          if (g_stream.name) gl.DeleteBuffers(1, &g_stream.name);
          g_stream.size = std::max(kStreamSize, g_stream.size);
          while (g_stream.size < size) g_stream.size *= 2;
          gl.CreateBuffers(1, &g_stream.name);
        }
        // New storage (orphaning): what draws already recorded keep reading the old one.
        gl.NamedBufferData(g_stream.name, g_stream.size, nullptr, GL_STREAM_DRAW);
        start = 0;
      }
      void* const mapped =
          gl.MapNamedBufferRange(g_stream.name, start, size, GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_RANGE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
      if (!mapped) return false;
      std::memcpy(mapped, data, bytes);
      gl.UnmapNamedBuffer(g_stream.name);
      g_stream.head = start + size;
      offset = start;
      return true;
    }

    bool Draw(const RenderLayerFrame& frame, const void* vertices, unsigned count, unsigned stride) {
      GLintptr offset = 0;
      if (!Stage(vertices, size_t(count) * stride, offset)) return false;
      const resource buffer = make_resource_handle(GL_BUFFER, g_stream.name);
      const uint64_t start = static_cast<uint64_t>(offset);
      frame.list->bind_vertex_buffers(0, 1, &buffer, &start, &stride);
      frame.list->draw(count, 1, 0, 0);
      return true;
    }

    resource_view GameTexture(const RenderLayerFrame&, const void* texture) {
      std::uint64_t image = 0, view = 0;
      unsigned width = 0, height = 0;
      if (!g_texture || !g_texture(texture, &image, &view, &width, &height)) return {0};
      return TextureView(view);
    }

    bool UploadBuffer(const RenderLayerFrame& frame, RenderLayerBuffer& buffer, const void* data, size_t bytes) {
      // GL keeps the old buffer's storage until the draws recorded with it are done.
      if (buffer.buffer != 0) frame.device->destroy_resource(buffer.buffer);
      buffer = {};
      if (bytes == 0) return true;
      const subresource_data initial = {const_cast<void*>(data), 0, 0};
      if (!frame.device->create_resource(resource_desc(bytes, memory_heap::default_, resource_usage::vertex_buffer), &initial,
                                         resource_usage::vertex_buffer, &buffer.buffer))
        return false;
      buffer.size = bytes;
      return true;
    }

    bool UpdateTexture(const RenderLayerFrame& frame, resource texture, const void* data, unsigned rowPitch, unsigned slicePitch) {
      frame.device->update_texture_region({const_cast<void*>(data), rowPitch, slicePitch}, texture, 0, nullptr);
      return true;
    }

    bool CopyTarget(const RenderLayerFrame& frame, resource destination) { return CopyTargetCommon(frame, destination); }

    void Clear(const RenderLayerFrame& frame, RenderLayerTarget& target, const float color[4], float depth) {
      // GL's clears obey the write masks and the scissor test the last pipeline left.
      const GladGLContext& gl = Gl();
      gl.ColorMaski(0, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
      gl.DepthMask(GL_TRUE);
      gl.Disable(GL_SCISSOR_TEST);
      ClearCommon(frame, target, color, depth);
    }

    RenderLayerBackend kBackend = [] {
      RenderLayerBackend backend = {Begin, End, CopyTarget, ReadDepth, Draw, WorldDepth, Clear, GameTexture, UploadBuffer, UpdateTexture, {0},
                                    nullptr, nullptr};
      backend.boundPipeline = BoundPipeline;
      return backend;
    }();

    unsigned g_published[4];

    RenderLayerFrame Frame(const NativeWorldContext& context) {
      const unsigned published = g_published[g_sequence() % 4];
      SetDrawing(published);
      kBackend.nullTexture = g_nullView;
      return {g_device.get(), g_list.get(), TextureView(context.scene), make_resource_handle(GL_TEXTURE_2D, static_cast<GLuint>(context.scene)),
              reshade::opengl::convert_format(static_cast<GLenum>(context.sceneFormat)), context.width, context.height, &kBackend, &context,
              published};
    }

    void WorldStage(const NativeWorldContext& context, void*) {
      if (!HasWorldCallbacks() || !Attach(context)) return;
      RunWorldCallbacks(Frame(context));
    }

    void StageStage(const NativeWorldContext& context, unsigned stage, void*) {
      if (!HasStageCallbacks() || !Attach(context)) return;
      RunStageCallbacks(Frame(context), static_cast<RenderLayerStage>(stage));
    }

    bool DrawWanted(const void* command, void*) {
      SetDrawing(g_published[g_sequence() % 4]);
      return HasDrawCallbacks() && WantsDraw(command);
    }

    bool DrawStage(const NativeWorldContext& context, const NativeWorldDraw& draw, void*) {
      if (!HasDrawCallbacks() || !WantsDraw(draw.command) || !Attach(context)) return false;
      const RenderLayerFrame frame = Frame(context);
      RenderLayerDraw args = {&frame, draw.command, TextureView(draw.textureView), draw.continued, false, 0.0f, 255.0f};
      AlphaRange(draw.alphaTest, draw.alphaFunction, draw.alphaReference, args.alphaMin, args.alphaMax);
      // `bound` stays false: RendererOpenGL binds its own state between draws, so a continued draw binds again.
      return RunDrawCallbacks(args);
    }

    void PublishOpenGL(unsigned sequence, void*) {
      g_published[sequence % 4] = renderlayer::Publish();
    }

    bool Demand(unsigned sequence, unsigned stage) {
      const unsigned published = g_published[sequence % 4];
      return stage == 3 ? DrawsIn(published) : NeedsPass(published, stage);
    }

    // With the renderer's context current (NativeWorld.h), before it is deleted.
    void Release(void*) {
      ReleaseAll();
      g_unsupported = false;
      g_unsupportedContext = nullptr;
    }

    const void* Original(const void* command) { return command; }
  }

  bool RegisterLayerOpenGL(const RoHostApi* host) {
    g_host = host;
    const HMODULE module = GetModuleHandleA("RendererCore.dll");
    if (!module) return false;
    using SetWorld = bool (*)(const NativeWorldLayer*);
    const auto setWorld = reinterpret_cast<SetWorld>(GetProcAddress(module, "RendererCore_SetNativeWorld"));
    g_nativeApi = reinterpret_cast<NativeApiFn>(GetProcAddress(module, "RendererCore_NativeApi"));
    g_sequence = reinterpret_cast<SequenceFn>(GetProcAddress(module, "RendererCore_DrawingSequence"));
    g_texture = reinterpret_cast<TextureFn>(GetProcAddress(module, "RendererCore_NativeTexture"));
    if (!setWorld || !g_nativeApi || !g_sequence || !g_texture) return false;
    // Native renderers draw the game's own commands (no copies).
    SetOriginalCommand(&Original);
    // GL names have no forget notification: the textures handed out live until the renderer releases them.
    static const NativeWorldLayer layer = {&WorldStage, &StageStage, &DrawStage, &DrawWanted, &PublishOpenGL, &Demand, nullptr, nullptr, &Release};
    return setWorld(&layer);
  }

  bool ActiveOpenGL() {
    return g_nativeApi && g_nativeApi() == NativeWorldApi_OpenGL;
  }
}
