// The pictures between two of a slow motion recording: where every spot moves to is found from coarse to fine (after Kroeger et al., "Fast Optical Flow
// using Dense Inverse Search", 2016), and the GPU moves both pictures along part of the way.
#include <EGL/egl.h>
#include <GLES3/gl31.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <jni.h>
#include <memory>
#include <sched.h>
#include <thread>
#include <vector>

namespace {
constexpr int THREADS = 4, SMALLER = 4;     // motion is searched for in pictures of a quarter of the size
constexpr int LEVELS = 4, PATCH = 8, STEP = 4, TRIES = 6, EDGE = 12;
constexpr float SAME = .5f;                 // motions this far apart (in small pixels) belong to different things

/** New threads would begin on the small cores, where this takes four times as long. */
void hurry() {
    cpu_set_t big;
    CPU_ZERO(&big);
    for (int i = 4; i < 8; i++) CPU_SET(i, &big);
    sched_setaffinity(0, sizeof big, &big);
}

template <class F> void rows(int h, F work) {
    std::array<std::thread, THREADS> all;
    for (int i = 0; i < THREADS; i++) all[i] = std::thread([=, &work] { hurry(), work(h * i / THREADS, h * (i + 1) / THREADS); });
    for (auto &t : all) t.join();
}

struct Map {
    int w = 0, h = 0;
    std::vector<float> v;
    Map() = default;
    Map(int w, int h) : w(w), h(h), v((size_t)w * h) {}
    float *row(int y) { return &v[(size_t)w * y]; }
    const float *row(int y) const { return &v[(size_t)w * y]; }
    float at(float x, float y) const {
        x = std::clamp(x, 0.f, w - 1.001f), y = std::clamp(y, 0.f, h - 1.001f);
        int a = (int)x, b = (int)y;
        const float *p = row(b) + a;
        x -= a, y -= b;
        return (p[0] * (1 - x) + p[1] * x) * (1 - y) + (p[w] * (1 - x) + p[w + 1] * x) * y;
    }
};
struct Motion {
    Map x, y;
    Motion() = default;
    Motion(int w, int h) : x(w, h), y(w, h) {}
};
struct Picture { const uint8_t *y; int stride, lines, w, h; };       // NV12, lines: rows in the buffer before the colors

Map small(const Picture &p) {
    Map m(p.w / SMALLER, p.h / SMALLER);
    rows(m.h, [&](int from, int to) {
        for (int y = from; y < to; y++) for (int x = 0; x < m.w; x++) {
            int sum = 0;
            for (int b = 0; b < SMALLER; b++) for (int a = 0; a < SMALLER; a++) sum += p.y[(size_t)p.stride * (y * SMALLER + b) + x * SMALLER + a];
            m.row(y)[x] = sum / (float)(SMALLER * SMALLER);
        }
    });
    return m;
}

Map half(const Map &a) {
    Map m(a.w / 2, a.h / 2);
    for (int y = 0; y < m.h; y++) {
        const float *p = a.row(y * 2), *q = a.row(y * 2 + 1);
        for (int x = 0; x < m.w; x++) m.row(y)[x] = (p[x * 2] + p[x * 2 + 1] + q[x * 2] + q[x * 2 + 1]) / 4;
    }
    return m;
}

using Steps = std::array<Map, LEVELS>;
Steps steps(const Picture &p) {
    Steps s;
    s[0] = small(p);
    for (int i = 1; i < LEVELS; i++) s[i] = half(s[i - 1]);
    return s;
}

/** With its edge repeated around it, for what moves out of the picture */
Map framed(const Map &a) {
    Map m(a.w + EDGE * 2, a.h + EDGE * 2);
    for (int y = 0; y < m.h; y++) {
        const float *p = a.row(std::clamp(y - EDGE, 0, a.h - 1));
        float *q = m.row(y);
        std::fill_n(q, EDGE, p[0]), std::copy_n(p, a.w, q + EDGE), std::fill_n(q + EDGE + a.w, EDGE, p[a.w - 1]);
    }
    return m;
}

struct Patch {
    const Map &a, &b, &gx, &gy;     // b: framed
    int x, y;
    float mean = 0, mx = 0, my = 0, ixx = 0, ixy = 0, iyy = 0;

    Patch(const Map &a, const Map &b, const Map &gx, const Map &gy, int x, int y) : a(a), b(b), gx(gx), gy(gy), x(x), y(y) {
        float xx = 0, xy = 0, yy = 0;
        for (int j = 0; j < PATCH; j++) {
            const float *p = a.row(y + j) + x, *u = gx.row(y + j) + x, *v = gy.row(y + j) + x;
            for (int i = 0; i < PATCH; i++) mean += p[i], mx += u[i], my += v[i], xx += u[i] * u[i], xy += u[i] * v[i], yy += v[i] * v[i];
        }
        constexpr float N = PATCH * PATCH;
        mean /= N, xx -= mx * mx / N, xy -= mx * my / N, yy -= my * my / N, mx /= N, my /= N;
        xx += N / 8, yy += N / 8;           // keeps flat spots where they are
        float d = 1 / (xx * yy - xy * xy);
        ixx = yy * d, ixy = -xy * d, iyy = xx * d;
    }

    /** The patch in the other picture */
    float moved(float u, float v, float (&to)[PATCH][PATCH]) const {
        float px = std::clamp(x + u + EDGE, 0.f, b.w - PATCH - 1.001f), py = std::clamp(y + v + EDGE, 0.f, b.h - PATCH - 1.001f), sum = 0;
        int i0 = (int)px, j0 = (int)py;
        px -= i0, py -= j0;
        float w00 = (1 - px) * (1 - py), w01 = px * (1 - py), w10 = (1 - px) * py, w11 = px * py;
        for (int j = 0; j < PATCH; j++) {
            const float *p = b.row(j0 + j) + i0, *q = p + b.w;
            for (int i = 0; i < PATCH; i++) to[j][i] = p[i] * w00 + p[i + 1] * w01 + q[i] * w10 + q[i + 1] * w11, sum += to[j][i];
        }
        return sum / (PATCH * PATCH);
    }

    /** How much each of its pixels counts there */
    void weigh(float u, float v, float *g) const {
        float to[PATCH][PATCH];
        moved(u, v, to);
        for (int j = 0; j < PATCH; j++) {
            const float *p = a.row(y + j) + x;
            for (int i = 0; i < PATCH; i++) g[j * PATCH + i] = 1 / std::max(1.f, (to[j][i] - p[i]) * (to[j][i] - p[i]));
        }
    }

    /** How different it is there, brightness aside; du, dv: a step to a better place */
    float compare(float u, float v, float &du, float &dv) const {
        float to[PATCH][PATCH], m = moved(u, v, to) - mean, bx = 0, by = 0, e = 0;
        for (int j = 0; j < PATCH; j++) {
            const float *p = a.row(y + j) + x, *g = gx.row(y + j) + x, *k = gy.row(y + j) + x;
            for (int i = 0; i < PATCH; i++) {
                float d = to[j][i] - p[i] - m;
                bx += d * g[i], by += d * k[i], e += d * d;
            }
        }
        du = -(ixx * bx + ixy * by), dv = -(ixy * bx + iyy * by);
        return e;
    }
};

/** From a to b, given a rough idea of it */
Motion level(const Map &a, const Map &b, const Motion *rough) {
    int w = a.w, h = a.h, pw = (w - PATCH) / STEP + 1, ph = (h - PATCH) / STEP + 1;
    Map gx(w, h), gy(w, h), wide = framed(b);
    for (int y = 0; y < h; y++) {
        const float *p = a.row(y), *up = a.row(std::max(y - 1, 0)), *down = a.row(std::min(y + 1, h - 1));
        for (int x = 0; x < w; x++) gy.row(y)[x] = (down[x] - up[x]) / 2;
        for (int x = 1; x < w - 1; x++) gx.row(y)[x] = (p[x + 1] - p[x - 1]) / 2;
    }
    Motion found(pw, ph);
    std::vector<float> weights((size_t)pw * ph * PATCH * PATCH);
    rows(ph, [&](int from, int to) {
        for (int j = from; j < to; j++) for (int i = 0; i < pw; i++) {
            Patch p(a, wide, gx, gy, i * STEP, j * STEP);
            float u = 0, v = 0, du, dv, best = 0;
            if (rough) {
                float x = (i * STEP + PATCH / 2 - .5f) / 2 - .25f, y = (j * STEP + PATCH / 2 - .5f) / 2 - .25f;
                u = rough->x.at(x, y) * 2, v = rough->y.at(x, y) * 2;
            }
            best = p.compare(u, v, du, dv);
            auto better = [&](float x, float y) {       // what the neighbors do
                float a, b, e = p.compare(x, y, a, b);
                if (e < best) best = e, u = x, v = y, du = a, dv = b;
            };
            if (rough) better(0, 0);
            if (i > 0) better(found.x.row(j)[i - 1], found.y.row(j)[i - 1]);
            if (j > from) better(found.x.row(j - 1)[i], found.y.row(j - 1)[i]);
            float su = u, sv = v;
            for (int k = 0; k < TRIES && du * du + dv * dv > 4e-4f; k++) {
                float a = u + du, b = v + dv;
                if (std::abs(a - su) > PATCH || std::abs(b - sv) > PATCH) break;
                float e = p.compare(a, b, du, dv);
                if (e >= best) break;
                best = e, u = a, v = b;
            }
            found.x.row(j)[i] = u, found.y.row(j)[i] = v;
            p.weigh(u, v, &weights[((size_t)pw * j + i) * PATCH * PATCH]);
        }
    });
    // Every pixel takes the motion of the patches it is in, the better they fit there the more
    Motion m(w, h);
    rows(h, [&](int from, int to) {
        std::vector<float> all(w);
        for (int y = from; y < to; y++) {
            float *u = m.x.row(y), *v = m.y.row(y);
            std::fill(all.begin(), all.end(), 0.f);
            for (int j = std::max((y - PATCH) / STEP + (y >= PATCH), 0); j <= std::min(y / STEP, ph - 1); j++) for (int i = 0; i < pw; i++) {
                const float *g = &weights[(((size_t)pw * j + i) * PATCH + y - j * STEP) * PATCH];
                float s = found.x.row(j)[i], t = found.y.row(j)[i], *p = u + i * STEP, *q = v + i * STEP, *o = &all[i * STEP];
                for (int k = 0; k < PATCH; k++) o[k] += g[k], p[k] += g[k] * s, q[k] += g[k] * t;
            }
            int last = (pw - 1) * STEP + PATCH - 1;
            if (all[0] == 0) {              // the last rows
                std::copy_n(m.x.row(y - 1), w, u), std::copy_n(m.y.row(y - 1), w, v);
                continue;
            }
            for (int x = 0; x <= last; x++) u[x] /= all[x], v[x] /= all[x];
            for (int x = last + 1; x < w; x++) u[x] = u[last], v[x] = v[last];
        }
    });
    return m;
}

/** Averages it with what moves about the same around it. */
Motion calm(const Motion &m) {
    constexpr int R = 2;
    int w = m.x.w, h = m.x.h;
    Motion o(w, h);
    rows(h, [&](int from, int to) {
        for (int y = from; y < to; y++) for (int x = 0; x < w; x++) {
            float u = m.x.row(y)[x], v = m.y.row(y)[x], all = 0, su = 0, sv = 0;
            for (int j = std::max(y - R, 0); j <= std::min(y + R, h - 1); j++) for (int i = std::max(x - R, 0); i <= std::min(x + R, w - 1); i++) {
                float p = m.x.row(j)[i], q = m.y.row(j)[i], d = (p - u) * (p - u) + (q - v) * (q - v), g = std::max(0.f, 1 - d / (SAME * SAME));
                all += g, su += g * p, sv += g * q;
            }
            o.x.row(y)[x] = su / all, o.y.row(y)[x] = sv / all;
        }
    });
    return o;
}

Motion motion(const Steps &a, const Steps &b) {
    Motion m = level(a[LEVELS - 1], b[LEVELS - 1], nullptr);
    for (int i = LEVELS - 2; i >= 0; i--) m = level(a[i], b[i], &m);
    return calm(m);
}

/** How sure a motion is: moving there and back should end where it began */
Map trust(const Motion &there, const Motion &back) {
    Map t(there.x.w, there.x.h);
    rows(t.h, [&](int from, int to) {
        for (int y = from; y < to; y++) for (int x = 0; x < t.w; x++) {
            float u = there.x.row(y)[x], v = there.y.row(y)[x], a = x + u, b = y + v, p = u + back.x.at(a, b), q = v + back.y.at(a, b);
            bool out = a < 0 || b < 0 || a > t.w - 1 || b > t.h - 1;
            t.row(y)[x] = out ? .001f : .001f + 1 / (1 + (p * p + q * q) / (SAME * SAME));
        }
    });
    return t;
}

struct Between {
    Motion m;       // from the first to the second, for the spots of the picture between
    Map second;     // how much of the second picture goes into it

    Between(const Motion &there, const Motion &back, const Map &sure, const Map &sure2, float t) : m(there.x.w, there.x.h), second(there.x.w, there.x.h) {
        int w = second.w, h = second.h;
        Map all(w, h);
        auto put = [&](const Motion &f, const Map &sure, float far, float sign) {
            for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
                float u = f.x.row(y)[x], v = f.y.row(y)[x], a = x + u * far, b = y + v * far;
                int i = (int)std::floor(a), j = (int)std::floor(b);
                if (i < 0 || j < 0 || i >= w - 1 || j >= h - 1) continue;
                a -= i, b -= j;
                float g[4] = {(1 - a) * (1 - b), a * (1 - b), (1 - a) * b, a * b}, s = sure.row(y)[x];
                for (int k = 0; k < 4; k++) {
                    size_t to = (size_t)w * (j + k / 2) + i + k % 2;
                    all.v[to] += g[k] * s, m.x.v[to] += g[k] * s * u * sign, m.y.v[to] += g[k] * s * v * sign;
                }
            }
        };
        put(there, sure, t, 1);
        put(back, sure2, 1 - t, -1);
        fill(m.x, m.y, all);
        for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
            float u = m.x.row(y)[x], v = m.y.row(y)[x], a = x - t * u, b = y - t * v, c = x + (1 - t) * u, d = y + (1 - t) * v;
            auto fits = [&](const Motion &f, float a, float b, float sign) {
                if (a < 0 || b < 0 || a > w - 1 || b > h - 1) return .001f;
                float p = f.x.at(a, b) * sign - u, q = f.y.at(a, b) * sign - v;
                return .001f + 1 / (1 + (p * p + q * q) / (SAME * SAME));
            };
            float one = (1 - t) * fits(there, a, b, 1), two = t * fits(back, c, d, -1);
            second.row(y)[x] = two / (one + two);
        }
    }

    /** Spots nothing moved to take after what is around them. */
    static void fill(Map &u, Map &v, Map &all) {
        if (u.w > 4 && u.h > 4) {
            int w = (u.w + 1) / 2, h = (u.h + 1) / 2;
            Map a(w, h), b(w, h), c(w, h);
            for (int y = 0; y < u.h; y++) for (int x = 0; x < u.w; x++) a.row(y / 2)[x / 2] += u.row(y)[x], b.row(y / 2)[x / 2] += v.row(y)[x], c.row(y / 2)[x / 2] += all.row(y)[x];
            for (size_t i = 0; i < c.v.size(); i++) {
                float k = c.v[i] > 1 ? 1 / c.v[i] : 1;      // enough is enough
                a.v[i] *= k, b.v[i] *= k, c.v[i] *= k;
            }
            fill(a, b, c);
            for (int y = 0; y < u.h; y++) for (int x = 0; x < u.w; x++) {
                float g = .05f, p = x / 2.f - .25f, q = y / 2.f - .25f, &s = all.row(y)[x];
                u.row(y)[x] = (u.row(y)[x] + g * a.at(p, q)) / (s + g), v.row(y)[x] = (v.row(y)[x] + g * b.at(p, q)) / (s + g);
            }
        } else {
            float a = 0, b = 0, c = 1e-6f;
            for (size_t i = 0; i < all.v.size(); i++) a += u.v[i], b += v.v[i], c += all.v[i];
            for (size_t i = 0; i < all.v.size(); i++) u.v[i] = a / c, v.v[i] = b / c;
        }
    }
};

constexpr char CORNERS[] = R"(#version 310 es
void main() { gl_Position = vec4(ivec2(gl_VertexID & 1, gl_VertexID >> 1) * 4 - 1, 0, 1); })";
// Four values in each pixel: first the brightness, below it the colors, as in the buffers. Everything is measured in pixels of the picture.
constexpr char DRAW[] = R"(#version 310 es
precision highp float;
uniform sampler2D light1, light2, color1, color2, maps;
uniform vec2 size;
uniform float t;
out vec4 o;

float light(sampler2D s, vec2 at) {     // Catmull-Rom: moving a picture by half a pixel must not blur it
    vec2 a = floor(at - .5) + .5, f = at - a, w0 = f * (-.5 + f * (1. - .5 * f)), w1 = 1. + f * f * (-2.5 + 1.5 * f), w2 = f * (.5 + f * (2. - 1.5 * f)), w3 = f * f * (-.5 + .5 * f),
         w = w1 + w2, p0 = (a - 1.) / size, p = (a + w2 / w) / size, p3 = (a + 2.) / size;
    return texture(s, vec2(p0.x, p0.y)).r * w0.x * w0.y + texture(s, vec2(p.x, p0.y)).r * w.x * w0.y + texture(s, vec2(p3.x, p0.y)).r * w3.x * w0.y
         + texture(s, vec2(p0.x, p.y)).r * w0.x * w.y + texture(s, vec2(p.x, p.y)).r * w.x * w.y + texture(s, vec2(p3.x, p.y)).r * w3.x * w.y
         + texture(s, vec2(p0.x, p3.y)).r * w0.x * w3.y + texture(s, vec2(p.x, p3.y)).r * w.x * w3.y + texture(s, vec2(p3.x, p3.y)).r * w3.x * w3.y;
}

void main() {
    vec2 at = floor(gl_FragCoord.xy);
    if (at.y < size.y) {
        for (int i = 0; i < 4; i++) {
            vec2 p = vec2(at.x * 4. + float(i), at.y) + .5;
            vec3 m = texture(maps, p / size).xyz;
            o[i] = mix(light(light1, p - t * m.xy), light(light2, p + (1. - t) * m.xy), m.z);
        }
    } else {
        for (int i = 0; i < 2; i++) {
            vec2 p = (vec2(at.x * 2. + float(i), at.y - size.y) + .5) * 2.;
            vec3 m = texture(maps, p / size).xyz;
            vec2 c = mix(texture(color1, (p - t * m.xy) / size).rg, texture(color2, (p + (1. - t) * m.xy) / size).rg, m.z);
            if (i == 0) o.rg = c; else o.ba = c;
        }
    }
})";

class Painter {
    EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLContext context = EGL_NO_CONTEXT;
    EGLSurface surface = EGL_NO_SURFACE;
    GLuint program = 0, textures[6] = {}, frame = 0;
    std::vector<GLuint> buffers;

    void texture(int i, GLenum format, int w, int h, GLint filter) {
        glActiveTexture(GL_TEXTURE0 + i), glBindTexture(GL_TEXTURE_2D, textures[i]), glTexStorage2D(GL_TEXTURE_2D, 1, format, w, h);
        for (GLenum p : {GL_TEXTURE_MIN_FILTER, GL_TEXTURE_MAG_FILTER}) glTexParameteri(GL_TEXTURE_2D, p, filter);
        for (GLenum p : {GL_TEXTURE_WRAP_S, GL_TEXTURE_WRAP_T}) glTexParameteri(GL_TEXTURE_2D, p, GL_CLAMP_TO_EDGE);
    }

    void shader(GLenum type, const char *text) {
        GLuint s = glCreateShader(type);
        glShaderSource(s, 1, &text, nullptr), glCompileShader(s), glAttachShader(program, s), glDeleteShader(s);
    }

    void fill(int i, const uint8_t *from, int row, int w, int h, GLenum format, GLenum type) {
        glPixelStorei(GL_UNPACK_ROW_LENGTH, row), glActiveTexture(GL_TEXTURE0 + i);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, format, type, from);
    }

public:
    const int w, h, n;
    bool good = false;

    /** For n pictures at a time */
    Painter(int w, int h, int n) : buffers(n), w(w), h(h), n(n) {
        EGLConfig config;
        EGLint count = 0;
        const EGLint kind[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE}, version[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE},
                     one[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
        if (!eglInitialize(display, nullptr, nullptr) || !eglChooseConfig(display, kind, &config, 1, &count) || !count) return;
        context = eglCreateContext(display, config, EGL_NO_CONTEXT, version), surface = eglCreatePbufferSurface(display, config, one);
        if (!use()) return;
        program = glCreateProgram();
        shader(GL_VERTEX_SHADER, CORNERS), shader(GL_FRAGMENT_SHADER, DRAW);
        glLinkProgram(program), glUseProgram(program);
        glGenTextures(6, textures);
        const char *names[] = {"light1", "light2", "color1", "color2", "maps"};
        for (int i = 0; i < 5; i++) glUniform1i(glGetUniformLocation(program, names[i]), i);
        glUniform2f(glGetUniformLocation(program, "size"), (float)w, (float)h);
        for (int i = 0; i < 2; i++) texture(i, GL_R8, w, h, GL_LINEAR), texture(2 + i, GL_RG8, w / 2, h / 2, GL_LINEAR);
        texture(4, GL_RGBA16F, w / SMALLER, h / SMALLER, GL_LINEAR), texture(5, GL_RGBA8, w / 4, h / 2 * 3, GL_NEAREST);
        glGenFramebuffers(1, &frame), glBindFramebuffer(GL_FRAMEBUFFER, frame);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, textures[5], 0);
        glViewport(0, 0, w / 4, h / 2 * 3), glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glGenBuffers(n, buffers.data());
        for (GLuint b : buffers) glBindBuffer(GL_PIXEL_PACK_BUFFER, b), glBufferData(GL_PIXEL_PACK_BUFFER, w * h / 2 * 3, nullptr, GL_STREAM_READ);
        good = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE && glGetError() == GL_NO_ERROR;
        leave();
    }

    ~Painter() {
        if (use()) {
            glDeleteProgram(program), glDeleteTextures(6, textures), glDeleteFramebuffers(1, &frame), glDeleteBuffers(n, buffers.data());
            leave();
        }
        if (surface != EGL_NO_SURFACE) eglDestroySurface(display, surface);
        if (context != EGL_NO_CONTEXT) eglDestroyContext(display, context);
    }

    bool use() { return context != EGL_NO_CONTEXT && surface != EGL_NO_SURFACE && eglMakeCurrent(display, surface, surface, context); }
    void leave() { eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT); }

    void pictures(const Picture &one, const Picture &two) {
        int i = 0;
        for (const Picture *p : {&one, &two}) {
            fill(i, p->y, p->stride, w, h, GL_RED, GL_UNSIGNED_BYTE);
            fill(2 + i++, p->y + (size_t)p->stride * p->lines, p->stride / 2, w / 2, h / 2, GL_RG, GL_UNSIGNED_BYTE);
        }
    }

    void draw(int i, const Between &f, float t) {
        std::vector<float> m(f.second.v.size() * 4);
        for (size_t k = 0; k < f.second.v.size(); k++) m[k * 4] = f.m.x.v[k] * SMALLER, m[k * 4 + 1] = f.m.y.v[k] * SMALLER, m[k * 4 + 2] = f.second.v[k];
        fill(4, (uint8_t *)m.data(), 0, f.second.w, f.second.h, GL_RGBA, GL_FLOAT);
        glUniform1f(glGetUniformLocation(program, "t"), t);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, buffers[i]), glReadPixels(0, 0, w / 4, h / 2 * 3, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    }

    bool get(int i, uint8_t *to, int stride, int lines) {
        glBindBuffer(GL_PIXEL_PACK_BUFFER, buffers[i]);
        auto p = (const uint8_t *)glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, w * h / 2 * 3, GL_MAP_READ_BIT);
        if (!p) return false;
        for (int y = 0; y < h / 2 * 3; y++) memcpy(to + (size_t)stride * (y < h ? y : lines + y - h), p + (size_t)w * y, w);
        glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
        return glGetError() == GL_NO_ERROR;
    }
};
std::unique_ptr<Painter> &painter = *new std::unique_ptr<Painter>;      // stays when the app ends: its driver may be gone by then

/** to: n pictures, evenly spread over the time between the two */
bool between(const Picture &one, const Picture &two, uint8_t *const *to, int n) {
    if (!painter || painter->w != one.w || painter->h != one.h || painter->n != n) painter = std::make_unique<Painter>(one.w, one.h, n);
    if (!painter->good) return false;
    Steps a = steps(one), b = steps(two);
    Motion there = motion(a, b), back = motion(b, a);
    Map sure = trust(there, back), sure2 = trust(back, there);
    std::vector<std::unique_ptr<Between>> f(n);
    std::vector<std::thread> all;
    auto when = [n](int i) { return (i + 1.f) / (n + 1); };
    for (int i = 0; i < n; i++) all.emplace_back([&, i] { hurry(), f[i] = std::make_unique<Between>(there, back, sure, sure2, when(i)); });
    for (auto &t : all) t.join();
    if (!painter->use()) return false;
    painter->pictures(one, two);
    for (int i = 0; i < n; i++) painter->draw(i, *f[i], when(i));
    bool ok = true;
    for (int i = 0; i < n; i++) ok &= painter->get(i, to[i], one.stride, one.lines);
    painter->leave();
    return ok;
}

}  // namespace

extern "C" JNIEXPORT jboolean JNICALL Java_com_xpeng_camera_Between_fill(JNIEnv *env, jclass, jbyteArray one, jbyteArray two, jobjectArray to, jint stride, jint lines,
                                                                          jint w, jint h) {
    int n = env->GetArrayLength(to), size = stride * lines / 2 * 3;
    if (env->GetArrayLength(one) < size || env->GetArrayLength(two) < size || w > stride || h > lines || w < 512 || h < 512 || w % 16 || h % 2) return false;
    std::vector<jbyteArray> outs(n);
    std::vector<uint8_t *> p(n);
    jbyte *a = env->GetByteArrayElements(one, nullptr), *b = env->GetByteArrayElements(two, nullptr);
    bool ok = a && b;
    for (int i = 0; i < n; i++) {
        outs[i] = (jbyteArray)env->GetObjectArrayElement(to, i);
        if (ok && env->GetArrayLength(outs[i]) >= size) p[i] = (uint8_t *)env->GetByteArrayElements(outs[i], nullptr);
        ok &= p[i] != nullptr;
    }
    ok = ok && between({(uint8_t *)a, stride, lines, w, h}, {(uint8_t *)b, stride, lines, w, h}, p.data(), n);
    for (int i = 0; i < n; i++) if (p[i]) env->ReleaseByteArrayElements(outs[i], (jbyte *)p[i], 0);
    if (b) env->ReleaseByteArrayElements(two, b, JNI_ABORT);
    if (a) env->ReleaseByteArrayElements(one, a, JNI_ABORT);
    return ok;
}

/** After a recording */
extern "C" JNIEXPORT void JNICALL Java_com_xpeng_camera_Between_free(JNIEnv *, jclass) {
    painter.reset();
}
