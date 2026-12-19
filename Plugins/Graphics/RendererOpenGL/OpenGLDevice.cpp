#include "OpenGLDevice.h"
#include "RendererCoreApi.h"
#include "NativeShaders.h"
#include "FastShaders.h"
#include "NativeWorld.h"
#include "../RendererCore/FastDraw.h"

#include <GL/gl.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <deque>
#include <string>
#include <unordered_map>

namespace {
  // The Windows GL import library stops at 1.1. Resolve the 4.5 entry points for this pixel format only.
  constexpr GLenum framebuffer = 0x8D40, colorAttachment = 0x8CE0, depthStencilAttachment = 0x821A, complete = 0x8CD5;
  // Effects (RenderLayer) may use the stencil, as on Direct3D: the scene's depth has one, cleared with the depth.
  constexpr GLenum depth32fStencil8 = 0x8CAD, bgra = 0x80E1, streamDraw = 0x88E0, uniformBuffer = 0x8A11;
  constexpr GLenum vertexShader = 0x8B31, fragmentShader = 0x8B30;
  constexpr GLenum compileStatus = 0x8B81, linkStatus = 0x8B82;
  constexpr GLenum clampEdge = 0x812F, clampBorder = 0x812D, constantColor = 0x8001, inverseConstantColor = 0x8002;
  constexpr GLenum storageBuffer = 0x90D2, numExtensions = 0x821D;
  constexpr GLenum maxTextureUnits = 0x8872, uniformAlignment = 0x8A34, storageAlignment = 0x90DF;
  constexpr GLenum lowerLeft = 0x8CA1, upperLeft = 0x8CA2, negativeOneToOne = 0x935E;
  constexpr GLenum syncGpuComplete = 0x9117, alreadySignaled = 0x911A, conditionSatisfied = 0x911C, waitFailed = 0x911D;
  constexpr GLbitfield syncFlush = 0x1;
  constexpr GLbitfield mapWrite = 0x0002, mapPersistent = 0x0040, mapCoherent = 0x0080, dynamicStorage = 0x0100;
  constexpr GLenum pixelPackBuffer = 0x88EB, pixelUnpackBuffer = 0x88EC;
  constexpr GLenum framebufferSrgb = 0x8DB9, alphaToCoverage = 0x809E, depthClamp = 0x864F, rasterizerDiscard = 0x8C89;
  constexpr GLenum primitiveRestart = 0x8F9D, primitiveRestartFixed = 0x8D69, sampleMask = 0x8E51, programPointSize = 0x8642;
  using GLsync = struct GLsyncObject*;

  constexpr UINT kMaxSpriteUnits = 16;
  // Streaming ring for constants, vertices, indices and sprite records. One allocation stays under a quarter of it.
  constexpr std::size_t kRingBytes = 32u << 20;
  constexpr std::size_t kRingLimit = kRingBytes / 4;
  constexpr UINT kSpriteChunk = UINT(kRingLimit / 2 / 144);
  // Frames that keep the scene texture after a readback: screenshots and back buffer locks come in runs.
  constexpr UINT kSceneHold = 32;
  static_assert(sizeof(SpriteQuad::Vertex) == 32);

  struct SpriteRecord { SpriteQuad::Vertex corners[4]; std::uint64_t selector; std::uint64_t pad; }; // std430 Sprite
  static_assert(sizeof(SpriteRecord) == 144);

  UINT SamplerIndex(UINT address) {
    UINT mode = address & 255;
    return (mode == D3DTADDRESS_CLAMP ? 1 : mode == D3DTADDRESS_BORDER ? 2 : 0) + ((address & 256) ? 3 : 0);
  }

  template<class T>
  T Extension(const char* name) {
    PROC proc = wglGetProcAddress(name);
    const auto value = reinterpret_cast<std::uintptr_t>(proc);
    return value <= 3 || value == ~std::uintptr_t(0) ? nullptr : reinterpret_cast<T>(proc);
  }

  GLenum Blend(UINT factor, bool source, bool textureTarget) {
    factor = OpaqueBlend(factor, textureTarget);
    if (!factor) return source ? GL_ONE : GL_ZERO;
    if (factor == D3DBLEND_BOTHSRCALPHA) return source ? GL_SRC_ALPHA : GL_ONE_MINUS_SRC_ALPHA;
    if (factor == D3DBLEND_BOTHINVSRCALPHA) return source ? GL_ONE_MINUS_SRC_ALPHA : GL_SRC_ALPHA;
    constexpr GLenum factors[] = {0, GL_ZERO, GL_ONE, GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR, GL_SRC_ALPHA,
                                  GL_ONE_MINUS_SRC_ALPHA, GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA, GL_DST_COLOR,
                                  GL_ONE_MINUS_DST_COLOR, GL_SRC_ALPHA_SATURATE, 0, 0, constantColor, inverseConstantColor};
    return factors[factor];
  }

  GLuint Name(const GpuResource& texture) {
    return static_cast<GLuint>(reinterpret_cast<std::uintptr_t>(texture.native));
  }

  // RendererOpenGL_RequestReadback: set while a device is initialized; the request is consumed by the next Present.
  volatile LONG g_deviceActive = 0, g_readbackRequested = 0;

  std::size_t RoundUp(std::size_t value, std::size_t align) {
    return (value + align - 1) / align * align;
  }

  // World callbacks (NativeWorld.h): RenderLayer draws effects with this device's context, which stays current on the
  // thread drawing the queues, into the scene texture and its depth texture (sceneFbo).
  struct OpenGLDevice final : NativeDevice, FastDraw, NativeWorldDevice {
    struct Current : QueueContext {
      bool valid;
      Current(HDC window, HGLRC context) : valid(Bind(*this, window, context)) {}

      static bool Bind(QueueContext& previous, HDC window, HGLRC context) {
        if (!context) return false;
        HGLRC gl = wglGetCurrentContext();
        if (gl == context) return true;
        previous.data[0] = wglGetCurrentDC();
        previous.data[1] = gl;
        previous.restore = [](void** data) {
          wglMakeCurrent(static_cast<HDC>(data[0]), static_cast<HGLRC>(data[1]));
        };
        return wglMakeCurrent(window, context) != FALSE;
      }
    };

    // Persistently mapped, coherent stream buffer. Space is recycled only behind fences the GPU has passed: one per
    // presented frame, plus one when a single frame would overrun the ring. Without a mapping (driver refusal) the
    // same offsets are written with BufferSubData. epoch changes whenever space is recycled, invalidating caches
    // of data left in the ring.
    struct Ring {
      GLuint buffer = 0;
      std::uint8_t* mapped = nullptr;
      std::size_t head = 0;
      std::uint64_t total = 0, retired = 0, epoch = 0;
      struct FencePoint { GLsync sync; std::uint64_t total; bool frameEnd; };
      std::deque<FencePoint> fences;
      std::vector<std::uint8_t> scratch;
    } ring;

    HWND window = nullptr;
    HDC dc = nullptr;
    HGLRC context = nullptr;
    BOOL (WINAPI* swapInterval)(int) = nullptr;
    int interval = -1;
    GLuint scene = 0, depth = 0, white = 0;
    GLuint sceneFbo = 0, targetFbo = 0, readFbo = 0;
    GLuint vao = 0, vertices = 0, indices = 0;
    GLuint samplers[6] = {};
    UINT width = 0, height = 0;
    UINT lastKey = ~0u;
    GLuint nativeProgram = 0;
    std::size_t uniformAlign = 256, storageAlign = 256;

    // Bound state, so unchanged bindings are not issued again.
    GLuint boundFbo = ~0u, attachedTarget = 0, currentProgram = ~0u, currentVao = ~0u;
    UINT viewportWidth = 0, viewportHeight = 0;
    GLenum clipOrigin = lowerLeft;
    GLuint boundTextures[2 + kMaxSpriteUnits] = {}, boundSamplers[2 + kMaxSpriteUnits] = {};
    GLuint vaoBuffer = ~0u, vaoElements = ~0u;
    UINT vaoStride = 0, vaoTexcoord1 = ~0u;
    DrawConstants boundConstants = {};
    std::uint64_t constantsEpoch = ~0ull;

    // Direct rendering: a frame whose first scene operation clears color and depth draws into the window's back
    // buffer, with an upper-left clip origin so rows and facing match the scene texture. Readbacks copy what the
    // frame drew so far into the scene texture, and the next kSceneHold frames render there again.
    enum class Frame { Undecided, Scene, Direct };
    enum class Use { Clear, Overwrite, Build };
    Frame mode = Frame::Undecided;
    // PresentationRate: with VSync off, SwapBuffers runs at most once per period; frames between are still rendered.
    LONGLONG presentPeriod = 0, nextPresent = 0;
    bool directEnabled = true, directCapable = false, sceneStale = false;
    UINT sceneHold = 0;
    bool fenceOwner = false; // this device set g_deviceActive
    bool staleInBack = false; // the last frame was a skipped present: its pixels are still in the back buffer

    // FastDraw sprite state.
    bool spritesReady = false, bindless = false;
    GLuint spriteProgram = 0, spriteVao = 0;
    GLint spriteUnits = 0;
    std::unordered_map<GLuint, std::array<std::uint64_t, 6>> handles; // resident bindless handle per sampler
    // Texture array fallback: which texture each sprite unit holds across calls, and when it was last used.
    GLuint spriteNames[kMaxSpriteUnits] = {};
    std::uint64_t spriteStamps[kMaxSpriteUnits] = {}, spriteClock = 0;
    struct SpriteBind { UINT group, slot; GLuint name; };
    std::vector<UINT> groups;
    std::vector<SpriteBind> spriteBinds;
    ULONGLONG fpsStart = 0;
    unsigned completedFrames = 0;

#define GL_FUNCTIONS(X) \
    X(GLuint, glCreateShader, (GLenum)) \
    X(void, glShaderSource, (GLuint, GLsizei, const char* const*, const GLint*)) \
    X(void, glCompileShader, (GLuint)) \
    X(void, glGetShaderiv, (GLuint, GLenum, GLint*)) \
    X(void, glGetShaderInfoLog, (GLuint, GLsizei, GLsizei*, char*)) \
    X(void, glDeleteShader, (GLuint)) \
    X(GLuint, glCreateProgram, ()) \
    X(void, glDeleteProgram, (GLuint)) \
    X(void, glAttachShader, (GLuint, GLuint)) \
    X(void, glLinkProgram, (GLuint)) \
    X(void, glGetProgramiv, (GLuint, GLenum, GLint*)) \
    X(void, glGetProgramInfoLog, (GLuint, GLsizei, GLsizei*, char*)) \
    X(void, glUseProgram, (GLuint)) \
    X(void, glCreateBuffers, (GLsizei, GLuint*)) \
    X(void, glBindBuffer, (GLenum, GLuint)) \
    X(void, glBindBufferBase, (GLenum, GLuint, GLuint)) \
    X(void, glBindBufferRange, (GLenum, GLuint, GLuint, std::ptrdiff_t, std::ptrdiff_t)) \
    X(void, glNamedBufferData, (GLuint, std::ptrdiff_t, const void*, GLenum)) \
    X(void, glNamedBufferStorage, (GLuint, std::ptrdiff_t, const void*, GLbitfield)) \
    X(void, glNamedBufferSubData, (GLuint, std::ptrdiff_t, std::ptrdiff_t, const void*)) \
    X(void*, glMapNamedBufferRange, (GLuint, std::ptrdiff_t, std::ptrdiff_t, GLbitfield)) \
    X(GLsync, glFenceSync, (GLenum, GLbitfield)) \
    X(GLenum, glClientWaitSync, (GLsync, GLbitfield, std::uint64_t)) \
    X(void, glDeleteSync, (GLsync)) \
    X(void, glCreateVertexArrays, (GLsizei, GLuint*)) \
    X(void, glBindVertexArray, (GLuint)) \
    X(void, glVertexArrayElementBuffer, (GLuint, GLuint)) \
    X(void, glVertexArrayVertexBuffer, (GLuint, GLuint, GLuint, std::ptrdiff_t, GLsizei)) \
    X(void, glEnableVertexArrayAttrib, (GLuint, GLuint)) \
    X(void, glVertexArrayAttribBinding, (GLuint, GLuint, GLuint)) \
    X(void, glVertexArrayAttribFormat, (GLuint, GLuint, GLint, GLenum, GLboolean, GLuint)) \
    X(void, glDrawElementsBaseVertex, (GLenum, GLsizei, GLenum, const void*, GLint)) \
    X(void, glCreateSamplers, (GLsizei, GLuint*)) \
    X(void, glSamplerParameteri, (GLuint, GLenum, GLint)) \
    X(void, glSamplerParameterfv, (GLuint, GLenum, const GLfloat*)) \
    X(void, glBindSampler, (GLuint, GLuint)) \
    X(void, glCreateTextures, (GLenum, GLsizei, GLuint*)) \
    X(void, glTextureStorage2D, (GLuint, GLsizei, GLenum, GLsizei, GLsizei)) \
    X(void, glTextureSubImage2D, (GLuint, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void*)) \
    X(void, glGetTextureImage, (GLuint, GLint, GLenum, GLenum, GLsizei, void*)) \
    X(void, glCopyImageSubData, (GLuint, GLenum, GLint, GLint, GLint, GLint, GLuint, GLenum, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei)) \
    X(void, glBindTextureUnit, (GLuint, GLuint)) \
    X(void, glCreateFramebuffers, (GLsizei, GLuint*)) \
    X(void, glDeleteFramebuffers, (GLsizei, const GLuint*)) \
    X(void, glBindFramebuffer, (GLenum, GLuint)) \
    X(void, glNamedFramebufferTexture, (GLuint, GLenum, GLuint, GLint)) \
    X(void, glNamedFramebufferReadBuffer, (GLuint, GLenum)) \
    X(GLenum, glCheckNamedFramebufferStatus, (GLuint, GLenum)) \
    X(void, glBlitNamedFramebuffer, (GLuint, GLuint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum)) \
    X(void, glClipControl, (GLenum, GLenum)) \
    X(void, glBlendEquation, (GLenum)) \
    X(void, glBlendColor, (GLfloat, GLfloat, GLfloat, GLfloat))
#define FAST_FUNCTIONS(X) \
    X(const GLubyte*, glGetStringi, (GLenum, GLuint)) \
    X(void, glDrawArraysInstanced, (GLenum, GLint, GLsizei, GLsizei)) \
    X(void, glUniform1ui, (GLint, GLuint))
#define BINDLESS_FUNCTIONS(X) \
    X(std::uint64_t, glGetTextureSamplerHandleARB, (GLuint, GLuint)) \
    X(void, glMakeTextureHandleResidentARB, (std::uint64_t)) \
    X(void, glMakeTextureHandleNonResidentARB, (std::uint64_t))
#define DECLARE_GL(result, name, args) result (APIENTRY* name) args = nullptr;
    GL_FUNCTIONS(DECLARE_GL)
    FAST_FUNCTIONS(DECLARE_GL)
    BINDLESS_FUNCTIONS(DECLARE_GL)
#undef DECLARE_GL
    // KHR/ARB_parallel_shader_compile.
    void (APIENTRY* glMaxShaderCompilerThreads)(GLuint) = nullptr;

    bool Load() {
      bool ok = true;
#define LOAD_GL(result, name, args) \
      name = Extension<decltype(name)>(#name); \
      if (!name) { g_host->Log("%s: OpenGL missing %s", kName, #name); ok = false; }
      GL_FUNCTIONS(LOAD_GL)
#undef LOAD_GL
#undef GL_FUNCTIONS
      return ok;
    }

    template<class T>
    static bool Optional(T& function, const char* name) {
      function = Extension<T>(name);
      return function != nullptr;
    }

    bool HasExtension(const char* name) {
      GLint count = 0;
      glGetIntegerv(numExtensions, &count);
      for (GLint i = 0; i < count; ++i)
        if (std::strcmp(reinterpret_cast<const char*>(glGetStringi(GL_EXTENSIONS, i)), name) == 0) return true;
      return false;
    }

    // ---- Stream ring ----

    bool CreateRing() {
      glCreateBuffers(1, &ring.buffer);
      glNamedBufferStorage(ring.buffer, kRingBytes, nullptr, mapWrite | mapPersistent | mapCoherent | dynamicStorage);
      if (glGetError() != GL_NO_ERROR) return false;
      ring.mapped = static_cast<std::uint8_t*>(glMapNamedBufferRange(ring.buffer, 0, kRingBytes, mapWrite | mapPersistent | mapCoherent));
      if (!ring.mapped) {
        glGetError();
        g_host->Log("%s: OpenGL persistent mapping unavailable, streaming with BufferSubData", kName);
      }
      return true;
    }

    void Fence(bool frameEnd = false) {
      GLsync sync = glFenceSync(syncGpuComplete, 0);
      if (sync) ring.fences.push_back({sync, ring.total, frameEnd});
    }

    void Retire(bool wait) {
      auto& front = ring.fences.front();
      GLenum status = glClientWaitSync(front.sync, syncFlush, wait ? 1000000000ull : 0);
      if (wait) {
        while (status != alreadySignaled && status != conditionSatisfied && status != waitFailed)
          status = glClientWaitSync(front.sync, syncFlush, 1000000000ull);
      } else if (status != alreadySignaled && status != conditionSatisfied) {
        return;
      }
      // Ring exhaustion can insert extra fences within a frame. Only count its final fence.
      if (front.frameEnd && (status == alreadySignaled || status == conditionSatisfied)) ++completedFrames;
      ring.retired = front.total;
      ++ring.epoch;
      glDeleteSync(front.sync);
      ring.fences.pop_front();
    }

    void Poll() {
      while (!ring.fences.empty()) {
        const std::size_t before = ring.fences.size();
        Retire(false);
        if (ring.fences.size() == before) break;
      }
    }

    // Space for bytes at a multiple of align (any value: vertex data aligns to its stride). Never above kRingLimit.
    std::size_t Claim(std::size_t bytes, std::size_t align) {
      for (;;) {
        std::size_t offset = RoundUp(ring.head, align);
        std::size_t waste = offset - ring.head;
        if (offset + bytes > kRingBytes) {
          waste = kRingBytes - ring.head;
          offset = 0;
        }
        if (ring.total - ring.retired + waste + bytes <= kRingBytes) {
          ring.total += waste + bytes;
          ring.head = offset + bytes;
          return offset;
        }
        // One frame filled the whole ring: wait for everything issued so far.
        if (ring.fences.empty()) Fence();
        if (!ring.fences.empty()) {
          Retire(true);
        } else {
          glFinish();
          ring.retired = ring.total;
          ++ring.epoch;
        }
      }
    }

    // Writable memory for an allocation; Commit publishes it when the ring is not mapped.
    void* Reserve(std::size_t bytes, std::size_t align, std::size_t& offset) {
      offset = Claim(bytes, align);
      if (ring.mapped) return ring.mapped + offset;
      if (ring.scratch.size() < bytes) ring.scratch.resize(bytes);
      return ring.scratch.data();
    }

    void Commit(std::size_t offset, std::size_t bytes) {
      if (!ring.mapped) glNamedBufferSubData(ring.buffer, offset, bytes, ring.scratch.data());
    }

    std::size_t Stream(const void* data, std::size_t bytes, std::size_t align) {
      const std::size_t offset = Claim(bytes, align);
      if (ring.mapped) std::memcpy(ring.mapped + offset, data, bytes);
      else glNamedBufferSubData(ring.buffer, offset, bytes, data);
      return offset;
    }

    // Ring data, or an oversized upload orphaning its own buffer.
    std::size_t Upload(const void* data, std::size_t bytes, std::size_t align, GLuint fallback, GLuint& buffer) {
      if (bytes <= kRingLimit) {
        buffer = ring.buffer;
        return Stream(data, bytes, align);
      }
      glNamedBufferData(fallback, bytes, data, streamDraw);
      buffer = fallback;
      return 0;
    }

    // ---- Bindings ----

    void UseProgram(GLuint program) {
      if (currentProgram == program) return;
      currentProgram = program;
      glUseProgram(program);
    }

    void BindVao(GLuint name) {
      if (currentVao == name) return;
      currentVao = name;
      glBindVertexArray(name);
    }

    void BindFbo(GLuint fbo) {
      if (boundFbo == fbo) return;
      boundFbo = fbo;
      glBindFramebuffer(framebuffer, fbo);
    }

    void BindTexture(UINT unit, GLuint name, GLuint sampler) {
      if (boundTextures[unit] != name) {
        boundTextures[unit] = name;
        glBindTextureUnit(unit, name);
      }
      if (boundSamplers[unit] != sampler) {
        boundSamplers[unit] = sampler;
        glBindSampler(unit, sampler);
      }
    }

    void Sample(UINT stage, GpuResource* texture, UINT address) {
      BindTexture(stage, texture ? Name(*texture) : white, samplers[SamplerIndex(address)]);
    }

    // Called after every other ring allocation of the draw: an allocation that recycles space changes the epoch, and
    // the constants bound earlier may sit in that space.
    void Constants(const DrawConstants& constants) {
      if (constantsEpoch == ring.epoch && std::memcmp(&boundConstants, &constants, sizeof(constants)) == 0) return;
      const std::size_t offset = Stream(&constants, sizeof(constants), uniformAlign);
      glBindBufferRange(uniformBuffer, 0, ring.buffer, offset, sizeof(constants));
      boundConstants = constants;
      constantsEpoch = ring.epoch;
    }

    // ---- Programs ----

    struct Build {
      GLuint program = 0;
      GLuint shaders[2] = {};
      const char* name = nullptr;
    };

    GLuint Compile(GLenum stage, const char* const* text, GLsizei parts) {
      GLuint shader = glCreateShader(stage);
      glShaderSource(shader, parts, text, nullptr);
      glCompileShader(shader);
      return shader;
    }

    // Compiles and links without querying: with parallel compilation, every program builds at once until Finish.
    Build Start(const char* name, GLuint first, GLuint second = 0) {
      Build build;
      build.name = name;
      build.program = glCreateProgram();
      build.shaders[0] = first;
      build.shaders[1] = second;
      for (GLuint shader : build.shaders)
        if (shader) glAttachShader(build.program, shader);
      glLinkProgram(build.program);
      return build;
    }

    void Discard(Build& build) {
      if (build.program) glDeleteProgram(build.program);
      for (GLuint shader : build.shaders)
        if (shader) glDeleteShader(shader);
      build = {};
    }

    GLuint Finish(Build& build) {
      if (!build.program) return 0;
      GLint ok = 0;
      glGetProgramiv(build.program, linkStatus, &ok);
      if (!ok) {
        char log[2048] = {};
        for (GLuint shader : build.shaders) {
          GLint compiled = 1;
          if (shader) glGetShaderiv(shader, compileStatus, &compiled);
          if (!compiled) {
            glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
            g_host->Log("%s: OpenGL %s shader: %s", kName, build.name, log);
          }
        }
        glGetProgramInfoLog(build.program, sizeof(log), nullptr, log);
        g_host->Log("%s: OpenGL %s program: %s", kName, build.name, log);
        glDeleteProgram(build.program);
        build.program = 0;
      }
      for (GLuint shader : build.shaders)
        if (shader) glDeleteShader(shader);
      return build.program;
    }

    // Builds the native program and, with fast draw, the sprite programs concurrently.
    void Programs(bool fastFunctions) {
      if (Optional(glMaxShaderCompilerThreads, "glMaxShaderCompilerThreadsKHR") ||
          Optional(glMaxShaderCompilerThreads, "glMaxShaderCompilerThreadsARB"))
        glMaxShaderCompilerThreads(0xFFFFFFFFu);
      const char* version = "#version 450 core\n";
      const char* nativeVertex[] = {version, NativeVertexShader};
      const char* nativeFragment[] = {version, NativeFragmentShader};
      Build native = Start("native", Compile(vertexShader, nativeVertex, 2), Compile(fragmentShader, nativeFragment, 2));
      Build spriteBindless, spriteArray;
      bool hasBindless = false;
      std::string bindlessHeader, arrayHeader;
      if (fastFunctions) {
        hasBindless = HasExtension("GL_ARB_bindless_texture") && HasExtension("GL_NV_gpu_shader5");
#define LOAD_BINDLESS(result, name, args) hasBindless = Optional(name, #name) && hasBindless;
        BINDLESS_FUNCTIONS(LOAD_BINDLESS)
#undef LOAD_BINDLESS
        GLint units = 0;
        glGetIntegerv(maxTextureUnits, &units);
        spriteUnits = std::min<GLint>(units - 2, kMaxSpriteUnits);
        const char* spriteVertex[] = {version, FastDrawConstants, SpriteVertexShader};
        if (hasBindless) {
          bindlessHeader = std::string(version) +
                           "#extension GL_ARB_bindless_texture : require\n#extension GL_NV_gpu_shader5 : require\n#define RO_BINDLESS\n";
          const char* fragment[] = {bindlessHeader.c_str(), SpriteFragmentPrefix, NativeFragmentShader, SpriteFragmentSuffix};
          spriteBindless = Start("bindless sprite", Compile(vertexShader, spriteVertex, 3), Compile(fragmentShader, fragment, 4));
        }
        if (spriteUnits > 0) {
          arrayHeader = std::string(version) + "#define RO_SPRITE_UNITS " + std::to_string(spriteUnits) + "\n";
          const char* fragment[] = {arrayHeader.c_str(), SpriteFragmentPrefix, NativeFragmentShader, SpriteFragmentSuffix};
          spriteArray = Start("sprite", Compile(vertexShader, spriteVertex, 3), Compile(fragmentShader, fragment, 4));
        }
      }
      nativeProgram = Finish(native);
      spriteProgram = Finish(spriteBindless);
      bindless = spriteProgram != 0;
      if (bindless) Discard(spriteArray);
      else spriteProgram = Finish(spriteArray);
    }

    // ---- Fast draw setup ----

    // The sprite path is optional: a failure leaves fast unset and the legacy path renders everything.
    void SetupFast() {
      if (spriteProgram) glCreateVertexArrays(1, &spriteVao);
      spritesReady = spriteProgram != 0 && glGetError() == GL_NO_ERROR;
      if (spritesReady) fast = this;
      g_host->Log("%s: OpenGL fast draw sprites %s", kName, !spritesReady ? "off" : bindless ? "bindless" : "texture array");
    }

    // Validates each program with the scene's formats and the two common pipeline states, so drivers finish
    // state-dependent compilation before the first frame. Every triangle is degenerate: nothing is written.
    void Prewarm() {
      const std::uint32_t keys[] = {keyZEnable | keyZWrite | (std::uint32_t(D3DCULL_NONE) << keyCullShift),
                                    keyBlend | (D3DBLEND_SRCALPHA << keySrcShift) | (D3DBLEND_INVSRCALPHA << keyDstShift) |
                                        keyZEnable | (std::uint32_t(D3DCULL_NONE) << keyCullShift)};
      DrawConstants constants = {};
      constants.targetWidth = float(width);
      constants.targetHeight = float(height);
      constants.alphaFunction = D3DCMP_ALWAYS;
      Sample(0, nullptr, 0);
      Sample(1, nullptr, 0);
      // Three zero vertices at a multiple of both the record stride (144 = 16 * 9) and the storage alignment.
      constexpr std::size_t bytes = 3 * sizeof(SpriteRecord);
      std::size_t offset = 0;
      void* zero = Reserve(bytes, 9 * std::max<std::size_t>(storageAlign, 16), offset);
      std::memset(zero, 0, bytes);
      Commit(offset, bytes);
      Constants(constants);
      const int passes = directCapable ? 2 : 1;
      for (int pass = 0; pass < passes; ++pass) {
        mode = pass ? Frame::Direct : Frame::Scene;
        Target(nullptr);
        for (std::uint32_t key : keys) {
          State(key);
          UseProgram(nativeProgram);
          BindVao(vao);
          BindVertices(ring.buffer, sizeof(SpriteRecord));
          glDrawArrays(GL_TRIANGLES, GLint(offset / sizeof(SpriteRecord)), 3);
          if (spriteProgram) {
            UseProgram(spriteProgram);
            BindVao(spriteVao);
            glBindBufferRange(storageBuffer, 2, ring.buffer, offset, bytes);
            glUniform1ui(0, 0);
            glDrawArraysInstanced(GL_TRIANGLES, 0, 3, 1);
          }
        }
      }
      glFinish();
      mode = Frame::Undecided;
      glGetError();
    }

    // ---- Device ----

    ~OpenGLDevice() override {
      if (fenceOwner) InterlockedExchange(&g_deviceActive, 0);
      // All objects are private to this unshared context, including textures still held by the game at shutdown.
      if (context) wglDeleteContext(context);
      if (dc) ReleaseDC(window, dc);
    }

    bool PixelFormat() {
      PIXELFORMATDESCRIPTOR format = {};
      format.nSize = sizeof(format);
      format.nVersion = 1;
      format.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
      format.iPixelType = PFD_TYPE_RGBA;
      format.cColorBits = 32;
      // Direct rendering draws the scene into the window: it needs the scene's alpha and a depth buffer.
      format.cAlphaBits = 8;
      format.cDepthBits = 24;
      format.cStencilBits = 8;
      // SetPixelFormat is legal only once per HWND, including device recreation.
      int index = GetPixelFormat(dc);
      if (!index) {
        index = ChoosePixelFormat(dc, &format);
        if (!index || !SetPixelFormat(dc, index, &format)) return false;
      }
      const DWORD required = format.dwFlags;
      if (!DescribePixelFormat(dc, index, sizeof(format), &format) || (format.dwFlags & required) != required ||
          format.iPixelType != PFD_TYPE_RGBA)
        return false;
      directCapable = format.cDepthBits >= 24 && format.cAlphaBits >= 8 && format.cRedBits == 8 && format.cGreenBits == 8 &&
                      format.cBlueBits == 8;
      return true;
    }

    HGLRC CreateContext() {
      Current current(dc, context);
      if (!current.valid) return nullptr;
      auto create = Extension<HGLRC (WINAPI*)(HDC, HGLRC, const int*)>("wglCreateContextAttribsARB");
      if (!create) return nullptr;
      // WGL_ARB_create_context major, minor and core profile. Avoid flushing every draw when handing the
      // context back: commands stay ordered in this same context regardless of which thread enters next.
      int attributes[] = {0x2091, 4, 0x2092, 5, 0x9126, 1, 0, 0, 0};
      auto extensions = Extension<const char* (WINAPI*)(HDC)>("wglGetExtensionsStringARB");
      const char* names = extensions ? extensions(dc) : nullptr;
      if (names && std::strstr(names, "WGL_ARB_context_flush_control")) attributes[6] = 0x2097; // RELEASE_BEHAVIOR_NONE
      return create(dc, nullptr, attributes);
    }

    HRESULT Initialize(HWND handle, UINT w, UINT h, const char*, bool) override {
      window = handle;
      dc = GetDC(window);
      if (!dc || !PixelFormat()) {
        g_host->Log("%s: OpenGL requires a double-buffered RGBA window pixel format", kName);
        return E_FAIL;
      }
      context = wglCreateContext(dc);
      HGLRC core = CreateContext();
      if (!core) {
        g_host->Log("%s: cannot create an OpenGL 4.5 core context", kName);
        return E_FAIL;
      }
      wglDeleteContext(context);
      context = core;
      Current current(dc, context);
      if (!current.valid || !Load()) return E_FAIL;
      g_host->Log("%s: OpenGL %s on %s", kName, glGetString(GL_VERSION), glGetString(GL_RENDERER));
      swapInterval = Extension<decltype(swapInterval)>("wglSwapIntervalEXT");
      if (g_host->version >= 6) {
        directEnabled = g_host->SettingBool(kName, "DirectPresent");
        const long long rate = g_host->SettingInt(kName, "PresentationRate");
        if (rate > 0) {
          LARGE_INTEGER frequency;
          QueryPerformanceFrequency(&frequency);
          presentPeriod = frequency.QuadPart / std::min<long long>(rate, 5000);
          g_host->Log("%s: presentation limited to %lld per second with VSync off", kName, rate);
        }
      }
      g_host->Log("%s: direct presentation %s", kName,
                  directEnabled && directCapable ? "on" : directEnabled ? "unavailable (window pixel format)" : "off");
      bool fastFunctions = false;
      if (fastEnabled) {
        fastFunctions = true;
#define LOAD_FAST(result, name, args) fastFunctions = Optional(name, #name) && fastFunctions;
        FAST_FUNCTIONS(LOAD_FAST)
#undef LOAD_FAST
#undef FAST_FUNCTIONS
        if (!fastFunctions) g_host->Log("%s: OpenGL fast draw unavailable", kName);
      }
      Programs(fastFunctions);
      if (!nativeProgram || !CreateRing()) return E_FAIL;
      GLint alignment = 0;
      glGetIntegerv(uniformAlignment, &alignment);
      if (alignment > 0) uniformAlign = std::size_t(alignment);
      glGetIntegerv(storageAlignment, &alignment);
      if (alignment > 0) storageAlign = std::size_t(alignment);
      glDisable(GL_DITHER);
      glBlendColor(1, 1, 1, 1);
      glCreateFramebuffers(1, &targetFbo);
      glCreateFramebuffers(1, &readFbo);
      glCreateBuffers(1, &vertices);
      glCreateBuffers(1, &indices);
      glCreateVertexArrays(1, &vao);
      for (GLuint i = 0; i < 5; ++i) {
        glEnableVertexArrayAttrib(vao, i);
        glVertexArrayAttribBinding(vao, i, 0);
      }
      glVertexArrayAttribFormat(vao, 0, 4, GL_FLOAT, GL_FALSE, 0);
      glVertexArrayAttribFormat(vao, 1, 4, GL_UNSIGNED_BYTE, GL_TRUE, 16);
      glVertexArrayAttribFormat(vao, 2, 4, GL_UNSIGNED_BYTE, GL_TRUE, 20);
      glVertexArrayAttribFormat(vao, 3, 2, GL_FLOAT, GL_FALSE, 24);
      glCreateSamplers(6, samplers);
      constexpr GLint modes[] = {GL_REPEAT, clampEdge, clampBorder};
      constexpr GLfloat black[] = {0, 0, 0, 1};
      for (UINT i = 0; i < 6; ++i) {
        glSamplerParameteri(samplers[i], GL_TEXTURE_MIN_FILTER, i < 3 ? GL_NEAREST : GL_LINEAR);
        glSamplerParameteri(samplers[i], GL_TEXTURE_MAG_FILTER, i < 3 ? GL_NEAREST : GL_LINEAR);
        glSamplerParameteri(samplers[i], GL_TEXTURE_WRAP_S, modes[i % 3]);
        glSamplerParameteri(samplers[i], GL_TEXTURE_WRAP_T, modes[i % 3]);
        glSamplerParameterfv(samplers[i], GL_TEXTURE_BORDER_COLOR, black);
      }
      white = Texture(1, 1, GL_RGBA8);
      const UINT pixel = 0xFFFFFFFFu;
      glTextureSubImage2D(white, 0, 0, 0, 1, 1, bgra, GL_UNSIGNED_BYTE, &pixel);
      if (fastFunctions) SetupFast();
      directCapable = directCapable && directEnabled;
      const HRESULT result = Resize(w, h);
      if (SUCCEEDED(result)) {
        Prewarm();
        fenceOwner = true;
        InterlockedExchange(&g_readbackRequested, 0);
        InterlockedExchange(&g_deviceActive, 1);
      }
      return result;
    }

    GLuint Texture(UINT w, UINT h, GLenum format) {
      GLuint name = 0;
      glCreateTextures(GL_TEXTURE_2D, 1, &name);
      glTextureStorage2D(name, 1, format, w, h);
      return name;
    }

    HRESULT Resize(UINT w, UINT h) override {
      Current current(dc, context);
      if (!current.valid) return E_FAIL;
      GLuint color = Texture(w, h, GL_RGBA8);
      GLuint z = Texture(w, h, depth32fStencil8);
      GLuint fbo = 0;
      glCreateFramebuffers(1, &fbo);
      glNamedFramebufferTexture(fbo, colorAttachment, color, 0);
      glNamedFramebufferTexture(fbo, depthStencilAttachment, z, 0);
      if (glGetError() != GL_NO_ERROR || glCheckNamedFramebufferStatus(fbo, framebuffer) != complete) {
        glDeleteFramebuffers(1, &fbo);
        glDeleteTextures(1, &color);
        glDeleteTextures(1, &z);
        g_host->Log("%s: cannot allocate OpenGL scene %ux%u", kName, w, h);
        return E_FAIL;
      }
      if (boundFbo == sceneFbo) boundFbo = ~0u;
      glDeleteFramebuffers(1, &sceneFbo);
      glDeleteTextures(1, &scene);
      glDeleteTextures(1, &depth);
      sceneFbo = fbo;
      scene = color;
      depth = z;
      width = w;
      height = h;
      // The rest of this frame and the next decide again against the new size; nothing old is recoverable.
      mode = Frame::Undecided;
      sceneStale = false;
      viewportWidth = 0;
      return S_OK;
    }

    void BindQueueContext(QueueContext& previous) override {
      Current::Bind(previous, dc, context);
    }

    bool ClientMatches() {
      RECT client;
      return !IsIconic(window) && GetClientRect(window, &client) && UINT(client.right) == width && UINT(client.bottom) == height;
    }

    // Window rows are bottom-up; game and scene texture rows top-down. Both directions flip.
    void CopyWindowToScene() {
      glBlitNamedFramebuffer(0, sceneFbo, 0, 0, width, height, 0, height, width, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }

    void CopySceneToWindow() {
      glBlitNamedFramebuffer(sceneFbo, 0, 0, 0, width, height, 0, height, width, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }

    // The last frame went straight to the window and this one builds on it: the front buffer shows that frame.
    // The next frames keep the scene, since a frame building on its predecessor usually repeats.
    void RecoverScene() {
      sceneStale = false;
      sceneHold = kSceneHold;
      if (!ClientMatches()) return;
      glNamedFramebufferReadBuffer(0, staleInBack ? GL_BACK : GL_FRONT);
      CopyWindowToScene();
      glNamedFramebufferReadBuffer(0, GL_BACK);
    }

    void Decide(Use use) {
      if (mode != Frame::Undecided) return;
      // World callbacks draw into the scene and its depth: none in the window while a layer subscribes.
      if (use == Use::Clear && directCapable && !sceneHold && !RendererCore_NativeSubscribed() && ClientMatches()) {
        mode = Frame::Direct;
        return;
      }
      mode = Frame::Scene;
      if (use == Use::Build && sceneStale) RecoverScene();
      sceneStale = false;
    }

    void Target(GpuResource* target) {
      GLuint fbo = sceneFbo;
      UINT w = width, h = height;
      GLenum origin = lowerLeft;
      if (target) {
        const GLuint name = Name(*target);
        if (attachedTarget != name) {
          attachedTarget = name;
          glNamedFramebufferTexture(targetFbo, colorAttachment, name, 0);
        }
        fbo = targetFbo;
        w = target->width;
        h = target->height;
      } else {
        Decide(Use::Build);
        if (mode == Frame::Direct) {
          fbo = 0;
          origin = upperLeft;
        }
      }
      BindFbo(fbo);
      if (viewportWidth != w || viewportHeight != h) {
        viewportWidth = w;
        viewportHeight = h;
        glViewport(0, 0, w, h);
      }
      if (clipOrigin != origin) {
        clipOrigin = origin;
        glClipControl(origin, negativeOneToOne);
      }
    }

    HRESULT Present(bool uncapped) override {
      Current current(dc, context);
      RECT client;
      if (!current.valid || !GetClientRect(window, &client)) return E_FAIL;
      if (swapInterval && interval != int(!uncapped)) {
        interval = !uncapped;
        if (!swapInterval(interval)) g_host->Log("%s: OpenGL swap interval %d unavailable", kName, interval);
      }
      // A requested readback keeps this frame in the scene texture and the next frames there too.
      const bool readback = InterlockedExchange(&g_readbackRequested, 0) != 0;
      if (readback) sceneHold = kSceneHold + 1;
      bool skip = false;
      if (presentPeriod && uncapped) {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        skip = now.QuadPart < nextPresent;
        if (!skip) nextPresent = std::max(nextPresent + presentPeriod, now.QuadPart);
      }
      if (mode == Frame::Direct) {
        // Already in the back buffer; the scene texture lacks this frame unless a readback asked for it.
        sceneStale = !readback;
        if (readback) CopyWindowToScene();
      } else {
        Decide(Use::Build);
        // Game row zero is the first texel row throughout; only the window needs the opposite orientation.
        if (!skip)
          glBlitNamedFramebuffer(sceneFbo, 0, 0, 0, width, height, 0, client.bottom, client.right, 0, GL_COLOR_BUFFER_BIT,
                                 GL_NEAREST);
      }
      Fence(true);
      // A skipped frame was fully rendered; only its display is dropped. The next frame clears or builds on the scene.
      const bool presented = skip || SwapBuffers(dc) != FALSE;
      // A skipped direct frame stays in the back buffer, which is where a building frame recovers it from.
      staleInBack = skip;
      if (skip) glFlush();
      mode = Frame::Undecided;
      if (sceneHold) --sceneHold;
      Poll();
      const auto tick = GetTickCount64();
      if (!fpsStart || tick - fpsStart >= 1000) {
        if (fpsStart) RendererCore_PublishGpuFps(1000.0f * completedFrames / static_cast<float>(tick - fpsStart));
        completedFrames = 0;
        fpsStart = tick;
      }
      return !presented ? E_FAIL : skip ? S_FALSE : S_OK;
    }

    bool Flush() override {
      Current current(dc, context);
      if (!current.valid) return false;
      glFinish();
      return glGetError() == GL_NO_ERROR;
    }

    bool CreateTexture(GpuResource& texture, bool) override {
      Current current(dc, context);
      if (!current.valid) return false;
      GLuint name = Texture(texture.width, texture.height, GL_RGBA8);
      if (glGetError() != GL_NO_ERROR) {
        glDeleteTextures(1, &name);
        return false;
      }
      texture.native = reinterpret_cast<void*>(static_cast<std::uintptr_t>(name));
      return true;
    }

    void ReleaseTexture(GpuResource& texture) override {
      Current current(dc, context);
      GLuint name = Name(texture);
      if (current.valid) {
        if (attachedTarget == name) {
          glNamedFramebufferTexture(targetFbo, colorAttachment, 0, 0);
          attachedTarget = 0;
        }
        auto handle = handles.find(name);
        if (handle != handles.end()) {
          for (std::uint64_t value : handle->second)
            if (value) glMakeTextureHandleNonResidentARB(value);
          handles.erase(handle);
        }
        glDeleteTextures(1, &name);
        // Deleting unbinds it from every unit of this context.
        for (GLuint& bound : boundTextures)
          if (bound == name) bound = 0;
        for (GLuint& held : spriteNames)
          if (held == name) held = 0;
      }
      texture.native = nullptr;
    }

    void UploadTexture(GpuResource& texture, const std::uint32_t* pixels, UINT pitch, UINT x, UINT y, UINT w, UINT h) override {
      Current current(dc, context);
      if (!current.valid) return;
      glPixelStorei(GL_UNPACK_ROW_LENGTH, pitch);
      glTextureSubImage2D(Name(texture), 0, x, y, w, h, bgra, GL_UNSIGNED_BYTE, pixels);
      glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    }

    void CopyTexture(GpuResource& dst, GpuResource& src) override {
      if (!dst.native || !src.native) return;
      Current current(dc, context);
      if (!current.valid) return;
      glCopyImageSubData(Name(src), GL_TEXTURE_2D, 0, 0, 0, 0, Name(dst), GL_TEXTURE_2D, 0, 0, 0, 0,
                         std::min(src.width, dst.width), std::min(src.height, dst.height), 1);
    }

    std::vector<std::uint32_t> ReadScene() override {
      Current current(dc, context);
      if (!current.valid) return {};
      // A direct frame copies what it drew so far and goes on in the window; the next frames keep the scene.
      Decide(Use::Build);
      if (mode == Frame::Direct) CopyWindowToScene();
      sceneHold = kSceneHold;
      std::vector<std::uint32_t> pixels(width * height);
      glGetTextureImage(scene, 0, bgra, GL_UNSIGNED_BYTE, GLsizei(pixels.size() * sizeof(UINT)), pixels.data());
      if (glGetError() != GL_NO_ERROR) return {};
      return pixels;
    }

    void WriteScene(const std::uint32_t* pixels) override {
      Current current(dc, context);
      if (!current.valid) return;
      Decide(Use::Overwrite);
      glTextureSubImage2D(scene, 0, 0, 0, width, height, bgra, GL_UNSIGNED_BYTE, pixels);
      // Color only: the window's depth stays this frame's.
      if (mode == Frame::Direct) CopySceneToWindow();
    }

    void Blit(GpuResource& source, const RECT& from, const RECT& to) override {
      Current current(dc, context);
      if (!current.valid) return;
      Decide(Use::Build);
      glNamedFramebufferTexture(readFbo, colorAttachment, Name(source), 0);
      if (mode == Frame::Direct)
        glBlitNamedFramebuffer(readFbo, 0, from.left, from.top, from.right, from.bottom, to.left, LONG(height) - to.top,
                               to.right, LONG(height) - to.bottom, GL_COLOR_BUFFER_BIT, GL_LINEAR);
      else
        glBlitNamedFramebuffer(readFbo, sceneFbo, from.left, from.top, from.right, from.bottom, to.left, to.top, to.right,
                               to.bottom, GL_COLOR_BUFFER_BIT, GL_LINEAR);
      glNamedFramebufferTexture(readFbo, colorAttachment, 0, 0);
    }

    void Clear(GpuResource* target, bool color, bool clearDepth, DWORD argb) override {
      Current current(dc, context);
      if (!current.valid) return;
      if (!target) Decide(color && clearDepth ? Use::Clear : Use::Build);
      Target(target);
      GLbitfield mask = 0;
      if (color) {
        glClearColor(((argb >> 16) & 255) / 255.f, ((argb >> 8) & 255) / 255.f, (argb & 255) / 255.f, (argb >> 24) / 255.f);
        mask |= GL_COLOR_BUFFER_BIT;
      }
      if (clearDepth && !target) {
        glDepthMask(GL_TRUE);
        lastKey = ~0u;
        mask |= GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT;
      }
      glClear(mask);
    }

    void State(UINT key) {
      if (lastKey == key) return;
      lastKey = key;
      bool textureTarget = (key & keyTextureTarget) != 0;
      if (key & keyBlend) {
        glEnable(GL_BLEND);
        glBlendFunc(Blend((key >> keySrcShift) & 15, true, textureTarget), Blend((key >> keyDstShift) & 15, false, textureTarget));
        // D3DBLENDOP: add, subtract, reverse subtract, min, max.
        constexpr GLenum equations[] = {0x8006, 0x8006, 0x800A, 0x800B, 0x8007, 0x8008, 0x8006, 0x8006};
        glBlendEquation(equations[(key >> keyOpShift) & 7]);
      } else {
        glDisable(GL_BLEND);
      }
      if (!textureTarget && (key & keyZEnable)) {
        glEnable(GL_DEPTH_TEST);
        glDepthMask((key & keyZWrite) ? GL_TRUE : GL_FALSE);
        UINT func = (key >> keyZFuncShift) & 15;
        glDepthFunc(func ? GL_NEVER + func - 1 : GL_LEQUAL);
      } else {
        glDisable(GL_DEPTH_TEST);
      }
      UINT cull = (key >> keyCullShift) & 3;
      if (cull == D3DCULL_CW || cull == D3DCULL_CCW) {
        glEnable(GL_CULL_FACE);
        // A clockwise triangle on the game screen is CCW in the bottom-up framebuffer. The upper-left clip origin
        // of direct frames flips rows and facing together, so the same face is culled there.
        glCullFace(cull == D3DCULL_CW ? GL_FRONT : GL_BACK);
      } else {
        glDisable(GL_CULL_FACE);
      }
    }

    // ---- World callbacks ----

    // Callbacks read the scene and depth textures, which a direct frame does not draw into (the window's depth cannot
    // be copied into the scene's format). Decide keeps frames in the scene while a layer subscribes; a frame that went
    // direct before the subscription goes without callbacks.
    bool BeginWorldCallback(NativeWorldContext& context) override {
      if (wglGetCurrentContext() != this->context) return false;
      CheckErrors("before a world callback");
      Decide(Use::Build);
      if (mode == Frame::Direct) return false;
      Target(nullptr);
      // The callback must not change this device's vertex array.
      BindVao(0);
      context.api = NativeWorldApi_OpenGL;
      context.frameIndex = 0;  // GL orders the callback's resource use itself
      context.frameCount = 1;
      context.instance = std::uint64_t(reinterpret_cast<std::uintptr_t>(dc));
      context.device = std::uint64_t(reinterpret_cast<std::uintptr_t>(this->context));
      context.list = sceneFbo;
      context.scene = context.sceneView = scene;
      context.sceneFormat = GL_RGBA8;
      context.depth = context.depthView = depth;
      context.depthFormat = depth32fStencil8;
      return true;
    }

    // The callback may have changed any state: what this device relies on is set again and its caches forgotten.
    void EndWorldCallback() override {
      boundFbo = currentProgram = currentVao = ~0u;
      viewportWidth = viewportHeight = 0;
      clipOrigin = 0;
      lastKey = ~0u;
      constantsEpoch = ~0ull;
      boundTextures[0] = boundTextures[1] = boundSamplers[0] = boundSamplers[1] = ~0u;
      // Sprite units keep the textures SpriteSlot planned across calls: bind them again.
      for (UINT unit = 2; unit < 2 + UINT(std::max<GLint>(spriteUnits, 0)); ++unit) {
        glBindTextureUnit(unit, boundTextures[unit]);
        glBindSampler(unit, boundSamplers[unit]);
      }
      glBindBuffer(pixelUnpackBuffer, 0);
      glBindBuffer(pixelPackBuffer, 0);
      for (GLenum store : {GLenum(GL_UNPACK_ROW_LENGTH), GLenum(GL_UNPACK_SKIP_ROWS), GLenum(GL_UNPACK_SKIP_PIXELS),
                           GLenum(GL_PACK_ROW_LENGTH), GLenum(GL_PACK_SKIP_ROWS), GLenum(GL_PACK_SKIP_PIXELS)})
        glPixelStorei(store, 0);
      glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
      glPixelStorei(GL_PACK_ALIGNMENT, 4);
      for (GLenum capability : {GLenum(GL_SCISSOR_TEST), GLenum(GL_STENCIL_TEST), GLenum(GL_POLYGON_OFFSET_FILL),
                                GLenum(GL_COLOR_LOGIC_OP), GLenum(GL_DITHER), framebufferSrgb, alphaToCoverage, depthClamp,
                                rasterizerDiscard, primitiveRestart, primitiveRestartFixed, sampleMask, programPointSize})
        glDisable(capability);
      glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
      glStencilMask(0xFFFFFFFFu);
      glStencilFunc(GL_ALWAYS, 0, 0xFFFFFFFFu);
      glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
      glClearStencil(0);
      glFrontFace(GL_CCW);
      glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
      glDepthRange(0, 1);
      glClearDepth(1);
      glLineWidth(1);
      glPointSize(1);
      glBlendColor(1, 1, 1, 1);
      // Draw buffers are framebuffer state: the scene's and the window's, then the window stays bound until Target.
      glBindFramebuffer(framebuffer, sceneFbo);
      glDrawBuffer(colorAttachment);
      glBindFramebuffer(framebuffer, 0);
      glDrawBuffer(GL_BACK);
      glNamedFramebufferReadBuffer(0, GL_BACK);
      boundFbo = 0;
      CheckErrors("in a world callback");
    }

    // Reports errors raised since the last check under `where`, so this device's own checks (CreateTexture, Flush,
    // ReadScene) see only errors of their own calls. The first is logged; worldErrors counts them all.
    unsigned worldErrors = 0;
    void CheckErrors(const char* where) {
      for (int i = 0; i < 16; ++i) {
        const GLenum error = glGetError();
        if (error == GL_NO_ERROR) return;
        if (!worldErrors++) g_host->Log("%s: OpenGL error 0x%04X %s", kName, error, where);
      }
    }

    bool CallbackTexture(GpuResource* texture, std::uint64_t& image, std::uint64_t& view) override {
      if (wglGetCurrentContext() != context) return false;
      image = view = texture && texture->native ? Name(*texture) : white;
      return true;
    }

    NativeWorldApi WorldApi() const override { return NativeWorldApi_OpenGL; }

    void BindVertices(GLuint buffer, UINT stride) {
      if (vaoBuffer == buffer && vaoStride == stride) return;
      vaoBuffer = buffer;
      vaoStride = stride;
      glVertexArrayVertexBuffer(vao, 0, buffer, 0, stride);
    }

    // ---- FastDraw: sprites ----

    std::uint64_t Handle(GLuint name, UINT sampler) {
      auto& slots = handles[name];
      std::uint64_t& handle = slots[sampler];
      if (!handle) {
        handle = glGetTextureSamplerHandleARB(name, samplers[sampler]);
        glMakeTextureHandleResidentARB(handle);
      }
      return handle;
    }

    // Texture array fallback: a unit already holding the texture is reused, across calls too; otherwise the least
    // recently used unit outside the current group is rebound. When every unit serves the current group, the group
    // ends before quad i (its end goes to groups) and the next one starts. spriteNames is the planned content of
    // each unit; spriteBinds lists the rebinds to issue before each group draws.
    UINT SpriteSlot(GLuint name, UINT i, std::uint32_t& mask) {
      const std::uint32_t all = (1u << spriteUnits) - 1;
      UINT slot = 0;
      while (slot < UINT(spriteUnits) && spriteNames[slot] != name) ++slot;
      if (slot == UINT(spriteUnits)) {
        if (mask == all) {
          groups.push_back(i);
          mask = 0;
        }
        slot = ~0u;
        for (UINT unit = 0; unit < UINT(spriteUnits); ++unit)
          if (!(mask & (1u << unit)) && (slot == ~0u || spriteStamps[unit] < spriteStamps[slot])) slot = unit;
        spriteNames[slot] = name;
        spriteBinds.push_back({UINT(groups.size()), slot, name});
      }
      mask |= 1u << slot;
      spriteStamps[slot] = ++spriteClock;
      return slot;
    }

    bool Sprites(const SpriteQuad* quads, UINT count, std::uint32_t key, const DrawConstants& constants) override {
      if (!spritesReady || !count || (key & keyLightmapped) || constants.stage[1][0] > 1) return false;
      Current current(dc, context);
      if (!current.valid) return false;
      Target(nullptr);
      State(key);
      UseProgram(spriteProgram);
      BindVao(spriteVao);
      const UINT sampler = SamplerIndex(constants.address[0]);
      for (UINT done = 0; done < count;) {
        const UINT chunk = std::min(count - done, kSpriteChunk);
        const SpriteQuad* chunkQuads = quads + done;
        std::size_t offset = 0;
        const std::size_t bytes = std::size_t(chunk) * sizeof(SpriteRecord);
        auto* records = static_cast<SpriteRecord*>(Reserve(bytes, storageAlign, offset));
        groups.clear();
        spriteBinds.clear();
        std::uint32_t mask = 0;
        for (UINT i = 0; i < chunk; ++i) {
          SpriteRecord& record = records[i];
          std::memcpy(record.corners, chunkQuads[i].vertices, sizeof(record.corners));
          record.pad = 0;
          const GLuint name = chunkQuads[i].texture ? Name(*chunkQuads[i].texture) : white;
          if (bindless) {
            record.selector = Handle(name, sampler);
            continue;
          }
          record.selector = SpriteSlot(name, i, mask);
        }
        Commit(offset, bytes);
        glBindBufferRange(storageBuffer, 2, ring.buffer, offset, bytes);
        Constants(constants);
        if (bindless) {
          glUniform1ui(0, 0);
          glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, GLsizei(chunk));
        } else {
          groups.push_back(chunk);
          UINT begin = 0, bind = 0;
          for (UINT group = 0; group < groups.size(); ++group) {
            for (; bind < spriteBinds.size() && spriteBinds[bind].group == group; ++bind)
              BindTexture(2 + spriteBinds[bind].slot, spriteBinds[bind].name, samplers[sampler]);
            // Units bound by earlier calls keep their texture; only the sampler may differ.
            for (UINT slot = 0; slot < UINT(spriteUnits); ++slot)
              if (boundTextures[2 + slot]) BindTexture(2 + slot, boundTextures[2 + slot], samplers[sampler]);
            glUniform1ui(0, begin);
            glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, GLsizei(groups[group] - begin));
            begin = groups[group];
          }
        }
        done += chunk;
      }
      return true;
    }

    void Draw(GpuResource* target, D3D_PRIMITIVE_TOPOLOGY topology, UINT count, const void* data, UINT vertexCount,
              UINT stride, const std::uint16_t* elements, std::uint32_t key, const DrawConstants& constants,
              GpuResource* texture0, GpuResource* texture1) override {
      Current current(dc, context);
      if (!current.valid) return;
      Target(target);
      State(key);
      Sample(0, texture0, constants.address[0]);
      Sample(1, texture1, constants.address[1]);
      UseProgram(nativeProgram);
      BindVao(vao);
      const UINT texcoord1 = (key & keyLightmapped) ? 32 : 24;
      if (vaoTexcoord1 != texcoord1) {
        vaoTexcoord1 = texcoord1;
        glVertexArrayAttribFormat(vao, 4, 2, GL_FLOAT, GL_FALSE, texcoord1);
      }
      // Vertex data sits at a multiple of its stride, so one binding per stride serves every draw.
      GLuint buffer = 0;
      const std::size_t offset = Upload(data, std::size_t(vertexCount) * stride, stride, vertices, buffer);
      BindVertices(buffer, stride);
      const GLint baseVertex = GLint(offset / stride);
      constexpr GLenum modes[] = {0, GL_POINTS, GL_LINES, GL_LINE_STRIP, GL_TRIANGLES, GL_TRIANGLE_STRIP};
      if (elements) {
        GLuint elementBuffer = 0;
        const std::size_t elementOffset = Upload(elements, std::size_t(count) * sizeof(*elements), sizeof(*elements), indices, elementBuffer);
        if (vaoElements != elementBuffer) {
          vaoElements = elementBuffer;
          glVertexArrayElementBuffer(vao, elementBuffer);
        }
        Constants(constants);
        glDrawElementsBaseVertex(modes[topology], count, GL_UNSIGNED_SHORT, reinterpret_cast<const void*>(elementOffset), baseVertex);
      } else {
        Constants(constants);
        glDrawArrays(modes[topology], baseVertex, count);
      }
    }
  };
}

extern "C" __declspec(dllexport) bool RendererOpenGL_RequestReadback() {
  if (!g_deviceActive) return false;
  InterlockedExchange(&g_readbackRequested, 1);
  return true;
}

RenderDevice* CreateOpenGLDevice() {
  return WrapNativeDevice(new OpenGLDevice);
}
