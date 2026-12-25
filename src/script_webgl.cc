// WebGL: each canvas's context is an OpenGL ES 3 context of its own (EGL, no window),
// drawing into a framebuffer object the canvas's size; what it drew is copied, when the
// page is painted, to an image the painter shows (GpuImage), or read back if it can't be. The context's JavaScript side (its objects, extensions, the checks
// the specification asks for that are easier there) is in the prelude; here is what
// reaches the driver.
//
// libEGL is opened at run time, not linked: the engine needs no graphics libraries to
// build or to test, and the Browser opens it (and the driver behind it) before its
// sandbox closes (prepareWebGL()).
//
// What a page could do through this that a driver wouldn't stop: read memory that isn't
// its own. Contexts are robust (out-of-range reads from buffers come back as zeros or
// as other data in the same buffer), each draw is refused while an attribute it would
// read has no buffer (a pointer into our memory, otherwise), and every pixel transfer is
// checked against the size of the array it reads or writes.

#include <dlfcn.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <span>
#include <unordered_set>

#include "script_impl.h"

namespace fbx::xweb {

using js::Object;
using js::PropertyKey;
using js::Runtime;
using js::Value;

namespace {

#define XWEB_GL_FUNCTIONS(X)                                                                                        \
    X(glActiveTexture) X(glAttachShader) X(glBindAttribLocation) X(glBindBuffer) X(glBindFramebuffer)               \
    X(glBindRenderbuffer) X(glBindTexture) X(glBlendColor) X(glBlendEquation) X(glBlendEquationSeparate)            \
    X(glBlendFunc) X(glBlendFuncSeparate) X(glBufferData) X(glBufferSubData) X(glCheckFramebufferStatus) X(glClear) \
    X(glClearColor) X(glClearDepthf) X(glClearStencil) X(glColorMask) X(glCompileShader) X(glCompressedTexImage2D)  \
    X(glCompressedTexSubImage2D) X(glCopyTexImage2D) X(glCopyTexSubImage2D) X(glCreateProgram) X(glCreateShader)    \
    X(glCullFace) X(glDeleteBuffers) X(glDeleteFramebuffers) X(glDeleteProgram) X(glDeleteRenderbuffers)            \
    X(glDeleteShader) X(glDeleteTextures) X(glDepthFunc) X(glDepthMask) X(glDepthRangef) X(glDetachShader)          \
    X(glDisable) X(glDisableVertexAttribArray) X(glDrawArrays) X(glDrawElements) X(glEnable)                        \
    X(glEnableVertexAttribArray) X(glFinish) X(glFlush) X(glFramebufferRenderbuffer) X(glFramebufferTexture2D)      \
    X(glFrontFace) X(glGenBuffers) X(glGenerateMipmap) X(glGenFramebuffers) X(glGenRenderbuffers) X(glGenTextures)  \
    X(glGetActiveAttrib) X(glGetActiveUniform) X(glGetAttribLocation) X(glGetBooleanv) X(glGetBufferParameteriv)    \
    X(glGetError) X(glGetFloatv) X(glGetFramebufferAttachmentParameteriv) X(glGetIntegerv) X(glGetProgramiv)        \
    X(glGetProgramInfoLog) X(glGetRenderbufferParameteriv) X(glGetShaderiv) X(glGetShaderInfoLog)                   \
    X(glGetShaderPrecisionFormat) X(glGetString) X(glGetStringi) X(glGetTexParameteriv) X(glGetTexParameterfv)      \
    X(glGetUniformfv) X(glGetUniformiv) X(glGetUniformLocation) X(glGetVertexAttribfv) X(glGetVertexAttribiv) X(glGetVertexAttribIiv) X(glGetVertexAttribIuiv) X(glGetVertexAttribPointerv)       \
    X(glHint) X(glIsEnabled) X(glLineWidth) X(glLinkProgram) X(glPixelStorei) X(glPolygonOffset) X(glReadPixels)    \
    X(glRenderbufferStorage) X(glRenderbufferStorageMultisample) X(glSampleCoverage) X(glScissor) X(glShaderSource) \
    X(glStencilFunc) X(glStencilFuncSeparate) X(glStencilMask) X(glStencilMaskSeparate) X(glStencilOp)             \
    X(glStencilOpSeparate) X(glTexImage2D) X(glTexParameterf) X(glTexParameteri) X(glTexSubImage2D) X(glUniform1f)  \
    X(glUniform2f) X(glUniform3f) X(glUniform4f) X(glUniform1i) X(glUniform2i) X(glUniform3i) X(glUniform4i)        \
    X(glUniform1fv) X(glUniform2fv) X(glUniform3fv) X(glUniform4fv) X(glUniform1iv) X(glUniform2iv) X(glUniform3iv) \
    X(glUniform4iv) X(glUniformMatrix2fv) X(glUniformMatrix3fv) X(glUniformMatrix4fv) X(glUseProgram)               \
    X(glValidateProgram) X(glVertexAttrib4f) X(glVertexAttribPointer) X(glViewport) X(glGenVertexArrays)            \
    X(glDeleteVertexArrays) X(glBindVertexArray) X(glDrawArraysInstanced) X(glDrawElementsInstanced)                \
    X(glVertexAttribDivisor) X(glBlitFramebuffer) X(glDrawBuffers) X(glReadBuffer) X(glCopyBufferSubData)           \
    X(glMapBufferRange) X(glUnmapBuffer) X(glFramebufferTextureLayer) X(glGetInternalformativ) X(glTexStorage2D)    \
    X(glTexStorage3D) X(glTexImage3D) X(glTexSubImage3D) X(glCopyTexSubImage3D) X(glCompressedTexImage3D)           \
    X(glCompressedTexSubImage3D) X(glGetFragDataLocation) X(glUniform1ui) X(glUniform2ui) X(glUniform3ui)           \
    X(glUniform4ui) X(glUniform1uiv) X(glUniform2uiv) X(glUniform3uiv) X(glUniform4uiv) X(glUniformMatrix2x3fv)     \
    X(glUniformMatrix3x2fv) X(glUniformMatrix2x4fv) X(glUniformMatrix4x2fv) X(glUniformMatrix3x4fv)                 \
    X(glUniformMatrix4x3fv) X(glVertexAttribI4i) X(glVertexAttribI4ui) X(glVertexAttribIPointer)                    \
    X(glDrawRangeElements) X(glClearBufferfv) X(glClearBufferiv) X(glClearBufferuiv) X(glClearBufferfi)             \
    X(glGenQueries) X(glDeleteQueries) X(glBeginQuery) X(glEndQuery) X(glGetQueryiv) X(glGetQueryObjectuiv)         \
    X(glGenSamplers) X(glDeleteSamplers) X(glBindSampler) X(glSamplerParameteri) X(glSamplerParameterf)             \
    X(glGetSamplerParameteriv) X(glGetSamplerParameterfv) X(glFenceSync) X(glDeleteSync) X(glClientWaitSync)        \
    X(glGetSynciv) X(glGenTransformFeedbacks) X(glDeleteTransformFeedbacks) X(glBindTransformFeedback)              \
    X(glBeginTransformFeedback) X(glEndTransformFeedback) X(glTransformFeedbackVaryings)                            \
    X(glGetTransformFeedbackVarying) X(glPauseTransformFeedback) X(glResumeTransformFeedback) X(glBindBufferBase)   \
    X(glBindBufferRange) X(glGetIntegeri_v) X(glGetUniformIndices) X(glGetActiveUniformsiv)                         \
    X(glGetUniformBlockIndex) X(glGetActiveUniformBlockiv) X(glGetActiveUniformBlockName) X(glUniformBlockBinding)

struct Gl {
#define XWEB_GL_MEMBER(name) decltype(&::name) name = nullptr;
    XWEB_GL_FUNCTIONS(XWEB_GL_MEMBER)
#undef XWEB_GL_MEMBER
};

struct Egl {
    bool ready = false;
    bool software = false;   // the CPU draws (llvmpipe)
    EGLDisplay display = EGL_NO_DISPLAY;
    decltype(&::eglGetProcAddress) getProcAddress = nullptr;
    decltype(&::eglBindAPI) bindAPI = nullptr;
    decltype(&::eglCreateContext) createContext = nullptr;
    decltype(&::eglDestroyContext) destroyContext = nullptr;
    decltype(&::eglMakeCurrent) makeCurrent = nullptr;
    std::string extensions;   // the GL ones, spaces around each
    // To draw in the painter's images; null if it can't be done.
    PFNGLCREATEMEMORYOBJECTSEXTPROC createMemory = nullptr;
    PFNGLDELETEMEMORYOBJECTSEXTPROC deleteMemory = nullptr;
    PFNGLMEMORYOBJECTPARAMETERIVEXTPROC memoryParameter = nullptr;
    PFNGLIMPORTMEMORYFDEXTPROC importMemory = nullptr;
    PFNGLTEXSTORAGEMEM2DEXTPROC texStorageMemory = nullptr;
    uint8_t device[16]{}, driver[16]{};   // UUIDs
    bool shares = false;
};

Gl gl;
Egl egl;
std::once_flag g_prepared;
thread_local EGLContext t_current = EGL_NO_CONTEXT;

constexpr EGLint kRobustAccess = 0x30BF;            // EGL_CONTEXT_OPENGL_ROBUST_ACCESS_EXT
constexpr EGLint kResetStrategy = 0x3138;           // EGL_CONTEXT_OPENGL_RESET_NOTIFICATION_STRATEGY_EXT
constexpr EGLint kLoseOnReset = 0x31BF;             // EGL_LOSE_CONTEXT_ON_RESET_EXT
constexpr EGLenum kPlatformSurfaceless = 0x31DD;    // EGL_PLATFORM_SURFACELESS_MESA

EGLContext newContext() {
    if (!egl.bindAPI(EGL_OPENGL_ES_API)) return EGL_NO_CONTEXT;
    const EGLint attrs[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 0, kRobustAccess, EGL_TRUE,
                            kResetStrategy, kLoseOnReset, EGL_NONE};
    return egl.createContext(egl.display, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attrs);
}

void prepare() {
    const char* mode = std::getenv("XWEB_WEBGL");
    if (mode && std::strcmp(mode, "0") == 0) return;
    if (mode && std::strcmp(mode, "software") == 0) ::setenv("LIBGL_ALWAYS_SOFTWARE", "1", 1);
    // Its cache is a directory we couldn't write in the sandbox.
    ::setenv("MESA_SHADER_CACHE_DISABLE", "true", 0);
    // Shaders as browsers have taken them: an #extension after other code; and what a
    // shader leaves unset zero (not what was there).
    static constexpr const char* kOptions[] = {"allow_glsl_extension_directive_midshader", "glsl_zero_init"};
    for (const char* option : kOptions) ::setenv(option, "true", 0);
    void* lib = ::dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib) lib = ::dlopen("libEGL.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) return;
    const auto sym = [&](auto& fn, const char* name) {
        fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(::dlsym(lib, name));
        return fn != nullptr;
    };
    decltype(&::eglInitialize) initialize = nullptr;
    decltype(&::eglQueryString) queryString = nullptr;
    if (!sym(egl.getProcAddress, "eglGetProcAddress") || !sym(initialize, "eglInitialize") || !sym(queryString, "eglQueryString") ||
        !sym(egl.bindAPI, "eglBindAPI") || !sym(egl.createContext, "eglCreateContext") ||
        !sym(egl.destroyContext, "eglDestroyContext") || !sym(egl.makeCurrent, "eglMakeCurrent"))
        return;
    const auto platformDisplay = reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(egl.getProcAddress("eglGetPlatformDisplayEXT"));
    if (!platformDisplay) return;
    egl.display = platformDisplay(kPlatformSurfaceless, EGL_DEFAULT_DISPLAY, nullptr);
    EGLint major = 0, minor = 0;
    const bool initialized = egl.display != EGL_NO_DISPLAY && initialize(egl.display, &major, &minor);
    for (const char* option : kOptions) ::unsetenv(option);   // (for WebGL alone, not the toolkit's drawing)
    if (!initialized) return;
    const std::string ext = std::string(" ") + [&] { const char* e = queryString(egl.display, EGL_EXTENSIONS); return e ? e : ""; }() + " ";
    for (const char* need : {" EGL_KHR_no_config_context ", " EGL_KHR_surfaceless_context ", " EGL_EXT_create_context_robustness "})
        if (ext.find(need) == std::string::npos) return;
    bool all = true;
#define XWEB_GL_LOAD(name)                                                                     \
    gl.name = reinterpret_cast<decltype(gl.name)>(egl.getProcAddress(#name));                  \
    all = all && gl.name != nullptr;
    XWEB_GL_FUNCTIONS(XWEB_GL_LOAD)
#undef XWEB_GL_LOAD
    if (!all) return;
    // One context made (and dropped) now: the driver loads what it needs while files can
    // still be opened.
    const EGLContext probe = newContext();
    if (probe == EGL_NO_CONTEXT) return;
    if (egl.makeCurrent(egl.display, EGL_NO_SURFACE, EGL_NO_SURFACE, probe)) {
        GLint n = 0;
        gl.glGetIntegerv(GL_NUM_EXTENSIONS, &n);
        egl.extensions = " ";
        for (GLint i = 0; i < n; ++i)
            if (const auto* e = reinterpret_cast<const char*>(gl.glGetStringi(GL_EXTENSIONS, static_cast<GLuint>(i)))) egl.extensions += std::string(e) + " ";
        // (XWEB_WEBGL_AS_GPU: read back as from a GPU all the same, to test that.)
        const auto* renderer = reinterpret_cast<const char*>(gl.glGetString(GL_RENDERER));
        egl.software = renderer && !std::getenv("XWEB_WEBGL_AS_GPU") && (std::strstr(renderer, "llvmpipe") || std::strstr(renderer, "softpipe"));
        // (XWEB_WEBGL_COPY: not shown from the GPU, but read back.)
        if (!egl.software && !std::getenv("XWEB_WEBGL_COPY") && egl.extensions.find(" GL_EXT_memory_object ") != std::string::npos &&
            egl.extensions.find(" GL_EXT_memory_object_fd ") != std::string::npos) {
            const auto get = [](auto& fn, const char* name) { return (fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(egl.getProcAddress(name))) != nullptr; };
            PFNGLGETUNSIGNEDBYTEVEXTPROC bytes = nullptr;
            PFNGLGETUNSIGNEDBYTEI_VEXTPROC bytesOf = nullptr;
            if (get(egl.createMemory, "glCreateMemoryObjectsEXT") && get(egl.deleteMemory, "glDeleteMemoryObjectsEXT") &&
                get(egl.memoryParameter, "glMemoryObjectParameterivEXT") && get(egl.importMemory, "glImportMemoryFdEXT") &&
                get(egl.texStorageMemory, "glTexStorageMem2DEXT") && get(bytes, "glGetUnsignedBytevEXT") && get(bytesOf, "glGetUnsignedBytei_vEXT")) {
                bytesOf(GL_DEVICE_UUID_EXT, 0, egl.device);
                bytes(GL_DRIVER_UUID_EXT, egl.driver);
                egl.shares = gl.glGetError() == GL_NO_ERROR;
            }
        }
        egl.makeCurrent(egl.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        egl.ready = true;
    }
    egl.destroyContext(egl.display, probe);
}

// XWEB_DEBUG_WEBGL: every 5 s, the frames read back and what that took, and the draws.
struct GlStats {
    bool on = std::getenv("XWEB_DEBUG_WEBGL") != nullptr;
    std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
    int frames = 0, draws = 0;
    double readback_ms = 0, convert_ms = 0;
    void report() {
        const auto now = std::chrono::steady_clock::now();
        if (now - since < std::chrono::seconds(5)) return;
        std::fprintf(stderr, "[webgl] 5 s: %d frames read back (%.1f ms, %.1f ms converting), %d draws\n", frames, readback_ms, convert_ms, draws);
        since = now;
        frames = draws = 0;
        readback_ms = convert_ms = 0;
    }
};
GlStats g_stats;

std::function<std::shared_ptr<GpuImage>(uint32_t, uint32_t)> g_gpu_images;   // the painter's

bool hasGl(const char* name) { return egl.extensions.find(std::string(" ") + name + " ") != std::string::npos; }

}  // namespace

bool prepareWebGL() {
    std::call_once(g_prepared, prepare);
    return egl.ready;
}

// One canvas's WebGL context.
struct GlCanvas {
    int id = 0;
    const Node* canvas = nullptr;
    EGLContext ctx = EGL_NO_CONTEXT;
    bool lost = false;
    bool webgl2 = false;
    bool alpha = true, depth = true, stencil = false, antialias = true, premultiplied = true;
    int samples = 0;
    uint32_t width = 0, height = 0;
    GLuint fbo = 0, color = 0, depth_stencil = 0;   // the drawing buffer
    GLuint resolve_fbo = 0, resolve_color = 0;      // its single-sampled copy, when antialiased
    GLuint shown_fbo = 0, shown_color = 0;          // what's read back: RGBA, top row first
    GLuint draw_fbo = 0, read_fbo = 0;              // the page's bound framebuffers; 0: the drawing buffer
    GLenum error = GL_NO_ERROR;                     // one of ours, given before the driver's
    bool flip_y = false, premultiply = false;
    GLint max_attribs = 16;
    uint32_t asked_w = 0, asked_h = 0;              // the size the canvas asked for (width and height may be less)
    bool preserve = false;                          // preserveDrawingBuffer
    bool stale = false;                             // shown, and so to be cleared before it's drawn on again
    GLuint clear_fbo = 0;                           // what new storage is attached to, to be cleared
    std::unordered_set<std::string> extensions;     // those the page has asked for
    std::unordered_set<GLuint> bad_programs;        // linked, but not by WebGL's rules
    // Front and back stencil state, which WebGL has agree to draw.
    GLint stencil_ref[2] = {0, 0};
    GLuint stencil_value_mask[2] = {~0u, ~0u}, stencil_write_mask[2] = {~0u, ~0u};
    bool on(const char* extension) const { return extensions.contains(extension); }
    bool drawn = true;                              // drawn on since it was last shown
    std::unordered_map<int, GLsync> syncs;          // WebGL 2's, by our numbers for them
    int next_sync = 1;
    std::shared_ptr<const Raster> frame;
    std::shared_ptr<Raster> spare;                  // the frame before, its pixels reused once nothing holds it
    // Read back for painting without waiting on the GPU: into a pixel buffer, behind a
    // fence, taken at a later paint. Each drawing counted (seq), so a frame read late
    // never replaces a newer one read at once (for toDataURL, say).
    GLuint pbo = 0;
    size_t pbo_size = 0;
    GLsync pending = nullptr;
    uint64_t seq = 1, frame_seq = 0, pending_seq = 0;
    // Or shown from the GPU: two of the painter's images, one shown while the next frame
    // is drawn in the other, behind a fence.
    struct Shown {
        std::shared_ptr<GpuImage> image;
        GLuint memory = 0, texture = 0, fbo = 0;
        uint64_t seq = 0;
    };
    Shown on_gpu[2];
    int gpu_shown = -1, gpu_newest = -1;   // which is; which was drawn in last
    GLsync gpu_fence = nullptr;            // the newest's, till it's finished
    bool gpu_failed = false;
    [[nodiscard]] uint64_t gpuSeq() const { return gpu_newest < 0 ? 0 : on_gpu[gpu_newest].seq; }

    ~GlCanvas() {
        if (ctx == EGL_NO_CONTEXT) return;
        if (t_current == ctx) {
            egl.makeCurrent(egl.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            t_current = EGL_NO_CONTEXT;
        }
        egl.destroyContext(egl.display, ctx);   // (its objects with it)
    }
    void fail(GLenum e) {
        if (error == GL_NO_ERROR) error = e;
    }
};

namespace {

bool makeCurrent(GlCanvas& c) {
    if (c.lost || c.ctx == EGL_NO_CONTEXT) return false;
    if (t_current == c.ctx) return true;
    if (!egl.makeCurrent(egl.display, EGL_NO_SURFACE, EGL_NO_SURFACE, c.ctx)) return false;
    t_current = c.ctx;
    return true;
}

// Errors the page's calls left, kept for its getError() before ours make more (which it
// mustn't see: dropped by settle()).
void keepErrors(GlCanvas& c) {
    for (GLenum e; (e = gl.glGetError()) != GL_NO_ERROR;) c.fail(e);
}
void settle() {
    while (gl.glGetError() != GL_NO_ERROR) {}
}

// The page's pixel store and pixel buffer for packing or unpacking set aside while we move
// pixels of our own (tightly packed, in client memory), and put back after.
class OwnTransfer {
public:
    explicit OwnTransfer(bool pack) : pack_(pack) {
        const GLenum* names = pack ? kPack : kUnpack;
        for (int i = 0; i < 6; ++i)
            if (names[i]) {
                gl.glGetIntegerv(names[i], &saved_[i]);
                gl.glPixelStorei(names[i], i == 0 ? (pack ? 4 : 1) : 0);
            }
        gl.glGetIntegerv(pack ? GL_PIXEL_PACK_BUFFER_BINDING : GL_PIXEL_UNPACK_BUFFER_BINDING, &buffer_);
        if (buffer_) gl.glBindBuffer(pack ? GL_PIXEL_PACK_BUFFER : GL_PIXEL_UNPACK_BUFFER, 0);
    }
    ~OwnTransfer() {
        const GLenum* names = pack_ ? kPack : kUnpack;
        for (int i = 0; i < 6; ++i)
            if (names[i]) gl.glPixelStorei(names[i], saved_[i]);
        if (buffer_) gl.glBindBuffer(pack_ ? GL_PIXEL_PACK_BUFFER : GL_PIXEL_UNPACK_BUFFER, static_cast<GLuint>(buffer_));
    }
    OwnTransfer(const OwnTransfer&) = delete;
    OwnTransfer& operator=(const OwnTransfer&) = delete;

private:
    static constexpr GLenum kPack[6] = {GL_PACK_ALIGNMENT, GL_PACK_ROW_LENGTH, GL_PACK_SKIP_PIXELS, GL_PACK_SKIP_ROWS, 0, 0};
    static constexpr GLenum kUnpack[6] = {GL_UNPACK_ALIGNMENT, GL_UNPACK_ROW_LENGTH, GL_UNPACK_SKIP_PIXELS, GL_UNPACK_SKIP_ROWS,
                                          GL_UNPACK_IMAGE_HEIGHT, GL_UNPACK_SKIP_IMAGES};
    bool pack_;
    GLint saved_[6] = {};
    GLint buffer_ = 0;
};

// The drawing buffer's framebuffers as the page sees them bound again (0 is ours).
void rebind(const GlCanvas& c) {
    gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, c.draw_fbo ? c.draw_fbo : c.fbo);
    gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, c.read_fbo ? c.read_fbo : c.fbo);
}

// The antialiased drawing buffer resolved into its single-sampled copy, ready to read.
void resolve(GlCanvas& c) {
    if (!c.samples) return;
    const GLboolean scissor = gl.glIsEnabled(GL_SCISSOR_TEST);
    const GLboolean discard = gl.glIsEnabled(GL_RASTERIZER_DISCARD);
    if (scissor) gl.glDisable(GL_SCISSOR_TEST);
    if (discard) gl.glDisable(GL_RASTERIZER_DISCARD);
    gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, c.fbo);
    gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, c.resolve_fbo);
    const auto w = static_cast<GLint>(c.width), h = static_cast<GLint>(c.height);
    gl.glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    if (scissor) gl.glEnable(GL_SCISSOR_TEST);
    if (discard) gl.glEnable(GL_RASTERIZER_DISCARD);
    rebind(c);
}

void freshen(GlCanvas& c);

// Something reading the page's read framebuffer: when that's the drawing buffer and it's
// antialiased, from its resolved copy.
template <typename F>
void readingDefault(GlCanvas& c, F&& read) {
    if (!c.read_fbo) freshen(c);
    if (c.read_fbo || !c.samples) {
        read();
        return;
    }
    resolve(c);
    gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, c.resolve_fbo);
    read();
    gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, c.fbo);
}

// What the page has said of clearing set aside while we clear something to zeros (depth
// to 1) of our own, and put back after.
class OwnClear {
public:
    OwnClear() {
        gl.glGetFloatv(GL_COLOR_CLEAR_VALUE, color_);
        gl.glGetFloatv(GL_DEPTH_CLEAR_VALUE, &depth_);
        gl.glGetIntegerv(GL_STENCIL_CLEAR_VALUE, &stencil_);
        gl.glGetIntegerv(GL_STENCIL_WRITEMASK, &stencil_mask_);
        gl.glGetIntegerv(GL_STENCIL_BACK_WRITEMASK, &stencil_back_mask_);
        gl.glGetBooleanv(GL_COLOR_WRITEMASK, color_mask_);
        gl.glGetBooleanv(GL_DEPTH_WRITEMASK, &depth_mask_);
        scissor_ = gl.glIsEnabled(GL_SCISSOR_TEST);
        discard_ = gl.glIsEnabled(GL_RASTERIZER_DISCARD);
        if (scissor_) gl.glDisable(GL_SCISSOR_TEST);
        if (discard_) gl.glDisable(GL_RASTERIZER_DISCARD);
        gl.glClearColor(0, 0, 0, 0);
        gl.glClearDepthf(1);
        gl.glClearStencil(0);
        gl.glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        gl.glDepthMask(GL_TRUE);
        gl.glStencilMask(~0u);
    }
    ~OwnClear() {
        gl.glClearColor(color_[0], color_[1], color_[2], color_[3]);
        gl.glClearDepthf(depth_);
        gl.glClearStencil(stencil_);
        gl.glColorMask(color_mask_[0], color_mask_[1], color_mask_[2], color_mask_[3]);
        gl.glDepthMask(depth_mask_);
        gl.glStencilMaskSeparate(GL_FRONT, static_cast<GLuint>(stencil_mask_));
        gl.glStencilMaskSeparate(GL_BACK, static_cast<GLuint>(stencil_back_mask_));
        if (scissor_) gl.glEnable(GL_SCISSOR_TEST);
        if (discard_) gl.glEnable(GL_RASTERIZER_DISCARD);
    }
    OwnClear(const OwnClear&) = delete;
    OwnClear& operator=(const OwnClear&) = delete;

private:
    GLfloat color_[4] = {}, depth_ = 1;
    GLint stencil_ = 0, stencil_mask_ = ~0, stencil_back_mask_ = ~0;
    GLboolean color_mask_[4] = {}, depth_mask_ = GL_TRUE, scissor_ = GL_FALSE, discard_ = GL_FALSE;
};

// A drawing buffer that's been shown, and isn't to be kept (preserveDrawingBuffer), cleared
// before anything's drawn on it or read from it again.
void freshen(GlCanvas& c) {
    if (!c.stale) return;
    c.stale = false;
    keepErrors(c);
    gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, c.fbo);
    {
        const OwnClear own;
        gl.glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    }
    rebind(c);
    settle();
}

// What's attached to clear_fbo cleared to zeros (depth to 1), if it can be drawn to. Its
// component types tell which way.
void clearAttached(GLenum attachment) {
    if (gl.glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) return;
    if (attachment == GL_DEPTH_STENCIL_ATTACHMENT) return gl.glClearBufferfi(GL_DEPTH_STENCIL, 0, 1, 0);
    if (attachment == GL_DEPTH_ATTACHMENT) {
        const GLfloat one = 1;
        return gl.glClearBufferfv(GL_DEPTH, 0, &one);
    }
    if (attachment == GL_STENCIL_ATTACHMENT) {
        const GLint zero = 0;
        return gl.glClearBufferiv(GL_STENCIL, 0, &zero);
    }
    GLint type = GL_NONE;
    gl.glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, attachment, GL_FRAMEBUFFER_ATTACHMENT_COMPONENT_TYPE, &type);
    const GLfloat f[4] = {};
    const GLint i[4] = {};
    const GLuint u[4] = {};
    if (type == GL_INT) gl.glClearBufferiv(GL_COLOR, 0, i);
    else if (type == GL_UNSIGNED_INT) gl.glClearBufferuiv(GL_COLOR, 0, u);
    else gl.glClearBufferfv(GL_COLOR, 0, f);
}
GLenum attachmentOf(GLenum format) {
    switch (format) {
    case GL_DEPTH_STENCIL: case GL_DEPTH24_STENCIL8: case GL_DEPTH32F_STENCIL8: return GL_DEPTH_STENCIL_ATTACHMENT;
    case GL_DEPTH_COMPONENT: case GL_DEPTH_COMPONENT16: case GL_DEPTH_COMPONENT24: case GL_DEPTH_COMPONENT32F: return GL_DEPTH_ATTACHMENT;
    case GL_STENCIL_INDEX8: return GL_STENCIL_ATTACHMENT;
    default: return GL_COLOR_ATTACHMENT0;
    }
}
// New storage given to the bound renderbuffer, or a texture: what the driver had there (it
// may be anyone's) is cleared away. Errors are kept first: whether the page's call made
// one is the answer to whether there is any.
bool storageMade(GlCanvas& c) {
    const GLenum before = c.error;
    c.error = GL_NO_ERROR;
    keepErrors(c);
    const bool ok = c.error == GL_NO_ERROR;
    if (before != GL_NO_ERROR) c.error = before;
    return ok;
}
template <typename F>
void clearingInto(GlCanvas& c, F&& f) {
    if (!c.clear_fbo) gl.glGenFramebuffers(1, &c.clear_fbo);
    gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, c.clear_fbo);
    {
        const OwnClear own;
        f();
    }
    rebind(c);
    settle();
}
void clearRenderbuffer(GlCanvas& c, GLenum format) {
    GLint name = 0;
    gl.glGetIntegerv(GL_RENDERBUFFER_BINDING, &name);
    const GLenum at = attachmentOf(format);
    clearingInto(c, [&] {
        gl.glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, at, GL_RENDERBUFFER, static_cast<GLuint>(name));
        clearAttached(at);
        gl.glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, at, GL_RENDERBUFFER, 0);
    });
}
void clearTexture(GlCanvas& c, GLenum target, GLenum format, GLsizei levels, GLsizei depth) {
    GLint name = 0;
    gl.glGetIntegerv(target == GL_TEXTURE_CUBE_MAP ? GL_TEXTURE_BINDING_CUBE_MAP : target == GL_TEXTURE_3D ? GL_TEXTURE_BINDING_3D
                     : target == GL_TEXTURE_2D_ARRAY ? GL_TEXTURE_BINDING_2D_ARRAY : GL_TEXTURE_BINDING_2D, &name);
    const GLenum at = attachmentOf(format);
    const auto texture = static_cast<GLuint>(name);
    clearingInto(c, [&] {
        for (GLsizei level = 0; level < levels; ++level) {
            const GLsizei layers = target == GL_TEXTURE_CUBE_MAP ? 6 : target == GL_TEXTURE_3D ? std::max(1, depth >> level) : depth;
            for (GLsizei k = 0; k < layers; ++k) {
                if (target == GL_TEXTURE_3D || target == GL_TEXTURE_2D_ARRAY) gl.glFramebufferTextureLayer(GL_DRAW_FRAMEBUFFER, at, texture, level, k);
                else gl.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, at, target == GL_TEXTURE_CUBE_MAP ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + static_cast<GLenum>(k) : target, texture, level);
                clearAttached(at);
            }
        }
        gl.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, at, GL_TEXTURE_2D, 0, 0);
    });
}

// One level of the bound texture, made by a copy with this internal format, zeros.
void clearLevel(GlCanvas& c, GLenum target, GLint level, GLenum format, GLsizei w, GLsizei h) {
    if (format == GL_ALPHA || format == GL_LUMINANCE || format == GL_LUMINANCE_ALPHA || format == GL_RGB || format == GL_RGBA) {
        constexpr GLsizei kRows = 64;   // at a time
        const std::vector<uint8_t> zeros(static_cast<size_t>(w) * static_cast<size_t>(std::min(h, kRows)) * 4);
        const OwnTransfer own(false);
        for (GLsizei y = 0; y < h; y += kRows) gl.glTexSubImage2D(target, level, 0, y, w, std::min(kRows, h - y), format, GL_UNSIGNED_BYTE, zeros.data());
    } else {
        GLint name = 0;
        gl.glGetIntegerv(target == GL_TEXTURE_2D ? GL_TEXTURE_BINDING_2D : GL_TEXTURE_BINDING_CUBE_MAP, &name);
        const GLenum at = attachmentOf(format);
        clearingInto(c, [&] {
            gl.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, at, target, static_cast<GLuint>(name), level);
            clearAttached(at);
            gl.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, at, GL_TEXTURE_2D, 0, 0);
        });
    }
    settle();
}

void dropShown(GlCanvas& c) {
    for (GlCanvas::Shown& s : c.on_gpu) {
        if (s.fbo) gl.glDeleteFramebuffers(1, &s.fbo);
        if (s.texture) gl.glDeleteTextures(1, &s.texture);
        if (s.memory) egl.deleteMemory(1, &s.memory);
        s = {};
    }
    if (c.gpu_fence) gl.glDeleteSync(c.gpu_fence);
    c.gpu_fence = nullptr;
    c.gpu_shown = c.gpu_newest = -1;
}

// The drawing buffer made (again) at this size, cleared.
bool allocate(GlCanvas& c, uint32_t w, uint32_t h) {
    keepErrors(c);
    GLint max_size = 4096;
    gl.glGetIntegerv(GL_MAX_RENDERBUFFER_SIZE, &max_size);
    const auto limit = static_cast<uint32_t>(std::clamp<GLint>(max_size, 1, static_cast<GLint>(kMaxRasterSide)));
    w = std::clamp<uint32_t>(w, 1, limit);
    h = std::clamp<uint32_t>(h, 1, limit);
    while (static_cast<uint64_t>(w) * h > kMaxRasterPixels) {
        w = std::max(1u, w / 2);
        h = std::max(1u, h / 2);
    }
    GLint bound_rb = 0;
    gl.glGetIntegerv(GL_RENDERBUFFER_BINDING, &bound_rb);
    if (c.fbo) {
        const GLuint fbos[] = {c.fbo, c.resolve_fbo, c.shown_fbo};
        const GLuint rbs[] = {c.color, c.depth_stencil, c.resolve_color, c.shown_color};
        gl.glDeleteFramebuffers(3, fbos);
        gl.glDeleteRenderbuffers(4, rbs);
        c.fbo = c.resolve_fbo = c.shown_fbo = c.color = c.depth_stencil = c.resolve_color = c.shown_color = 0;
    }
    const GLenum color_format = c.alpha ? GL_RGBA8 : GL_RGB8;
    const auto storage = [&](GLenum format, int samples) {
        if (samples) gl.glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, format, static_cast<GLsizei>(w), static_cast<GLsizei>(h));
        else gl.glRenderbufferStorage(GL_RENDERBUFFER, format, static_cast<GLsizei>(w), static_cast<GLsizei>(h));
    };
    gl.glGenFramebuffers(1, &c.fbo);
    gl.glBindFramebuffer(GL_FRAMEBUFFER, c.fbo);
    gl.glGenRenderbuffers(1, &c.color);
    gl.glBindRenderbuffer(GL_RENDERBUFFER, c.color);
    storage(color_format, c.samples);
    gl.glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, c.color);
    if (c.depth || c.stencil) {
        const GLenum format = c.depth && c.stencil ? GL_DEPTH24_STENCIL8 : c.depth ? GL_DEPTH_COMPONENT24 : GL_STENCIL_INDEX8;
        const GLenum attachment = c.depth && c.stencil ? GL_DEPTH_STENCIL_ATTACHMENT : c.depth ? GL_DEPTH_ATTACHMENT : GL_STENCIL_ATTACHMENT;
        gl.glGenRenderbuffers(1, &c.depth_stencil);
        gl.glBindRenderbuffer(GL_RENDERBUFFER, c.depth_stencil);
        storage(format, c.samples);
        gl.glFramebufferRenderbuffer(GL_FRAMEBUFFER, attachment, GL_RENDERBUFFER, c.depth_stencil);
    }
    bool complete = gl.glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    if (c.samples) {
        gl.glGenFramebuffers(1, &c.resolve_fbo);
        gl.glBindFramebuffer(GL_FRAMEBUFFER, c.resolve_fbo);
        gl.glGenRenderbuffers(1, &c.resolve_color);
        gl.glBindRenderbuffer(GL_RENDERBUFFER, c.resolve_color);
        storage(color_format, 0);
        gl.glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, c.resolve_color);
        complete = complete && gl.glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    }
    // (Turned the right way up and made RGBA by the GPU, the frame is read back as it's
    // painted, with no pass over it here but for unpremultiplying.)
    gl.glGenFramebuffers(1, &c.shown_fbo);
    gl.glBindFramebuffer(GL_FRAMEBUFFER, c.shown_fbo);
    gl.glGenRenderbuffers(1, &c.shown_color);
    gl.glBindRenderbuffer(GL_RENDERBUFFER, c.shown_color);
    storage(GL_RGBA8, 0);
    gl.glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, c.shown_color);
    complete = complete && gl.glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    c.spare.reset();
    dropShown(c);
    if (c.pending) {
        gl.glDeleteSync(c.pending);
        c.pending = nullptr;
    }
    c.width = w;
    c.height = h;
    c.gpu_failed = false;
    // Cleared, whatever the page has set its clearing to.
    gl.glBindFramebuffer(GL_FRAMEBUFFER, c.fbo);
    {
        const OwnClear own;
        gl.glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    }
    c.stale = false;
    gl.glBindRenderbuffer(GL_RENDERBUFFER, static_cast<GLuint>(bound_rb));
    rebind(c);
    settle();
    c.drawn = true;
    ++c.seq;
    return complete;
}

// The drawing buffer blitted into the shown one, upside down (as it's painted) and RGBA,
// and that bound to read from. Our state: the page's is put back by finishShown().
struct ShownState {
    GLboolean scissor, discard;
    GLint read_buffer;
};
ShownState blitShown(GlCanvas& c, GLuint into) {
    ShownState st{gl.glIsEnabled(GL_SCISSOR_TEST), gl.glIsEnabled(GL_RASTERIZER_DISCARD), GL_COLOR_ATTACHMENT0};
    keepErrors(c);
    resolve(c);
    if (st.scissor) gl.glDisable(GL_SCISSOR_TEST);
    if (st.discard) gl.glDisable(GL_RASTERIZER_DISCARD);
    gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, c.samples ? c.resolve_fbo : c.fbo);
    gl.glGetIntegerv(GL_READ_BUFFER, &st.read_buffer);
    gl.glReadBuffer(GL_COLOR_ATTACHMENT0);   // (whatever the page made it)
    gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, into);
    const auto w = static_cast<GLint>(c.width), h = static_cast<GLint>(c.height);
    gl.glBlitFramebuffer(0, 0, w, h, 0, h, w, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    gl.glReadBuffer(static_cast<GLenum>(st.read_buffer));
    gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, into);
    return st;
}
void finishShown(GlCanvas& c, const ShownState& st) {
    if (st.scissor) gl.glEnable(GL_SCISSOR_TEST);
    if (st.discard) gl.glEnable(GL_RASTERIZER_DISCARD);
    rebind(c);
    settle();
}

// What the CPU drew, straight into `out`, and turned over there: a blit to turn it is all
// of it drawn again, and there's nothing to wait for.
void readDrawn(GlCanvas& c, Raster& out) {
    keepErrors(c);
    resolve(c);
    gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, c.samples ? c.resolve_fbo : c.fbo);
    GLint read_buffer = GL_COLOR_ATTACHMENT0;
    gl.glGetIntegerv(GL_READ_BUFFER, &read_buffer);
    gl.glReadBuffer(GL_COLOR_ATTACHMENT0);
    {
        const OwnTransfer own(true);
        gl.glReadPixels(0, 0, static_cast<GLsizei>(c.width), static_cast<GLsizei>(c.height), GL_RGBA, GL_UNSIGNED_BYTE, out.rgba.data());
    }
    gl.glReadBuffer(static_cast<GLenum>(read_buffer));
    rebind(c);
    settle();
    const size_t row = static_cast<size_t>(c.width) * 4;
    uint8_t* top = out.rgba.data();
    uint8_t* bottom = top + row * (c.height - 1);
    for (; top < bottom; top += row, bottom -= row) std::swap_ranges(top, top + row, bottom);
}

// A frame's pixels to fill: the spare one, if nothing else holds it now.
std::shared_ptr<Raster> newFrame(GlCanvas& c, uint32_t w, uint32_t h) {
    if (c.spare && c.spare.use_count() == 1 && c.spare->width == w && c.spare->height == h) return std::move(c.spare);
    auto out = std::make_shared<Raster>();
    out->width = w;
    out->height = h;
    out->rgba.resize(static_cast<size_t>(w) * h * 4);
    return out;
}
// Made the canvas's frame: unpremultiplied, when the page said its colours are
// premultiplied (without alpha, alpha's read as 1).
void installFrame(GlCanvas& c, std::shared_ptr<Raster> out, uint64_t seq) {
    if (c.alpha && c.premultiplied) {
        uint8_t* px = out->rgba.data();
        for (size_t i = 0, n = out->rgba.size(); i < n; i += 4) {
            const unsigned a = px[i + 3];
            if (a == 255 || a == 0) continue;
            for (int k = 0; k < 3; ++k) px[i + k] = static_cast<uint8_t>(std::min(255u, (px[i + k] * 255u + a / 2) / a));
        }
    }
    if (c.frame) c.spare = std::const_pointer_cast<Raster>(std::exchange(c.frame, nullptr));
    c.frame = std::move(out);
    c.frame_seq = seq;
}

void countFrame(std::chrono::steady_clock::time_point t0, std::chrono::steady_clock::time_point t1) {
    if (!g_stats.on) return;
    const auto t2 = std::chrono::steady_clock::now();
    ++g_stats.frames;
    g_stats.readback_ms += std::chrono::duration<double, std::milli>(t1 - t0).count();
    g_stats.convert_ms += std::chrono::duration<double, std::milli>(t2 - t1).count();
    g_stats.report();
}

// The newest frame shown from the GPU, if nothing's newer, as the canvas's frame: for
// whatever needs its pixels.
void readShown(GlCanvas& c) {
    if (c.drawn || c.gpuSeq() <= std::max(c.frame_seq, c.pending ? c.pending_seq : 0) || !makeCurrent(c)) return;
    const auto t0 = std::chrono::steady_clock::now();
    std::shared_ptr<Raster> out = newFrame(c, c.width, c.height);
    keepErrors(c);
    gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, c.on_gpu[c.gpu_newest].fbo);
    {
        const OwnTransfer own(true);
        gl.glReadPixels(0, 0, static_cast<GLsizei>(c.width), static_cast<GLsizei>(c.height), GL_RGBA, GL_UNSIGNED_BYTE, out->rgba.data());
    }
    rebind(c);
    settle();
    const auto t1 = std::chrono::steady_clock::now();
    installFrame(c, std::move(out), c.gpuSeq());
    countFrame(t0, t1);
}

// One of the painter's images, to draw in.
bool openShown(GlCanvas& c, GlCanvas::Shown& s) {
    if (s.fbo) return true;
    s.image = g_gpu_images(c.width, c.height);
    if (!s.image || s.image->fd < 0 || std::memcmp(s.image->device, egl.device, sizeof egl.device) != 0 ||
        std::memcmp(s.image->driver, egl.driver, sizeof egl.driver) != 0) {
        s.image.reset();
        return false;
    }
    keepErrors(c);
    GLint bound = 0;
    gl.glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
    egl.createMemory(1, &s.memory);
    const GLint dedicated = 1;
    egl.memoryParameter(s.memory, GL_DEDICATED_MEMORY_OBJECT_EXT, &dedicated);
    egl.importMemory(s.memory, s.image->bytes, GL_HANDLE_TYPE_OPAQUE_FD_EXT, s.image->fd);
    bool ok = gl.glGetError() == GL_NO_ERROR;
    if (ok) s.image->fd = -1;   // (the driver's now)
    gl.glGenTextures(1, &s.texture);
    gl.glBindTexture(GL_TEXTURE_2D, s.texture);
    gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_TILING_EXT, GL_OPTIMAL_TILING_EXT);
    if (ok) egl.texStorageMemory(GL_TEXTURE_2D, 1, GL_RGBA8, static_cast<GLsizei>(c.width), static_cast<GLsizei>(c.height), s.memory, 0);
    gl.glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(bound));
    gl.glGenFramebuffers(1, &s.fbo);
    gl.glBindFramebuffer(GL_FRAMEBUFFER, s.fbo);
    gl.glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s.texture, 0);
    ok = ok && gl.glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE && gl.glGetError() == GL_NO_ERROR;
    rebind(c);
    settle();
    return ok;
}

// The newest frame the GPU has finished, left there; what's been drawn since started on
// its way. Null: not to be had so.
std::shared_ptr<GpuImage> presentOnGpu(GlCanvas& c, bool& more) {
    more = false;
    if (!egl.shares || !g_gpu_images || c.gpu_failed) return nullptr;
    // (Read back since it was drawn: what was read is what there is.)
    if (!c.drawn && c.gpuSeq() < std::max(c.frame_seq, c.pending ? c.pending_seq : 0)) return nullptr;
    if (!makeCurrent(c)) return nullptr;
    const auto finished = [&](uint64_t wait_ns) {
        const GLenum waited = gl.glClientWaitSync(c.gpu_fence, 0, wait_ns);
        if (waited == GL_TIMEOUT_EXPIRED) return false;
        gl.glDeleteSync(c.gpu_fence);
        c.gpu_fence = nullptr;
        c.gpu_shown = c.gpu_newest;
        return true;
    };
    if (c.gpu_fence && !finished(0)) {
        more = true;
    } else if (c.drawn) {
        const int into = c.gpu_shown == 0 ? 1 : 0;
        GlCanvas::Shown& s = c.on_gpu[into];
        if (!openShown(c, s)) {
            // Read back, from now on (at this size, anyway: there may be room at another).
            readShown(c);
            dropShown(c);
            c.gpu_failed = true;
            return nullptr;
        }
        c.drawn = false;
        const ShownState st = blitShown(c, s.fbo);
        c.gpu_fence = gl.glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        gl.glFlush();
        finishShown(c, st);
        s.seq = c.seq;
        c.gpu_newest = into;
        c.stale = !c.preserve;
        more = c.gpu_fence != nullptr;
        if (!c.gpu_fence) c.gpu_shown = into;
        // (The first has nothing to show meanwhile.)
        else if (c.gpu_shown < 0 && finished(100'000'000)) more = false;
    }
    return c.gpu_shown < 0 ? nullptr : c.on_gpu[c.gpu_shown].image;
}

// What the drawing buffer holds, as the page would be painted with it: now (for the page's
// own reading of it).
std::shared_ptr<const Raster> present(GlCanvas& c) {
    readShown(c);
    if ((!c.drawn && (c.stale || c.frame_seq >= c.seq)) || !makeCurrent(c)) return c.frame;
    c.drawn = false;
    const auto t0 = std::chrono::steady_clock::now();
    std::shared_ptr<Raster> out = newFrame(c, c.width, c.height);
    if (egl.software) {
        readDrawn(c, *out);
    } else {
        const ShownState st = blitShown(c, c.shown_fbo);
        {
            const OwnTransfer own(true);
            gl.glReadPixels(0, 0, static_cast<GLsizei>(c.width), static_cast<GLsizei>(c.height), GL_RGBA, GL_UNSIGNED_BYTE, out->rgba.data());
        }
        finishShown(c, st);
    }
    const auto t1 = std::chrono::steady_clock::now();
    installFrame(c, std::move(out), c.seq);
    countFrame(t0, t1);
    return c.frame;
}

// The same for painting: the newest frame the GPU has finished, a read of the one drawn
// since started. `more`: one's on its way (paint again).
std::shared_ptr<const Raster> presentLater(GlCanvas& c, bool& more) {
    static const bool at_once = std::getenv("XWEB_WEBGL_READ_AT_ONCE") != nullptr;
    more = false;
    if (at_once || egl.software) {
        const bool drew = c.drawn;
        std::shared_ptr<const Raster> frame = present(c);
        if (drew && !c.drawn) c.stale = !c.preserve;
        return frame;
    }
    readShown(c);
    if ((!c.pending && !c.drawn) || !makeCurrent(c)) return c.frame;
    const size_t size = static_cast<size_t>(c.width) * c.height * 4;
    if (c.pending) {
        const GLenum waited = gl.glClientWaitSync(c.pending, 0, 0);
        if (waited == GL_TIMEOUT_EXPIRED) {
            more = true;
            return c.frame;
        }
        gl.glDeleteSync(c.pending);
        c.pending = nullptr;
        if (waited != GL_WAIT_FAILED && c.pending_seq > c.frame_seq && c.pbo_size == size) {
            const auto t0 = std::chrono::steady_clock::now();
            keepErrors(c);
            GLint bound = 0;
            gl.glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &bound);
            gl.glBindBuffer(GL_PIXEL_PACK_BUFFER, c.pbo);
            if (const void* map = gl.glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, static_cast<GLsizeiptr>(size), GL_MAP_READ_BIT)) {
                std::shared_ptr<Raster> out = newFrame(c, c.width, c.height);
                std::memcpy(out->rgba.data(), map, size);
                gl.glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
                const auto t1 = std::chrono::steady_clock::now();
                installFrame(c, std::move(out), c.pending_seq);
                countFrame(t0, t1);
            }
            gl.glBindBuffer(GL_PIXEL_PACK_BUFFER, static_cast<GLuint>(bound));
            settle();
        }
    }
    if (c.drawn) {
        c.drawn = false;
        const ShownState st = blitShown(c, c.shown_fbo);
        {
            const OwnTransfer own(true);   // (the page's pack buffer set aside)
            if (!c.pbo) gl.glGenBuffers(1, &c.pbo);
            gl.glBindBuffer(GL_PIXEL_PACK_BUFFER, c.pbo);
            if (c.pbo_size != size) {
                gl.glBufferData(GL_PIXEL_PACK_BUFFER, static_cast<GLsizeiptr>(size), nullptr, GL_STREAM_READ);
                c.pbo_size = size;
            }
            gl.glReadPixels(0, 0, static_cast<GLsizei>(c.width), static_cast<GLsizei>(c.height), GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            gl.glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        }
        c.pending = gl.glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        gl.glFlush();
        c.pending_seq = c.seq;
        finishShown(c, st);
        c.stale = !c.preserve;
        more = c.pending != nullptr;
    }
    return c.frame;
}

// ── Pixel transfers ──

int channels(GLenum format) {
    switch (format) {
    case GL_ALPHA: case GL_LUMINANCE: case GL_DEPTH_COMPONENT: case GL_RED: case GL_RED_INTEGER: case GL_DEPTH_STENCIL: return 1;
    case GL_LUMINANCE_ALPHA: case GL_RG: case GL_RG_INTEGER: return 2;
    case GL_RGB: case GL_RGB_INTEGER: return 3;
    case GL_RGBA: case GL_RGBA_INTEGER: return 4;
    default: return 0;
    }
}

// Bytes a pixel takes in client memory; 0 for a combination we don't know.
size_t pixelBytes(GLenum format, GLenum type) {
    const int n = channels(format);
    if (!n) return 0;
    switch (type) {
    case GL_UNSIGNED_BYTE: case GL_BYTE: return static_cast<size_t>(n);
    case GL_UNSIGNED_SHORT: case GL_SHORT: case GL_HALF_FLOAT: case GL_HALF_FLOAT_OES: return 2 * static_cast<size_t>(n);
    case GL_UNSIGNED_INT: case GL_INT: case GL_FLOAT: return 4 * static_cast<size_t>(n);
    case GL_UNSIGNED_SHORT_5_6_5: case GL_UNSIGNED_SHORT_4_4_4_4: case GL_UNSIGNED_SHORT_5_5_5_1: return 2;
    case GL_UNSIGNED_INT_24_8: case GL_UNSIGNED_INT_2_10_10_10_REV: case GL_UNSIGNED_INT_10F_11F_11F_REV:
    case GL_UNSIGNED_INT_5_9_9_9_REV: return 4;
    case GL_FLOAT_32_UNSIGNED_INT_24_8_REV: return 8;
    default: return 0;
    }
}

// How pixels are laid out in client memory (the pack or unpack settings now).
struct Store {
    GLint alignment = 4, row_length = 0, image_height = 0, skip_pixels = 0, skip_rows = 0, skip_images = 0;
};
Store storeOf(bool pack) {
    Store s;
    if (pack) {
        gl.glGetIntegerv(GL_PACK_ALIGNMENT, &s.alignment);
        gl.glGetIntegerv(GL_PACK_ROW_LENGTH, &s.row_length);
        gl.glGetIntegerv(GL_PACK_SKIP_PIXELS, &s.skip_pixels);
        gl.glGetIntegerv(GL_PACK_SKIP_ROWS, &s.skip_rows);
    } else {
        gl.glGetIntegerv(GL_UNPACK_ALIGNMENT, &s.alignment);
        gl.glGetIntegerv(GL_UNPACK_ROW_LENGTH, &s.row_length);
        gl.glGetIntegerv(GL_UNPACK_IMAGE_HEIGHT, &s.image_height);
        gl.glGetIntegerv(GL_UNPACK_SKIP_PIXELS, &s.skip_pixels);
        gl.glGetIntegerv(GL_UNPACK_SKIP_ROWS, &s.skip_rows);
        gl.glGetIntegerv(GL_UNPACK_SKIP_IMAGES, &s.skip_images);
    }
    return s;
}
// A pixel buffer bound for packing or unpacking: client memory isn't what's moved then.
bool pixelBuffer(bool pack) {
    GLint n = 0;
    gl.glGetIntegerv(pack ? GL_PIXEL_PACK_BUFFER_BINDING : GL_PIXEL_UNPACK_BUFFER_BINDING, &n);
    return n != 0;
}

constexpr size_t kNothing = ~size_t{0};
// The bytes of client memory a w×h(×d) transfer reaches, laid out so: 0 if the format
// is unknown or it's too many. (`row_out`: the bytes from a row to the next.)
size_t imageBytes(GLsizei w, GLsizei h, GLsizei d, GLenum format, GLenum type, const Store& s, bool three_d, size_t* row_out = nullptr) {
    const size_t bpp = pixelBytes(format, type);
    if (!bpp || w < 0 || h < 0 || d < 0) return 0;
    if (w == 0 || h == 0 || d == 0) return kNothing;   // (nothing moved; any array will do)
    const auto a = static_cast<uint64_t>(std::max(1, s.alignment));
    const uint64_t row_pixels = s.row_length > 0 ? static_cast<uint64_t>(s.row_length) : static_cast<uint64_t>(w);
    const uint64_t row = (row_pixels * bpp + a - 1) / a * a;
    if (row_out) *row_out = static_cast<size_t>(row);
    const uint64_t rows = s.image_height > 0 && three_d ? static_cast<uint64_t>(s.image_height) : static_cast<uint64_t>(h);
    const uint64_t images = three_d ? static_cast<uint64_t>(std::max(0, s.skip_images)) + static_cast<uint64_t>(d - 1) : 0;
    const uint64_t total = images * rows * row + (static_cast<uint64_t>(std::max(0, s.skip_rows)) + static_cast<uint64_t>(h - 1)) * row +
                           (static_cast<uint64_t>(std::max(0, s.skip_pixels)) + static_cast<uint64_t>(w)) * bpp;
    return total > (1ull << 31) ? 0 : static_cast<size_t>(total);
}

uint16_t toHalf(float f) {
    uint32_t x;
    std::memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000;
    const int exp = static_cast<int>((x >> 23) & 0xff) - 127 + 15;
    const uint32_t mant = x & 0x7fffff;
    if (exp <= 0) return static_cast<uint16_t>(sign);
    if (exp >= 31) return static_cast<uint16_t>(sign | 0x7c00);
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | (mant >> 13));
}

// A picture (straight alpha, top row first) as the page asked a texture to be given it:
// tightly packed rows, in this format and type. Empty if we can't.
// A row of a page's own pixels (RGBA, or luminance and alpha) multiplied by their alpha.
void premultiplyRow(uint8_t* p, size_t w, GLenum format, GLenum type) {
    const size_t n = format == GL_RGBA ? 4 : 2;
    switch (type) {
    case GL_UNSIGNED_BYTE:
        for (size_t x = 0; x < w; ++x, p += n)
            for (size_t k = 0; k + 1 < n; ++k) p[k] = static_cast<uint8_t>((p[k] * p[n - 1] + 127u) / 255u);
        break;
    case GL_UNSIGNED_SHORT_4_4_4_4:
        for (size_t x = 0; x < w; ++x, p += 2) {
            uint16_t v;
            std::memcpy(&v, p, 2);
            const unsigned a = v & 15u;
            const auto by = [&](int shift) { return static_cast<unsigned>((((v >> shift) & 15u) * a + 7u) / 15u) << shift; };
            v = static_cast<uint16_t>(by(12) | by(8) | by(4) | a);
            std::memcpy(p, &v, 2);
        }
        break;
    case GL_UNSIGNED_SHORT_5_5_5_1:
        for (size_t x = 0; x < w; ++x, p += 2)
            if (!(p[0] & 1)) p[0] = p[1] = 0;
        break;
    case GL_FLOAT:
        for (size_t x = 0; x < w; ++x, p += 4 * n) {
            float px[4];
            std::memcpy(px, p, 4 * n);
            for (size_t k = 0; k + 1 < n; ++k) px[k] *= px[n - 1];
            std::memcpy(p, px, 4 * n);
        }
        break;
    default: break;
    }
}

std::vector<uint8_t> converted(const Raster& image, GLenum format, GLenum type, bool premultiply, bool flip_y) {
    const size_t bpp = pixelBytes(format, type);
    const int n = channels(format);
    std::vector<uint8_t> out;
    if (!bpp || image.empty()) return out;
    const size_t w = image.width, h = image.height;
    out.resize(w * h * bpp);
    for (size_t y = 0; y < h; ++y) {
        const uint8_t* row = image.rgba.data() + (flip_y ? h - 1 - y : y) * w * 4;
        uint8_t* dst = out.data() + y * w * bpp;
        if (type == GL_UNSIGNED_BYTE && (format == GL_RGBA || format == GL_RGBA_INTEGER)) {   // (what most are)
            std::memcpy(dst, row, w * 4);
            if (premultiply) premultiplyRow(dst, w, GL_RGBA, type);
            continue;
        }
        for (size_t x = 0; x < w; ++x) {
            float px[4] = {row[x * 4] / 255.0f, row[x * 4 + 1] / 255.0f, row[x * 4 + 2] / 255.0f, row[x * 4 + 3] / 255.0f};
            if (premultiply) px[0] *= px[3], px[1] *= px[3], px[2] *= px[3];
            float ch[4];
            switch (format) {
            case GL_ALPHA: ch[0] = px[3]; break;
            case GL_LUMINANCE: case GL_RED: case GL_RED_INTEGER: ch[0] = px[0]; break;
            case GL_LUMINANCE_ALPHA: ch[0] = px[0], ch[1] = px[3]; break;
            case GL_RG: case GL_RG_INTEGER: ch[0] = px[0], ch[1] = px[1]; break;
            default: ch[0] = px[0], ch[1] = px[1], ch[2] = px[2], ch[3] = px[3]; break;
            }
            uint8_t* d = dst + x * bpp;
            const auto byte = [](float v) { return static_cast<unsigned>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255)); };
            const auto bits = [](float v, int b) { return static_cast<unsigned>(std::lround(std::clamp(v, 0.0f, 1.0f) * static_cast<float>((1 << b) - 1))); };
            switch (type) {
            case GL_UNSIGNED_BYTE:
                for (int k = 0; k < n; ++k) d[k] = static_cast<uint8_t>(byte(ch[k]));
                break;
            case GL_FLOAT:
                std::memcpy(d, ch, sizeof(float) * static_cast<size_t>(n));
                break;
            case GL_HALF_FLOAT: case GL_HALF_FLOAT_OES:
                for (int k = 0; k < n; ++k) {
                    const uint16_t hf = toHalf(ch[k]);
                    std::memcpy(d + 2 * k, &hf, 2);
                }
                break;
            case GL_UNSIGNED_SHORT_5_6_5: {
                const auto v = static_cast<uint16_t>(bits(ch[0], 5) << 11 | bits(ch[1], 6) << 5 | bits(ch[2], 5));
                std::memcpy(d, &v, 2);
                break;
            }
            case GL_UNSIGNED_SHORT_4_4_4_4: {
                const auto v = static_cast<uint16_t>(bits(ch[0], 4) << 12 | bits(ch[1], 4) << 8 | bits(ch[2], 4) << 4 | bits(ch[3], 4));
                std::memcpy(d, &v, 2);
                break;
            }
            case GL_UNSIGNED_SHORT_5_5_5_1: {
                const auto v = static_cast<uint16_t>(bits(ch[0], 5) << 11 | bits(ch[1], 5) << 6 | bits(ch[2], 5) << 1 | bits(ch[3], 1));
                std::memcpy(d, &v, 2);
                break;
            }
            case GL_UNSIGNED_INT_2_10_10_10_REV: {
                const uint32_t v = bits(ch[0], 10) | bits(ch[1], 10) << 10 | bits(ch[2], 10) << 20 | bits(ch[3], 2) << 30;
                std::memcpy(d, &v, 4);
                break;
            }
            case GL_UNSIGNED_INT_10F_11F_11F_REV: {
                // (Half floats, all positive here, with fewer bits after the point.)
                const uint32_t v = static_cast<uint32_t>(toHalf(ch[0]) >> 4) | static_cast<uint32_t>(toHalf(ch[1]) >> 4) << 11 |
                                   static_cast<uint32_t>(toHalf(ch[2]) >> 5) << 22;
                std::memcpy(d, &v, 4);
                break;
            }
            case GL_UNSIGNED_INT_5_9_9_9_REV: {
                // (One exponent for all three: 0 to 1 here, so 2^0 and 9 bits, 256ths.)
                const auto nine = [](float f) { return static_cast<uint32_t>(std::lround(std::clamp(f, 0.0f, 1.0f) * 256)); };
                const uint32_t v = nine(ch[0]) | nine(ch[1]) << 9 | nine(ch[2]) << 18 | 16u << 27;
                std::memcpy(d, &v, 4);
                break;
            }
            default: return {};
            }
        }
    }
    return out;
}

// ── Numbers from scripts ──

GLint toInt(double d) {
    if (!std::isfinite(d)) return 0;
    const double m = std::fmod(std::trunc(d), 4294967296.0);
    return static_cast<GLint>(static_cast<uint32_t>(static_cast<int64_t>(m < 0 ? m + 4294967296.0 : m)));
}
GLuint toUint(double d) { return static_cast<GLuint>(toInt(d)); }
int64_t toInt64(double d) { return std::isfinite(d) ? static_cast<int64_t>(std::clamp(std::trunc(d), -9007199254740991.0, 9007199254740991.0)) : 0; }

// The WebGL constants (WebGLRenderingContext's own and OpenGL ES 2's), "NAME=hex,...".
constexpr const char* kConstants1 =
    "DEPTH_BUFFER_BIT=100,STENCIL_BUFFER_BIT=400,COLOR_BUFFER_BIT=4000,FALSE=0,TRUE=1,POINTS=0,LINES=1,LINE_LOOP=2,"
    "LINE_STRIP=3,TRIANGLES=4,TRIANGLE_STRIP=5,TRIANGLE_FAN=6,ZERO=0,ONE=1,SRC_COLOR=300,ONE_MINUS_SRC_COLOR=301,SR"
    "C_ALPHA=302,ONE_MINUS_SRC_ALPHA=303,DST_ALPHA=304,ONE_MINUS_DST_ALPHA=305,DST_COLOR=306,ONE_MINUS_DST_COLOR=30"
    "7,SRC_ALPHA_SATURATE=308,FUNC_ADD=8006,BLEND_EQUATION=8009,BLEND_EQUATION_RGB=8009,BLEND_EQUATION_ALPHA=883d,F"
    "UNC_SUBTRACT=800a,FUNC_REVERSE_SUBTRACT=800b,BLEND_DST_RGB=80c8,BLEND_SRC_RGB=80c9,BLEND_DST_ALPHA=80ca,BLEND_"
    "SRC_ALPHA=80cb,CONSTANT_COLOR=8001,ONE_MINUS_CONSTANT_COLOR=8002,CONSTANT_ALPHA=8003,ONE_MINUS_CONSTANT_ALPHA="
    "8004,BLEND_COLOR=8005,ARRAY_BUFFER=8892,ELEMENT_ARRAY_BUFFER=8893,ARRAY_BUFFER_BINDING=8894,ELEMENT_ARRAY_BUFF"
    "ER_BINDING=8895,STREAM_DRAW=88e0,STATIC_DRAW=88e4,DYNAMIC_DRAW=88e8,BUFFER_SIZE=8764,BUFFER_USAGE=8765,CURRENT"
    "_VERTEX_ATTRIB=8626,FRONT=404,BACK=405,FRONT_AND_BACK=408,TEXTURE_2D=de1,CULL_FACE=b44,BLEND=be2,DITHER=bd0,ST"
    "ENCIL_TEST=b90,DEPTH_TEST=b71,SCISSOR_TEST=c11,POLYGON_OFFSET_FILL=8037,SAMPLE_ALPHA_TO_COVERAGE=809e,SAMPLE_C"
    "OVERAGE=80a0,NO_ERROR=0,INVALID_ENUM=500,INVALID_VALUE=501,INVALID_OPERATION=502,OUT_OF_MEMORY=505,CW=900,CCW="
    "901,LINE_WIDTH=b21,ALIASED_POINT_SIZE_RANGE=846d,ALIASED_LINE_WIDTH_RANGE=846e,CULL_FACE_MODE=b45,FRONT_FACE=b"
    "46,DEPTH_RANGE=b70,DEPTH_WRITEMASK=b72,DEPTH_CLEAR_VALUE=b73,DEPTH_FUNC=b74,STENCIL_CLEAR_VALUE=b91,STENCIL_FU"
    "NC=b92,STENCIL_FAIL=b94,STENCIL_PASS_DEPTH_FAIL=b95,STENCIL_PASS_DEPTH_PASS=b96,STENCIL_REF=b97,STENCIL_VALUE_"
    "MASK=b93,STENCIL_WRITEMASK=b98,STENCIL_BACK_FUNC=8800,STENCIL_BACK_FAIL=8801,STENCIL_BACK_PASS_DEPTH_FAIL=8802"
    ",STENCIL_BACK_PASS_DEPTH_PASS=8803,STENCIL_BACK_REF=8ca3,STENCIL_BACK_VALUE_MASK=8ca4,STENCIL_BACK_WRITEMASK=8"
    "ca5,VIEWPORT=ba2,SCISSOR_BOX=c10,COLOR_CLEAR_VALUE=c22,COLOR_WRITEMASK=c23,UNPACK_ALIGNMENT=cf5,PACK_ALIGNMENT"
    "=d05,MAX_TEXTURE_SIZE=d33,MAX_VIEWPORT_DIMS=d3a,SUBPIXEL_BITS=d50,RED_BITS=d52,GREEN_BITS=d53,BLUE_BITS=d54,AL"
    "PHA_BITS=d55,DEPTH_BITS=d56,STENCIL_BITS=d57,POLYGON_OFFSET_UNITS=2a00,POLYGON_OFFSET_FACTOR=8038,TEXTURE_BIND"
    "ING_2D=8069,SAMPLE_BUFFERS=80a8,SAMPLES=80a9,SAMPLE_COVERAGE_VALUE=80aa,SAMPLE_COVERAGE_INVERT=80ab,NUM_COMPRE"
    "SSED_TEXTURE_FORMATS=86a2,COMPRESSED_TEXTURE_FORMATS=86a3,DONT_CARE=1100,FASTEST=1101,NICEST=1102,GENERATE_MIP"
    "MAP_HINT=8192,BYTE=1400,UNSIGNED_BYTE=1401,SHORT=1402,UNSIGNED_SHORT=1403,INT=1404,UNSIGNED_INT=1405,FLOAT=140"
    "6,FIXED=140c,DEPTH_COMPONENT=1902,ALPHA=1906,RGB=1907,RGBA=1908,LUMINANCE=1909,LUMINANCE_ALPHA=190a,UNSIGNED_S"
    "HORT_4_4_4_4=8033,UNSIGNED_SHORT_5_5_5_1=8034,UNSIGNED_SHORT_5_6_5=8363,FRAGMENT_SHADER=8b30,VERTEX_SHADER=8b3"
    "1,MAX_VERTEX_ATTRIBS=8869,MAX_VERTEX_UNIFORM_VECTORS=8dfb,MAX_VARYING_VECTORS=8dfc,MAX_COMBINED_TEXTURE_IMAGE_"
    "UNITS=8b4d,MAX_VERTEX_TEXTURE_IMAGE_UNITS=8b4c,MAX_TEXTURE_IMAGE_UNITS=8872,MAX_FRAGMENT_UNIFORM_VECTORS=8dfd,"
    "SHADER_TYPE=8b4f,DELETE_STATUS=8b80,LINK_STATUS=8b82,VALIDATE_STATUS=8b83,ATTACHED_SHADERS=8b85,ACTIVE_UNIFORM"
    "S=8b86,ACTIVE_UNIFORM_MAX_LENGTH=8b87,ACTIVE_ATTRIBUTES=8b89,ACTIVE_ATTRIBUTE_MAX_LENGTH=8b8a,SHADING_LANGUAGE"
    "_VERSION=8b8c,CURRENT_PROGRAM=8b8d,NEVER=200,LESS=201,EQUAL=202,LEQUAL=203,GREATER=204,NOTEQUAL=205,GEQUAL=206"
    ",ALWAYS=207,KEEP=1e00,REPLACE=1e01,INCR=1e02,DECR=1e03,INVERT=150a,INCR_WRAP=8507,DECR_WRAP=8508,VENDOR=1f00,R"
    "ENDERER=1f01,VERSION=1f02,EXTENSIONS=1f03,NEAREST=2600,LINEAR=2601,NEAREST_MIPMAP_NEAREST=2700,LINEAR_MIPMAP_N"
    "EAREST=2701,NEAREST_MIPMAP_LINEAR=2702,LINEAR_MIPMAP_LINEAR=2703,TEXTURE_MAG_FILTER=2800,TEXTURE_MIN_FILTER=28"
    "01,TEXTURE_WRAP_S=2802,TEXTURE_WRAP_T=2803,TEXTURE=1702,TEXTURE_CUBE_MAP=8513,TEXTURE_BINDING_CUBE_MAP=8514,TE"
    "XTURE_CUBE_MAP_POSITIVE_X=8515,TEXTURE_CUBE_MAP_NEGATIVE_X=8516,TEXTURE_CUBE_MAP_POSITIVE_Y=8517,TEXTURE_CUBE_"
    "MAP_NEGATIVE_Y=8518,TEXTURE_CUBE_MAP_POSITIVE_Z=8519,TEXTURE_CUBE_MAP_NEGATIVE_Z=851a,MAX_CUBE_MAP_TEXTURE_SIZ"
    "E=851c,TEXTURE0=84c0,TEXTURE1=84c1,TEXTURE2=84c2,TEXTURE3=84c3,TEXTURE4=84c4,TEXTURE5=84c5,TEXTURE6=84c6,TEXTU"
    "RE7=84c7,TEXTURE8=84c8,TEXTURE9=84c9,TEXTURE10=84ca,TEXTURE11=84cb,TEXTURE12=84cc,TEXTURE13=84cd,TEXTURE14=84c"
    "e,TEXTURE15=84cf,TEXTURE16=84d0,TEXTURE17=84d1,TEXTURE18=84d2,TEXTURE19=84d3,TEXTURE20=84d4,TEXTURE21=84d5,TEX"
    "TURE22=84d6,TEXTURE23=84d7,TEXTURE24=84d8,TEXTURE25=84d9,TEXTURE26=84da,TEXTURE27=84db,TEXTURE28=84dc,TEXTURE2"
    "9=84dd,TEXTURE30=84de,TEXTURE31=84df,ACTIVE_TEXTURE=84e0,REPEAT=2901,CLAMP_TO_EDGE=812f,MIRRORED_REPEAT=8370,F"
    "LOAT_VEC2=8b50,FLOAT_VEC3=8b51,FLOAT_VEC4=8b52,INT_VEC2=8b53,INT_VEC3=8b54,INT_VEC4=8b55,BOOL=8b56,BOOL_VEC2=8"
    "b57,BOOL_VEC3=8b58,BOOL_VEC4=8b59,FLOAT_MAT2=8b5a,FLOAT_MAT3=8b5b,FLOAT_MAT4=8b5c,SAMPLER_2D=8b5e,SAMPLER_CUBE"
    "=8b60,VERTEX_ATTRIB_ARRAY_ENABLED=8622,VERTEX_ATTRIB_ARRAY_SIZE=8623,VERTEX_ATTRIB_ARRAY_STRIDE=8624,VERTEX_AT"
    "TRIB_ARRAY_TYPE=8625,VERTEX_ATTRIB_ARRAY_NORMALIZED=886a,VERTEX_ATTRIB_ARRAY_POINTER=8645,VERTEX_ATTRIB_ARRAY_"
    "BUFFER_BINDING=889f,IMPLEMENTATION_COLOR_READ_TYPE=8b9a,IMPLEMENTATION_COLOR_READ_FORMAT=8b9b,COMPILE_STATUS=8"
    "b81,INFO_LOG_LENGTH=8b84,SHADER_SOURCE_LENGTH=8b88,SHADER_COMPILER=8dfa,SHADER_BINARY_FORMATS=8df8,NUM_SHADER_"
    "BINARY_FORMATS=8df9,LOW_FLOAT=8df0,MEDIUM_FLOAT=8df1,HIGH_FLOAT=8df2,LOW_INT=8df3,MEDIUM_INT=8df4,HIGH_INT=8df"
    "5,FRAMEBUFFER=8d40,RENDERBUFFER=8d41,RGBA4=8056,RGB5_A1=8057,RGB565=8d62,DEPTH_COMPONENT16=81a5,STENCIL_INDEX8"
    "=8d48,RENDERBUFFER_WIDTH=8d42,RENDERBUFFER_HEIGHT=8d43,RENDERBUFFER_INTERNAL_FORMAT=8d44,RENDERBUFFER_RED_SIZE"
    "=8d50,RENDERBUFFER_GREEN_SIZE=8d51,RENDERBUFFER_BLUE_SIZE=8d52,RENDERBUFFER_ALPHA_SIZE=8d53,RENDERBUFFER_DEPTH"
    "_SIZE=8d54,RENDERBUFFER_STENCIL_SIZE=8d55,FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE=8cd0,FRAMEBUFFER_ATTACHMENT_OBJEC"
    "T_NAME=8cd1,FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL=8cd2,FRAMEBUFFER_ATTACHMENT_TEXTURE_CUBE_MAP_FACE=8cd3,COLOR_"
    "ATTACHMENT0=8ce0,DEPTH_ATTACHMENT=8d00,STENCIL_ATTACHMENT=8d20,NONE=0,FRAMEBUFFER_COMPLETE=8cd5,FRAMEBUFFER_IN"
    "COMPLETE_ATTACHMENT=8cd6,FRAMEBUFFER_INCOMPLETE_MISSING_ATTACHMENT=8cd7,FRAMEBUFFER_INCOMPLETE_DIMENSIONS=8cd9"
    ",FRAMEBUFFER_UNSUPPORTED=8cdd,FRAMEBUFFER_BINDING=8ca6,RENDERBUFFER_BINDING=8ca7,MAX_RENDERBUFFER_SIZE=84e8,IN"
    "VALID_FRAMEBUFFER_OPERATION=506,DEPTH_STENCIL=84f9,DEPTH_STENCIL_ATTACHMENT=821a,UNPACK_FLIP_Y_WEBGL=9240,UNPA"
    "CK_PREMULTIPLY_ALPHA_WEBGL=9241,CONTEXT_LOST_WEBGL=9242,UNPACK_COLORSPACE_CONVERSION_WEBGL=9243,BROWSER_DEFAUL"
    "T_WEBGL=9244"
    ;
// WebGL 2's besides (OpenGL ES 3's).
constexpr const char* kConstants2 =
    "READ_BUFFER=c02,UNPACK_ROW_LENGTH=cf2,UNPACK_SKIP_ROWS=cf3,UNPACK_SKIP_PIXELS=cf4,PACK_ROW_LENGTH=d02,PACK_SKI"
    "P_ROWS=d03,PACK_SKIP_PIXELS=d04,COLOR=1800,DEPTH=1801,STENCIL=1802,RED=1903,RGB8=8051,RGBA8=8058,RGB10_A2=8059"
    ",TEXTURE_BINDING_3D=806a,UNPACK_SKIP_IMAGES=806d,UNPACK_IMAGE_HEIGHT=806e,TEXTURE_3D=806f,TEXTURE_WRAP_R=8072,"
    "MAX_3D_TEXTURE_SIZE=8073,UNSIGNED_INT_2_10_10_10_REV=8368,MAX_ELEMENTS_VERTICES=80e8,MAX_ELEMENTS_INDICES=80e9"
    ",TEXTURE_MIN_LOD=813a,TEXTURE_MAX_LOD=813b,TEXTURE_BASE_LEVEL=813c,TEXTURE_MAX_LEVEL=813d,MIN=8007,MAX=8008,DE"
    "PTH_COMPONENT24=81a6,MAX_TEXTURE_LOD_BIAS=84fd,TEXTURE_COMPARE_MODE=884c,TEXTURE_COMPARE_FUNC=884d,CURRENT_QUE"
    "RY=8865,QUERY_RESULT=8866,QUERY_RESULT_AVAILABLE=8867,BUFFER_MAPPED=88bc,BUFFER_MAP_POINTER=88bd,STREAM_READ=8"
    "8e1,STREAM_COPY=88e2,STATIC_READ=88e5,STATIC_COPY=88e6,DYNAMIC_READ=88e9,DYNAMIC_COPY=88ea,MAX_DRAW_BUFFERS=88"
    "24,DRAW_BUFFER0=8825,DRAW_BUFFER1=8826,DRAW_BUFFER2=8827,DRAW_BUFFER3=8828,DRAW_BUFFER4=8829,DRAW_BUFFER5=882a"
    ",DRAW_BUFFER6=882b,DRAW_BUFFER7=882c,DRAW_BUFFER8=882d,DRAW_BUFFER9=882e,DRAW_BUFFER10=882f,DRAW_BUFFER11=8830"
    ",DRAW_BUFFER12=8831,DRAW_BUFFER13=8832,DRAW_BUFFER14=8833,DRAW_BUFFER15=8834,MAX_FRAGMENT_UNIFORM_COMPONENTS=8"
    "b49,MAX_VERTEX_UNIFORM_COMPONENTS=8b4a,SAMPLER_3D=8b5f,SAMPLER_2D_SHADOW=8b62,FRAGMENT_SHADER_DERIVATIVE_HINT="
    "8b8b,PIXEL_PACK_BUFFER=88eb,PIXEL_UNPACK_BUFFER=88ec,PIXEL_PACK_BUFFER_BINDING=88ed,PIXEL_UNPACK_BUFFER_BINDIN"
    "G=88ef,SRGB=8c40,SRGB8=8c41,SRGB8_ALPHA8=8c43,COMPARE_REF_TO_TEXTURE=884e,MAJOR_VERSION=821b,MINOR_VERSION=821"
    "c,NUM_EXTENSIONS=821d,RGBA32F=8814,RGB32F=8815,RGBA16F=881a,RGB16F=881b,VERTEX_ATTRIB_ARRAY_INTEGER=88fd,MAX_A"
    "RRAY_TEXTURE_LAYERS=88ff,MIN_PROGRAM_TEXEL_OFFSET=8904,MAX_PROGRAM_TEXEL_OFFSET=8905,MAX_VARYING_COMPONENTS=8b"
    "4b,TEXTURE_2D_ARRAY=8c1a,TEXTURE_BINDING_2D_ARRAY=8c1d,R11F_G11F_B10F=8c3a,UNSIGNED_INT_10F_11F_11F_REV=8c3b,R"
    "GB9_E5=8c3d,UNSIGNED_INT_5_9_9_9_REV=8c3e,TRANSFORM_FEEDBACK_VARYING_MAX_LENGTH=8c76,TRANSFORM_FEEDBACK_BUFFER"
    "_MODE=8c7f,MAX_TRANSFORM_FEEDBACK_SEPARATE_COMPONENTS=8c80,TRANSFORM_FEEDBACK_VARYINGS=8c83,TRANSFORM_FEEDBACK"
    "_BUFFER_START=8c84,TRANSFORM_FEEDBACK_BUFFER_SIZE=8c85,TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN=8c88,RASTERIZER_D"
    "ISCARD=8c89,MAX_TRANSFORM_FEEDBACK_INTERLEAVED_COMPONENTS=8c8a,MAX_TRANSFORM_FEEDBACK_SEPARATE_ATTRIBS=8c8b,IN"
    "TERLEAVED_ATTRIBS=8c8c,SEPARATE_ATTRIBS=8c8d,TRANSFORM_FEEDBACK_BUFFER=8c8e,TRANSFORM_FEEDBACK_BUFFER_BINDING="
    "8c8f,RGBA32UI=8d70,RGB32UI=8d71,RGBA16UI=8d76,RGB16UI=8d77,RGBA8UI=8d7c,RGB8UI=8d7d,RGBA32I=8d82,RGB32I=8d83,R"
    "GBA16I=8d88,RGB16I=8d89,RGBA8I=8d8e,RGB8I=8d8f,RED_INTEGER=8d94,RGB_INTEGER=8d98,RGBA_INTEGER=8d99,SAMPLER_2D_"
    "ARRAY=8dc1,SAMPLER_2D_ARRAY_SHADOW=8dc4,SAMPLER_CUBE_SHADOW=8dc5,UNSIGNED_INT_VEC2=8dc6,UNSIGNED_INT_VEC3=8dc7"
    ",UNSIGNED_INT_VEC4=8dc8,INT_SAMPLER_2D=8dca,INT_SAMPLER_3D=8dcb,INT_SAMPLER_CUBE=8dcc,INT_SAMPLER_2D_ARRAY=8dc"
    "f,UNSIGNED_INT_SAMPLER_2D=8dd2,UNSIGNED_INT_SAMPLER_3D=8dd3,UNSIGNED_INT_SAMPLER_CUBE=8dd4,UNSIGNED_INT_SAMPLE"
    "R_2D_ARRAY=8dd7,BUFFER_ACCESS_FLAGS=911f,BUFFER_MAP_LENGTH=9120,BUFFER_MAP_OFFSET=9121,DEPTH_COMPONENT32F=8cac"
    ",DEPTH32F_STENCIL8=8cad,FLOAT_32_UNSIGNED_INT_24_8_REV=8dad,FRAMEBUFFER_ATTACHMENT_COLOR_ENCODING=8210,FRAMEBU"
    "FFER_ATTACHMENT_COMPONENT_TYPE=8211,FRAMEBUFFER_ATTACHMENT_RED_SIZE=8212,FRAMEBUFFER_ATTACHMENT_GREEN_SIZE=821"
    "3,FRAMEBUFFER_ATTACHMENT_BLUE_SIZE=8214,FRAMEBUFFER_ATTACHMENT_ALPHA_SIZE=8215,FRAMEBUFFER_ATTACHMENT_DEPTH_SI"
    "ZE=8216,FRAMEBUFFER_ATTACHMENT_STENCIL_SIZE=8217,FRAMEBUFFER_DEFAULT=8218,FRAMEBUFFER_UNDEFINED=8219,DEPTH_STE"
    "NCIL_ATTACHMENT=821a,DEPTH_STENCIL=84f9,UNSIGNED_INT_24_8=84fa,DEPTH24_STENCIL8=88f0,UNSIGNED_NORMALIZED=8c17,"
    "DRAW_FRAMEBUFFER_BINDING=8ca6,READ_FRAMEBUFFER=8ca8,DRAW_FRAMEBUFFER=8ca9,READ_FRAMEBUFFER_BINDING=8caa,RENDER"
    "BUFFER_SAMPLES=8cab,FRAMEBUFFER_ATTACHMENT_TEXTURE_LAYER=8cd4,MAX_COLOR_ATTACHMENTS=8cdf,COLOR_ATTACHMENT1=8ce"
    "1,COLOR_ATTACHMENT2=8ce2,COLOR_ATTACHMENT3=8ce3,COLOR_ATTACHMENT4=8ce4,COLOR_ATTACHMENT5=8ce5,COLOR_ATTACHMENT"
    "6=8ce6,COLOR_ATTACHMENT7=8ce7,COLOR_ATTACHMENT8=8ce8,COLOR_ATTACHMENT9=8ce9,COLOR_ATTACHMENT10=8cea,COLOR_ATTA"
    "CHMENT11=8ceb,COLOR_ATTACHMENT12=8cec,COLOR_ATTACHMENT13=8ced,COLOR_ATTACHMENT14=8cee,COLOR_ATTACHMENT15=8cef,"
    "COLOR_ATTACHMENT16=8cf0,COLOR_ATTACHMENT17=8cf1,COLOR_ATTACHMENT18=8cf2,COLOR_ATTACHMENT19=8cf3,COLOR_ATTACHME"
    "NT20=8cf4,COLOR_ATTACHMENT21=8cf5,COLOR_ATTACHMENT22=8cf6,COLOR_ATTACHMENT23=8cf7,COLOR_ATTACHMENT24=8cf8,COLO"
    "R_ATTACHMENT25=8cf9,COLOR_ATTACHMENT26=8cfa,COLOR_ATTACHMENT27=8cfb,COLOR_ATTACHMENT28=8cfc,COLOR_ATTACHMENT29"
    "=8cfd,COLOR_ATTACHMENT30=8cfe,COLOR_ATTACHMENT31=8cff,FRAMEBUFFER_INCOMPLETE_MULTISAMPLE=8d56,MAX_SAMPLES=8d57"
    ",HALF_FLOAT=140b,MAP_READ_BIT=1,MAP_WRITE_BIT=2,MAP_INVALIDATE_RANGE_BIT=4,MAP_INVALIDATE_BUFFER_BIT=8,MAP_FLU"
    "SH_EXPLICIT_BIT=10,MAP_UNSYNCHRONIZED_BIT=20,RG=8227,RG_INTEGER=8228,R8=8229,RG8=822b,R16F=822d,R32F=822e,RG16"
    "F=822f,RG32F=8230,R8I=8231,R8UI=8232,R16I=8233,R16UI=8234,R32I=8235,R32UI=8236,RG8I=8237,RG8UI=8238,RG16I=8239"
    ",RG16UI=823a,RG32I=823b,RG32UI=823c,VERTEX_ARRAY_BINDING=85b5,R8_SNORM=8f94,RG8_SNORM=8f95,RGB8_SNORM=8f96,RGB"
    "A8_SNORM=8f97,SIGNED_NORMALIZED=8f9c,PRIMITIVE_RESTART_FIXED_INDEX=8d69,COPY_READ_BUFFER=8f36,COPY_WRITE_BUFFE"
    "R=8f37,COPY_READ_BUFFER_BINDING=8f36,COPY_WRITE_BUFFER_BINDING=8f37,UNIFORM_BUFFER=8a11,UNIFORM_BUFFER_BINDING"
    "=8a28,UNIFORM_BUFFER_START=8a29,UNIFORM_BUFFER_SIZE=8a2a,MAX_VERTEX_UNIFORM_BLOCKS=8a2b,MAX_FRAGMENT_UNIFORM_B"
    "LOCKS=8a2d,MAX_COMBINED_UNIFORM_BLOCKS=8a2e,MAX_UNIFORM_BUFFER_BINDINGS=8a2f,MAX_UNIFORM_BLOCK_SIZE=8a30,MAX_C"
    "OMBINED_VERTEX_UNIFORM_COMPONENTS=8a31,MAX_COMBINED_FRAGMENT_UNIFORM_COMPONENTS=8a33,UNIFORM_BUFFER_OFFSET_ALI"
    "GNMENT=8a34,ACTIVE_UNIFORM_BLOCK_MAX_NAME_LENGTH=8a35,ACTIVE_UNIFORM_BLOCKS=8a36,UNIFORM_TYPE=8a37,UNIFORM_SIZ"
    "E=8a38,UNIFORM_NAME_LENGTH=8a39,UNIFORM_BLOCK_INDEX=8a3a,UNIFORM_OFFSET=8a3b,UNIFORM_ARRAY_STRIDE=8a3c,UNIFORM"
    "_MATRIX_STRIDE=8a3d,UNIFORM_IS_ROW_MAJOR=8a3e,UNIFORM_BLOCK_BINDING=8a3f,UNIFORM_BLOCK_DATA_SIZE=8a40,UNIFORM_"
    "BLOCK_NAME_LENGTH=8a41,UNIFORM_BLOCK_ACTIVE_UNIFORMS=8a42,UNIFORM_BLOCK_ACTIVE_UNIFORM_INDICES=8a43,UNIFORM_BL"
    "OCK_REFERENCED_BY_VERTEX_SHADER=8a44,UNIFORM_BLOCK_REFERENCED_BY_FRAGMENT_SHADER=8a46,INVALID_INDEX=ffffffff,M"
    "AX_VERTEX_OUTPUT_COMPONENTS=9122,MAX_FRAGMENT_INPUT_COMPONENTS=9125,MAX_SERVER_WAIT_TIMEOUT=9111,OBJECT_TYPE=9"
    "112,SYNC_CONDITION=9113,SYNC_STATUS=9114,SYNC_FLAGS=9115,SYNC_FENCE=9116,SYNC_GPU_COMMANDS_COMPLETE=9117,UNSIG"
    "NALED=9118,SIGNALED=9119,ALREADY_SIGNALED=911a,TIMEOUT_EXPIRED=911b,CONDITION_SATISFIED=911c,WAIT_FAILED=911d,"
    "SYNC_FLUSH_COMMANDS_BIT=1,VERTEX_ATTRIB_ARRAY_DIVISOR=88fe,ANY_SAMPLES_PASSED=8c2f,ANY_SAMPLES_PASSED_CONSERVA"
    "TIVE=8d6a,SAMPLER_BINDING=8919,RGB10_A2UI=906f,TEXTURE_SWIZZLE_R=8e42,TEXTURE_SWIZZLE_G=8e43,TEXTURE_SWIZZLE_B"
    "=8e44,TEXTURE_SWIZZLE_A=8e45,GREEN=1904,BLUE=1905,INT_2_10_10_10_REV=8d9f,TRANSFORM_FEEDBACK=8e22,TRANSFORM_FE"
    "EDBACK_PAUSED=8e23,TRANSFORM_FEEDBACK_ACTIVE=8e24,TRANSFORM_FEEDBACK_BINDING=8e25,PROGRAM_BINARY_RETRIEVABLE_H"
    "INT=8257,PROGRAM_BINARY_LENGTH=8741,NUM_PROGRAM_BINARY_FORMATS=87fe,PROGRAM_BINARY_FORMATS=87ff,COMPRESSED_R11"
    "_EAC=9270,COMPRESSED_SIGNED_R11_EAC=9271,COMPRESSED_RG11_EAC=9272,COMPRESSED_SIGNED_RG11_EAC=9273,COMPRESSED_R"
    "GB8_ETC2=9274,COMPRESSED_SRGB8_ETC2=9275,COMPRESSED_RGB8_PUNCHTHROUGH_ALPHA1_ETC2=9276,COMPRESSED_SRGB8_PUNCHT"
    "HROUGH_ALPHA1_ETC2=9277,COMPRESSED_RGBA8_ETC2_EAC=9278,COMPRESSED_SRGB8_ALPHA8_ETC2_EAC=9279,TEXTURE_IMMUTABLE"
    "_FORMAT=912f,MAX_ELEMENT_INDEX=8d6b,NUM_SAMPLE_COUNTS=9380,TEXTURE_IMMUTABLE_LEVELS=82df,MAX_CLIENT_WAIT_TIMEO"
    "UT_WEBGL=9247,FLOAT_MAT2x3=8b65,FLOAT_MAT2x4=8b66,FLOAT_MAT3x2=8b67,FLOAT_MAT3x4=8b68,FLOAT_MAT4x2=8b69,FLOAT_MAT4x3=8b6a"
    ;

void defineConstants(Runtime& rt, Object* target, const char* table) {
    std::string_view s(table);
    while (!s.empty()) {
        const size_t comma = s.find(',');
        const std::string_view item = s.substr(0, comma);
        s = comma == std::string_view::npos ? std::string_view() : s.substr(comma + 1);
        const size_t eq = item.find('=');
        if (eq == std::string_view::npos) continue;
        static constexpr std::string_view kNotOurs[] = {
            "FALSE", "TRUE", "FIXED", "NUM_COMPRESSED_TEXTURE_FORMATS", "ACTIVE_UNIFORM_MAX_LENGTH", "ACTIVE_ATTRIBUTE_MAX_LENGTH", "SHADER_COMPILER",
            "SHADER_BINARY_FORMATS", "NUM_SHADER_BINARY_FORMATS", "EXTENSIONS", "INFO_LOG_LENGTH", "SHADER_SOURCE_LENGTH",
            "BUFFER_ACCESS_FLAGS", "BUFFER_MAP_LENGTH", "BUFFER_MAP_OFFSET", "BUFFER_MAPPED", "BUFFER_MAP_POINTER", "ACTIVE_UNIFORM_BLOCK_MAX_NAME_LENGTH",
            "UNIFORM_NAME_LENGTH", "UNIFORM_BLOCK_NAME_LENGTH", "MAP_READ_BIT", "MAP_WRITE_BIT", "MAP_INVALIDATE_RANGE_BIT", "MAP_INVALIDATE_BUFFER_BIT",
            "MAP_FLUSH_EXPLICIT_BIT", "MAP_UNSYNCHRONIZED_BIT", "TRANSFORM_FEEDBACK_VARYING_MAX_LENGTH", "FRAMEBUFFER_UNDEFINED",
            "PROGRAM_BINARY_RETRIEVABLE_HINT", "PROGRAM_BINARY_LENGTH", "PROGRAM_BINARY_FORMATS", "NUM_PROGRAM_BINARY_FORMATS", "TEXTURE_SWIZZLE_A",
            "TEXTURE_SWIZZLE_B", "TEXTURE_SWIZZLE_G", "TEXTURE_SWIZZLE_R", "PRIMITIVE_RESTART_FIXED_INDEX", "MAJOR_VERSION", "MINOR_VERSION",
            "NUM_EXTENSIONS", "GREEN", "BLUE", "NUM_SAMPLE_COUNTS"};
        if (std::ranges::find(kNotOurs, item.substr(0, eq)) != std::end(kNotOurs)) continue;
        if (item.starts_with("COMPRESSED_") && item.substr(0, eq) != "COMPRESSED_TEXTURE_FORMATS") continue;
        const double value = static_cast<double>(std::strtoul(std::string(item.substr(eq + 1)).c_str(), nullptr, 16));
        if (value >= GL_COLOR_ATTACHMENT16 && value <= GL_COLOR_ATTACHMENT31) continue;
        rt.put(target, PropertyKey(js::utf16(item.substr(0, eq))), Value::number(value), js::kEnumerable);
    }
}

// The numbers a native function is given, all made numbers before anything else happens
// (a page's valueOf may run, and even draw with another context).
template <size_t N>
void numbers(Runtime& r, Args a, double (&v)[N]) {
    for (size_t i = 0; i < N; ++i) {
        const double d = i < a.size() ? r.toNumber(a[i]) : 0.0;
        v[i] = std::isnan(d) ? 0.0 : d;
    }
}

// ── What WebGL allows that a driver doesn't ask about ──

// The stencil state of front and back faces not what WebGL draws with: the same.
bool stencilApart(const GlCanvas& c) {
    return c.stencil_ref[0] != c.stencil_ref[1] || ((c.stencil_value_mask[0] ^ c.stencil_value_mask[1]) & 0xFF) ||
           ((c.stencil_write_mask[0] ^ c.stencil_write_mask[1]) & 0xFF);
}
// Whether a context has this capability (enable() and friends).
bool capability(const GlCanvas& c, GLenum cap) {
    switch (cap) {
    case GL_BLEND: case GL_CULL_FACE: case GL_DEPTH_TEST: case GL_DITHER: case GL_POLYGON_OFFSET_FILL: case GL_SAMPLE_ALPHA_TO_COVERAGE:
    case GL_SAMPLE_COVERAGE: case GL_SCISSOR_TEST: case GL_STENCIL_TEST: return true;
    case GL_RASTERIZER_DISCARD: return c.webgl2;
    case 0x864F: return c.on("EXT_depth_clamp");
    default: return false;
    }
}
// Whether getParameter() may be asked this.
bool parameter(const GlCanvas& c, GLenum p) {
    static const std::unordered_set<GLenum> kBoth{
        0x84E0, 0x846E, 0x846D, 0x0D55, 0x8894, 0x8005, 0x80CA, 0x80C8, 0x8009, 0x883D, 0x80CB, 0x80C9, 0x0D54, 0x0C22, 0x0C23, 0x0B45, 0x0D56,
        0x0B73, 0x0B74, 0x0B70, 0x0B72, 0x8895, 0x8CA6, 0x0B46, 0x8192, 0x0D53, 0x8B9B, 0x8B9A, 0x0B21, 0x8B4D, 0x851C, 0x8DFD, 0x84E8, 0x8872,
        0x0D33, 0x8DFC, 0x8869, 0x8B4C, 0x8DFB, 0x0D3A, 0x0D05, 0x8038, 0x2A00, 0x0D52, 0x8CA7, 0x80A8, 0x80AB, 0x80AA, 0x80A9, 0x0C10, 0x8801,
        0x8800, 0x8802, 0x8803, 0x8CA3, 0x8CA4, 0x8CA5, 0x0D57, 0x0B91, 0x0B94, 0x0B92, 0x0B95, 0x0B96, 0x0B97, 0x0B93, 0x0B98, 0x0D50, 0x8069,
        0x8514, 0x0CF5, 0x0BA2};
    static const std::unordered_set<GLenum> kTwo{
        0x8F36, 0x8F37, 0x8CAA, 0x8B8B, 0x8073, 0x88FF, 0x8CDF, 0x8A33, 0x8A2E, 0x8A31, 0x8824, 0x8D6B, 0x80E9, 0x80E8, 0x9125, 0x8A2D, 0x8B49,
        0x8905, 0x8904, 0x8D57, 0x9111, 0x84FD, 0x8C8A, 0x8C8B, 0x8C80, 0x8A30, 0x8A2F, 0x8B4B, 0x9122, 0x8A2B, 0x8B4A, 0x0D02, 0x0D04, 0x0D03,
        0x88ED, 0x88EF, 0x0C02, 0x8919, 0x8C1D, 0x806A, 0x8E24, 0x8E25, 0x8C8F, 0x8E23, 0x8A28, 0x8A34, 0x806E, 0x0CF2, 0x806D, 0x0CF4, 0x0CF3,
        0x85B5};
    if (kBoth.contains(p) || capability(c, p)) return true;
    const bool buffers = (p >= GL_DRAW_BUFFER0 && p <= GL_DRAW_BUFFER15);
    if (c.webgl2 && (buffers || kTwo.contains(p))) return true;
    switch (p) {
    case GL_FRAGMENT_SHADER_DERIVATIVE_HINT: return c.on("OES_standard_derivatives");
    case GL_VERTEX_ARRAY_BINDING: return c.on("OES_vertex_array_object");
    case GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT: return c.on("EXT_texture_filter_anisotropic");
    case 0x9245: case 0x9246: return c.on("WEBGL_debug_renderer_info");
    case GL_MAX_COLOR_ATTACHMENTS: case GL_MAX_DRAW_BUFFERS: return c.on("WEBGL_draw_buffers");
    case 0x935C: case 0x935D: return c.on("EXT_clip_control");
    case 0x8E1B: return c.on("EXT_polygon_offset_clamp");
    default: return buffers && c.on("WEBGL_draw_buffers");
    }
}
bool textureParameter(const GlCanvas& c, GLenum p, bool asking) {
    switch (p) {
    case GL_TEXTURE_MAG_FILTER: case GL_TEXTURE_MIN_FILTER: case GL_TEXTURE_WRAP_S: case GL_TEXTURE_WRAP_T: return true;
    case GL_TEXTURE_MAX_ANISOTROPY_EXT: return c.on("EXT_texture_filter_anisotropic");
    case GL_TEXTURE_WRAP_R: case GL_TEXTURE_MIN_LOD: case GL_TEXTURE_MAX_LOD: case GL_TEXTURE_BASE_LEVEL: case GL_TEXTURE_MAX_LEVEL:
    case GL_TEXTURE_COMPARE_MODE: case GL_TEXTURE_COMPARE_FUNC: return c.webgl2;
    case GL_TEXTURE_IMMUTABLE_FORMAT: case GL_TEXTURE_IMMUTABLE_LEVELS: return c.webgl2 && asking;
    default: return false;
    }
}
bool compressedFormat(GLenum f) {
    return (f >= 0x83F0 && f <= 0x83F3) || (f >= 0x8C4C && f <= 0x8C4F) || (f >= 0x8DBB && f <= 0x8DBE) || (f >= 0x8E8C && f <= 0x8E8F) ||
           (f >= 0x9270 && f <= 0x9279) || (f >= 0x93B0 && f <= 0x93DD) || f == 0x8D64;
}
bool compressedAllowed(const GlCanvas& c, GLenum f) {
    if (f >= 0x83F0 && f <= 0x83F3) return c.on("WEBGL_compressed_texture_s3tc");
    if (f >= 0x8C4C && f <= 0x8C4F) return c.on("WEBGL_compressed_texture_s3tc_srgb");
    if (f >= 0x8DBB && f <= 0x8DBE) return c.on("EXT_texture_compression_rgtc");
    if (f >= 0x8E8C && f <= 0x8E8F) return c.on("EXT_texture_compression_bptc");
    if (f >= 0x9270 && f <= 0x9279) return c.on("WEBGL_compressed_texture_etc");
    if (f >= 0x93B0 && f <= 0x93DD) return c.on("WEBGL_compressed_texture_astc");
    return false;
}
bool renderbufferFormat1(const GlCanvas& c, GLenum f) {
    switch (f) {
    case GL_RGBA4: case GL_RGB565: case GL_RGB5_A1: case GL_DEPTH_COMPONENT16: case GL_STENCIL_INDEX8: case GL_DEPTH_STENCIL: return true;
    case GL_RGBA8: case GL_RGB8: return c.on("EXT_color_buffer_half_float") || c.on("WEBGL_color_buffer_float");
    case GL_RGBA16F: case GL_RGB16F: return c.on("EXT_color_buffer_half_float");
    case GL_RGBA32F: return c.on("WEBGL_color_buffer_float");
    case GL_SRGB8_ALPHA8: return c.on("EXT_sRGB");
    default: return false;
    }
}
// A texture to work on: a page's own, not the one a driver has when there's none.
bool textureBound(GlCanvas& c, GLenum target) {
    GLenum binding = 0;
    switch (target) {
    case GL_TEXTURE_2D: binding = GL_TEXTURE_BINDING_2D; break;
    case GL_TEXTURE_3D: binding = GL_TEXTURE_BINDING_3D; break;
    case GL_TEXTURE_2D_ARRAY: binding = GL_TEXTURE_BINDING_2D_ARRAY; break;
    default:
        if (target != GL_TEXTURE_CUBE_MAP && (target < GL_TEXTURE_CUBE_MAP_POSITIVE_X || target > GL_TEXTURE_CUBE_MAP_NEGATIVE_Z)) return c.fail(GL_INVALID_ENUM), false;
        binding = GL_TEXTURE_BINDING_CUBE_MAP;
    }
    if (!c.webgl2 && (target == GL_TEXTURE_3D || target == GL_TEXTURE_2D_ARRAY)) return c.fail(GL_INVALID_ENUM), false;
    GLint name = 0;
    gl.glGetIntegerv(binding, &name);
    if (!name) c.fail(GL_INVALID_OPERATION);
    return name != 0;
}
// Compressed pictures in 4x4 blocks: whole ones, but for small levels of a mipmap.
bool blocksWhole(GlCanvas& c, GLenum format, GLint level, GLsizei w, GLsizei h) {
    if (format >= 0x93B0 || (format >= 0x9270 && format <= 0x9279)) return true;
    const auto whole = [level](GLsizei n) { return level >= 0 && level < 16 && (static_cast<int64_t>(n) << level) % 4 == 0; };
    if (whole(w) && whole(h)) return true;
    return c.fail(GL_INVALID_OPERATION), false;
}
// WebGL 1's texture formats (the driver is an ES 3 one, with many more): what's asked for
// is one, by the extensions there are, or the error is given. Float and half float ones
// are made sized, which may be drawn to.
bool textureFormat(GlCanvas& c, bool sub, GLenum target, GLint level, GLint& internalformat, GLenum& format, GLenum& type) {
    if (c.webgl2) return true;
    const bool srgb = format == 0x8C40 || format == 0x8C42;
    bool ok = format == GL_ALPHA || format == GL_RGB || format == GL_RGBA || format == GL_LUMINANCE || format == GL_LUMINANCE_ALPHA;
    const bool depth = format == GL_DEPTH_COMPONENT || format == GL_DEPTH_STENCIL;
    ok = ok || (depth && c.on("WEBGL_depth_texture")) || (srgb && c.on("EXT_sRGB"));
    ok = ok && (type == GL_UNSIGNED_BYTE || type == GL_UNSIGNED_SHORT_5_6_5 || type == GL_UNSIGNED_SHORT_4_4_4_4 || type == GL_UNSIGNED_SHORT_5_5_5_1 ||
                (depth && (type == GL_UNSIGNED_SHORT || type == GL_UNSIGNED_INT || type == GL_UNSIGNED_INT_24_8)) ||
                (type == GL_FLOAT && c.on("OES_texture_float")) || (type == GL_HALF_FLOAT_OES && c.on("OES_texture_half_float")));
    if (!ok) return c.fail(GL_INVALID_ENUM), false;
    // (Pairs of a format and a type there isn't.)
    const bool pair = type == GL_UNSIGNED_SHORT_5_6_5 ? format == GL_RGB
                      : type == GL_UNSIGNED_SHORT_4_4_4_4 || type == GL_UNSIGNED_SHORT_5_5_5_1 ? format == GL_RGBA
                      : type == GL_UNSIGNED_SHORT || type == GL_UNSIGNED_INT ? format == GL_DEPTH_COMPONENT
                      : type == GL_UNSIGNED_INT_24_8 ? format == GL_DEPTH_STENCIL : !depth;
    if (!pair || (depth && (sub || target != GL_TEXTURE_2D || level != 0))) return c.fail(GL_INVALID_OPERATION), false;
    if (!sub && static_cast<GLenum>(internalformat) != format) return c.fail(GL_INVALID_OPERATION), false;
    if (srgb) {
        internalformat = format == 0x8C40 ? GL_SRGB8 : GL_SRGB8_ALPHA8;
        format = format == 0x8C40 ? GL_RGB : GL_RGBA;
    } else if (format == GL_RGBA || format == GL_RGB) {
        if (type == GL_FLOAT) internalformat = format == GL_RGBA ? GL_RGBA32F : GL_RGB32F;
        if (type == GL_HALF_FLOAT_OES) internalformat = format == GL_RGBA ? GL_RGBA16F : GL_RGB16F, type = GL_HALF_FLOAT;
    }
    return true;
}
// A framebuffer's attachment may be set: it's the page's own, and a point it has.
bool attachable(GlCanvas& c, GLenum target, GLenum at) {
    if (!c.webgl2 && (target != GL_FRAMEBUFFER || (at != GL_DEPTH_ATTACHMENT && at != GL_STENCIL_ATTACHMENT && at != GL_DEPTH_STENCIL_ATTACHMENT &&
                                                   (at < GL_COLOR_ATTACHMENT0 || at > GL_COLOR_ATTACHMENT15))))
        return c.fail(GL_INVALID_ENUM), false;
    if (!(target == GL_READ_FRAMEBUFFER ? c.read_fbo : c.draw_fbo)) return c.fail(GL_INVALID_OPERATION), false;
    if (!c.webgl2 && at > GL_COLOR_ATTACHMENT0 && at <= GL_COLOR_ATTACHMENT15 && !c.on("WEBGL_draw_buffers")) return c.fail(GL_INVALID_ENUM), false;
    return true;
}
// A name a page may ask about: not too long, of the shading language's characters.
bool nameOk(const GlCanvas& c, const std::string& name) {
    if (name.size() > (c.webgl2 ? 1024u : 256u)) return false;
    return std::ranges::none_of(name, [](char ch) {
        return static_cast<unsigned char>(ch) > 126 || ch == '"' || ch == '$' || ch == '`' || ch == '@' || ch == '\\' || ch == '\'';
    });
}
bool reservedName(const std::string& name) { return name.starts_with("webgl_") || name.starts_with("_webgl_"); }

// No two of a program's attributes at one location (the driver may let them).
bool attributesApart(GLuint program) {
    GLint linked = 0, count = 0;
    gl.glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (!linked) return true;
    gl.glGetProgramiv(program, GL_ACTIVE_ATTRIBUTES, &count);
    uint64_t used = 0;
    for (GLint i = 0; i < count; ++i) {
        char name[1100] = {};
        GLint size = 0;
        GLenum type = 0;
        gl.glGetActiveAttrib(program, static_cast<GLuint>(i), sizeof name - 1, nullptr, &size, &type, name);
        const GLint at = gl.glGetAttribLocation(program, name);
        if (at < 0) continue;
        const int columns = type == GL_FLOAT_MAT2 || type == GL_FLOAT_MAT2x3 || type == GL_FLOAT_MAT2x4 ? 2
                            : type == GL_FLOAT_MAT3 || type == GL_FLOAT_MAT3x2 || type == GL_FLOAT_MAT3x4 ? 3
                            : type == GL_FLOAT_MAT4 || type == GL_FLOAT_MAT4x2 || type == GL_FLOAT_MAT4x3 ? 4 : 1;
        for (int k = at; k < at + columns && k < 64; ++k) {
            if (used >> k & 1) return false;
            used |= uint64_t{1} << k;
        }
    }
    return true;
}

// ── A shader's source, checked ──

// What's wrong with it by WebGL's rules that a driver wouldn't say (empty: nothing), and
// the source to compile: in a WebGL 1 shader, extensions not asked for aren't there.
std::string checkedSource(const GlCanvas& c, const std::string& source, std::string& problem) {
    const auto word = [](char ch) { return std::isalnum(static_cast<unsigned char>(ch)) || ch == '_'; };
    // Without its comments (and with as many lines).
    std::string s;
    s.reserve(source.size());
    for (size_t i = 0; i < source.size();) {
        if (source.compare(i, 2, "//") == 0) {
            while (i < source.size() && source[i] != '\n') ++i;
        } else if (source.compare(i, 2, "/*") == 0) {
            s += ' ';
            for (i += 2; i < source.size() && source.compare(i, 2, "*/") != 0; ++i)
                if (source[i] == '\n') s += '\n';
            i = std::min(source.size(), i + 2);
        } else {
            s += source[i++];
        }
    }
    const size_t start = s.find_first_not_of(" \t\r\n");
    const bool three = start != std::string::npos && s.compare(start, 8, "#version") == 0 && s.find("300", start) < s.find('\n', start);
    if (three && !c.webgl2) problem = "#version 300 es is WebGL 2's";
    std::string out;
    out.reserve(s.size());
    bool directive = false, fresh_line = true;
    const size_t longest = c.webgl2 ? 1024 : 256;
    for (size_t i = 0; i < s.size() && problem.empty();) {
        const char ch = s[i];
        if (ch == '\n') fresh_line = true, directive = directive && i && s[i - 1] == '\\';
        else if (ch == '#' && fresh_line) directive = true, fresh_line = false;
        else if (ch != ' ' && ch != '\t' && ch != '\r') fresh_line = false;
        if (!word(ch) || std::isdigit(static_cast<unsigned char>(ch))) {
            // (A number is passed over whole: its letters aren't a name.)
            out += ch;
            ++i;
            if (std::isdigit(static_cast<unsigned char>(ch)))
                while (i < s.size() && word(s[i])) out += s[i++];
            continue;
        }
        size_t end = i;
        while (end < s.size() && word(s[end])) ++end;
        std::string name = s.substr(i, end - i);
        i = end;
        if (name.size() > longest) problem = "a name is too long: " + name.substr(0, 64) + "...";
        else if (name.starts_with("gl_") && (name == "gl_ClipVertex" || name == "gl_Color" || name == "gl_ProjectionMatrix" || name == "gl_ModelViewMatrix" ||
                                             name == "gl_ModelViewProjectionMatrix" || name == "gl_Vertex" || name == "gl_Normal"))
            problem = "no such variable: " + name;
        else if (reservedName(name)) problem = "a name is reserved: " + name;
        else if (!three && !directive && (name == "while" || name == "do")) problem = "'" + name + "' loops aren't in WebGL 1's shaders";
        if (directive && !three &&
            ((name == "GL_OES_standard_derivatives" && !c.on("OES_standard_derivatives")) || (name == "GL_EXT_frag_depth" && !c.on("EXT_frag_depth")) ||
             (name == "GL_EXT_shader_texture_lod" && !c.on("EXT_shader_texture_lod")) || (name == "GL_EXT_draw_buffers" && !c.on("WEBGL_draw_buffers"))))
            name += "_not_enabled";
        out += name;
    }
    return out;
}

std::string stringOf(const GLchar* s) { return s ? std::string(s) : std::string(); }

}  // namespace

GlCanvas* PageScript::Impl::glUse(double id) {
    const auto it = gl_contexts.find(static_cast<int>(id));
    if (it == gl_contexts.end() || !makeCurrent(*it->second)) return nullptr;
    return it->second.get();
}

// Something was drawn into the drawing buffer: the page is painted again.
void PageScript::Impl::glDrew(GlCanvas& c) {
    if (g_stats.on) ++g_stats.draws;
    if (c.draw_fbo || c.drawn) return;
    c.drawn = true;
    ++c.seq;
    if (const auto it = canvases.find(c.canvas); it != canvases.end()) ++it->second->version;
    dirty.set = true;
    canvas_drawn = true;
}

std::shared_ptr<const Raster> PageScript::Impl::glFrame(GlCanvas& c) { return present(c); }

std::shared_ptr<const Raster> PageScript::Impl::glShown(GlCanvas& c, uint64_t& version) {
    bool more = false;
    std::shared_ptr<const Raster> frame = presentLater(c, more);
    if (more) {   // (painted again when it's come)
        dirty.set = true;
        canvas_drawn = true;
    }
    version = c.frame_seq;
    return frame;
}

std::optional<PageScript::GpuFrame> PageScript::Impl::glOnGpu(GlCanvas& c) {
    bool more = false;
    std::shared_ptr<GpuImage> image = presentOnGpu(c, more);
    if (more) {   // (painted again when it's come)
        dirty.set = true;
        canvas_drawn = true;
    }
    if (!image) return std::nullopt;
    return PageScript::GpuFrame{std::move(image), c.on_gpu[c.gpu_shown].seq, c.alpha && c.premultiplied};
}

void PageScript::setGpuImages(std::function<std::shared_ptr<GpuImage>(uint32_t, uint32_t)> make) { g_gpu_images = std::move(make); }

void PageScript::Impl::glResize(GlCanvas& c, uint32_t w, uint32_t h) {
    // (The same size said again changes nothing, for WebGL.)
    if ((w == c.asked_w && h == c.asked_h) || !makeCurrent(c)) return;
    c.asked_w = w;
    c.asked_h = h;
    (void)allocate(c, w, h);
    if (const auto it = canvases.find(c.canvas); it != canvases.end()) ++it->second->version;
    dirty.set = true;
    canvas_drawn = true;
}

void PageScript::Impl::installWebGL() {
    // (The driver is opened when the first context is asked for, unless it was already.)
    if (const char* mode = std::getenv("XWEB_WEBGL"); mode && std::strcmp(mode, "0") == 0) return;
    Impl* self = this;
    Object* g = rt.newObject();

    // create(canvas, alpha, depth, stencil, antialias, premultipliedAlpha): its number, 0 if
    // none could be made.
    rt.method(g, u"create", 6, [self](Runtime& r, const Value&, Args a) {
        Node* canvas = self->node(arg(a, 0));
        if (!canvas || !canvas->isHtml("canvas") || !prepareWebGL()) return Value::number(0);
        auto& slot = self->canvases[canvas];
        if (slot && slot->gl) return Value::number(slot->gl->id);
        // As many as a page may have at once (Chrome's 16); the oldest is lost for another.
        int live = 0, oldest = 0;
        for (const auto& [id, c] : self->gl_contexts)
            if (!c->lost) ++live, oldest = oldest && oldest < id ? oldest : id;
        if (live >= 16) {
            const auto& c = self->gl_contexts[oldest];
            c->lost = true;
            if (t_current == c->ctx) {
                egl.makeCurrent(egl.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
                t_current = EGL_NO_CONTEXT;
            }
            egl.destroyContext(egl.display, c->ctx);
            c->ctx = EGL_NO_CONTEXT;
        }
        auto c = std::make_shared<GlCanvas>();
        c->ctx = newContext();
        if (c->ctx == EGL_NO_CONTEXT) return Value::number(0);
        c->id = self->gl_next_id++;
        c->canvas = canvas;
        c->alpha = r.toBoolean(arg(a, 1));
        c->depth = r.toBoolean(arg(a, 2));
        c->stencil = r.toBoolean(arg(a, 3));
        c->antialias = r.toBoolean(arg(a, 4));
        c->premultiplied = r.toBoolean(arg(a, 5));
        c->webgl2 = r.toBoolean(arg(a, 6));
        c->preserve = r.toBoolean(arg(a, 7));
        if (!makeCurrent(*c)) return Value::number(0);
        if (c->antialias) {
            GLint max_samples = 0;
            gl.glGetIntegerv(GL_MAX_SAMPLES, &max_samples);
            c->samples = std::min(4, max_samples);
        }
        gl.glGetIntegerv(GL_MAX_VERTEX_ATTRIBS, &c->max_attribs);
        c->max_attribs = std::clamp(c->max_attribs, 1, 64);
        const auto [w, h] = canvasSize(canvas);
        c->asked_w = w;
        c->asked_h = h;
        if (!allocate(*c, w, h)) return Value::number(0);
        gl.glViewport(0, 0, static_cast<GLsizei>(c->width), static_cast<GLsizei>(c->height));
        gl.glScissor(0, 0, static_cast<GLsizei>(c->width), static_cast<GLsizei>(c->height));
        if (!slot) {
            slot = std::make_unique<CanvasSurface>();
            slot->pixels = std::make_unique<Canvas>(1, 1);   // (never drawn on: the context is)
        }
        slot->gl = c.get();
        self->gl_contexts[c->id] = c;
        self->dirty.set = true;
        self->canvas_drawn = true;
        return Value::number(c->id);
    });
    // lose(id): the context gone, as WEBGL_lose_context's loseContext() asks.
    // Whether it's antialiased, as asked or not.
    rt.method(g, u"antialiased", 1, [self](Runtime& r, const Value&, Args a) {
        const auto it = self->gl_contexts.find(static_cast<int>(r.toNumber(arg(a, 0))));
        return Value::boolean(it != self->gl_contexts.end() && it->second->samples > 1);
    });
    rt.method(g, u"lose", 1, [self](Runtime& r, const Value&, Args a) {
        const auto it = self->gl_contexts.find(static_cast<int>(r.toNumber(arg(a, 0))));
        if (it == self->gl_contexts.end() || it->second->lost) return Value::undefined();
        GlCanvas& c = *it->second;
        c.lost = true;
        if (t_current == c.ctx) {
            egl.makeCurrent(egl.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            t_current = EGL_NO_CONTEXT;
        }
        egl.destroyContext(egl.display, c.ctx);
        c.ctx = EGL_NO_CONTEXT;
        return Value::undefined();
    });
    // enableExtension(id, name): the page has it now.
    rt.method(g, u"enableExtension", 2, [self](Runtime& r, const Value&, Args a) {
        const std::string name = js::utf8(r.toStringValue(arg(a, 1)));
        if (GlCanvas* c = self->glUse(r.toNumber(arg(a, 0)))) c->extensions.insert(name);
        return Value::undefined();
    });
    // restore(id): a lost context made again, as a new one; whether it could be.
    rt.method(g, u"restore", 1, [self](Runtime& r, const Value&, Args a) {
        const auto it = self->gl_contexts.find(static_cast<int>(r.toNumber(arg(a, 0))));
        if (it == self->gl_contexts.end() || !it->second->lost) return Value::boolean(false);
        GlCanvas& old = *it->second;
        GlCanvas fresh;
        fresh.id = old.id;
        fresh.canvas = old.canvas;
        fresh.webgl2 = old.webgl2;
        fresh.alpha = old.alpha, fresh.depth = old.depth, fresh.stencil = old.stencil, fresh.antialias = old.antialias;
        fresh.premultiplied = old.premultiplied, fresh.preserve = old.preserve;
        fresh.samples = old.samples, fresh.max_attribs = old.max_attribs;
        fresh.seq = old.seq + 1, fresh.frame_seq = old.frame_seq;   // (its frames come after the old one's)
        const auto [w, h] = canvasSize(const_cast<Node*>(old.canvas));
        fresh.asked_w = w, fresh.asked_h = h;
        fresh.ctx = newContext();
        if (fresh.ctx == EGL_NO_CONTEXT) return Value::boolean(false);
        old = fresh;   // (the old one's driver context is gone already)
        fresh.ctx = EGL_NO_CONTEXT;
        if (!makeCurrent(old) || !allocate(old, w, h)) return Value::boolean(false);
        gl.glViewport(0, 0, static_cast<GLsizei>(old.width), static_cast<GLsizei>(old.height));
        gl.glScissor(0, 0, static_cast<GLsizei>(old.width), static_cast<GLsizei>(old.height));
        self->dirty.set = true;
        self->canvas_drawn = true;
        return Value::boolean(true);
    });
    rt.method(g, u"lost", 1, [self](Runtime& r, const Value&, Args a) {
        const auto it = self->gl_contexts.find(static_cast<int>(r.toNumber(arg(a, 0))));
        return Value::boolean(it == self->gl_contexts.end() || it->second->lost);
    });
    rt.method(g, u"size", 1, [self](Runtime& r, const Value&, Args a) {
        const auto it = self->gl_contexts.find(static_cast<int>(r.toNumber(arg(a, 0))));
        if (it == self->gl_contexts.end()) return Value::object(r.newArray({Value::number(0), Value::number(0)}));
        return Value::object(r.newArray({Value::number(it->second->width), Value::number(it->second->height)}));
    });
    // The extensions the driver has, by its names (" GL_OES_texture_float ...").
    rt.method(g, u"hasGl", 1, [](Runtime& r, const Value&, Args a) {
        return Value::boolean(hasGl(js::utf8(r.toStringValue(arg(a, 0))).c_str()));
    });
    rt.method(g, u"constants", 2, [](Runtime& r, const Value&, Args a) {
        if (!arg(a, 0).isObject()) return Value::undefined();
        defineConstants(r, arg(a, 0).asObject(), kConstants1);
        if (r.toBoolean(arg(a, 1))) defineConstants(r, arg(a, 0).asObject(), kConstants2);
        return Value::undefined();
    });
    rt.method(g, u"error", 2, [self](Runtime& r, const Value&, Args a) {
        double v[2];
        numbers(r, a, v);
        if (GlCanvas* c = self->glUse(v[0])) c->fail(toUint(v[1]));
        return Value::undefined();
    });
    rt.method(g, u"getError", 1, [self](Runtime& r, const Value&, Args a) {
        double v[1];
        numbers(r, a, v);
        GlCanvas* c = self->glUse(v[0]);
        if (!c) return Value::number(0);
        if (c->error != GL_NO_ERROR) {
            const GLenum e = c->error;
            c->error = GL_NO_ERROR;
            return Value::number(e);
        }
        return Value::number(gl.glGetError());
    });

// A native function of only numbers: N of them after the context's.
#define GL_FN(js_name, N, ...)                                                       \
    rt.method(g, u"" js_name, (N) + 1, [self](Runtime& r, const Value&, Args a) {   \
        double v[(N) + 1];                                                          \
        numbers(r, a, v);                                                           \
        GlCanvas* c = self->glUse(v[0]);                                            \
        if (!c) return Value::undefined();                                          \
        (void)c;                                                                    \
        __VA_ARGS__;                                                                \
        return Value::undefined();                                                  \
    })
#define I(k) toInt(v[(k) + 1])
#define U(k) toUint(v[(k) + 1])
#define F(k) static_cast<GLfloat>(v[(k) + 1])
#define B(k) static_cast<GLboolean>(v[(k) + 1] != 0)

    GL_FN("activeTexture", 1, gl.glActiveTexture(U(0)));
    GL_FN("attachShader", 2, gl.glAttachShader(U(0), U(1)));
    GL_FN("detachShader", 2, gl.glDetachShader(U(0), U(1)));
    GL_FN("bindBuffer", 2, gl.glBindBuffer(U(0), U(1)));
    GL_FN("bindRenderbuffer", 2, gl.glBindRenderbuffer(U(0), U(1)));
    GL_FN("bindTexture", 2, gl.glBindTexture(U(0), U(1)));
    GL_FN("bindVertexArray", 1, gl.glBindVertexArray(U(0)));
    GL_FN("bindFramebuffer", 2, {
        const GLenum target = U(0);
        const GLuint fb = U(1);
        if (target == GL_FRAMEBUFFER || target == GL_DRAW_FRAMEBUFFER) c->draw_fbo = fb;
        if (target == GL_FRAMEBUFFER || target == GL_READ_FRAMEBUFFER) c->read_fbo = fb;
        gl.glBindFramebuffer(target, fb ? fb : c->fbo);
    });
    GL_FN("blendColor", 4, gl.glBlendColor(F(0), F(1), F(2), F(3)));
    const auto equationOk = [](const GlCanvas& c, GLenum e) {
        return e == GL_FUNC_ADD || e == GL_FUNC_SUBTRACT || e == GL_FUNC_REVERSE_SUBTRACT ||
               ((e == GL_MIN || e == GL_MAX) && (c.webgl2 || c.on("EXT_blend_minmax")));
    };
    rt.method(g, u"blendEquationSeparate", 3, [self, equationOk](Runtime& r, const Value&, Args a) {
        double v[3];
        numbers(r, a, v);
        GlCanvas* c = self->glUse(v[0]);
        if (!c) return Value::undefined();
        if (!equationOk(*c, U(0)) || !equationOk(*c, U(1))) c->fail(GL_INVALID_ENUM);
        else gl.glBlendEquationSeparate(U(0), U(1));
        return Value::undefined();
    });
    // (A constant colour with a constant alpha, as source and destination: not in WebGL.)
    rt.method(g, u"blendFuncSeparate", 5, [self](Runtime& r, const Value&, Args a) {
        double v[5];
        numbers(r, a, v);
        GlCanvas* c = self->glUse(v[0]);
        if (!c) return Value::undefined();
        const auto colour = [](GLenum f) { return f == GL_CONSTANT_COLOR || f == GL_ONE_MINUS_CONSTANT_COLOR; };
        const auto alpha = [](GLenum f) { return f == GL_CONSTANT_ALPHA || f == GL_ONE_MINUS_CONSTANT_ALPHA; };
        if (!c->webgl2 && (U(1) == GL_SRC_ALPHA_SATURATE || U(3) == GL_SRC_ALPHA_SATURATE)) c->fail(GL_INVALID_ENUM);
        else if ((colour(U(0)) && alpha(U(1))) || (alpha(U(0)) && colour(U(1)))) c->fail(GL_INVALID_OPERATION);
        else gl.glBlendFuncSeparate(U(0), U(1), U(2), U(3));
        return Value::undefined();
    });
    GL_FN("clearColor", 4, gl.glClearColor(F(0), F(1), F(2), F(3)));
    GL_FN("clearDepth", 1, gl.glClearDepthf(F(0)));
    GL_FN("clearStencil", 1, gl.glClearStencil(I(0)));
    GL_FN("colorMask", 4, gl.glColorMask(B(0), B(1), B(2), B(3)));
    GL_FN("cullFace", 1, gl.glCullFace(U(0)));
    GL_FN("depthFunc", 1, gl.glDepthFunc(U(0)));
    GL_FN("depthMask", 1, gl.glDepthMask(B(0)));
    GL_FN("depthRange", 2, {
        if (F(0) > F(1)) c->fail(GL_INVALID_OPERATION);
        else gl.glDepthRangef(F(0), F(1));
    });
    GL_FN("disable", 1, {
        if (capability(*c, U(0))) gl.glDisable(U(0));
        else c->fail(GL_INVALID_ENUM);
    });
    GL_FN("enable", 1, {
        if (capability(*c, U(0))) gl.glEnable(U(0));
        else c->fail(GL_INVALID_ENUM);
    });
    GL_FN("disableVertexAttribArray", 1, gl.glDisableVertexAttribArray(U(0)));
    GL_FN("enableVertexAttribArray", 1, gl.glEnableVertexAttribArray(U(0)));
    GL_FN("finish", 0, gl.glFinish());
    GL_FN("flush", 0, gl.glFlush());
    GL_FN("framebufferRenderbuffer", 4, {
        if (!attachable(*c, U(0), U(1))) return Value::undefined();
        gl.glFramebufferRenderbuffer(U(0), U(1), U(2), U(3));
    });
    GL_FN("framebufferTexture2D", 5, {
        if (!attachable(*c, U(0), U(1))) return Value::undefined();
        if (!c->webgl2 && I(4) != 0 && !c->on("OES_fbo_render_mipmap")) return c->fail(GL_INVALID_VALUE), Value::undefined();
        gl.glFramebufferTexture2D(U(0), U(1), U(2), U(3), I(4));
    });
    GL_FN("frontFace", 1, gl.glFrontFace(U(0)));
    GL_FN("generateMipmap", 1, gl.glGenerateMipmap(U(0)));
    GL_FN("hint", 2, {
        if (U(0) != GL_GENERATE_MIPMAP_HINT && !(U(0) == GL_FRAGMENT_SHADER_DERIVATIVE_HINT && (c->webgl2 || c->on("OES_standard_derivatives"))))
            c->fail(GL_INVALID_ENUM);
        else gl.glHint(U(0), U(1));
    });
    GL_FN("lineWidth", 1, gl.glLineWidth(F(0)));
    GL_FN("linkProgram", 1, {
        gl.glLinkProgram(U(0));
        c->bad_programs.erase(U(0));
        if (!attributesApart(U(0))) c->bad_programs.insert(U(0));
    });
    GL_FN("polygonOffset", 2, gl.glPolygonOffset(F(0), F(1)));
    GL_FN("renderbufferStorage", 4, {
        // WebGL's DEPTH_STENCIL is a sized format here.
        const GLenum format = U(1) == GL_DEPTH_STENCIL ? GL_DEPTH24_STENCIL8 : U(1);
        if (!c->webgl2 && !renderbufferFormat1(*c, U(1))) return c->fail(GL_INVALID_ENUM), Value::undefined();
        keepErrors(*c);
        gl.glRenderbufferStorage(U(0), format, I(2), I(3));
        if (storageMade(*c) && I(2) > 0 && I(3) > 0) clearRenderbuffer(*c, format);
    });
    GL_FN("sampleCoverage", 2, gl.glSampleCoverage(F(0), B(1)));
    GL_FN("scissor", 4, gl.glScissor(I(0), I(1), I(2), I(3)));
    // (Kept, for each face: WebGL has both agree; and a reference is no less than 0.)
    const auto stencilFaces = [](GLenum face, auto&& f) {
        if (face == GL_FRONT || face == GL_FRONT_AND_BACK) f(0);
        if (face == GL_BACK || face == GL_FRONT_AND_BACK) f(1);
    };
    const auto isFunc = [](GLenum f) { return f >= GL_NEVER && f <= GL_ALWAYS; };
    rt.method(g, u"stencilFuncSeparate", 5, [self, stencilFaces, isFunc](Runtime& r, const Value&, Args a) {
        double v[5];
        numbers(r, a, v);
        GlCanvas* c = self->glUse(v[0]);
        if (!c) return Value::undefined();
        gl.glStencilFuncSeparate(U(0), U(1), I(2), U(3));
        if (isFunc(U(1))) stencilFaces(U(0), [&](int k) { c->stencil_ref[k] = std::clamp(I(2), 0, 255), c->stencil_value_mask[k] = U(3); });
        return Value::undefined();
    });
    rt.method(g, u"stencilMaskSeparate", 3, [self, stencilFaces](Runtime& r, const Value&, Args a) {
        double v[3];
        numbers(r, a, v);
        GlCanvas* c = self->glUse(v[0]);
        if (!c) return Value::undefined();
        gl.glStencilMaskSeparate(U(0), U(1));
        stencilFaces(U(0), [&](int k) { c->stencil_write_mask[k] = U(1); });
        return Value::undefined();
    });
    GL_FN("stencilOp", 3, gl.glStencilOp(U(0), U(1), U(2)));
    GL_FN("stencilOpSeparate", 4, gl.glStencilOpSeparate(U(0), U(1), U(2), U(3)));
    GL_FN("texParameterf", 3, {
        if (!textureParameter(*c, U(1), false) || (U(1) >= GL_TEXTURE_WRAP_S && U(1) <= GL_TEXTURE_WRAP_T && F(2) == 0x8743)) c->fail(GL_INVALID_ENUM);
        else if (textureBound(*c, U(0))) gl.glTexParameterf(U(0), U(1), F(2));
    });
    GL_FN("texParameteri", 3, {
        if (!textureParameter(*c, U(1), false) || (U(1) >= GL_TEXTURE_WRAP_S && U(1) <= GL_TEXTURE_WRAP_T && I(2) == 0x8743)) c->fail(GL_INVALID_ENUM);
        else if (textureBound(*c, U(0))) gl.glTexParameteri(U(0), U(1), I(2));
    });
    GL_FN("uniform1f", 2, gl.glUniform1f(I(0), F(1)));
    GL_FN("uniform2f", 3, gl.glUniform2f(I(0), F(1), F(2)));
    GL_FN("uniform3f", 4, gl.glUniform3f(I(0), F(1), F(2), F(3)));
    GL_FN("uniform4f", 5, gl.glUniform4f(I(0), F(1), F(2), F(3), F(4)));
    GL_FN("uniform1i", 2, gl.glUniform1i(I(0), I(1)));
    GL_FN("uniform2i", 3, gl.glUniform2i(I(0), I(1), I(2)));
    GL_FN("uniform3i", 4, gl.glUniform3i(I(0), I(1), I(2), I(3)));
    GL_FN("uniform4i", 5, gl.glUniform4i(I(0), I(1), I(2), I(3), I(4)));
    GL_FN("useProgram", 1, {
        if (c->bad_programs.contains(U(0))) return c->fail(GL_INVALID_OPERATION), Value::boolean(false);
        keepErrors(*c);
        gl.glUseProgram(U(0));
        return Value::boolean(storageMade(*c));
    });
    GL_FN("validateProgram", 1, gl.glValidateProgram(U(0)));
    GL_FN("vertexAttrib4f", 5, gl.glVertexAttrib4f(U(0), F(1), F(2), F(3), F(4)));
    GL_FN("vertexAttribDivisor", 2, gl.glVertexAttribDivisor(U(0), U(1)));
    GL_FN("viewport", 4, gl.glViewport(I(0), I(1), I(2), I(3)));
    GL_FN("deleteBuffer", 1, { const GLuint n = U(0); gl.glDeleteBuffers(1, &n); });
    GL_FN("deleteFramebuffer", 1, {
        const GLuint n = U(0);
        if (!n) return Value::undefined();
        gl.glDeleteFramebuffers(1, &n);
        // (A bound one's binding goes back to 0: the drawing buffer.)
        if (c->draw_fbo == n) c->draw_fbo = 0;
        if (c->read_fbo == n) c->read_fbo = 0;
        rebind(*c);
    });
    GL_FN("deleteProgram", 1, {
        gl.glDeleteProgram(U(0));
        c->bad_programs.erase(U(0));
    });
    GL_FN("deleteRenderbuffer", 1, { const GLuint n = U(0); gl.glDeleteRenderbuffers(1, &n); });
    GL_FN("deleteShader", 1, gl.glDeleteShader(U(0)));
    GL_FN("deleteTexture", 1, { const GLuint n = U(0); gl.glDeleteTextures(1, &n); });
    GL_FN("deleteVertexArray", 1, { const GLuint n = U(0); gl.glDeleteVertexArrays(1, &n); });
    GL_FN("copyTexImage2D", 8, {
        keepErrors(*c);
        readingDefault(*c, [&] { gl.glCopyTexImage2D(U(0), I(1), U(2), I(3), I(4), I(5), I(6), I(7)); });
        // What's outside what's copied from is zeros (not whatever was there): all of it
        // made so, then copied again, which leaves those be.
        const int64_t x = I(3), y = I(4), w = I(5), h = I(6);
        const bool inside = !c->read_fbo && x >= 0 && y >= 0 && x + w <= static_cast<int64_t>(c->width) && y + h <= static_cast<int64_t>(c->height);
        if (!inside && w > 0 && h > 0 && storageMade(*c)) {
            clearLevel(*c, U(0), I(1), U(2), I(5), I(6));
            readingDefault(*c, [&] { gl.glCopyTexSubImage2D(U(0), I(1), 0, 0, I(3), I(4), I(5), I(6)); });
        }
    });
    GL_FN("copyTexSubImage2D", 8, readingDefault(*c, [&] { gl.glCopyTexSubImage2D(U(0), I(1), I(2), I(3), I(4), I(5), I(6), I(7)); }));
    GL_FN("pixelStorei", 2, {
        const GLenum pname = U(0);
        const GLint value = I(1);
        switch (pname) {
        case 0x9240: c->flip_y = value != 0; break;        // UNPACK_FLIP_Y_WEBGL
        case 0x9241: c->premultiply = value != 0; break;   // UNPACK_PREMULTIPLY_ALPHA_WEBGL
        case 0x9243: break;                                 // UNPACK_COLORSPACE_CONVERSION_WEBGL
        case GL_PACK_ALIGNMENT: case GL_UNPACK_ALIGNMENT:
            if (value != 1 && value != 2 && value != 4 && value != 8) c->fail(GL_INVALID_VALUE);
            else gl.glPixelStorei(pname, value);
            break;
        case GL_PACK_ROW_LENGTH: case GL_PACK_SKIP_PIXELS: case GL_PACK_SKIP_ROWS: case GL_UNPACK_ROW_LENGTH:
        case GL_UNPACK_IMAGE_HEIGHT: case GL_UNPACK_SKIP_PIXELS: case GL_UNPACK_SKIP_ROWS: case GL_UNPACK_SKIP_IMAGES:
            if (!c->webgl2) c->fail(GL_INVALID_ENUM);
            else if (value < 0) c->fail(GL_INVALID_VALUE);
            else gl.glPixelStorei(pname, value);
            break;
        default: c->fail(GL_INVALID_ENUM); break;
        }
    });

    // Draws: each attribute the program may read has a buffer, or nothing is drawn.
    const auto attribsBacked = [](GlCanvas& c) {
        GLint program = 0;
        gl.glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        if (!program) return c.fail(GL_INVALID_OPERATION), false;
        for (GLint i = 0; i < c.max_attribs; ++i) {
            GLint enabled = 0, buffer = 0;
            gl.glGetVertexAttribiv(static_cast<GLuint>(i), GL_VERTEX_ATTRIB_ARRAY_ENABLED, &enabled);
            if (!enabled) continue;
            gl.glGetVertexAttribiv(static_cast<GLuint>(i), GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &buffer);
            if (!buffer) {
                c.fail(GL_INVALID_OPERATION);
                return false;
            }
        }
        return true;
    };
    // Indices all in the element array buffer.
    const auto elementsBacked = [](GlCanvas& c, int64_t offset, GLsizei count, GLenum type) {
        const int64_t each = type == GL_UNSIGNED_BYTE ? 1 : type == GL_UNSIGNED_SHORT ? 2
                             : type == GL_UNSIGNED_INT && (c.webgl2 || c.on("OES_element_index_uint")) ? 4 : 0;
        if (!each) return c.fail(GL_INVALID_ENUM), false;
        if (offset < 0 || count < 0) return c.fail(GL_INVALID_VALUE), false;
        if (offset % each) return c.fail(GL_INVALID_OPERATION), false;
        GLint buffer = 0, size = 0;
        gl.glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &buffer);
        if (buffer) gl.glGetBufferParameteriv(GL_ELEMENT_ARRAY_BUFFER, GL_BUFFER_SIZE, &size);
        if (!buffer || (count > 0 && offset + count * each > size)) return c.fail(GL_INVALID_OPERATION), false;
        return true;
    };
    // What else a draw is refused for; and the drawing buffer readied for it.
    const auto drawable = [](GlCanvas& c) {
        if ((c.draw_fbo || c.stencil) && gl.glIsEnabled(GL_STENCIL_TEST) && stencilApart(c)) {
            GLint bits = 0;
            gl.glGetIntegerv(GL_STENCIL_BITS, &bits);
            if (bits) return c.fail(GL_INVALID_OPERATION), false;
        }
        if (!c.draw_fbo) freshen(c);
        return true;
    };
    rt.method(g, u"clear", 2, [self](Runtime& r, const Value&, Args a) {
        double v[2];
        numbers(r, a, v);
        GlCanvas* c = self->glUse(v[0]);
        if (!c) return Value::undefined();
        if (!c->draw_fbo) freshen(*c);
        gl.glClear(U(0));
        self->glDrew(*c);
        return Value::undefined();
    });
    rt.method(g, u"drawArrays", 4, [self, attribsBacked, drawable](Runtime& r, const Value&, Args a) {
        double v[6];
        numbers(r, a, v);
        GlCanvas* c = self->glUse(v[0]);
        if (!c || !attribsBacked(*c)) return Value::undefined();
        if (I(1) < 0) return c->fail(GL_INVALID_VALUE), Value::undefined();
        if (!drawable(*c)) return Value::undefined();
        // (drawArraysInstanced: a fourth number, the instances.)
        if (a.size() > 4) gl.glDrawArraysInstanced(U(0), I(1), I(2), I(3));
        else gl.glDrawArrays(U(0), I(1), I(2));
        self->glDrew(*c);
        return Value::undefined();
    });
    rt.method(g, u"drawElements", 5, [self, attribsBacked, elementsBacked, drawable](Runtime& r, const Value&, Args a) {
        double v[6];
        numbers(r, a, v);
        GlCanvas* c = self->glUse(v[0]);
        const int64_t offset = toInt64(v[4]);
        if (!c || !attribsBacked(*c) || !elementsBacked(*c, offset, I(1), U(2)) || !drawable(*c)) return Value::undefined();
        const auto* at = reinterpret_cast<const void*>(static_cast<uintptr_t>(offset));
        if (a.size() > 5) gl.glDrawElementsInstanced(U(0), I(1), U(2), at, I(4));
        else gl.glDrawElements(U(0), I(1), U(2), at);
        self->glDrew(*c);
        return Value::undefined();
    });
    rt.method(g, u"vertexAttribPointer", 7, [self](Runtime& r, const Value&, Args a) {
        double v[7];
        numbers(r, a, v);
        GlCanvas* c = self->glUse(v[0]);
        if (!c) return Value::undefined();
        const int64_t offset = toInt64(v[6]);
        GLint buffer = 0;
        gl.glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &buffer);
        if (offset < 0 || I(4) < 0 || I(4) > 255) return c->fail(GL_INVALID_VALUE), Value::undefined();
        if (!buffer && offset != 0) return c->fail(GL_INVALID_OPERATION), Value::undefined();
        const int64_t each = U(2) == GL_BYTE || U(2) == GL_UNSIGNED_BYTE ? 1 : U(2) == GL_SHORT || U(2) == GL_UNSIGNED_SHORT ? 2 : U(2) == GL_FLOAT ? 4
                             : !c->webgl2 ? 0 : U(2) == GL_HALF_FLOAT ? 2
                             : U(2) == GL_INT || U(2) == GL_UNSIGNED_INT || U(2) == GL_INT_2_10_10_10_REV || U(2) == GL_UNSIGNED_INT_2_10_10_10_REV ? 4 : 0;
        if (!each) return c->fail(GL_INVALID_ENUM), Value::undefined();
        if (offset % each || I(4) % each) return c->fail(GL_INVALID_OPERATION), Value::undefined();
        gl.glVertexAttribPointer(U(0), I(1), U(2), B(3), I(4), reinterpret_cast<const void*>(static_cast<uintptr_t>(offset)));
        return Value::undefined();
    });

    // Creating: the new object's name (0 if none).
    const auto create = [&](const char16_t* name, GLuint (*make)()) {
        rt.method(g, name, 1, [self, make](Runtime& r, const Value&, Args a) {
            double v[1];
            numbers(r, a, v);
            return self->glUse(v[0]) ? Value::number(make()) : Value::number(0);
        });
    };
    create(u"createBuffer", [] { GLuint n = 0; gl.glGenBuffers(1, &n); return n; });
    create(u"createFramebuffer", [] { GLuint n = 0; gl.glGenFramebuffers(1, &n); return n; });
    create(u"createRenderbuffer", [] { GLuint n = 0; gl.glGenRenderbuffers(1, &n); return n; });
    create(u"createTexture", [] { GLuint n = 0; gl.glGenTextures(1, &n); return n; });
    create(u"createVertexArray", [] { GLuint n = 0; gl.glGenVertexArrays(1, &n); return n; });
    create(u"createProgram", [] { return gl.glCreateProgram(); });
    GL_FN("createShader", 1, {
        if (U(0) != GL_VERTEX_SHADER && U(0) != GL_FRAGMENT_SHADER) return c->fail(GL_INVALID_ENUM), Value::number(0);
        return Value::number(gl.glCreateShader(U(0)));
    });

    // Questions answered with a number.
    GL_FN("checkFramebufferStatus", 1, if (!c->webgl2 && U(0) != GL_FRAMEBUFFER) return c->fail(GL_INVALID_ENUM), Value::number(0); return Value::number(gl.glCheckFramebufferStatus(U(0))));
    GL_FN("isEnabled", 1, {
        if (!capability(*c, U(0))) return c->fail(GL_INVALID_ENUM), Value::boolean(false);
        return Value::boolean(gl.glIsEnabled(U(0)));
    });
    GL_FN("getBufferParameter", 2, {
        if (U(1) != GL_BUFFER_SIZE && U(1) != GL_BUFFER_USAGE) return c->fail(GL_INVALID_ENUM), Value::null();
        GLint n = 0;
        keepErrors(*c);
        gl.glGetBufferParameteriv(U(0), U(1), &n);
        return storageMade(*c) ? Value::number(n) : Value::null();
    });
    GL_FN("getRenderbufferParameter", 2, {
        if (U(1) == GL_RENDERBUFFER_SAMPLES && !c->webgl2) return c->fail(GL_INVALID_ENUM), Value::null();
        GLint n = 0;
        keepErrors(*c);
        gl.glGetRenderbufferParameteriv(U(0), U(1), &n);
        if (!storageMade(*c)) return Value::null();
        if (U(1) == GL_RENDERBUFFER_INTERNAL_FORMAT && n == GL_DEPTH24_STENCIL8 && !c->webgl2) n = GL_DEPTH_STENCIL;
        return Value::number(n);
    });
    GL_FN("getTexParameter", 2, {
        if (!textureParameter(*c, U(1), true)) return c->fail(GL_INVALID_ENUM), Value::null();
        if (!textureBound(*c, U(0))) return Value::null();
        keepErrors(*c);
        if (U(1) == GL_TEXTURE_MAX_ANISOTROPY_EXT) {
            GLfloat f = 0;
            gl.glGetTexParameterfv(U(0), U(1), &f);
            return Value::number(f);
        }
        GLint n = 0;
        gl.glGetTexParameteriv(U(0), U(1), &n);
        if (!storageMade(*c)) return Value::null();
        if (U(1) == GL_TEXTURE_IMMUTABLE_FORMAT) return Value::boolean(n != 0);
        return Value::number(n);
    });
    GL_FN("getFramebufferAttachmentParameter", 3, {
        GLenum at = U(1);
        const bool ours = !(U(0) == GL_READ_FRAMEBUFFER ? c->read_fbo : c->draw_fbo);
        if (!c->webgl2) {
            if (U(0) != GL_FRAMEBUFFER) return c->fail(GL_INVALID_ENUM), Value::null();
            if (ours) return c->fail(GL_INVALID_OPERATION), Value::null();
            if (at > GL_COLOR_ATTACHMENT0 && at <= GL_COLOR_ATTACHMENT15 && !c->on("WEBGL_draw_buffers")) return c->fail(GL_INVALID_ENUM), Value::null();
            if ((U(2) == 0x8210 && !c->on("EXT_sRGB")) ||
                (U(2) == 0x8211 && !c->on("EXT_color_buffer_half_float") && !c->on("WEBGL_color_buffer_float")) || (U(2) >= 0x8212 && U(2) <= 0x8217))
                return c->fail(GL_INVALID_ENUM), Value::null();
        } else if (ours) {
            // (The drawing buffer's parts, by the names its own have.)
            if (at != GL_BACK && at != GL_DEPTH && at != GL_STENCIL) return c->fail(GL_INVALID_ENUM), Value::null();
            const bool none = (at == GL_DEPTH && !c->depth) || (at == GL_STENCIL && !c->stencil);
            if (U(2) == GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE) return Value::number(none ? GL_NONE : GL_FRAMEBUFFER_DEFAULT);
            if (U(2) == GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME || none) return c->fail(GL_INVALID_ENUM), Value::null();
            at = at == GL_BACK ? GL_COLOR_ATTACHMENT0 : at == GL_DEPTH ? GL_DEPTH_ATTACHMENT : GL_STENCIL_ATTACHMENT;
        }
        GLint n = 0;
        keepErrors(*c);
        gl.glGetFramebufferAttachmentParameteriv(U(0), at, U(2), &n);
        return storageMade(*c) ? Value::number(n) : Value::null();
    });
    GL_FN("getProgramParameter", 2, {
        switch (U(1)) {
        case GL_LINK_STATUS:
            if (c->bad_programs.contains(U(0))) return Value::number(0);
            break;
        case GL_DELETE_STATUS: case GL_VALIDATE_STATUS: case GL_ATTACHED_SHADERS: case GL_ACTIVE_ATTRIBUTES: case GL_ACTIVE_UNIFORMS: break;
        case GL_ACTIVE_UNIFORM_BLOCKS: case GL_TRANSFORM_FEEDBACK_BUFFER_MODE: case GL_TRANSFORM_FEEDBACK_VARYINGS:
            if (c->webgl2) break;
            [[fallthrough]];
        default: return c->fail(GL_INVALID_ENUM), Value::null();
        }
        GLint n = 0;
        gl.glGetProgramiv(U(0), U(1), &n);
        return Value::number(n);
    });
    GL_FN("getShaderParameter", 2, {
        if (U(1) != GL_SHADER_TYPE && U(1) != GL_DELETE_STATUS && U(1) != GL_COMPILE_STATUS) return c->fail(GL_INVALID_ENUM), Value::null();
        GLint n = 0;
        gl.glGetShaderiv(U(0), U(1), &n);
        return Value::number(n);
    });
    GL_FN("getShaderPrecisionFormat", 2, {
        GLint range[2] = {0, 0}, precision = 0;
        keepErrors(*c);
        gl.glGetShaderPrecisionFormat(U(0), U(1), range, &precision);
        if (!storageMade(*c)) return Value::null();
        return Value::object(r.newArray({Value::number(range[0]), Value::number(range[1]), Value::number(precision)}));
    });
    GL_FN("getProgramInfoLog", 1, {
        GLint n = 0;
        gl.glGetProgramiv(U(0), GL_INFO_LOG_LENGTH, &n);
        std::string log(static_cast<size_t>(std::max(n, 1)), '\0');
        GLsizei got = 0;
        gl.glGetProgramInfoLog(U(0), static_cast<GLsizei>(log.size()), &got, log.data());
        log.resize(static_cast<size_t>(std::max(got, 0)));
        return Value::string(js::utf16(log));
    });
    GL_FN("getShaderInfoLog", 1, {
        GLint n = 0;
        gl.glGetShaderiv(U(0), GL_INFO_LOG_LENGTH, &n);
        std::string log(static_cast<size_t>(std::max(n, 1)), '\0');
        GLsizei got = 0;
        gl.glGetShaderInfoLog(U(0), static_cast<GLsizei>(log.size()), &got, log.data());
        log.resize(static_cast<size_t>(std::max(got, 0)));
        return Value::string(js::utf16(log));
    });
    // getActive(id, program, index, uniform): [name, size, type], or null.
    GL_FN("getActive", 3, {
        GLint count = 0, longest = 0;
        const bool uniform = v[3] != 0;
        gl.glGetProgramiv(U(0), uniform ? GL_ACTIVE_UNIFORMS : GL_ACTIVE_ATTRIBUTES, &count);
        gl.glGetProgramiv(U(0), uniform ? GL_ACTIVE_UNIFORM_MAX_LENGTH : GL_ACTIVE_ATTRIBUTE_MAX_LENGTH, &longest);
        if (I(1) < 0 || I(1) >= count) return c->fail(GL_INVALID_VALUE), Value::null();
        std::string name(static_cast<size_t>(std::max(longest, 1)), '\0');
        GLsizei got = 0;
        GLint size = 0;
        GLenum type = 0;
        (uniform ? gl.glGetActiveUniform : gl.glGetActiveAttrib)(U(0), U(1), static_cast<GLsizei>(name.size()), &got, &size, &type, name.data());
        name.resize(static_cast<size_t>(std::max(got, 0)));
        return Value::object(r.newArray({Value::string(js::utf16(name)), Value::number(size), Value::number(type)}));
    });
    // getUniform(id, program, location): its value as numbers (and its type, to shape them).
    GL_FN("getUniform", 2, {
        const GLuint program = U(0);
        const GLint location = I(1);
        GLint count = 0, longest = 0;
        gl.glGetProgramiv(program, GL_ACTIVE_UNIFORMS, &count);
        gl.glGetProgramiv(program, GL_ACTIVE_UNIFORM_MAX_LENGTH, &longest);
        GLenum type = 0;
        for (GLint i = 0; i < count && !type; ++i) {
            std::string name(static_cast<size_t>(std::max(longest, 1)), '\0');
            GLsizei got = 0;
            GLint size = 0;
            GLenum t = 0;
            gl.glGetActiveUniform(program, static_cast<GLuint>(i), static_cast<GLsizei>(name.size()), &got, &size, &t, name.data());
            name.resize(static_cast<size_t>(std::max(got, 0)));
            const std::string base = name.ends_with("[0]") ? name.substr(0, name.size() - 3) : name;
            for (GLint k = 0; k < size && !type; ++k)
                if (gl.glGetUniformLocation(program, (k ? base + "[" + std::to_string(k) + "]" : name).c_str()) == location) type = t;
        }
        if (!type) return c->fail(GL_INVALID_OPERATION), Value::null();
        int n = 1;
        bool ints = false;
        switch (type) {
        case GL_FLOAT_VEC2: n = 2; break;
        case GL_FLOAT_VEC3: n = 3; break;
        case GL_FLOAT_VEC4: case GL_FLOAT_MAT2: n = 4; break;
        case GL_FLOAT_MAT3: n = 9; break;
        case GL_FLOAT_MAT4: n = 16; break;
        case GL_INT: case GL_BOOL: case GL_SAMPLER_2D: case GL_SAMPLER_CUBE: case GL_SAMPLER_3D: case GL_SAMPLER_2D_SHADOW:
        case GL_SAMPLER_2D_ARRAY: case GL_UNSIGNED_INT: ints = true; break;
        case GL_INT_VEC2: case GL_BOOL_VEC2: case GL_UNSIGNED_INT_VEC2: ints = true, n = 2; break;
        case GL_INT_VEC3: case GL_BOOL_VEC3: case GL_UNSIGNED_INT_VEC3: ints = true, n = 3; break;
        case GL_INT_VEC4: case GL_BOOL_VEC4: case GL_UNSIGNED_INT_VEC4: ints = true, n = 4; break;
        default: break;
        }
        std::vector<Value> out;
        if (ints) {
            GLint iv[4] = {};
            gl.glGetUniformiv(program, location, iv);
            for (int k = 0; k < n; ++k) out.push_back(Value::number(iv[k]));
        } else {
            GLfloat fv[16] = {};
            gl.glGetUniformfv(program, location, fv);
            for (int k = 0; k < n; ++k) out.push_back(Value::number(fv[k]));
        }
        out.push_back(Value::number(type));
        return Value::object(r.newArray(std::move(out)));
    });
    // getVertexAttrib(id, index, pname): a number, or the current value's four.
    GL_FN("getVertexAttrib", 2, {
        if (U(1) == GL_CURRENT_VERTEX_ATTRIB) {
            if (c->webgl2 && r.toNumber(arg(a, 3)) > 0) {   // (as whole numbers: 1 signed, 2 not)
                GLint n[4] = {};
                keepErrors(*c);
                if (r.toNumber(arg(a, 3)) == 1) gl.glGetVertexAttribIiv(U(0), U(1), n);
                else gl.glGetVertexAttribIuiv(U(0), U(1), reinterpret_cast<GLuint*>(n));
                if (!storageMade(*c)) return Value::null();
                return Value::object(r.newArray({Value::number(n[0]), Value::number(n[1]), Value::number(n[2]), Value::number(n[3])}));
            }
            GLfloat f[4] = {};
            keepErrors(*c);
            gl.glGetVertexAttribfv(U(0), U(1), f);
            if (!storageMade(*c)) return Value::null();
            return Value::object(r.newArray({Value::number(f[0]), Value::number(f[1]), Value::number(f[2]), Value::number(f[3])}));
        }
        switch (U(1)) {
        case GL_VERTEX_ATTRIB_ARRAY_ENABLED: case GL_VERTEX_ATTRIB_ARRAY_SIZE: case GL_VERTEX_ATTRIB_ARRAY_STRIDE: case GL_VERTEX_ATTRIB_ARRAY_TYPE:
        case GL_VERTEX_ATTRIB_ARRAY_NORMALIZED: case GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING: case 0x8645: break;
        case GL_VERTEX_ATTRIB_ARRAY_DIVISOR:
            if (c->webgl2 || c->on("ANGLE_instanced_arrays")) break;
            return c->fail(GL_INVALID_ENUM), Value::null();
        case GL_VERTEX_ATTRIB_ARRAY_INTEGER:
            if (c->webgl2) break;
            [[fallthrough]];
        default: return c->fail(GL_INVALID_ENUM), Value::null();
        }
        keepErrors(*c);
        if (U(1) == 0x8645) {   // VERTEX_ATTRIB_ARRAY_POINTER: where in its buffer it starts
            void* at = nullptr;
            gl.glGetVertexAttribPointerv(U(0), U(1), &at);
            return storageMade(*c) ? Value::number(static_cast<double>(reinterpret_cast<uintptr_t>(at))) : Value::number(0);
        }
        GLint n = 0;
        gl.glGetVertexAttribiv(U(0), U(1), &n);
        return storageMade(*c) ? Value::number(n) : Value::null();
    });
    // getParameter(id, pname): a number, a boolean or an array of either (the prelude
    // makes typed arrays of them, and objects of the names).
    GL_FN("getParameter", 1, {
        const GLenum p = U(0);
        if (!parameter(*c, p)) return c->fail(GL_INVALID_ENUM), Value::null();
        switch (p) {
        case GL_DRAW_BUFFER0: case GL_READ_BUFFER: {   // (the drawing buffer's is BACK)
            GLint n = 0;
            gl.glGetIntegerv(p, &n);
            if (!(p == GL_READ_BUFFER ? c->read_fbo : c->draw_fbo) && n == GL_COLOR_ATTACHMENT0) n = GL_BACK;
            return Value::number(n);
        }
        case GL_MAX_ELEMENT_INDEX: case GL_MAX_SERVER_WAIT_TIMEOUT: case GL_MAX_COMBINED_FRAGMENT_UNIFORM_COMPONENTS:
        case GL_MAX_COMBINED_VERTEX_UNIFORM_COMPONENTS: case GL_MAX_UNIFORM_BLOCK_SIZE: case GL_STENCIL_VALUE_MASK: case GL_STENCIL_BACK_VALUE_MASK:
        case GL_STENCIL_WRITEMASK: case GL_STENCIL_BACK_WRITEMASK: {
            GLint n = 0;
            gl.glGetIntegerv(p, &n);
            return Value::number(static_cast<GLuint>(n));
        }
        case GL_DEPTH_BITS: case GL_STENCIL_BITS: {
            GLint n = 0;
            if (!c->draw_fbo && !(p == GL_DEPTH_BITS ? c->depth : c->stencil)) return Value::number(0);
            gl.glGetIntegerv(p, &n);
            return Value::number(n);
        }
        case GL_BLEND: case GL_CULL_FACE: case GL_DEPTH_TEST: case GL_DITHER: case GL_POLYGON_OFFSET_FILL:
        case GL_SAMPLE_ALPHA_TO_COVERAGE: case GL_SAMPLE_COVERAGE: case GL_SCISSOR_TEST: case GL_STENCIL_TEST:
        case GL_DEPTH_WRITEMASK: case GL_SAMPLE_COVERAGE_INVERT: case GL_RASTERIZER_DISCARD: case GL_TRANSFORM_FEEDBACK_ACTIVE:
        case GL_TRANSFORM_FEEDBACK_PAUSED: case GL_PRIMITIVE_RESTART_FIXED_INDEX: {
            GLboolean b = GL_FALSE;
            gl.glGetBooleanv(p, &b);
            return Value::boolean(b);
        }
        case GL_COLOR_WRITEMASK: {
            GLboolean b[4] = {};
            gl.glGetBooleanv(p, b);
            return Value::object(r.newArray({Value::boolean(b[0]), Value::boolean(b[1]), Value::boolean(b[2]), Value::boolean(b[3])}));
        }
        case GL_DEPTH_CLEAR_VALUE: case GL_LINE_WIDTH: case GL_POLYGON_OFFSET_FACTOR: case GL_POLYGON_OFFSET_UNITS:
        case GL_SAMPLE_COVERAGE_VALUE: case GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT: case GL_MAX_TEXTURE_LOD_BIAS: {
            GLfloat f = 0;
            gl.glGetFloatv(p, &f);
            return Value::number(f);
        }
        case GL_ALIASED_LINE_WIDTH_RANGE: case GL_ALIASED_POINT_SIZE_RANGE: case GL_DEPTH_RANGE:
        case GL_BLEND_COLOR: case GL_COLOR_CLEAR_VALUE: {
            GLfloat f[4] = {};
            gl.glGetFloatv(p, f);
            const int n = p == GL_BLEND_COLOR || p == GL_COLOR_CLEAR_VALUE ? 4 : 2;
            std::vector<Value> out;
            for (int k = 0; k < n; ++k) out.push_back(Value::number(f[k]));
            return Value::object(r.newArray(std::move(out)));
        }
        case GL_MAX_VIEWPORT_DIMS: case GL_SCISSOR_BOX: case GL_VIEWPORT: {
            GLint iv[4] = {};
            gl.glGetIntegerv(p, iv);
            const int n = p == GL_MAX_VIEWPORT_DIMS ? 2 : 4;
            std::vector<Value> out;
            for (int k = 0; k < n; ++k) out.push_back(Value::number(iv[k]));
            return Value::object(r.newArray(std::move(out)));
        }
        case GL_DRAW_FRAMEBUFFER_BINDING: return Value::number(c->draw_fbo);
        case GL_READ_FRAMEBUFFER_BINDING: return Value::number(c->read_fbo);
        case 0x9245: return Value::string(js::utf16(stringOf(reinterpret_cast<const GLchar*>(gl.glGetString(GL_VENDOR)))));     // UNMASKED_VENDOR_WEBGL
        case 0x9246: return Value::string(js::utf16(stringOf(reinterpret_cast<const GLchar*>(gl.glGetString(GL_RENDERER)))));   // UNMASKED_RENDERER_WEBGL
        default: {
            GLint n = 0;
            gl.glGetIntegerv(p, &n);
            return Value::number(n);
        }
        }
    });

    // Functions given a string as well.
    // compileShader(id, shader, source): as it was given, or not at all.
    rt.method(g, u"compileShader", 3, [self](Runtime& r, const Value&, Args a) {
        double v[2];
        numbers(r, a, v);
        const std::string source = js::utf8(r.toStringValue(arg(a, 2)));
        GlCanvas* c = self->glUse(v[0]);
        if (!c) return Value::undefined();
        std::string problem;
        std::string text = checkedSource(*c, source, problem);
        if (text.find("_not_enabled") == std::string::npos) text = source;   // (as it was written)
        if (!problem.empty()) text = "#error " + problem + "\n";
        const GLchar* at = text.c_str();
        const auto length = static_cast<GLint>(text.size());
        gl.glShaderSource(toUint(v[1]), 1, &at, &length);
        gl.glCompileShader(toUint(v[1]));
        return Value::undefined();
    });
    rt.method(g, u"bindAttribLocation", 4, [self](Runtime& r, const Value&, Args a) {
        double v[3];
        numbers(r, a, v);
        const std::string name = js::utf8(r.toStringValue(arg(a, 3)));
        GlCanvas* c = self->glUse(v[0]);
        if (!c) return Value::undefined();
        if (!nameOk(*c, name)) return c->fail(GL_INVALID_VALUE), Value::undefined();
        if (reservedName(name)) return c->fail(GL_INVALID_OPERATION), Value::undefined();
        gl.glBindAttribLocation(toUint(v[1]), toUint(v[2]), name.c_str());
        return Value::undefined();
    });
    const auto location = [&](const char16_t* js_name, bool uniform) {
        rt.method(g, js_name, 3, [self, uniform](Runtime& r, const Value&, Args a) {
            double v[2];
            numbers(r, a, v);
            const std::string name = js::utf8(r.toStringValue(arg(a, 2)));
            GlCanvas* c = self->glUse(v[0]);
            if (!c) return Value::number(-1);
            if (!nameOk(*c, name)) return c->fail(GL_INVALID_VALUE), Value::number(-1);
            if (c->bad_programs.contains(toUint(v[1]))) return c->fail(GL_INVALID_OPERATION), Value::number(-1);
            if (reservedName(name)) return Value::number(-1);
            // (An index no array has; the driver would take only its low bits.)
            // The index alone: "lights[0].direction" is a member's name after it.
            for (size_t open = name.find('['); open != std::string::npos; open = name.find('[', open + 1))
                if (const size_t close = name.find(']', open); close != std::string::npos && close - open > 10) return Value::number(-1);
            return Value::number(uniform ? gl.glGetUniformLocation(toUint(v[1]), name.c_str()) : gl.glGetAttribLocation(toUint(v[1]), name.c_str()));
        });
    };
    location(u"getUniformLocation", true);
    location(u"getAttribLocation", false);

    // Functions given an array of numbers.
    // uniformv(id, location, kind (1-4 floats, 11-14 ints), Float32Array|Int32Array)
    rt.method(g, u"uniformv", 4, [self](Runtime& r, const Value&, Args a) {
        double v[3];
        numbers(r, a, v);
        std::span<uint8_t> bytes;
        GlCanvas* c = self->glUse(v[0]);
        if (!c || !r.bufferSpan(arg(a, 3), bytes)) return Value::undefined();
        const int kind = toInt(v[2]);   // (21-24: unsigned)
        const int n = kind % 10;
        const size_t each = 4 * static_cast<size_t>(n);
        if (n < 1 || n > 4 || bytes.size() < each || bytes.size() % each) return c->fail(GL_INVALID_VALUE), Value::undefined();
        const GLint loc = toInt(v[1]);
        const auto count = static_cast<GLsizei>(bytes.size() / each);
        if (kind > 20) {
            const auto* p = reinterpret_cast<const GLuint*>(bytes.data());
            (n == 1 ? gl.glUniform1uiv : n == 2 ? gl.glUniform2uiv : n == 3 ? gl.glUniform3uiv : gl.glUniform4uiv)(loc, count, p);
        } else if (kind > 10) {
            const auto* p = reinterpret_cast<const GLint*>(bytes.data());
            (n == 1 ? gl.glUniform1iv : n == 2 ? gl.glUniform2iv : n == 3 ? gl.glUniform3iv : gl.glUniform4iv)(loc, count, p);
        } else {
            const auto* p = reinterpret_cast<const GLfloat*>(bytes.data());
            (n == 1 ? gl.glUniform1fv : n == 2 ? gl.glUniform2fv : n == 3 ? gl.glUniform3fv : gl.glUniform4fv)(loc, count, p);
        }
        return Value::undefined();
    });
    // uniformMatrix(id, location, columns×10 + rows (22-44), transpose, Float32Array)
    rt.method(g, u"uniformMatrix", 5, [self](Runtime& r, const Value&, Args a) {
        double v[4];
        numbers(r, a, v);
        std::span<uint8_t> bytes;
        GlCanvas* c = self->glUse(v[0]);
        if (!c || !r.bufferSpan(arg(a, 4), bytes)) return Value::undefined();
        const int code = toInt(v[2]), cols = code / 10, rows = code % 10;
        if (cols < 2 || cols > 4 || rows < 2 || rows > 4) return c->fail(GL_INVALID_VALUE), Value::undefined();
        const size_t each = 4 * static_cast<size_t>(cols) * static_cast<size_t>(rows);
        if (bytes.size() < each || bytes.size() % each) return c->fail(GL_INVALID_VALUE), Value::undefined();
        const auto* p = reinterpret_cast<const GLfloat*>(bytes.data());
        const auto count = static_cast<GLsizei>(bytes.size() / each);
        const GLboolean transpose = v[3] != 0;
        decltype(gl.glUniformMatrix2fv) set = nullptr;
        switch (code) {
        case 22: set = gl.glUniformMatrix2fv; break;
        case 33: set = gl.glUniformMatrix3fv; break;
        case 44: set = gl.glUniformMatrix4fv; break;
        case 23: set = gl.glUniformMatrix2x3fv; break;
        case 32: set = gl.glUniformMatrix3x2fv; break;
        case 24: set = gl.glUniformMatrix2x4fv; break;
        case 42: set = gl.glUniformMatrix4x2fv; break;
        case 34: set = gl.glUniformMatrix3x4fv; break;
        default: set = gl.glUniformMatrix4x3fv; break;
        }
        set(toInt(v[1]), count, transpose, p);
        return Value::undefined();
    });
    // vertexAttribv(id, index, n, Float32Array): its first n (1-4) numbers (the rest 0, 0, 1).
    rt.method(g, u"vertexAttribv", 4, [self](Runtime& r, const Value&, Args a) {
        double v[3];
        numbers(r, a, v);
        std::span<uint8_t> bytes;
        GlCanvas* c = self->glUse(v[0]);
        if (!c || !r.bufferSpan(arg(a, 3), bytes)) return Value::undefined();
        const auto n = static_cast<size_t>(std::clamp(toInt(v[2]), 1, 4));
        if (bytes.size() < 4 * n) return c->fail(GL_INVALID_VALUE), Value::undefined();
        GLfloat f[4] = {0, 0, 0, 1};
        std::memcpy(f, bytes.data(), 4 * n);
        gl.glVertexAttrib4f(toUint(v[1]), f[0], f[1], f[2], f[3]);
        return Value::undefined();
    });

    // Buffers: bufferData(id, target, size | data, usage); bufferSubData(id, target, offset, data).
    rt.method(g, u"bufferData", 4, [self](Runtime& r, const Value&, Args a) {
        double v[2];
        numbers(r, a, v);
        const double usage = r.toNumber(arg(a, 3));
        if (GlCanvas* c = self->glUse(v[0]); c && !c->webgl2 && usage != GL_STREAM_DRAW && usage != GL_STATIC_DRAW && usage != GL_DYNAMIC_DRAW)
            return c->fail(GL_INVALID_ENUM), Value::undefined();
        const Value data = arg(a, 2);
        double size = data.isObject() ? 0 : r.toNumber(data);
        std::span<uint8_t> bytes;
        GlCanvas* c = self->glUse(v[0]);
        if (!c) return Value::undefined();
        if (data.isObject()) {
            if (!r.bufferSpan(data, bytes)) return c->fail(GL_INVALID_VALUE), Value::undefined();
            gl.glBufferData(toUint(v[1]), static_cast<GLsizeiptr>(bytes.size()), bytes.data(), toUint(usage));
            return Value::undefined();
        }
        // A size: that many zeros (not what the driver had there).
        if (std::isnan(size)) size = 0;
        if (!std::isfinite(size) || size < 0 || size > 1024.0 * 1024 * 1024) return c->fail(GL_INVALID_VALUE), Value::undefined();
        const std::vector<uint8_t> zeros(static_cast<size_t>(size));
        gl.glBufferData(toUint(v[1]), static_cast<GLsizeiptr>(zeros.size()), zeros.data(), toUint(usage));
        return Value::undefined();
    });
    rt.method(g, u"bufferSubData", 4, [self](Runtime& r, const Value&, Args a) {
        double v[3];
        numbers(r, a, v);
        std::span<uint8_t> bytes;
        GlCanvas* c = self->glUse(v[0]);
        if (!c) return Value::undefined();
        const int64_t offset = toInt64(v[2]);
        if (!r.bufferSpan(arg(a, 3), bytes) || offset < 0) return c->fail(GL_INVALID_VALUE), Value::undefined();
        gl.glBufferSubData(toUint(v[1]), static_cast<GLintptr>(offset), static_cast<GLsizeiptr>(bytes.size()), bytes.data());
        return Value::undefined();
    });

    // Pixels from an array (or zeros, for none):
    //   texImage2D(id, target, level, internalformat, width, height, border, format, type, view | null)
    //   texSubImage2D(id, target, level, x, y, width, height, format, type, view)
    //   texImage3D(id, sub, target, level, internalformat, x, y, z, width, height, depth, border, format, type, view | null)
    const auto texFromArray = [self](GlCanvas& c, Runtime& r, const Value& data, bool sub, bool three_d, GLenum target, GLint level,
                                     GLint internalformat, GLint x, GLint y, GLint z, GLsizei w, GLsizei h, GLsizei d, GLint border,
                                     GLenum format, GLenum type) {
        (void)self;
        std::span<uint8_t> bytes;
        if (!textureBound(c, target) || !textureFormat(c, sub, target, level, internalformat, format, type)) return;
        const bool has_data = data.isObject();
        if (has_data && !r.bufferSpan(data, bytes)) return c.fail(GL_INVALID_VALUE);
        if (pixelBuffer(false)) return c.fail(GL_INVALID_OPERATION);   // (an offset into it is wanted then)
        if (sub && !has_data) return c.fail(GL_INVALID_VALUE);
        const Store store = storeOf(false);
        size_t row = 0;
        size_t need = imageBytes(w, h, d, format, type, store, three_d, &row);
        if (!need) return c.fail(w < 0 || h < 0 || d < 0 ? GL_INVALID_VALUE : GL_INVALID_ENUM);
        if (need == kNothing) need = 0;
        if (has_data && bytes.size() < need) return c.fail(GL_INVALID_OPERATION);
        std::vector<uint8_t> copy;
        const uint8_t* pixels = has_data ? bytes.data() : nullptr;
        const bool premultiply = has_data && need && c.premultiply && (format == GL_RGBA || format == GL_LUMINANCE_ALPHA);
        if (!has_data) {
            copy.assign(need, 0);   // zeros, not what the driver had there
            pixels = copy.data();
        } else if (need && (premultiply || (c.flip_y && !three_d && h > 1))) {
            copy.assign(bytes.begin(), bytes.begin() + static_cast<ptrdiff_t>(need));
            const size_t first = static_cast<size_t>(std::max(0, store.skip_rows)) * row +
                                 static_cast<size_t>(std::max(0, store.skip_pixels)) * pixelBytes(format, type);
            const size_t used = static_cast<size_t>(w) * pixelBytes(format, type);
            if (premultiply) {
                const size_t images = three_d ? static_cast<size_t>(std::max(0, store.skip_images)) : 0;
                const size_t image_rows = three_d && store.image_height > 0 ? static_cast<size_t>(store.image_height) : static_cast<size_t>(h);
                for (size_t k = 0; k < static_cast<size_t>(d); ++k)
                    for (size_t y0 = 0; y0 < static_cast<size_t>(h); ++y0)
                        premultiplyRow(copy.data() + first + ((images + k) * image_rows + y0) * row, static_cast<size_t>(w), format, type);
            }
            // Rows bottom up (as they're laid out, skips and all).
            std::vector<uint8_t> tmp(used);
            for (GLsizei k = 0; c.flip_y && !three_d && k < h / 2; ++k) {
                uint8_t* top = copy.data() + first + static_cast<size_t>(k) * row;
                uint8_t* bottom = copy.data() + first + static_cast<size_t>(h - 1 - k) * row;
                std::memcpy(tmp.data(), top, used);
                std::memcpy(top, bottom, used);
                std::memcpy(bottom, tmp.data(), used);
            }
            pixels = copy.data();
        }
        if (three_d) {
            if (sub) gl.glTexSubImage3D(target, level, x, y, z, w, h, d, format, type, pixels);
            else gl.glTexImage3D(target, level, internalformat, w, h, d, border, format, type, pixels);
        } else {
            if (sub) gl.glTexSubImage2D(target, level, x, y, w, h, format, type, pixels);
            else gl.glTexImage2D(target, level, internalformat, w, h, border, format, type, pixels);
        }
    };
    rt.method(g, u"texImage2D", 10, [self, texFromArray](Runtime& r, const Value&, Args a) {
        double v[9];
        numbers(r, a, v);
        if (GlCanvas* c = self->glUse(v[0]))
            texFromArray(*c, r, arg(a, 9), false, false, U(0), I(1), I(2), 0, 0, 0, I(3), I(4), 1, I(5), U(6), U(7));
        return Value::undefined();
    });
    rt.method(g, u"texSubImage2D", 10, [self, texFromArray](Runtime& r, const Value&, Args a) {
        double v[9];
        numbers(r, a, v);
        if (GlCanvas* c = self->glUse(v[0]))
            texFromArray(*c, r, arg(a, 9), true, false, U(0), I(1), 0, I(2), I(3), 0, I(4), I(5), 1, 0, U(6), U(7));
        return Value::undefined();
    });
    rt.method(g, u"texImage3D", 15, [self, texFromArray](Runtime& r, const Value&, Args a) {
        double v[14];
        numbers(r, a, v);
        if (GlCanvas* c = self->glUse(v[0]))
            texFromArray(*c, r, arg(a, 14), v[1] != 0, true, U(1), I(2), I(3), I(4), I(5), I(6), I(7), I(8), I(9), I(10), U(11), U(12));
        return Value::undefined();
    });
    // From a pixel unpack buffer, at an offset into it: texImageOffset(id, sub, target, level,
    // internalformat, width, height, depth, border, format, type, offset, x, y, z).
    GL_FN("texImageOffset", 14, {
        if (!pixelBuffer(false)) return c->fail(GL_INVALID_OPERATION), Value::undefined();
        const int64_t offset = toInt64(v[11]);
        if (offset < 0) return c->fail(GL_INVALID_VALUE), Value::undefined();
        const auto* at = reinterpret_cast<const void*>(static_cast<uintptr_t>(offset));
        const GLenum target = U(1);
        const bool three_d = target == GL_TEXTURE_3D || target == GL_TEXTURE_2D_ARRAY;
        if (v[1] != 0) {
            if (three_d) gl.glTexSubImage3D(target, I(2), I(11), I(12), I(13), I(4), I(5), I(6), U(8), U(9), at);
            else gl.glTexSubImage2D(target, I(2), I(11), I(12), I(4), I(5), U(8), U(9), at);
        } else {
            if (three_d) gl.glTexImage3D(target, I(2), I(3), I(4), I(5), I(6), I(7), U(8), U(9), at);
            else gl.glTexImage2D(target, I(2), I(3), I(4), I(5), I(7), U(8), U(9), at);
        }
    });
    // From a picture: texSource(id, sub, target, level, internalformat, x, y, format, type,
    // kind (0 an image's URL, 1 a canvas, 2 pixels), source, width, height, [z, w, h, d]): with
    // the last, a w×h part of it (at the unpack settings' skips) for each of d layers.
    rt.method(g, u"texSource", 17, [self](Runtime& r, const Value&, Args a) {
        double v[10];
        numbers(r, a, v);
        // (The part: z, width, height, depth; -1: all of it.)
        double part[4] = {0, -1, -1, 1};
        if (a.size() > 14)
            for (size_t k = 0; k < 4; ++k) part[k] = r.toNumber(arg(a, 13 + k));
        const int kind = toInt(v[9]);
        std::shared_ptr<const Raster> image;
        if (kind == 0) {
            const std::string url = js::utf8(r.toStringValue(arg(a, 10)));
            if (self->host.image_pixels) image = self->host.image_pixels(url);
        } else if (kind == 1) {
            if (Node* n = self->node(arg(a, 10)); n && n->isHtml("canvas")) image = self->canvasPixels(n);
        } else {
            const double w = r.toNumber(arg(a, 11)), h = r.toNumber(arg(a, 12));
            std::string bytes;
            if (r.bufferBytes(arg(a, 10), bytes) && w > 0 && h > 0 && w * h * 4 <= static_cast<double>(bytes.size())) {
                auto pixels = std::make_shared<Raster>();
                pixels->width = static_cast<uint32_t>(w);
                pixels->height = static_cast<uint32_t>(h);
                pixels->rgba.assign(bytes.begin(), bytes.begin() + static_cast<ptrdiff_t>(pixels->width * pixels->height * 4));
                image = std::move(pixels);
            }
        }
        GlCanvas* c = self->glUse(v[0]);
        if (!c || !image || image->empty()) return Value::undefined();
        if (image->tainted) return Value::null();
        GLenum format = toUint(v[7]), type = toUint(v[8]);
        GLint internalformat = toInt(v[4]);
        if (!textureBound(*c, toUint(v[2])) || !textureFormat(*c, v[1] != 0, toUint(v[2]), toInt(v[3]), internalformat, format, type)) return Value::undefined();
        if (pixelBuffer(false) || format == GL_RGB10_A2UI || internalformat == GL_RGB10_A2UI) return c->fail(GL_INVALID_OPERATION), Value::undefined();
        std::vector<uint8_t> pixels = converted(*image, format, type, c->premultiply, c->flip_y);
        if (pixels.empty()) return c->fail(GL_INVALID_ENUM), Value::undefined();
        auto w = static_cast<GLsizei>(image->width), h = static_cast<GLsizei>(image->height);
        GLsizei d = 1;
        const GLenum target = toUint(v[2]);
        const bool three_d = target == GL_TEXTURE_3D || target == GL_TEXTURE_2D_ARRAY;
        if (part[1] >= 0) {
            const int64_t iw = w, ih = h;
            w = toInt(part[1]), h = toInt(part[2]), d = three_d ? toInt(part[3]) : 1;
            const Store store = storeOf(false);
            const int64_t x0 = store.skip_pixels, rows = three_d && store.image_height > 0 ? store.image_height : h;
            const int64_t y0 = store.skip_rows + (three_d ? store.skip_images * rows : 0);
            if (w < 0 || h < 0 || d < 0) return c->fail(GL_INVALID_VALUE), Value::undefined();
            if (x0 + w > iw || (d > 0 && y0 + (d - 1) * rows + h > ih)) return c->fail(GL_INVALID_OPERATION), Value::undefined();
            if (x0 || y0 || w != iw || rows != h || d * h != ih) {
                const size_t bpp = pixelBytes(format, type), row = static_cast<size_t>(w) * bpp;
                std::vector<uint8_t> cut(row * static_cast<size_t>(h) * static_cast<size_t>(d));
                for (GLsizei k = 0; k < d; ++k)
                    for (GLsizei y = 0; y < h; ++y)
                        std::memcpy(cut.data() + (static_cast<size_t>(k) * static_cast<size_t>(h) + static_cast<size_t>(y)) * row,
                                    pixels.data() + (static_cast<size_t>((y0 + k * rows + y) * iw + x0)) * bpp, row);
                pixels = std::move(cut);
            }
        }
        const OwnTransfer own(false);
        const GLint level = toInt(v[3]);
        if (three_d) {
            if (v[1] != 0) gl.glTexSubImage3D(target, level, toInt(v[5]), toInt(v[6]), toInt(part[0]), w, h, d, format, type, pixels.data());
            else gl.glTexImage3D(target, level, internalformat, w, h, d, 0, format, type, pixels.data());
        } else {
            if (v[1] != 0) gl.glTexSubImage2D(target, level, toInt(v[5]), toInt(v[6]), w, h, format, type, pixels.data());
            else gl.glTexImage2D(target, level, internalformat, w, h, 0, format, type, pixels.data());
        }
        return Value::undefined();
    });
    // compressedTexImage2D(id, target, level, internalformat, width, height, border, view) and
    // compressedTexSubImage2D(id, target, level, x, y, width, height, format, view).
    rt.method(g, u"compressedTexImage2D", 8, [self](Runtime& r, const Value&, Args a) {
        double v[7];
        numbers(r, a, v);
        std::span<uint8_t> bytes;
        GlCanvas* c = self->glUse(v[0]);
        if (!c) return Value::undefined();
        // (Out of a pixel buffer: so many bytes, from an offset in it.)
        if (arg(a, 7).isNumber()) {
            const double size = r.toNumber(arg(a, 7)), from = r.toNumber(arg(a, 8));
            if (!compressedAllowed(*c, U(2))) return c->fail(GL_INVALID_ENUM), Value::undefined();
            if (!pixelBuffer(false)) return c->fail(GL_INVALID_OPERATION), Value::undefined();
            if (!(size >= 0 && size <= 0x7FFFFFFF) || !(from >= 0 && from <= 0x7FFFFFFF)) return c->fail(GL_INVALID_VALUE), Value::undefined();
            if (!textureBound(*c, U(0)) || !blocksWhole(*c, U(2), I(1), I(3), I(4))) return Value::undefined();
            gl.glCompressedTexImage2D(U(0), I(1), U(2), I(3), I(4), I(5), static_cast<GLsizei>(size), reinterpret_cast<const void*>(static_cast<uintptr_t>(from)));
            return Value::undefined();
        }
        if (!r.bufferSpan(arg(a, 7), bytes) || pixelBuffer(false)) return c->fail(GL_INVALID_OPERATION), Value::undefined();
        if (!compressedAllowed(*c, U(2))) return c->fail(GL_INVALID_ENUM), Value::undefined();
        if (!textureBound(*c, U(0)) || !blocksWhole(*c, U(2), I(1), I(3), I(4))) return Value::undefined();
        gl.glCompressedTexImage2D(U(0), I(1), U(2), I(3), I(4), I(5), static_cast<GLsizei>(bytes.size()), bytes.data());
        return Value::undefined();
    });
    rt.method(g, u"compressedTexSubImage2D", 9, [self](Runtime& r, const Value&, Args a) {
        double v[8];
        numbers(r, a, v);
        std::span<uint8_t> bytes;
        GlCanvas* c = self->glUse(v[0]);
        if (!c) return Value::undefined();
        // (Out of a pixel buffer: so many bytes, from an offset in it.)
        if (arg(a, 8).isNumber()) {
            const double size = r.toNumber(arg(a, 8)), from = r.toNumber(arg(a, 9));
            if (!compressedAllowed(*c, U(6))) return c->fail(GL_INVALID_ENUM), Value::undefined();
            if (!pixelBuffer(false)) return c->fail(GL_INVALID_OPERATION), Value::undefined();
            if (!(size >= 0 && size <= 0x7FFFFFFF) || !(from >= 0 && from <= 0x7FFFFFFF)) return c->fail(GL_INVALID_VALUE), Value::undefined();
            gl.glCompressedTexSubImage2D(U(0), I(1), I(2), I(3), I(4), I(5), U(6), static_cast<GLsizei>(size), reinterpret_cast<const void*>(static_cast<uintptr_t>(from)));
            return Value::undefined();
        }
        if (!r.bufferSpan(arg(a, 8), bytes) || pixelBuffer(false)) return c->fail(GL_INVALID_OPERATION), Value::undefined();
        if (!compressedAllowed(*c, U(6))) return c->fail(GL_INVALID_ENUM), Value::undefined();
        gl.glCompressedTexSubImage2D(U(0), I(1), I(2), I(3), I(4), I(5), U(6), static_cast<GLsizei>(bytes.size()), bytes.data());
        return Value::undefined();
    });
    // readPixels(id, x, y, width, height, format, type, view)
    rt.method(g, u"readPixels", 8, [self](Runtime& r, const Value&, Args a) {
        double v[7];
        numbers(r, a, v);
        std::span<uint8_t> bytes;
        GlCanvas* c = self->glUse(v[0]);
        if (!c) return Value::undefined();
        if (!r.bufferSpan(arg(a, 7), bytes)) return c->fail(GL_INVALID_VALUE), Value::undefined();
        const GLsizei w = I(2), h = I(3);
        const GLenum format = U(4), type = U(5);
        if (w < 0 || h < 0) return c->fail(GL_INVALID_VALUE), Value::undefined();
        if (pixelBuffer(true)) return c->fail(GL_INVALID_OPERATION), Value::undefined();
        const size_t need = imageBytes(w, h, 1, format, type, storeOf(true), false);
        if (!need) return c->fail(GL_INVALID_ENUM), Value::undefined();
        if (need != kNothing && bytes.size() < need) return c->fail(GL_INVALID_OPERATION), Value::undefined();
        if (need == kNothing && bytes.empty()) return Value::undefined();
        readingDefault(*c, [&] { gl.glReadPixels(I(0), I(1), w, h, format, type, bytes.data()); });
        return Value::undefined();
    });
    // Into a pixel pack buffer: readPixelsOffset(id, x, y, width, height, format, type, offset)
    GL_FN("readPixelsOffset", 7, {
        const int64_t offset = toInt64(v[7]);
        if (!pixelBuffer(true)) return c->fail(GL_INVALID_OPERATION), Value::undefined();
        if (offset < 0) return c->fail(GL_INVALID_VALUE), Value::undefined();
        readingDefault(*c, [&] { gl.glReadPixels(I(0), I(1), I(2), I(3), U(4), U(5), reinterpret_cast<void*>(static_cast<uintptr_t>(offset))); });
    });
    // compressedTexImage3D(id, target, level, format, w, h, d, border, view) and
    // compressedTexSubImage3D(id, target, level, x, y, z, w, h, d, format, view).
    rt.method(g, u"compressedTexImage3D", 9, [self](Runtime& r, const Value&, Args a) {
        double v[8];
        numbers(r, a, v);
        std::span<uint8_t> bytes;
        GlCanvas* c = self->glUse(v[0]);
        if (!c) return Value::undefined();
        // (Out of a pixel buffer: so many bytes, from an offset in it.)
        if (arg(a, 8).isNumber()) {
            const double size = r.toNumber(arg(a, 8)), from = r.toNumber(arg(a, 9));
            if (!compressedAllowed(*c, U(2))) return c->fail(GL_INVALID_ENUM), Value::undefined();
            if (!pixelBuffer(false)) return c->fail(GL_INVALID_OPERATION), Value::undefined();
            if (!(size >= 0 && size <= 0x7FFFFFFF) || !(from >= 0 && from <= 0x7FFFFFFF)) return c->fail(GL_INVALID_VALUE), Value::undefined();
            gl.glCompressedTexImage3D(U(0), I(1), U(2), I(3), I(4), I(5), I(6), static_cast<GLsizei>(size), reinterpret_cast<const void*>(static_cast<uintptr_t>(from)));
            return Value::undefined();
        }
        if (!r.bufferSpan(arg(a, 8), bytes) || pixelBuffer(false)) return c->fail(GL_INVALID_OPERATION), Value::undefined();
        if (!compressedAllowed(*c, U(2))) return c->fail(GL_INVALID_ENUM), Value::undefined();
        gl.glCompressedTexImage3D(U(0), I(1), U(2), I(3), I(4), I(5), I(6), static_cast<GLsizei>(bytes.size()), bytes.data());
        return Value::undefined();
    });
    rt.method(g, u"compressedTexSubImage3D", 11, [self](Runtime& r, const Value&, Args a) {
        double v[10];
        numbers(r, a, v);
        std::span<uint8_t> bytes;
        GlCanvas* c = self->glUse(v[0]);
        if (!c) return Value::undefined();
        // (Out of a pixel buffer: so many bytes, from an offset in it.)
        if (arg(a, 10).isNumber()) {
            const double size = r.toNumber(arg(a, 10)), from = r.toNumber(arg(a, 11));
            if (!compressedAllowed(*c, U(8))) return c->fail(GL_INVALID_ENUM), Value::undefined();
            if (!pixelBuffer(false)) return c->fail(GL_INVALID_OPERATION), Value::undefined();
            if (!(size >= 0 && size <= 0x7FFFFFFF) || !(from >= 0 && from <= 0x7FFFFFFF)) return c->fail(GL_INVALID_VALUE), Value::undefined();
            gl.glCompressedTexSubImage3D(U(0), I(1), I(2), I(3), I(4), I(5), I(6), I(7), U(8), static_cast<GLsizei>(size), reinterpret_cast<const void*>(static_cast<uintptr_t>(from)));
            return Value::undefined();
        }
        if (!r.bufferSpan(arg(a, 10), bytes) || pixelBuffer(false)) return c->fail(GL_INVALID_OPERATION), Value::undefined();
        if (!compressedAllowed(*c, U(8))) return c->fail(GL_INVALID_ENUM), Value::undefined();
        gl.glCompressedTexSubImage3D(U(0), I(1), I(2), I(3), I(4), I(5), I(6), I(7), U(8), static_cast<GLsizei>(bytes.size()), bytes.data());
        return Value::undefined();
    });

    // ── WebGL 2 ──

    // Buffers.
    GL_FN("copyBufferSubData", 5, {
        if (toInt64(v[3]) < 0 || toInt64(v[4]) < 0 || toInt64(v[5]) < 0) return c->fail(GL_INVALID_VALUE), Value::undefined();
        gl.glCopyBufferSubData(U(0), U(1), static_cast<GLintptr>(toInt64(v[3])), static_cast<GLintptr>(toInt64(v[4])), static_cast<GLsizeiptr>(toInt64(v[5])));
    });
    // getBufferSubData(id, target, offset, view): the buffer's bytes from offset into all of view.
    rt.method(g, u"getBufferSubData", 4, [self](Runtime& r, const Value&, Args a) {
        double v[3];
        numbers(r, a, v);
        std::span<uint8_t> bytes;
        GlCanvas* c = self->glUse(v[0]);
        if (!c) return Value::undefined();
        const int64_t offset = toInt64(v[2]);
        if (!r.bufferSpan(arg(a, 3), bytes) || offset < 0) return c->fail(GL_INVALID_VALUE), Value::undefined();
        if (bytes.empty()) return Value::undefined();
        void* mapped = gl.glMapBufferRange(toUint(v[1]), static_cast<GLintptr>(offset), static_cast<GLsizeiptr>(bytes.size()), GL_MAP_READ_BIT);
        if (!mapped) return Value::undefined();   // (out of its range: the driver said INVALID_VALUE)
        std::memcpy(bytes.data(), mapped, bytes.size());
        gl.glUnmapBuffer(toUint(v[1]));
        return Value::undefined();
    });
    GL_FN("bindBufferBase", 3, gl.glBindBufferBase(U(0), U(1), U(2)));
    GL_FN("bindBufferRange", 5, {
        if (toInt64(v[4]) < 0 || toInt64(v[5]) < 0) return c->fail(GL_INVALID_VALUE), Value::undefined();
        gl.glBindBufferRange(U(0), U(1), U(2), static_cast<GLintptr>(toInt64(v[4])), static_cast<GLsizeiptr>(toInt64(v[5])));
    });
    GL_FN("getIndexedParameter", 2, { GLint n = 0; gl.glGetIntegeri_v(U(0), U(1), &n); return Value::number(n); });

    // Framebuffers.
    GL_FN("blitFramebuffer", 10, {
        if (!c->draw_fbo || !c->read_fbo) freshen(*c);
        gl.glBlitFramebuffer(I(0), I(1), I(2), I(3), I(4), I(5), I(6), I(7), U(8), U(9));
        self->glDrew(*c);
    });
    GL_FN("framebufferTextureLayer", 5, {
        if (attachable(*c, U(0), U(1))) gl.glFramebufferTextureLayer(U(0), U(1), U(2), I(3), I(4));
    });
    GL_FN("readBuffer", 1, {
        // The drawing buffer's one colour buffer is BACK to the page.
        const GLenum src = U(0) == GL_BACK && !c->read_fbo ? GL_COLOR_ATTACHMENT0 : U(0);
        gl.glReadBuffer(src);
    });
    GL_FN("renderbufferStorageMultisample", 5, {
        const GLenum format = U(2) == GL_DEPTH_STENCIL ? GL_DEPTH24_STENCIL8 : U(2);
        keepErrors(*c);
        gl.glRenderbufferStorageMultisample(U(0), I(1), format, I(3), I(4));
        if (storageMade(*c) && I(3) > 0 && I(4) > 0) clearRenderbuffer(*c, format);
    });
    GL_FN("getInternalformatSamples", 2, {
        GLint n = 0;
        gl.glGetInternalformativ(U(0), U(1), GL_NUM_SAMPLE_COUNTS, 1, &n);
        std::vector<GLint> counts(static_cast<size_t>(std::clamp(n, 0, 32)));
        if (!counts.empty()) gl.glGetInternalformativ(U(0), U(1), GL_SAMPLES, static_cast<GLsizei>(counts.size()), counts.data());
        std::vector<Value> out;
        for (GLint k : counts) out.push_back(Value::number(k));
        return Value::object(r.newArray(std::move(out)));
    });
    // drawBuffers(id, Uint32Array): BACK, to the drawing buffer, is its colour attachment.
    rt.method(g, u"drawBuffers", 2, [self](Runtime& r, const Value&, Args a) {
        double v[1];
        numbers(r, a, v);
        std::span<uint8_t> bytes;
        GlCanvas* c = self->glUse(v[0]);
        if (!c || !r.bufferSpan(arg(a, 1), bytes)) return Value::undefined();
        std::vector<GLenum> list(bytes.size() / 4);
        std::memcpy(list.data(), bytes.data(), list.size() * 4);
        if (list.size() > 16) return c->fail(GL_INVALID_VALUE), Value::undefined();
        if (!c->draw_fbo)
            for (GLenum& e : list)
                if (e == GL_BACK) e = GL_COLOR_ATTACHMENT0;
        gl.glDrawBuffers(static_cast<GLsizei>(list.size()), list.data());
        return Value::undefined();
    });
    // clearBuffer(id, kind (0 f, 1 i, 2 ui), buffer, drawbuffer, view) and clearBufferfi.
    rt.method(g, u"clearBuffer", 5, [self](Runtime& r, const Value&, Args a) {
        double v[4];
        numbers(r, a, v);
        std::span<uint8_t> bytes;
        GlCanvas* c = self->glUse(v[0]);
        if (!c || !r.bufferSpan(arg(a, 4), bytes)) return Value::undefined();
        const GLenum buffer = toUint(v[2]);
        const size_t need = buffer == GL_COLOR ? 16 : 4;
        if (bytes.size() < need) return c->fail(GL_INVALID_VALUE), Value::undefined();
        const int kind = toInt(v[1]);
        if (!c->draw_fbo) freshen(*c);
        if (kind == 0) gl.glClearBufferfv(buffer, toInt(v[3]), reinterpret_cast<const GLfloat*>(bytes.data()));
        else if (kind == 1) gl.glClearBufferiv(buffer, toInt(v[3]), reinterpret_cast<const GLint*>(bytes.data()));
        else gl.glClearBufferuiv(buffer, toInt(v[3]), reinterpret_cast<const GLuint*>(bytes.data()));
        self->glDrew(*c);
        return Value::undefined();
    });
    GL_FN("clearBufferfi", 4, {
        if (!c->draw_fbo) freshen(*c);
        gl.glClearBufferfi(U(0), I(1), F(2), I(3));
        self->glDrew(*c);
    });

    // Textures.
    GL_FN("texStorage2D", 5, {
        if (compressedFormat(U(2)) && !compressedAllowed(*c, U(2))) return c->fail(GL_INVALID_ENUM), Value::undefined();
        keepErrors(*c);
        gl.glTexStorage2D(U(0), I(1), U(2), I(3), I(4));
        if (storageMade(*c)) clearTexture(*c, U(0), U(2), I(1), 1);
    });
    GL_FN("texStorage3D", 6, {
        if (compressedFormat(U(2)) && !compressedAllowed(*c, U(2))) return c->fail(GL_INVALID_ENUM), Value::undefined();
        keepErrors(*c);
        gl.glTexStorage3D(U(0), I(1), U(2), I(3), I(4), I(5));
        if (storageMade(*c)) clearTexture(*c, U(0), U(2), I(1), I(5));
    });
    GL_FN("copyTexSubImage3D", 9, readingDefault(*c, [&] { gl.glCopyTexSubImage3D(U(0), I(1), I(2), I(3), I(4), I(5), I(6), I(7), I(8)); }));

    // Programs.
    rt.method(g, u"getFragDataLocation", 3, [self](Runtime& r, const Value&, Args a) {
        double v[2];
        numbers(r, a, v);
        const std::string name = js::utf8(r.toStringValue(arg(a, 2)));
        if (!self->glUse(v[0])) return Value::number(-1);
        return Value::number(gl.glGetFragDataLocation(toUint(v[1]), name.c_str()));
    });
    GL_FN("uniform1ui", 2, gl.glUniform1ui(I(0), U(1)));
    GL_FN("uniform2ui", 3, gl.glUniform2ui(I(0), U(1), U(2)));
    GL_FN("uniform3ui", 4, gl.glUniform3ui(I(0), U(1), U(2), U(3)));
    GL_FN("uniform4ui", 5, gl.glUniform4ui(I(0), U(1), U(2), U(3), U(4)));
    GL_FN("vertexAttribI4i", 5, gl.glVertexAttribI4i(U(0), I(1), I(2), I(3), I(4)));
    GL_FN("vertexAttribI4ui", 5, gl.glVertexAttribI4ui(U(0), U(1), U(2), U(3), U(4)));
    rt.method(g, u"vertexAttribIPointer", 6, [self](Runtime& r, const Value&, Args a) {
        double v[6];
        numbers(r, a, v);
        GlCanvas* c = self->glUse(v[0]);
        if (!c) return Value::undefined();
        const int64_t offset = toInt64(v[5]);
        GLint buffer = 0;
        gl.glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &buffer);
        if (offset < 0 || I(3) < 0 || I(3) > 255) return c->fail(GL_INVALID_VALUE), Value::undefined();
        if (!buffer && offset != 0) return c->fail(GL_INVALID_OPERATION), Value::undefined();
        const int64_t each = U(2) == GL_BYTE || U(2) == GL_UNSIGNED_BYTE ? 1 : U(2) == GL_SHORT || U(2) == GL_UNSIGNED_SHORT ? 2
                             : U(2) == GL_INT || U(2) == GL_UNSIGNED_INT ? 4 : 0;
        if (!each) return c->fail(GL_INVALID_ENUM), Value::undefined();
        if (offset % each || I(3) % each) return c->fail(GL_INVALID_OPERATION), Value::undefined();
        gl.glVertexAttribIPointer(U(0), I(1), U(2), I(3), reinterpret_cast<const void*>(static_cast<uintptr_t>(offset)));
        return Value::undefined();
    });
    rt.method(g, u"drawRangeElements", 7, [self, attribsBacked, elementsBacked, drawable](Runtime& r, const Value&, Args a) {
        double v[7];
        numbers(r, a, v);
        GlCanvas* c = self->glUse(v[0]);
        const int64_t offset = toInt64(v[6]);
        if (!c || !attribsBacked(*c) || !elementsBacked(*c, offset, I(3), U(4)) || !drawable(*c)) return Value::undefined();
        gl.glDrawRangeElements(U(0), U(1), U(2), I(3), U(4), reinterpret_cast<const void*>(static_cast<uintptr_t>(offset)));
        self->glDrew(*c);
        return Value::undefined();
    });

    // Uniform blocks.
    rt.method(g, u"getUniformBlockIndex", 3, [self](Runtime& r, const Value&, Args a) {
        double v[2];
        numbers(r, a, v);
        const std::string name = js::utf8(r.toStringValue(arg(a, 2)));
        if (!self->glUse(v[0])) return Value::number(GL_INVALID_INDEX);
        return Value::number(gl.glGetUniformBlockIndex(toUint(v[1]), name.c_str()));
    });
    GL_FN("uniformBlockBinding", 3, gl.glUniformBlockBinding(U(0), U(1), U(2)));
    // getActiveUniformBlockParameter(id, program, index, pname): a number, or the indices.
    GL_FN("getActiveUniformBlockParameter", 3, {
        if (U(2) == GL_UNIFORM_BLOCK_ACTIVE_UNIFORM_INDICES) {
            GLint n = 0;
            gl.glGetActiveUniformBlockiv(U(0), U(1), GL_UNIFORM_BLOCK_ACTIVE_UNIFORMS, &n);
            std::vector<GLint> list(static_cast<size_t>(std::clamp(n, 0, 4096)));
            if (!list.empty()) gl.glGetActiveUniformBlockiv(U(0), U(1), U(2), list.data());
            std::vector<Value> out;
            for (GLint k : list) out.push_back(Value::number(k));
            return Value::object(r.newArray(std::move(out)));
        }
        GLint n = 0;
        gl.glGetActiveUniformBlockiv(U(0), U(1), U(2), &n);
        return Value::number(n);
    });
    GL_FN("getActiveUniformBlockName", 2, {
        GLint n = 0;
        gl.glGetActiveUniformBlockiv(U(0), U(1), GL_UNIFORM_BLOCK_NAME_LENGTH, &n);
        std::string name(static_cast<size_t>(std::clamp(n, 1, 4096)), '\0');
        GLsizei got = 0;
        gl.glGetActiveUniformBlockName(U(0), U(1), static_cast<GLsizei>(name.size()), &got, name.data());
        name.resize(static_cast<size_t>(std::max(got, 0)));
        return Value::string(js::utf16(name));
    });
    // getUniformIndices(id, program, [names]) and getActiveUniforms(id, program, Uint32Array, pname).
    rt.method(g, u"getUniformIndices", 3, [self](Runtime& r, const Value&, Args a) {
        double v[2];
        numbers(r, a, v);
        std::vector<std::string> names;
        if (arg(a, 2).isObject()) {
            const auto n = static_cast<size_t>(std::clamp(r.toNumber(r.get(arg(a, 2), u"length")), 0.0, 4096.0));
            for (size_t i = 0; i < n; ++i) names.push_back(js::utf8(r.toStringValue(r.get(arg(a, 2), PropertyKey(js::utf16(std::to_string(i)))))));
        }
        if (!self->glUse(v[0])) return Value::null();
        std::vector<const GLchar*> ptrs;
        for (const std::string& s : names) ptrs.push_back(s.c_str());
        std::vector<GLuint> out(names.size());
        if (!names.empty()) gl.glGetUniformIndices(toUint(v[1]), static_cast<GLsizei>(names.size()), ptrs.data(), out.data());
        std::vector<Value> list;
        for (GLuint k : out) list.push_back(Value::number(k));
        return Value::object(r.newArray(std::move(list)));
    });
    rt.method(g, u"getActiveUniforms", 4, [self](Runtime& r, const Value&, Args a) {
        double v[2];
        numbers(r, a, v);
        const GLenum pname = toUint(r.toNumber(arg(a, 3)));
        std::span<uint8_t> bytes;
        GlCanvas* c = self->glUse(v[0]);
        if (!c || !r.bufferSpan(arg(a, 2), bytes)) return Value::null();
        std::vector<GLuint> indices(bytes.size() / 4);
        std::memcpy(indices.data(), bytes.data(), indices.size() * 4);
        std::vector<GLint> out(indices.size());
        if (!indices.empty()) gl.glGetActiveUniformsiv(toUint(v[1]), static_cast<GLsizei>(indices.size()), indices.data(), pname, out.data());
        std::vector<Value> list;
        for (GLint k : out) list.push_back(Value::number(k));
        return Value::object(r.newArray(std::move(list)));
    });

    // Queries, samplers, transform feedback: names, as the other objects.
    create(u"createQuery", [] { GLuint n = 0; gl.glGenQueries(1, &n); return n; });
    create(u"createSampler", [] { GLuint n = 0; gl.glGenSamplers(1, &n); return n; });
    create(u"createTransformFeedback", [] { GLuint n = 0; gl.glGenTransformFeedbacks(1, &n); return n; });
    GL_FN("deleteQuery", 1, { const GLuint n = U(0); gl.glDeleteQueries(1, &n); });
    GL_FN("deleteSampler", 1, { const GLuint n = U(0); gl.glDeleteSamplers(1, &n); });
    GL_FN("deleteTransformFeedback", 1, { const GLuint n = U(0); gl.glDeleteTransformFeedbacks(1, &n); });
    GL_FN("beginQuery", 2, gl.glBeginQuery(U(0), U(1)));
    GL_FN("endQuery", 1, gl.glEndQuery(U(0)));
    GL_FN("getQuery", 2, { GLint n = 0; gl.glGetQueryiv(U(0), U(1), &n); return Value::number(n); });
    GL_FN("getQueryParameter", 2, { GLuint n = 0; gl.glGetQueryObjectuiv(U(0), U(1), &n); return Value::number(n); });
    GL_FN("bindSampler", 2, gl.glBindSampler(U(0), U(1)));
    GL_FN("samplerParameteri", 3, gl.glSamplerParameteri(U(0), U(1), I(2)));
    GL_FN("samplerParameterf", 3, gl.glSamplerParameterf(U(0), U(1), F(2)));
    GL_FN("getSamplerParameter", 2, {
        if (U(1) == GL_TEXTURE_MIN_LOD || U(1) == GL_TEXTURE_MAX_LOD) {
            GLfloat f = 0;
            gl.glGetSamplerParameterfv(U(0), U(1), &f);
            return Value::number(f);
        }
        GLint n = 0;
        gl.glGetSamplerParameteriv(U(0), U(1), &n);
        return Value::number(n);
    });
    GL_FN("bindTransformFeedback", 2, gl.glBindTransformFeedback(U(0), U(1)));
    GL_FN("beginTransformFeedback", 1, gl.glBeginTransformFeedback(U(0)));
    GL_FN("endTransformFeedback", 0, gl.glEndTransformFeedback());
    GL_FN("pauseTransformFeedback", 0, gl.glPauseTransformFeedback());
    GL_FN("resumeTransformFeedback", 0, gl.glResumeTransformFeedback());
    // transformFeedbackVaryings(id, program, [names], mode)
    rt.method(g, u"transformFeedbackVaryings", 4, [self](Runtime& r, const Value&, Args a) {
        double v[2];
        numbers(r, a, v);
        const GLenum mode = toUint(r.toNumber(arg(a, 3)));
        std::vector<std::string> names;
        if (arg(a, 2).isObject()) {
            const auto n = static_cast<size_t>(std::clamp(r.toNumber(r.get(arg(a, 2), u"length")), 0.0, 1024.0));
            for (size_t i = 0; i < n; ++i) names.push_back(js::utf8(r.toStringValue(r.get(arg(a, 2), PropertyKey(js::utf16(std::to_string(i)))))));
        }
        if (!self->glUse(v[0])) return Value::undefined();
        std::vector<const GLchar*> ptrs;
        for (const std::string& s : names) ptrs.push_back(s.c_str());
        gl.glTransformFeedbackVaryings(toUint(v[1]), static_cast<GLsizei>(ptrs.size()), ptrs.data(), mode);
        return Value::undefined();
    });
    GL_FN("getTransformFeedbackVarying", 2, {
        GLint longest = 0;
        gl.glGetProgramiv(U(0), GL_TRANSFORM_FEEDBACK_VARYING_MAX_LENGTH, &longest);
        std::string name(static_cast<size_t>(std::clamp(longest, 1, 4096)), '\0');
        GLsizei got = 0, size = 0;
        GLenum type = 0;
        gl.glGetTransformFeedbackVarying(U(0), U(1), static_cast<GLsizei>(name.size()), &got, &size, &type, name.data());
        if (!type) return Value::null();
        name.resize(static_cast<size_t>(std::max(got, 0)));
        return Value::object(r.newArray({Value::string(js::utf16(name)), Value::number(size), Value::number(type)}));
    });

    // Syncs: numbers of ours for the driver's pointers.
    GL_FN("fenceSync", 0, {
        GLsync s = gl.glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        if (!s) return Value::number(0);
        const int n = c->next_sync++;
        c->syncs[n] = s;
        return Value::number(n);
    });
    GL_FN("deleteSync", 1, {
        if (const auto it = c->syncs.find(I(0)); it != c->syncs.end()) {
            gl.glDeleteSync(it->second);
            c->syncs.erase(it);
        }
    });
    // clientWaitSync(id, sync, flags): never waits (MAX_CLIENT_WAIT_TIMEOUT_WEBGL is 0).
    GL_FN("clientWaitSync", 2, {
        const auto it = c->syncs.find(I(0));
        if (it == c->syncs.end()) return Value::number(GL_WAIT_FAILED);
        return Value::number(gl.glClientWaitSync(it->second, U(1) & GL_SYNC_FLUSH_COMMANDS_BIT, 0));
    });
    GL_FN("getSyncParameter", 2, {
        const auto it = c->syncs.find(I(0));
        if (it == c->syncs.end()) return Value::null();
        GLint n = 0;
        gl.glGetSynciv(it->second, U(1), 1, nullptr, &n);
        return Value::number(n);
    });

#undef GL_FN
#undef I
#undef U
#undef F
#undef B

    rt.put(rt.global(), u"__xwebGL", Value::object(g), js::kWritable | js::kConfigurable);
}

}  // namespace fbx::xweb
