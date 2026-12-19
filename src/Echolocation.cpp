// Echolocation - native mod for LeviLauncher (Minecraft Bedrock, Android arm64)
//
// The world goes black (your arm and the hotbar stay visible). Tap the scan button and white dots
// sweep outwards from the middle of the screen, showing the edges of what you are looking at.
//
// How it works (same trick as the GL effects in Random Jumpscare):
//   1. We hook eglSwapBuffers, so we run once per frame on the game's render thread.
//   2. The finished frame is copied into a texture.
//   3. A full-screen shader draws it back: black everywhere except the keep-areas, plus scan dots.
// No game functions or addresses are used, so this does not depend on one exact Minecraft build.
//
// Two round buttons are drawn at the right edge of the screen:
//   upper = ON/OFF for the black world      lower = SCAN
// Tune the look at the top of the shader (ARM_*, HOTBAR, EDGE_THR, DOT_ROWS).

#include <pl/Input.hpp>
#include <pl/Mod.hpp>
#include <pl/memory/Hook.hpp>

#include <dlfcn.h>

#include <atomic>
#include <chrono>
#include <cstdint>

namespace glfx {

using GLuint = unsigned int;
using GLint = int;
using GLenum = unsigned int;
using GLsizei = int;
using GLboolean = unsigned char;
using GLchar = char;

constexpr GLenum TEXTURE_2D = 0x0DE1, RGBA = 0x1908, UNSIGNED_BYTE = 0x1401, TEXTURE_MIN_FILTER = 0x2801,
                 TEXTURE_MAG_FILTER = 0x2800, LINEAR = 0x2601, TEXTURE_WRAP_S = 0x2802, TEXTURE_WRAP_T = 0x2803,
                 CLAMP_TO_EDGE = 0x812F, FRAMEBUFFER = 0x8D40, READ_FRAMEBUFFER = 0x8CA8, DRAW_FRAMEBUFFER = 0x8CA9,
                 DRAW_FRAMEBUFFER_BINDING = 0x8CA6, READ_FRAMEBUFFER_BINDING = 0x8CAA, VERTEX_SHADER = 0x8B31,
                 FRAGMENT_SHADER = 0x8B30, COMPILE_STATUS = 0x8B81, LINK_STATUS = 0x8B82, CURRENT_PROGRAM = 0x8B8D,
                 ACTIVE_TEXTURE = 0x84E0, TEXTURE0 = 0x84C0, TEXTURE_BINDING_2D = 0x8069, SAMPLER_BINDING = 0x8919,
                 VERTEX_ARRAY_BINDING = 0x85B5, VIEWPORT = 0x0BA2, COLOR_WRITEMASK = 0x0C23, TRIANGLES = 0x0004,
                 BLEND = 0x0BE2, DEPTH_TEST = 0x0B71, SCISSOR_TEST = 0x0C11, CULL_FACE = 0x0B44, STENCIL_TEST = 0x0B90,
                 SAMPLE_ALPHA_TO_COVERAGE = 0x809E;

struct Gl {
  void (*GetIntegerv)(GLenum, GLint *) = nullptr;
  void (*GetBooleanv)(GLenum, GLboolean *) = nullptr;
  GLboolean (*IsEnabled)(GLenum) = nullptr;
  void (*Enable)(GLenum) = nullptr;
  void (*Disable)(GLenum) = nullptr;
  void (*GenTextures)(GLsizei, GLuint *) = nullptr;
  void (*BindTexture)(GLenum, GLuint) = nullptr;
  void (*TexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *) = nullptr;
  void (*TexParameteri)(GLenum, GLenum, GLint) = nullptr;
  void (*CopyTexSubImage2D)(GLenum, GLint, GLint, GLint, GLint, GLint, GLsizei, GLsizei) = nullptr;
  void (*ActiveTexture)(GLenum) = nullptr;
  GLuint (*CreateShader)(GLenum) = nullptr;
  void (*ShaderSource)(GLuint, GLsizei, const GLchar *const *, const GLint *) = nullptr;
  void (*CompileShader)(GLuint) = nullptr;
  void (*GetShaderiv)(GLuint, GLenum, GLint *) = nullptr;
  GLuint (*CreateProgram)() = nullptr;
  void (*AttachShader)(GLuint, GLuint) = nullptr;
  void (*LinkProgram)(GLuint) = nullptr;
  void (*GetProgramiv)(GLuint, GLenum, GLint *) = nullptr;
  void (*UseProgram)(GLuint) = nullptr;
  GLint (*GetUniformLocation)(GLuint, const GLchar *) = nullptr;
  void (*Uniform1i)(GLint, GLint) = nullptr;
  void (*Uniform1f)(GLint, float) = nullptr;
  void (*Uniform2f)(GLint, float, float) = nullptr;
  void (*DeleteShader)(GLuint) = nullptr;
  void (*GenVertexArrays)(GLsizei, GLuint *) = nullptr;
  void (*BindVertexArray)(GLuint) = nullptr;
  void (*DrawArrays)(GLenum, GLint, GLsizei) = nullptr;
  void (*Viewport)(GLint, GLint, GLsizei, GLsizei) = nullptr;
  void (*BindFramebuffer)(GLenum, GLuint) = nullptr;
  void (*ColorMask)(GLboolean, GLboolean, GLboolean, GLboolean) = nullptr;
  GLenum (*GetError)() = nullptr;
  void (*BindSampler)(GLuint, GLuint) = nullptr;
};

// ---- shared state (render thread <-> touch thread)
inline std::atomic_bool gActive{false};   // the mod is enabled
inline std::atomic_bool gBroken{false};   // something failed: stop drawing for good
inline std::atomic_bool gDark{false};     // black world on/off (tap the upper button)
inline std::atomic<long long> gScanStartMs{0};  // when the last scan began (0 = none)
inline std::atomic_int gW{0}, gH{0};      // screen size in pixels (set by the render thread)
inline std::atomic_int gOwner{-1};        // finger that is holding one of our buttons

inline long long steadyMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() + 1;
}

// ---- button layout (pixels; y counted from the TOP, like touch events)
inline float btnR(int h) { return 0.055f * static_cast<float>(h); }
inline float btnX(int w) { return 0.935f * static_cast<float>(w); }
inline float togY(int h) { return 0.24f * static_cast<float>(h); }   // upper: ON/OFF
inline float scanY(int h) { return 0.40f * static_cast<float>(h); }  // lower: SCAN

// Seconds since the scan began, or -1 when no scan is running.
inline float scanTime() {
  const long long s = gScanStartMs.load();
  if (!s) return -1.f;
  const float t = static_cast<float>(steadyMs() - s) / 1000.f;
  return t > 3.0f ? -1.f : t;
}

// Returns true when the touch belongs to one of our buttons (the game then never sees it).
inline bool handleTouch(const pl::input::TouchEvent &e) {
  const int w = gW.load(), h = gH.load();
  if (!gActive.load() || gBroken.load() || w < 16 || h < 16) return false;
  const bool down = e.action == 0 || e.action == 5;               // ACTION_DOWN / ACTION_POINTER_DOWN
  const bool up = e.action == 1 || e.action == 6 || e.action == 3;  // UP / POINTER_UP / CANCEL
  auto inside = [&](float cy) {
    const float dx = e.x - btnX(w), dy = e.y - cy, r = btnR(h) * 1.25f;
    return dx * dx + dy * dy <= r * r;
  };
  if (down) {
    if (inside(scanY(h))) {
      gOwner = e.pointerId;
      gScanStartMs = steadyMs();
      return true;
    }
    if (inside(togY(h))) {
      gOwner = e.pointerId;
      gDark = !gDark.load();
      return true;
    }
    return false;
  }
  if (gOwner.load() == e.pointerId) {  // follow the same finger until it lifts
    if (up) gOwner = -1;
    return true;
  }
  return false;
}

// ---- shaders
constexpr const char *kVertex = R"GLSL(#version 300 es
out vec2 vUv;
void main() {
  vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
  vUv = p;
  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
})GLSL";

constexpr const char *kFragment = R"GLSL(#version 300 es
precision highp float;
uniform sampler2D uTex;   // the frame the game just drew
uniform vec2  uRes;       // screen size in pixels
uniform float uTime;      // seconds since the scan began, < 0 = no scan
uniform float uDark;      // 1 = black world
uniform vec2  uBtnScan;   // button centres in pixels (y from the bottom)
uniform vec2  uBtnTog;
uniform float uBtnR;      // button radius in pixels
in vec2 vUv;
out vec4 oColor;

// ---- tune these after the first test (uv: x 0..1 left->right, y 0..1 bottom->top) ----
const vec2  ARM_A = vec2(0.97, -0.05);              // arm: end at the bottom-right corner
const vec2  ARM_B = vec2(0.70, 0.40);               // arm: end near the hand
const float ARM_R = 0.13;                           // arm thickness (in screen heights)
const vec4  HOTBAR = vec4(0.27, 0.0, 0.73, 0.14);   // x0 y0 x1 y1 : area kept visible for the hotbar
const float EDGE_THR = 0.22;                        // lower = more dots on faint edges
const float DOT_ROWS = 40.0;                        // number of dot rows on the screen

float lum(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }

float hash21(vec2 p) {
  p = fract(p * vec2(123.34, 456.21));
  p += dot(p, p + 45.32);
  return fract(p.x * p.y);
}

float sdCapsule(vec2 p, vec2 a, vec2 b) {
  vec2 pa = p - a, ba = b - a;
  float h = clamp(dot(pa, ba) / dot(ba, ba), 0.0, 1.0);
  return length(pa - ba * h);
}

float rectMask(vec2 uv, vec4 r) {
  vec2 a = smoothstep(r.xy - 0.01, r.xy + 0.01, uv);
  vec2 b = 1.0 - smoothstep(r.zw - 0.01, r.zw + 0.01, uv);
  return a.x * a.y * b.x * b.y;
}

// Sobel edge strength around uv; `off` = how far (in pixels) the samples reach.
float edgeAt(vec2 uv, float off) {
  vec2 o = vec2(off) / uRes;
  float tl = lum(texture(uTex, uv + vec2(-o.x,  o.y)).rgb);
  float t  = lum(texture(uTex, uv + vec2( 0.0,  o.y)).rgb);
  float tr = lum(texture(uTex, uv + vec2( o.x,  o.y)).rgb);
  float l  = lum(texture(uTex, uv + vec2(-o.x,  0.0)).rgb);
  float r  = lum(texture(uTex, uv + vec2( o.x,  0.0)).rgb);
  float bl = lum(texture(uTex, uv + vec2(-o.x, -o.y)).rgb);
  float b  = lum(texture(uTex, uv + vec2( 0.0, -o.y)).rgb);
  float br = lum(texture(uTex, uv + vec2( o.x, -o.y)).rgb);
  float gx = (tr + 2.0 * r + br) - (tl + 2.0 * l + bl);
  float gy = (tl + 2.0 * t + tr) - (bl + 2.0 * b + br);
  return length(vec2(gx, gy));
}

float ring(vec2 p, vec2 c, float r) {
  float d = length(p - c);
  return (1.0 - smoothstep(r - 3.0, r - 1.0, d)) - (1.0 - smoothstep(r * 0.84 - 3.0, r * 0.84 - 1.0, d));
}

void main() {
  vec3 c = texture(uTex, vUv).rgb;
  vec3 col = c;
  vec2 fc = gl_FragCoord.xy;

  if (uDark > 0.5) {
    float aspect = uRes.x / uRes.y;
    vec2 p = vec2(vUv.x * aspect, vUv.y);
    float dArm = sdCapsule(p, vec2(ARM_A.x * aspect, ARM_A.y), vec2(ARM_B.x * aspect, ARM_B.y));
    float keep = 1.0 - smoothstep(ARM_R - 0.03, ARM_R + 0.03, dArm);
    keep = max(keep, rectMask(vUv, HOTBAR));

    float dots = 0.0;
    if (uTime >= 0.0) {
      float cell = uRes.y / DOT_ROWS;
      vec2 cid = floor(fc / cell);
      float h = hash21(cid);
      vec2 jit = vec2(hash21(cid + 7.1), hash21(cid + 3.7)) * 0.6 + 0.2;
      vec2 cpx = (cid + jit) * cell;                 // centre of this cell's dot
      float e = edgeAt(cpx / uRes, cell * 0.5);
      bool on = (e > EDGE_THR && h > 0.2) || h > 0.95;   // dots on edges, plus a few on flat surfaces
      if (on) {
        vec2 d = (cpx - 0.5 * uRes) / uRes.y;        // distance from the screen centre, in screen heights
        float behind = uTime * 0.9 - length(d);      // > 0 once the wave has passed this dot
        if (behind > 0.0) {
          float fade = exp(-behind * 1.6) * smoothstep(0.0, 0.04, behind) * (1.0 - smoothstep(1.8, 2.8, uTime));
          float rr = cell * (0.14 + 0.10 * h);
          dots = (1.0 - smoothstep(rr * 0.6, rr, length(fc - cpx))) * fade;
        }
      }
    }
    col = mix(vec3(dots), c, keep);
  }

  // the two round buttons: a dark disc, a white ring, and a dot inside
  float dS = length(fc - uBtnScan), dT = length(fc - uBtnTog);
  float disc = max(1.0 - smoothstep(uBtnR - 1.0, uBtnR + 1.0, dS), 1.0 - smoothstep(uBtnR - 1.0, uBtnR + 1.0, dT));
  col = mix(col, col * 0.3, disc * 0.8);
  float inner = 1.0 - smoothstep(uBtnR * 0.22, uBtnR * 0.22 + 2.0, dS);                 // scan: always a dot
  float innerT = uDark > 0.5 ? 1.0 - smoothstep(uBtnR * 0.22, uBtnR * 0.22 + 2.0, dT) : 0.0;  // toggle: dot only when ON
  float b = clamp(max(max(ring(fc, uBtnScan, uBtnR), ring(fc, uBtnTog, uBtnR)), max(inner, innerT)), 0.0, 1.0);
  col = mix(col, vec3(1.0), b * 0.9);

  oColor = vec4(col, 1.0);
})GLSL";

// ---- draws the effect over the finished frame; every GL state it touches is put back afterwards
class Renderer {
public:
  bool draw(const Gl &g, const void *context, int w, int h) {
    if (context != mContext) {  // new GL context (e.g. after the app was in the background): start fresh
      mContext = context;
      mProgram = mTexture = mVao = 0;
      mW = mH = 0;
    }
    if (!mProgram && !build(g)) return false;
    g.GetError();  // clear errors the game left behind, so we only see our own

    GLint prog = 0, vao = 0, activeTex = 0, tex0 = 0, sampler0 = 0, drawFb = 0, readFb = 0, vp[4] = {0, 0, 0, 0};
    GLboolean cm[4] = {1, 1, 1, 1};
    g.GetIntegerv(CURRENT_PROGRAM, &prog);
    g.GetIntegerv(VERTEX_ARRAY_BINDING, &vao);
    g.GetIntegerv(ACTIVE_TEXTURE, &activeTex);
    g.GetIntegerv(DRAW_FRAMEBUFFER_BINDING, &drawFb);
    g.GetIntegerv(READ_FRAMEBUFFER_BINDING, &readFb);
    g.GetIntegerv(VIEWPORT, vp);
    g.GetBooleanv(COLOR_WRITEMASK, cm);
    g.ActiveTexture(TEXTURE0);
    g.GetIntegerv(TEXTURE_BINDING_2D, &tex0);
    g.GetIntegerv(SAMPLER_BINDING, &sampler0);
    const GLboolean blend = g.IsEnabled(BLEND), depth = g.IsEnabled(DEPTH_TEST), scissor = g.IsEnabled(SCISSOR_TEST),
                    cull = g.IsEnabled(CULL_FACE), stencil = g.IsEnabled(STENCIL_TEST), a2c = g.IsEnabled(SAMPLE_ALPHA_TO_COVERAGE);

    g.Disable(BLEND); g.Disable(DEPTH_TEST); g.Disable(SCISSOR_TEST);
    g.Disable(CULL_FACE); g.Disable(STENCIL_TEST); g.Disable(SAMPLE_ALPHA_TO_COVERAGE);
    g.ColorMask(1, 1, 1, 1);
    g.BindFramebuffer(FRAMEBUFFER, 0);  // the picture that is about to be shown
    g.Viewport(0, 0, w, h);
    g.ActiveTexture(TEXTURE0);
    g.BindTexture(TEXTURE_2D, mTexture);
    g.BindSampler(0, 0);
    if (w != mW || h != mH) {
      g.TexImage2D(TEXTURE_2D, 0, static_cast<GLint>(RGBA), w, h, 0, RGBA, UNSIGNED_BYTE, nullptr);
      g.TexParameteri(TEXTURE_2D, TEXTURE_MIN_FILTER, static_cast<GLint>(LINEAR));
      g.TexParameteri(TEXTURE_2D, TEXTURE_MAG_FILTER, static_cast<GLint>(LINEAR));
      g.TexParameteri(TEXTURE_2D, TEXTURE_WRAP_S, static_cast<GLint>(CLAMP_TO_EDGE));
      g.TexParameteri(TEXTURE_2D, TEXTURE_WRAP_T, static_cast<GLint>(CLAMP_TO_EDGE));
      mW = w;
      mH = h;
    }
    g.CopyTexSubImage2D(TEXTURE_2D, 0, 0, 0, 0, 0, w, h);

    const float fw = static_cast<float>(w), fh = static_cast<float>(h);
    g.UseProgram(mProgram);
    g.Uniform1i(mUTex, 0);
    g.Uniform2f(mURes, fw, fh);
    g.Uniform1f(mUTime, scanTime());
    g.Uniform1f(mUDark, gDark.load() ? 1.f : 0.f);
    g.Uniform2f(mUBtnScan, btnX(w), fh - scanY(h));  // shader wants y from the bottom
    g.Uniform2f(mUBtnTog, btnX(w), fh - togY(h));
    g.Uniform1f(mUBtnR, btnR(h));
    g.BindVertexArray(mVao);
    g.DrawArrays(TRIANGLES, 0, 3);
    const GLenum err = g.GetError();

    // put everything back exactly as the game had it
    g.BindVertexArray(static_cast<GLuint>(vao));
    g.UseProgram(static_cast<GLuint>(prog));
    g.ActiveTexture(TEXTURE0);
    g.BindTexture(TEXTURE_2D, static_cast<GLuint>(tex0));
    g.BindSampler(0, static_cast<GLuint>(sampler0));
    g.ActiveTexture(static_cast<GLenum>(activeTex));
    g.BindFramebuffer(DRAW_FRAMEBUFFER, static_cast<GLuint>(drawFb));
    g.BindFramebuffer(READ_FRAMEBUFFER, static_cast<GLuint>(readFb));
    g.Viewport(vp[0], vp[1], vp[2], vp[3]);
    g.ColorMask(cm[0], cm[1], cm[2], cm[3]);
    auto restore = [&g](GLenum cap, GLboolean on) { if (on) g.Enable(cap); else g.Disable(cap); };
    restore(BLEND, blend); restore(DEPTH_TEST, depth); restore(SCISSOR_TEST, scissor);
    restore(CULL_FACE, cull); restore(STENCIL_TEST, stencil); restore(SAMPLE_ALPHA_TO_COVERAGE, a2c);

    if (err != 0) {
      if (++mErrors >= 3) return false;  // three bad frames in a row: give up
    } else {
      mErrors = 0;
    }
    return true;
  }

private:
  const void *mContext = nullptr;
  GLuint mProgram = 0, mTexture = 0, mVao = 0;
  GLint mUTex = -1, mURes = -1, mUTime = -1, mUDark = -1, mUBtnScan = -1, mUBtnTog = -1, mUBtnR = -1;
  int mW = 0, mH = 0, mErrors = 0;

  static GLuint compile(const Gl &g, GLenum type, const char *src) {
    const GLuint s = g.CreateShader(type);
    if (!s) return 0;
    g.ShaderSource(s, 1, &src, nullptr);
    g.CompileShader(s);
    GLint ok = 0;
    g.GetShaderiv(s, COMPILE_STATUS, &ok);
    if (!ok) { g.DeleteShader(s); return 0; }
    return s;
  }

  bool build(const Gl &g) {
    const GLuint vs = compile(g, VERTEX_SHADER, kVertex);
    const GLuint fs = compile(g, FRAGMENT_SHADER, kFragment);
    if (!vs || !fs) return false;
    const GLuint p = g.CreateProgram();
    if (!p) return false;
    g.AttachShader(p, vs);
    g.AttachShader(p, fs);
    g.LinkProgram(p);
    g.DeleteShader(vs);
    g.DeleteShader(fs);
    GLint ok = 0;
    g.GetProgramiv(p, LINK_STATUS, &ok);
    if (!ok) return false;
    mUTex = g.GetUniformLocation(p, "uTex");
    mURes = g.GetUniformLocation(p, "uRes");
    mUTime = g.GetUniformLocation(p, "uTime");
    mUDark = g.GetUniformLocation(p, "uDark");
    mUBtnScan = g.GetUniformLocation(p, "uBtnScan");
    mUBtnTog = g.GetUniformLocation(p, "uBtnTog");
    mUBtnR = g.GetUniformLocation(p, "uBtnR");
    g.GenTextures(1, &mTexture);
    g.GenVertexArrays(1, &mVao);
    if (!mTexture || !mVao) return false;
    mProgram = p;
    mW = mH = 0;
    return true;
  }
};

// ---- loading the real GL / EGL functions (no GL headers needed)
inline void *findSymbol(const char *name) {
  static void *libs[3] = {nullptr, nullptr, nullptr};
  static bool opened = false;
  if (!opened) {
    opened = true;
    libs[0] = dlopen("libGLESv3.so", RTLD_NOW);
    libs[1] = dlopen("libGLESv2.so", RTLD_NOW);
    libs[2] = dlopen("libEGL.so", RTLD_NOW);
  }
  for (void *h : libs)
    if (h)
      if (void *s = dlsym(h, name)) return s;
  return dlsym(RTLD_DEFAULT, name);
}

template <class F> inline bool load(F &fn, const char *name) {
  fn = reinterpret_cast<F>(findSymbol(name));
  return fn != nullptr;
}

inline bool loadGl(Gl &g) {
  return load(g.GetIntegerv, "glGetIntegerv") && load(g.GetBooleanv, "glGetBooleanv") && load(g.IsEnabled, "glIsEnabled") &&
         load(g.Enable, "glEnable") && load(g.Disable, "glDisable") && load(g.GenTextures, "glGenTextures") &&
         load(g.BindTexture, "glBindTexture") && load(g.TexImage2D, "glTexImage2D") && load(g.TexParameteri, "glTexParameteri") &&
         load(g.CopyTexSubImage2D, "glCopyTexSubImage2D") && load(g.ActiveTexture, "glActiveTexture") &&
         load(g.CreateShader, "glCreateShader") && load(g.ShaderSource, "glShaderSource") && load(g.CompileShader, "glCompileShader") &&
         load(g.GetShaderiv, "glGetShaderiv") && load(g.CreateProgram, "glCreateProgram") && load(g.AttachShader, "glAttachShader") &&
         load(g.LinkProgram, "glLinkProgram") && load(g.GetProgramiv, "glGetProgramiv") && load(g.UseProgram, "glUseProgram") &&
         load(g.GetUniformLocation, "glGetUniformLocation") && load(g.Uniform1i, "glUniform1i") && load(g.Uniform1f, "glUniform1f") &&
         load(g.Uniform2f, "glUniform2f") && load(g.DeleteShader, "glDeleteShader") && load(g.GenVertexArrays, "glGenVertexArrays") &&
         load(g.BindVertexArray, "glBindVertexArray") && load(g.DrawArrays, "glDrawArrays") && load(g.Viewport, "glViewport") &&
         load(g.BindFramebuffer, "glBindFramebuffer") && load(g.ColorMask, "glColorMask") && load(g.GetError, "glGetError") &&
         load(g.BindSampler, "glBindSampler");
}

using SwapFn = unsigned int (*)(void *, void *);
inline SwapFn gSwapOrig = nullptr;
inline Gl gGl;
inline bool gGlLoaded = false;
inline Renderer gRenderer;
inline void *(*gGetContext)() = nullptr;
inline unsigned int (*gQuerySurface)(void *, void *, int, int *) = nullptr;

// Replacement for eglSwapBuffers: runs on the game's render thread, once per frame.
inline unsigned int swapDetour(void *dpy, void *surface) {
  if (gActive.load() && !gBroken.load()) {
    if (!gGlLoaded) {
      gGlLoaded = loadGl(gGl) && load(gGetContext, "eglGetCurrentContext") && load(gQuerySurface, "eglQuerySurface");
      if (!gGlLoaded) gBroken = true;
    }
    if (gGlLoaded) {
      int w = 0, h = 0;
      const void *ctx = gGetContext();
      const bool sized = ctx && gQuerySurface(dpy, surface, 0x3057, &w) && gQuerySurface(dpy, surface, 0x3056, &h);  // EGL_WIDTH / EGL_HEIGHT
      if (sized && w >= 16 && h >= 16) {
        gW = w;
        gH = h;
        if (!gRenderer.draw(gGl, ctx, w, h)) gBroken = true;
      }
    }
  }
  return gSwapOrig ? gSwapOrig(dpy, surface) : 0;
}

}  // namespace glfx

namespace {

class EchoMod {
public:
  static EchoMod &instance() {
    static EchoMod mod;
    return mod;
  }

  EchoMod() : mSelf(*ll::mod::NativeMod::current()) {}
  [[nodiscard]] ll::mod::NativeMod &getSelf() const { return mSelf; }

  bool load() {
    getSelf().getLogger().info("Echolocation loaded");
    return true;
  }

  bool enable() {
    glfx::gActive = true;
    installSwapHook();
    if (!mInputHooked.exchange(true)) {
      pl::input::registerTouchCallback([](const pl::input::TouchEvent &e) { return glfx::handleTouch(e); });
    }
    return true;
  }

  bool disable() {
    glfx::gActive = false;  // the hook stays installed but just passes frames through
    return true;
  }

  bool unload() {
    glfx::gActive = false;
    return true;
  }

private:
  void installSwapHook() {
    if (mHookTried.exchange(true)) return;
    void *target = glfx::findSymbol("eglSwapBuffers");
    if (!target) {
      glfx::gBroken = true;
      getSelf().getLogger().warn("Echolocation: eglSwapBuffers not found");
      return;
    }
    const int rc = pl::memory::hook(reinterpret_cast<pl::memory::FuncPtr>(target),
                                    reinterpret_cast<pl::memory::FuncPtr>(&glfx::swapDetour),
                                    reinterpret_cast<pl::memory::FuncPtr *>(&glfx::gSwapOrig));
    if (rc != 0 || !glfx::gSwapOrig) {
      glfx::gBroken = true;
      getSelf().getLogger().warn("Echolocation: hook failed");
      return;
    }
    getSelf().getLogger().info("Echolocation: hook installed");
  }

  ll::mod::NativeMod &mSelf;
  std::atomic_bool mHookTried{false};
  std::atomic_bool mInputHooked{false};
};

}  // namespace

PL_REGISTER_MOD(EchoMod, EchoMod::instance())
