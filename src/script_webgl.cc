// WebGL: each canvas's context is an OpenGL ES 3 context of its own (EGL, no window),
// drawing into a framebuffer object the canvas's size; what it drew is read back when the
// page is painted. The context's JavaScript side (its objects, extensions, the checks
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

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <span>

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
    X(glGetUniformfv) X(glGetUniformiv) X(glGetUniformLocation) X(glGetVertexAttribfv) X(glGetVertexAttribiv)       \
    X(glHint) X(glIsEnabled) X(glLineWidth) X(glLinkProgram) X(glPixelStorei) X(glPolygonOffset) X(glReadPixels)    \
    X(glRenderbufferStorage) X(glRenderbufferStorageMultisample) X(glSampleCoverage) X(glScissor) X(glShaderSource) \
    X(glStencilFunc) X(glStencilFuncSeparate) X(glStencilMask) X(glStencilMaskSeparate) X(glStencilOp)             \
    X(glStencilOpSeparate) X(glTexImage2D) X(glTexParameterf) X(glTexParameteri) X(glTexSubImage2D) X(glUniform1f)  \
    X(glUniform2f) X(glUniform3f) X(glUniform4f) X(glUniform1i) X(glUniform2i) X(glUniform3i) X(glUniform4i)        \
    X(glUniform1fv) X(glUniform2fv) X(glUniform3fv) X(glUniform4fv) X(glUniform1iv) X(glUniform2iv) X(glUniform3iv) \
    X(glUniform4iv) X(glUniformMatrix2fv) X(glUniformMatrix3fv) X(glUniformMatrix4fv) X(glUseProgram)               \
    X(glValidateProgram) X(glVertexAttrib4f) X(glVertexAttribPointer) X(glViewport) X(glGenVertexArrays)            \
    X(glDeleteVertexArrays) X(glBindVertexArray) X(glDrawArraysInstanced) X(glDrawElementsInstanced)                \
    X(glVertexAttribDivisor) X(glBlitFramebuffer) X(glDrawBuffers) X(glReadBuffer)

struct Gl {
#define XWEB_GL_MEMBER(name) decltype(&::name) name = nullptr;
    XWEB_GL_FUNCTIONS(XWEB_GL_MEMBER)
#undef XWEB_GL_MEMBER
};

struct Egl {
    bool ready = false;
    EGLDisplay display = EGL_NO_DISPLAY;
    decltype(&::eglGetProcAddress) getProcAddress = nullptr;
    decltype(&::eglBindAPI) bindAPI = nullptr;
    decltype(&::eglCreateContext) createContext = nullptr;
    decltype(&::eglDestroyContext) destroyContext = nullptr;
    decltype(&::eglMakeCurrent) makeCurrent = nullptr;
    std::string extensions;   // the GL ones, spaces around each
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
    if (egl.display == EGL_NO_DISPLAY || !initialize(egl.display, &major, &minor)) return;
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
        egl.makeCurrent(egl.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        egl.ready = true;
    }
    egl.destroyContext(egl.display, probe);
}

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
    bool alpha = true, depth = true, stencil = false, antialias = true, premultiplied = true;
    int samples = 0;
    uint32_t width = 0, height = 0;
    GLuint fbo = 0, color = 0, depth_stencil = 0;   // the drawing buffer
    GLuint resolve_fbo = 0, resolve_color = 0;      // its single-sampled copy, when antialiased
    GLuint draw_fbo = 0, read_fbo = 0;              // the page's bound framebuffers; 0: the drawing buffer
    GLenum error = GL_NO_ERROR;                     // one of ours, given before the driver's
    bool flip_y = false, premultiply = false;
    GLint max_attribs = 16;
    bool drawn = true;                              // drawn on since it was last shown
    std::shared_ptr<const Raster> frame;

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

// The drawing buffer's framebuffers as the page sees them bound again (0 is ours).
void rebind(const GlCanvas& c) {
    gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, c.draw_fbo ? c.draw_fbo : c.fbo);
    gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, c.read_fbo ? c.read_fbo : c.fbo);
}

// The antialiased drawing buffer resolved into its single-sampled copy, ready to read.
void resolve(GlCanvas& c) {
    if (!c.samples) return;
    const GLboolean scissor = gl.glIsEnabled(GL_SCISSOR_TEST);
    if (scissor) gl.glDisable(GL_SCISSOR_TEST);
    gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, c.fbo);
    gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, c.resolve_fbo);
    const auto w = static_cast<GLint>(c.width), h = static_cast<GLint>(c.height);
    gl.glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    if (scissor) gl.glEnable(GL_SCISSOR_TEST);
    rebind(c);
}

// Something reading the page's read framebuffer: when that's the drawing buffer and it's
// antialiased, from its resolved copy.
template <typename F>
void readingDefault(GlCanvas& c, F&& read) {
    if (c.read_fbo || !c.samples) {
        read();
        return;
    }
    resolve(c);
    gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, c.resolve_fbo);
    read();
    gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, c.fbo);
}

// The drawing buffer made (again) at this size, cleared.
bool allocate(GlCanvas& c, uint32_t w, uint32_t h) {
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
        const GLuint fbos[] = {c.fbo, c.resolve_fbo};
        const GLuint rbs[] = {c.color, c.depth_stencil, c.resolve_color};
        gl.glDeleteFramebuffers(2, fbos);
        gl.glDeleteRenderbuffers(3, rbs);
        c.fbo = c.resolve_fbo = c.color = c.depth_stencil = c.resolve_color = 0;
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
    c.width = w;
    c.height = h;
    // Cleared, whatever the page has set its clearing to.
    gl.glBindFramebuffer(GL_FRAMEBUFFER, c.fbo);
    GLfloat clear_color[4];
    GLfloat clear_depth = 1;
    GLint clear_stencil = 0, stencil_mask = ~0, stencil_back_mask = ~0;
    GLboolean color_mask[4], depth_mask = GL_TRUE;
    gl.glGetFloatv(GL_COLOR_CLEAR_VALUE, clear_color);
    gl.glGetFloatv(GL_DEPTH_CLEAR_VALUE, &clear_depth);
    gl.glGetIntegerv(GL_STENCIL_CLEAR_VALUE, &clear_stencil);
    gl.glGetIntegerv(GL_STENCIL_WRITEMASK, &stencil_mask);
    gl.glGetIntegerv(GL_STENCIL_BACK_WRITEMASK, &stencil_back_mask);
    gl.glGetBooleanv(GL_COLOR_WRITEMASK, color_mask);
    gl.glGetBooleanv(GL_DEPTH_WRITEMASK, &depth_mask);
    const GLboolean scissor = gl.glIsEnabled(GL_SCISSOR_TEST);
    gl.glDisable(GL_SCISSOR_TEST);
    gl.glClearColor(0, 0, 0, 0);
    gl.glClearDepthf(1);
    gl.glClearStencil(0);
    gl.glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    gl.glDepthMask(GL_TRUE);
    gl.glStencilMask(~0u);
    gl.glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    gl.glClearColor(clear_color[0], clear_color[1], clear_color[2], clear_color[3]);
    gl.glClearDepthf(clear_depth);
    gl.glClearStencil(clear_stencil);
    gl.glColorMask(color_mask[0], color_mask[1], color_mask[2], color_mask[3]);
    gl.glDepthMask(depth_mask);
    gl.glStencilMaskSeparate(GL_FRONT, static_cast<GLuint>(stencil_mask));
    gl.glStencilMaskSeparate(GL_BACK, static_cast<GLuint>(stencil_back_mask));
    if (scissor) gl.glEnable(GL_SCISSOR_TEST);
    gl.glBindRenderbuffer(GL_RENDERBUFFER, static_cast<GLuint>(bound_rb));
    rebind(c);
    c.drawn = true;
    return complete;
}

// What the drawing buffer holds, as the page would be painted with it.
std::shared_ptr<const Raster> present(GlCanvas& c) {
    if (!c.drawn || !makeCurrent(c)) return c.frame;
    c.drawn = false;
    const size_t w = c.width, h = c.height;
    auto out = std::make_shared<Raster>();
    out->width = c.width;
    out->height = c.height;
    out->rgba.resize(w * h * 4);
    std::vector<uint8_t> px(w * h * 4);
    resolve(c);
    gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, c.samples ? c.resolve_fbo : c.fbo);
    GLint pack = 4;
    gl.glGetIntegerv(GL_PACK_ALIGNMENT, &pack);
    gl.glPixelStorei(GL_PACK_ALIGNMENT, 4);
    gl.glReadPixels(0, 0, static_cast<GLsizei>(w), static_cast<GLsizei>(h), GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    gl.glPixelStorei(GL_PACK_ALIGNMENT, pack);
    rebind(c);
    // Bottom row first there; and its colours premultiplied, when the page said they are.
    const bool unpremultiply = c.alpha && c.premultiplied;
    for (size_t y = 0; y < h; ++y) {
        const uint8_t* src = px.data() + (h - 1 - y) * w * 4;
        uint8_t* dst = out->rgba.data() + y * w * 4;
        if (!c.alpha) {
            for (size_t x = 0; x < w * 4; x += 4) {
                dst[x] = src[x], dst[x + 1] = src[x + 1], dst[x + 2] = src[x + 2], dst[x + 3] = 255;
            }
        } else if (!unpremultiply) {
            std::memcpy(dst, src, w * 4);
        } else {
            for (size_t x = 0; x < w * 4; x += 4) {
                const unsigned a = src[x + 3];
                if (a == 255 || a == 0) {
                    std::memcpy(dst + x, src + x, 4);
                    continue;
                }
                for (int k = 0; k < 3; ++k) dst[x + k] = static_cast<uint8_t>(std::min(255u, (src[x + k] * 255u + a / 2) / a));
                dst[x + 3] = static_cast<uint8_t>(a);
            }
        }
    }
    c.frame = std::move(out);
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

// Bytes w×h pixels take with rows aligned so: 0 if unknown or too many.
size_t imageBytes(GLsizei w, GLsizei h, GLenum format, GLenum type, GLint alignment, size_t* row_out = nullptr) {
    const size_t bpp = pixelBytes(format, type);
    if (!bpp || w < 0 || h < 0) return 0;
    if (w == 0 || h == 0) return 1;   // (nothing read; any array will do)
    const auto a = static_cast<size_t>(std::max(1, alignment));
    const size_t row = (static_cast<size_t>(w) * bpp + a - 1) / a * a;
    if (row_out) *row_out = row;
    const uint64_t total = static_cast<uint64_t>(row) * static_cast<uint64_t>(h - 1) + static_cast<uint64_t>(w) * bpp;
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
        for (size_t x = 0; x < w; ++x) {
            float px[4] = {row[x * 4] / 255.0f, row[x * 4 + 1] / 255.0f, row[x * 4 + 2] / 255.0f, row[x * 4 + 3] / 255.0f};
            if (premultiply) px[0] *= px[3], px[1] *= px[3], px[2] *= px[3];
            float ch[4];
            switch (format) {
            case GL_ALPHA: ch[0] = px[3]; break;
            case GL_LUMINANCE: case GL_RED: ch[0] = px[0]; break;
            case GL_LUMINANCE_ALPHA: ch[0] = px[0], ch[1] = px[3]; break;
            case GL_RG: ch[0] = px[0], ch[1] = px[1]; break;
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

void defineConstants(Runtime& rt, Object* target, const char* table) {
    std::string_view s(table);
    while (!s.empty()) {
        const size_t comma = s.find(',');
        const std::string_view item = s.substr(0, comma);
        s = comma == std::string_view::npos ? std::string_view() : s.substr(comma + 1);
        const size_t eq = item.find('=');
        if (eq == std::string_view::npos) continue;
        const double value = static_cast<double>(std::strtoul(std::string(item.substr(eq + 1)).c_str(), nullptr, 16));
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

std::string stringOf(const GLchar* s) { return s ? std::string(s) : std::string(); }

}  // namespace

GlCanvas* PageScript::Impl::glUse(double id) {
    const auto it = gl_contexts.find(static_cast<int>(id));
    if (it == gl_contexts.end() || !makeCurrent(*it->second)) return nullptr;
    return it->second.get();
}

// Something was drawn into the drawing buffer: the page is painted again.
void PageScript::Impl::glDrew(GlCanvas& c) {
    if (c.draw_fbo || c.drawn) return;
    c.drawn = true;
    if (const auto it = canvases.find(c.canvas); it != canvases.end()) ++it->second->version;
    dirty.set = true;
}

std::shared_ptr<const Raster> PageScript::Impl::glFrame(GlCanvas& c) { return present(c); }

void PageScript::Impl::glResize(GlCanvas& c, uint32_t w, uint32_t h) {
    if (!makeCurrent(c)) return;
    (void)allocate(c, w, h);
    if (const auto it = canvases.find(c.canvas); it != canvases.end()) ++it->second->version;
    dirty.set = true;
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
        if (!makeCurrent(*c)) return Value::number(0);
        if (c->antialias) {
            GLint max_samples = 0;
            gl.glGetIntegerv(GL_MAX_SAMPLES, &max_samples);
            c->samples = std::min(4, max_samples);
        }
        gl.glGetIntegerv(GL_MAX_VERTEX_ATTRIBS, &c->max_attribs);
        c->max_attribs = std::clamp(c->max_attribs, 1, 64);
        const auto [w, h] = canvasSize(canvas);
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
        return Value::number(c->id);
    });
    // lose(id): the context gone, as WEBGL_lose_context's loseContext() asks.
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
    rt.method(g, u"constants", 1, [](Runtime& r, const Value&, Args a) {
        if (arg(a, 0).isObject()) defineConstants(r, arg(a, 0).asObject(), kConstants1);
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
    GL_FN("blendEquation", 1, gl.glBlendEquation(U(0)));
    GL_FN("blendEquationSeparate", 2, gl.glBlendEquationSeparate(U(0), U(1)));
    GL_FN("blendFunc", 2, gl.glBlendFunc(U(0), U(1)));
    GL_FN("blendFuncSeparate", 4, gl.glBlendFuncSeparate(U(0), U(1), U(2), U(3)));
    GL_FN("clearColor", 4, gl.glClearColor(F(0), F(1), F(2), F(3)));
    GL_FN("clearDepth", 1, gl.glClearDepthf(F(0)));
    GL_FN("clearStencil", 1, gl.glClearStencil(I(0)));
    GL_FN("colorMask", 4, gl.glColorMask(B(0), B(1), B(2), B(3)));
    GL_FN("compileShader", 1, gl.glCompileShader(U(0)));
    GL_FN("cullFace", 1, gl.glCullFace(U(0)));
    GL_FN("depthFunc", 1, gl.glDepthFunc(U(0)));
    GL_FN("depthMask", 1, gl.glDepthMask(B(0)));
    GL_FN("depthRange", 2, gl.glDepthRangef(F(0), F(1)));
    GL_FN("disable", 1, gl.glDisable(U(0)));
    GL_FN("enable", 1, gl.glEnable(U(0)));
    GL_FN("disableVertexAttribArray", 1, gl.glDisableVertexAttribArray(U(0)));
    GL_FN("enableVertexAttribArray", 1, gl.glEnableVertexAttribArray(U(0)));
    GL_FN("finish", 0, gl.glFinish());
    GL_FN("flush", 0, gl.glFlush());
    GL_FN("framebufferRenderbuffer", 4, gl.glFramebufferRenderbuffer(U(0), U(1), U(2), U(3)));
    GL_FN("framebufferTexture2D", 5, gl.glFramebufferTexture2D(U(0), U(1), U(2), U(3), I(4)));
    GL_FN("frontFace", 1, gl.glFrontFace(U(0)));
    GL_FN("generateMipmap", 1, gl.glGenerateMipmap(U(0)));
    GL_FN("hint", 2, gl.glHint(U(0), U(1)));
    GL_FN("lineWidth", 1, gl.glLineWidth(F(0)));
    GL_FN("linkProgram", 1, gl.glLinkProgram(U(0)));
    GL_FN("polygonOffset", 2, gl.glPolygonOffset(F(0), F(1)));
    GL_FN("renderbufferStorage", 4, {
        // WebGL's DEPTH_STENCIL is a sized format here.
        const GLenum format = U(1) == GL_DEPTH_STENCIL ? GL_DEPTH24_STENCIL8 : U(1);
        gl.glRenderbufferStorage(U(0), format, I(2), I(3));
    });
    GL_FN("sampleCoverage", 2, gl.glSampleCoverage(F(0), B(1)));
    GL_FN("scissor", 4, gl.glScissor(I(0), I(1), I(2), I(3)));
    GL_FN("stencilFunc", 3, gl.glStencilFunc(U(0), I(1), U(2)));
    GL_FN("stencilFuncSeparate", 4, gl.glStencilFuncSeparate(U(0), U(1), I(2), U(3)));
    GL_FN("stencilMask", 1, gl.glStencilMask(U(0)));
    GL_FN("stencilMaskSeparate", 2, gl.glStencilMaskSeparate(U(0), U(1)));
    GL_FN("stencilOp", 3, gl.glStencilOp(U(0), U(1), U(2)));
    GL_FN("stencilOpSeparate", 4, gl.glStencilOpSeparate(U(0), U(1), U(2), U(3)));
    GL_FN("texParameterf", 3, gl.glTexParameterf(U(0), U(1), F(2)));
    GL_FN("texParameteri", 3, gl.glTexParameteri(U(0), U(1), I(2)));
    GL_FN("uniform1f", 2, gl.glUniform1f(I(0), F(1)));
    GL_FN("uniform2f", 3, gl.glUniform2f(I(0), F(1), F(2)));
    GL_FN("uniform3f", 4, gl.glUniform3f(I(0), F(1), F(2), F(3)));
    GL_FN("uniform4f", 5, gl.glUniform4f(I(0), F(1), F(2), F(3), F(4)));
    GL_FN("uniform1i", 2, gl.glUniform1i(I(0), I(1)));
    GL_FN("uniform2i", 3, gl.glUniform2i(I(0), I(1), I(2)));
    GL_FN("uniform3i", 4, gl.glUniform3i(I(0), I(1), I(2), I(3)));
    GL_FN("uniform4i", 5, gl.glUniform4i(I(0), I(1), I(2), I(3), I(4)));
    GL_FN("useProgram", 1, gl.glUseProgram(U(0)));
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
    GL_FN("deleteProgram", 1, gl.glDeleteProgram(U(0)));
    GL_FN("deleteRenderbuffer", 1, { const GLuint n = U(0); gl.glDeleteRenderbuffers(1, &n); });
    GL_FN("deleteShader", 1, gl.glDeleteShader(U(0)));
    GL_FN("deleteTexture", 1, { const GLuint n = U(0); gl.glDeleteTextures(1, &n); });
    GL_FN("deleteVertexArray", 1, { const GLuint n = U(0); gl.glDeleteVertexArrays(1, &n); });
    GL_FN("copyTexImage2D", 8, readingDefault(*c, [&] { gl.glCopyTexImage2D(U(0), I(1), U(2), I(3), I(4), I(5), I(6), I(7)); }));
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
        default: c->fail(GL_INVALID_ENUM); break;
        }
    });

    // Draws: each attribute the program may read has a buffer, or nothing is drawn.
    const auto attribsBacked = [](GlCanvas& c) {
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
    const auto elementsBacked = [](GlCanvas& c, int64_t offset) {
        GLint buffer = 0;
        gl.glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &buffer);
        if (!buffer) c.fail(GL_INVALID_OPERATION);
        else if (offset < 0) c.fail(GL_INVALID_VALUE);
        return buffer && offset >= 0;
    };
    rt.method(g, u"clear", 2, [self](Runtime& r, const Value&, Args a) {
        double v[2];
        numbers(r, a, v);
        GlCanvas* c = self->glUse(v[0]);
        if (!c) return Value::undefined();
        gl.glClear(U(0));
        self->glDrew(*c);
        return Value::undefined();
    });
    rt.method(g, u"drawArrays", 4, [self, attribsBacked](Runtime& r, const Value&, Args a) {
        double v[6];
        numbers(r, a, v);
        GlCanvas* c = self->glUse(v[0]);
        if (!c || !attribsBacked(*c)) return Value::undefined();
        // (drawArraysInstanced: a fourth number, the instances.)
        if (a.size() > 4) gl.glDrawArraysInstanced(U(0), I(1), I(2), I(3));
        else gl.glDrawArrays(U(0), I(1), I(2));
        self->glDrew(*c);
        return Value::undefined();
    });
    rt.method(g, u"drawElements", 5, [self, attribsBacked, elementsBacked](Runtime& r, const Value&, Args a) {
        double v[6];
        numbers(r, a, v);
        GlCanvas* c = self->glUse(v[0]);
        const int64_t offset = toInt64(v[4]);
        if (!c || !attribsBacked(*c) || !elementsBacked(*c, offset)) return Value::undefined();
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
    GL_FN("createShader", 1, return Value::number(gl.glCreateShader(U(0))));

    // Questions answered with a number.
    GL_FN("checkFramebufferStatus", 1, return Value::number(gl.glCheckFramebufferStatus(U(0))));
    GL_FN("isEnabled", 1, return Value::boolean(gl.glIsEnabled(U(0))));
    GL_FN("getBufferParameter", 2, { GLint n = 0; gl.glGetBufferParameteriv(U(0), U(1), &n); return Value::number(n); });
    GL_FN("getRenderbufferParameter", 2, { GLint n = 0; gl.glGetRenderbufferParameteriv(U(0), U(1), &n); return Value::number(n); });
    GL_FN("getTexParameter", 2, {
        if (U(1) == GL_TEXTURE_MAX_ANISOTROPY_EXT) {
            GLfloat f = 0;
            gl.glGetTexParameterfv(U(0), U(1), &f);
            return Value::number(f);
        }
        GLint n = 0;
        gl.glGetTexParameteriv(U(0), U(1), &n);
        return Value::number(n);
    });
    GL_FN("getFramebufferAttachmentParameter", 3, {
        GLint n = 0;
        gl.glGetFramebufferAttachmentParameteriv(U(0), U(1), U(2), &n);
        return Value::number(n);
    });
    GL_FN("getProgramParameter", 2, { GLint n = 0; gl.glGetProgramiv(U(0), U(1), &n); return Value::number(n); });
    GL_FN("getShaderParameter", 2, { GLint n = 0; gl.glGetShaderiv(U(0), U(1), &n); return Value::number(n); });
    GL_FN("getShaderPrecisionFormat", 2, {
        GLint range[2] = {0, 0}, precision = 0;
        gl.glGetShaderPrecisionFormat(U(0), U(1), range, &precision);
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
            GLfloat f[4] = {};
            gl.glGetVertexAttribfv(U(0), U(1), f);
            return Value::object(r.newArray({Value::number(f[0]), Value::number(f[1]), Value::number(f[2]), Value::number(f[3])}));
        }
        GLint n = 0;
        gl.glGetVertexAttribiv(U(0), U(1), &n);
        return Value::number(n);
    });
    // getParameter(id, pname): a number, a boolean or an array of either (the prelude
    // makes typed arrays of them, and objects of the names).
    GL_FN("getParameter", 1, {
        const GLenum p = U(0);
        switch (p) {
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
    rt.method(g, u"shaderSource", 3, [self](Runtime& r, const Value&, Args a) {
        double v[2];
        numbers(r, a, v);
        const std::string source = js::utf8(r.toStringValue(arg(a, 2)));
        if (!self->glUse(v[0])) return Value::undefined();
        const GLchar* text = source.c_str();
        const auto length = static_cast<GLint>(source.size());
        gl.glShaderSource(toUint(v[1]), 1, &text, &length);
        return Value::undefined();
    });
    rt.method(g, u"bindAttribLocation", 4, [self](Runtime& r, const Value&, Args a) {
        double v[3];
        numbers(r, a, v);
        const std::string name = js::utf8(r.toStringValue(arg(a, 3)));
        GlCanvas* c = self->glUse(v[0]);
        if (!c) return Value::undefined();
        if (name.size() > 256) return c->fail(GL_INVALID_VALUE), Value::undefined();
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
            if (name.size() > 256) return c->fail(GL_INVALID_VALUE), Value::number(-1);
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
        const int kind = toInt(v[2]);
        const int n = kind % 10;
        const size_t each = 4 * static_cast<size_t>(n);
        if (n < 1 || n > 4 || bytes.size() < each || bytes.size() % each) return c->fail(GL_INVALID_VALUE), Value::undefined();
        const GLint loc = toInt(v[1]);
        const auto count = static_cast<GLsizei>(bytes.size() / each);
        if (kind > 10) {
            const auto* p = reinterpret_cast<const GLint*>(bytes.data());
            (n == 1 ? gl.glUniform1iv : n == 2 ? gl.glUniform2iv : n == 3 ? gl.glUniform3iv : gl.glUniform4iv)(loc, count, p);
        } else {
            const auto* p = reinterpret_cast<const GLfloat*>(bytes.data());
            (n == 1 ? gl.glUniform1fv : n == 2 ? gl.glUniform2fv : n == 3 ? gl.glUniform3fv : gl.glUniform4fv)(loc, count, p);
        }
        return Value::undefined();
    });
    // uniformMatrix(id, location, n (2-4), transpose, Float32Array)
    rt.method(g, u"uniformMatrix", 5, [self](Runtime& r, const Value&, Args a) {
        double v[4];
        numbers(r, a, v);
        std::span<uint8_t> bytes;
        GlCanvas* c = self->glUse(v[0]);
        if (!c || !r.bufferSpan(arg(a, 4), bytes)) return Value::undefined();
        const int n = toInt(v[2]);
        const size_t each = 4 * static_cast<size_t>(n) * static_cast<size_t>(n);
        if (n < 2 || n > 4 || bytes.size() < each || bytes.size() % each) return c->fail(GL_INVALID_VALUE), Value::undefined();
        const auto* p = reinterpret_cast<const GLfloat*>(bytes.data());
        const auto count = static_cast<GLsizei>(bytes.size() / each);
        const GLboolean transpose = v[3] != 0;
        (n == 2 ? gl.glUniformMatrix2fv : n == 3 ? gl.glUniformMatrix3fv : gl.glUniformMatrix4fv)(toInt(v[1]), count, transpose, p);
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

    // Pixels from an array: texImage2D(id, target, level, internalformat, width, height,
    // border, format, type, view | null) and texSubImage2D(id, target, level, x, y, width,
    // height, format, type, view).
    const auto texFromArray = [self](Runtime& r, Args a, bool sub) {
        double v[9];
        numbers(r, a, v);
        std::span<uint8_t> bytes;
        GlCanvas* c = self->glUse(v[0]);
        if (!c) return;
        const Value data = arg(a, 9);
        const bool has_data = data.isObject();
        if (has_data && !r.bufferSpan(data, bytes)) return c->fail(GL_INVALID_VALUE);
        const GLenum target = U(0), format = U(6), type = U(7);
        const GLint level = I(1);
        const GLsizei w = I(sub ? 4 : 3), h = I(sub ? 5 : 4);
        GLint alignment = 4;
        gl.glGetIntegerv(GL_UNPACK_ALIGNMENT, &alignment);
        size_t row = 0;
        const size_t need = imageBytes(w, h, format, type, alignment, &row);
        if (!need) return c->fail(w < 0 || h < 0 ? GL_INVALID_VALUE : GL_INVALID_ENUM);
        if (sub && !has_data) return c->fail(GL_INVALID_VALUE);
        if (has_data && bytes.size() < need) return c->fail(GL_INVALID_OPERATION);
        std::vector<uint8_t> copy;
        const uint8_t* pixels = has_data ? bytes.data() : nullptr;
        if (!has_data) {
            copy.assign(need, 0);   // zeros, not what the driver had there
            pixels = copy.data();
        } else if (c->flip_y && h > 1) {
            copy.assign(bytes.begin(), bytes.begin() + static_cast<ptrdiff_t>(need));
            const size_t used = static_cast<size_t>(w) * pixelBytes(format, type);
            std::vector<uint8_t> tmp(used);
            for (GLsizei y = 0; y < h / 2; ++y) {
                uint8_t* top = copy.data() + static_cast<size_t>(y) * row;
                uint8_t* bottom = copy.data() + static_cast<size_t>(h - 1 - y) * row;
                std::memcpy(tmp.data(), top, used);
                std::memcpy(top, bottom, used);
                std::memcpy(bottom, tmp.data(), used);
            }
            pixels = copy.data();
        }
        if (sub) gl.glTexSubImage2D(target, level, I(2), I(3), w, h, format, type, pixels);
        else gl.glTexImage2D(target, level, I(2), w, h, I(5), format, type, pixels);
    };
    rt.method(g, u"texImage2D", 10, [texFromArray](Runtime& r, const Value&, Args a) {
        texFromArray(r, a, false);
        return Value::undefined();
    });
    rt.method(g, u"texSubImage2D", 10, [texFromArray](Runtime& r, const Value&, Args a) {
        texFromArray(r, a, true);
        return Value::undefined();
    });
    // From a picture: texSource(id, sub, target, level, internalformat, x, y, format, type,
    // kind (0 an image's URL, 1 a canvas, 2 pixels), source, width, height).
    rt.method(g, u"texSource", 13, [self](Runtime& r, const Value&, Args a) {
        double v[10];
        numbers(r, a, v);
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
        const GLenum format = toUint(v[7]), type = toUint(v[8]);
        const std::vector<uint8_t> pixels = converted(*image, format, type, c->premultiply, c->flip_y);
        if (pixels.empty()) return c->fail(GL_INVALID_ENUM), Value::undefined();
        GLint alignment = 4;
        gl.glGetIntegerv(GL_UNPACK_ALIGNMENT, &alignment);
        gl.glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        const auto w = static_cast<GLsizei>(image->width), h = static_cast<GLsizei>(image->height);
        if (v[1] != 0) gl.glTexSubImage2D(toUint(v[2]), toInt(v[3]), toInt(v[5]), toInt(v[6]), w, h, format, type, pixels.data());
        else gl.glTexImage2D(toUint(v[2]), toInt(v[3]), toInt(v[4]), w, h, 0, format, type, pixels.data());
        gl.glPixelStorei(GL_UNPACK_ALIGNMENT, alignment);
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
        if (!r.bufferSpan(arg(a, 7), bytes)) return c->fail(GL_INVALID_VALUE), Value::undefined();
        gl.glCompressedTexImage2D(U(0), I(1), U(2), I(3), I(4), I(5), static_cast<GLsizei>(bytes.size()), bytes.data());
        return Value::undefined();
    });
    rt.method(g, u"compressedTexSubImage2D", 9, [self](Runtime& r, const Value&, Args a) {
        double v[8];
        numbers(r, a, v);
        std::span<uint8_t> bytes;
        GlCanvas* c = self->glUse(v[0]);
        if (!c) return Value::undefined();
        if (!r.bufferSpan(arg(a, 8), bytes)) return c->fail(GL_INVALID_VALUE), Value::undefined();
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
        GLint alignment = 4;
        gl.glGetIntegerv(GL_PACK_ALIGNMENT, &alignment);
        const size_t need = imageBytes(w, h, format, type, alignment);
        if (!need) return c->fail(GL_INVALID_ENUM), Value::undefined();
        if (bytes.size() < need) return c->fail(GL_INVALID_OPERATION), Value::undefined();
        readingDefault(*c, [&] { gl.glReadPixels(I(0), I(1), w, h, format, type, bytes.data()); });
        return Value::undefined();
    });

#undef GL_FN
#undef I
#undef U
#undef F
#undef B

    rt.put(rt.global(), u"__xwebGL", Value::object(g), js::kWritable | js::kConfigurable);
}

}  // namespace fbx::xweb
