#include "PictureSettings.h"

#include "Preference.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>

extern "C" {
#include "ygl.h"
}

const std::array<PictureControl, PictureControlCount> picture_controls = {{
  {"picture gamma",      "Gamma",        50, 200, 5, 100, "%"},
  {"picture contrast",   "Contrast",     50, 150, 5, 100, "%"},
  {"picture brightness", "Brightness",  -50,  50, 5,   0, "%"},
  {"picture saturation", "Saturation",    0, 200, 5, 100, "%"},
  {"picture hue",        "Hue",        -180, 180, 5,   0, "°"},
  {"picture sharpness",  "Sharpness",     0, 100, 5,   0, "%"},
}};

PictureValues ReadPictureSettings(Preference &preference) {
  PictureValues values;
  for (int i = 0; i < PictureControlCount; ++i) {
    const auto &control = picture_controls[i];
    values[i] = std::max(control.minimum, std::min(control.maximum,
        preference.getInt(control.key, control.neutral)));
  }
  return values;
}

namespace {
enum Control { Gamma, Contrast, Brightness, Saturation, Hue, Sharpness };

std::atomic<int> picture_values[PictureControlCount];
std::atomic<bool> picture_enabled{false};

const char vertex_source[] =
    "attribute vec2 position;\n"
    "varying highp vec2 uv;\n"
    "void main() {\n"
    "  gl_Position = vec4(position, 0.0, 1.0);\n"
    "  uv = position * 0.5 + 0.5;\n"
    "}\n";

const char fragment_source[] =
    "precision highp float;\n"
    "varying highp vec2 uv;\n"
    "uniform sampler2D frame;\n"
    "uniform vec2 pixel;\n"
    "uniform vec4 levels;\n" // Reciprocal gamma, contrast, brightness, saturation
    "uniform vec3 detail;\n" // Cosine and sine of hue, sharpness
    "void main() {\n"
    "  vec4 source = texture2D(frame, uv);\n"
    "  vec3 rgb = source.rgb;\n"
    "  if (detail.z != 0.0) {\n"
    "    vec3 adjacent = texture2D(frame, uv + vec2(pixel.x, 0.0)).rgb\n"
    "                  + texture2D(frame, uv - vec2(pixel.x, 0.0)).rgb\n"
    "                  + texture2D(frame, uv + vec2(0.0, pixel.y)).rgb\n"
    "                  + texture2D(frame, uv - vec2(0.0, pixel.y)).rgb;\n"
    "    rgb += (rgb - adjacent * 0.25) * detail.z;\n"
    "  }\n"
    "  if (levels.w != 1.0 || detail.x != 1.0 || detail.y != 0.0) {\n"
    "    float y = dot(rgb, vec3(0.299, 0.587, 0.114));\n"
    "    vec2 uvColor = (rgb.br - y) * vec2(0.492, 0.877);\n"
    "    uvColor = mat2(detail.x, detail.y, -detail.y, detail.x) * uvColor * levels.w;\n"
    "    float b = uvColor.x / 0.492;\n"
    "    float r = uvColor.y / 0.877;\n"
    "    rgb = y + vec3(r, -(0.299 * r + 0.114 * b) / 0.587, b);\n"
    "  }\n"
    "  rgb = clamp((rgb - 0.5) * levels.y + 0.5 + levels.z, 0.0, 1.0);\n"
    "  if (levels.x != 1.0) rgb = pow(rgb, vec3(levels.x));\n"
    "  gl_FragColor = vec4(rgb, source.a);\n"
    "}\n";

GLuint CompileShader(GLenum type, const char *source) {
  const GLuint shader = glCreateShader(type);
  glShaderSource(shader, 1, &source, nullptr);
  glCompileShader(shader);
  GLint compiled = GL_FALSE;
  glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
  if (compiled) return shader;
  char log[512] = {};
  glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
  std::fprintf(stderr, "Picture shader: %s\n", log);
  glDeleteShader(shader);
  return 0;
}

struct PicturePass {
  GLuint program = 0;
  GLuint texture = 0;
  GLint frame = -1, pixel = -1, levels = -1, detail = -1;
  int width = 0, height = 0;
  bool initialized = false;

  bool initialize() {
    if (initialized) return program != 0;
    initialized = true;
    const GLuint vertex = CompileShader(GL_VERTEX_SHADER, vertex_source);
    const GLuint fragment = CompileShader(GL_FRAGMENT_SHADER, fragment_source);
    if (vertex && fragment) {
      program = glCreateProgram();
      glAttachShader(program, vertex);
      glAttachShader(program, fragment);
      glBindAttribLocation(program, 0, "position");
      glLinkProgram(program);
      GLint linked = GL_FALSE;
      glGetProgramiv(program, GL_LINK_STATUS, &linked);
      if (!linked) {
        char log[512] = {};
        glGetProgramInfoLog(program, sizeof(log), nullptr, log);
        std::fprintf(stderr, "Picture shader link: %s\n", log);
        glDeleteProgram(program);
        program = 0;
      }
    }
    if (vertex) glDeleteShader(vertex);
    if (fragment) glDeleteShader(fragment);
    if (!program) return false;
    frame = glGetUniformLocation(program, "frame");
    pixel = glGetUniformLocation(program, "pixel");
    levels = glGetUniformLocation(program, "levels");
    detail = glGetUniformLocation(program, "detail");
    glGenTextures(1, &texture);
    return true;
  }
};

PicturePass picture_pass;

// Draw the bound texture over the whole viewport with the current settings.
void DrawPicture(int w, int h) {
  PictureValues values;
  for (int i = 0; i < PictureControlCount; ++i)
    values[i] = picture_values[i].load(std::memory_order_relaxed);

  const float hue = values[Hue] * (3.14159265f / 180.0f);
  YglUseProgramCached(picture_pass.program);
  glUniform1i(picture_pass.frame, 0);
  glUniform2f(picture_pass.pixel, 1.0f / w, 1.0f / h);
  glUniform4f(picture_pass.levels, 100.0f / values[Gamma], values[Contrast] / 100.0f,
              values[Brightness] / 100.0f, values[Saturation] / 100.0f);
  glUniform3f(picture_pass.detail, std::cos(hue), std::sin(hue), values[Sharpness] / 100.0f);
  const GLfloat quad[] = {-1.0f, -1.0f, 1.0f, -1.0f, -1.0f, 1.0f, 1.0f, 1.0f};
  glEnableVertexAttribArray(0);
  glDisableVertexAttribArray(1);
  glDisableVertexAttribArray(2);
  glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  glDisableVertexAttribArray(0);
  YglUseProgramCached(0);
}
} // namespace

void ApplyPictureSettings(const PictureValues &values) {
  bool enabled = false;
  for (int i = 0; i < PictureControlCount; ++i) {
    picture_values[i].store(values[i], std::memory_order_relaxed);
    enabled |= values[i] != picture_controls[i].neutral;
  }
  picture_enabled.store(enabled, std::memory_order_release);
}

// Replaces YglBlitFramebuffer() when the frame was rendered into a texture:
// the picture settings are applied while it is drawn to the screen, which
// saves the copy and the extra pass of YuiAdjustPicture(). The caller has set
// the framebuffer and the viewport. Returns 0 if nothing was drawn.
extern "C" int YuiDrawPicture(unsigned texture, int width, int height, int linear) {
  if (!picture_enabled.load(std::memory_order_acquire) || width <= 0 || height <= 0 ||
      !picture_pass.initialize()) return 0;
  glDisable(GL_DEPTH_TEST);
  glDisable(GL_BLEND);
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, texture);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, linear ? GL_LINEAR : GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, linear ? GL_LINEAR : GL_NEAREST);
  DrawPicture(width, height);
  glEnable(GL_DEPTH_TEST);
  glEnable(GL_BLEND);
  return 1;
}

// Run on the render thread after composition and before the overlays. Copy
// only the visible game area so the aspect-ratio bars keep their original color.
extern "C" void YuiAdjustPicture(unsigned framebuffer, int x, int y, int width, int height,
                                 int screen_width, int screen_height) {
  if (!picture_enabled.load(std::memory_order_acquire)) return;
  const int left = std::max(0, x);
  const int bottom = std::max(0, y);
  const int w = std::min(screen_width, x + width) - left;
  const int h = std::min(screen_height, y + height) - bottom;
  if (w <= 0 || h <= 0 || !picture_pass.initialize()) return;

  glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, picture_pass.texture);
  if (picture_pass.width != w || picture_pass.height != h) {
    glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, left, bottom, w, h, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    picture_pass.width = w;
    picture_pass.height = h;
  } else {
    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, left, bottom, w, h);
  }

  const bool was_blending = glIsEnabled(GL_BLEND);
  glDisable(GL_BLEND);
  glViewport(left, bottom, w, h);
  DrawPicture(w, h);
  if (was_blending) glEnable(GL_BLEND);
  glViewport(x, y, width, height);
}
