#pragma once
// Around a call into the OpenXR runtime that makes or first uses GL objects in the page's context (xrCreateSwapchain,
// the first acquire / release / xrEndFrame of each swapchain image): the Quest runtime binds the images to set them
// up and leaves TEXTURE_2D on the active unit bound to 0, behind the page's back.
// three binds its PBR DFG lookup texture on unit 0 once and never again (its state cache believes it is still
// there), so every MeshStandard / MeshPhysical material sampled zero: black faces, cyan specular. The guard saves the
// texture bindings of every unit, the active unit, the samplers and the buffer / framebuffer / renderbuffer /
// program / VAO bindings, and puts back whatever changed. Only while a swapchain is new
// (OpenXrDevice::bindGuardFrames_); after that only the active unit (a dozen queries a frame). Include after the GLES 3 headers.
#include "core/log.h"
#include <cstdio>
namespace host {
struct BindingGuard {
  static constexpr GLenum kTargets[4] = {GL_TEXTURE_2D, GL_TEXTURE_CUBE_MAP, GL_TEXTURE_3D, GL_TEXTURE_2D_ARRAY};
  static constexpr GLenum kBindings[4] = {GL_TEXTURE_BINDING_2D, GL_TEXTURE_BINDING_CUBE_MAP, GL_TEXTURE_BINDING_3D, GL_TEXTURE_BINDING_2D_ARRAY};
  static constexpr int kMaxUnits = 32;
  const char* what; int* changedOut;
  GLint active = GL_TEXTURE0, first = 0, units = 0, tex[kMaxUnits][4] = {}, sampler[kMaxUnits] = {};
  GLint array = 0, unpack = 0, pack = 0, drawFb = 0, readFb = 0, rb = 0, program = 0, vao = 0;
  // all = false: only the active unit's textures and sampler, and the other bindings (the steady per-frame check: the
  // runtime binds on whatever unit is active).
  explicit BindingGuard(const char* w, int* changed = nullptr, bool all = true) : what(w), changedOut(changed) {
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
    if (all) { glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &units); if (units > kMaxUnits) units = kMaxUnits; if (units < 0) units = 0; }
    else { first = active - GL_TEXTURE0; units = first + 1; if (first < 0 || units > kMaxUnits) first = units = 0; }
    for (GLint u = first; u < units; ++u) {
      glActiveTexture(GL_TEXTURE0 + u);
      for (int t = 0; t < 4; ++t) glGetIntegerv(kBindings[t], &tex[u][t]);
      glGetIntegerv(GL_SAMPLER_BINDING, &sampler[u]);
    }
    glActiveTexture((GLenum)active);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &array); glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &unpack); glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &pack);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &drawFb); glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &readFb); glGetIntegerv(GL_RENDERBUFFER_BINDING, &rb);
    glGetIntegerv(GL_CURRENT_PROGRAM, &program); glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
  }
  ~BindingGuard() {
    int changed = 0; char why[160] = ""; size_t wn = 0;
    auto note = [&](const char* k, int u, GLint was, GLint now) { if (wn < sizeof why - 24) wn += (size_t)snprintf(why + wn, sizeof why - wn, " %s%d:%d->%d", k, u, (int)was, (int)now); };
    GLint a = 0; glGetIntegerv(GL_ACTIVE_TEXTURE, &a); if (a != active) { note("active", 0, active - GL_TEXTURE0, a - GL_TEXTURE0); ++changed; }
    for (GLint u = first; u < units; ++u) {
      glActiveTexture(GL_TEXTURE0 + u);
      for (int t = 0; t < 4; ++t) { GLint now = 0; glGetIntegerv(kBindings[t], &now); if (now != tex[u][t]) { note(t == 0 ? "tex2d" : t == 1 ? "cube" : t == 2 ? "tex3d" : "array", u, tex[u][t], now); glBindTexture(kTargets[t], (GLuint)tex[u][t]); ++changed; } }
      GLint s = 0; glGetIntegerv(GL_SAMPLER_BINDING, &s); if (s != sampler[u]) { note("sampler", u, sampler[u], s); glBindSampler((GLuint)u, (GLuint)sampler[u]); ++changed; }
    }
    glActiveTexture((GLenum)active);
    auto put = [&](GLenum q, GLint was, auto bind) { GLint now = 0; glGetIntegerv(q, &now); if (now != was) { note("pname", (int)q, was, now); bind((GLuint)was); ++changed; } };
    put(GL_ARRAY_BUFFER_BINDING, array, [](GLuint n) { glBindBuffer(GL_ARRAY_BUFFER, n); });
    put(GL_PIXEL_UNPACK_BUFFER_BINDING, unpack, [](GLuint n) { glBindBuffer(GL_PIXEL_UNPACK_BUFFER, n); });
    put(GL_PIXEL_PACK_BUFFER_BINDING, pack, [](GLuint n) { glBindBuffer(GL_PIXEL_PACK_BUFFER, n); });
    put(GL_DRAW_FRAMEBUFFER_BINDING, drawFb, [](GLuint n) { glBindFramebuffer(GL_DRAW_FRAMEBUFFER, n); });
    put(GL_READ_FRAMEBUFFER_BINDING, readFb, [](GLuint n) { glBindFramebuffer(GL_READ_FRAMEBUFFER, n); });
    put(GL_RENDERBUFFER_BINDING, rb, [](GLuint n) { glBindRenderbuffer(GL_RENDERBUFFER, n); });
    put(GL_CURRENT_PROGRAM, program, [](GLuint n) { glUseProgram(n); });
    put(GL_VERTEX_ARRAY_BINDING, vao, [](GLuint n) { glBindVertexArray(n); });
    static int logged = 0;  // the first ones tell what the runtime does; a runtime that kept doing it would flood the log
    if (changed && ++logged <= 40) HOST_LOGI("%s: put back %d GL binding(s) the XR runtime changed:%s", what, changed, why);
    if (changedOut) *changedOut += changed;
  }
  BindingGuard(const BindingGuard&) = delete; BindingGuard& operator=(const BindingGuard&) = delete;
};
}  // namespace host
