// The game's OpenGL 1.1 renderer on OpenGL ES 3. The engine loads opengl32 by name and looks every function up
// (GetProcAddress, wglGetProcAddress); those it really uses are implemented here, the rest of the 1.1 API is
// answered by a stub that pops its arguments and says once that it was called.
// What ES lacks is done here: the matrix stacks, immediate mode (glBegin..glEnd), the fixed texture stages of two
// units, alpha test, fog and one clip plane become a small shader chosen by the state at each draw; quads become
// triangles; textures are converted to RGBA8 and their names are the game's own numbers.
#ifdef __APPLE__
#include <OpenGLES/ES3/gl.h>
#include <OpenGLES/ES3/glext.h>
#else
#include <GLES3/gl3.h>
#endif

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "host.h"
#include "port.h"
#include "win32.h"

namespace scimitar::imports {
using namespace scimitar::win32;
void describe_pixel_format(uint32_t p);  // shim_win.cpp

namespace {
// ---- desktop names ES does not have ----
enum : uint32_t {
    kModelview = 0x1700, kProjection = 0x1701, kTexture = 0x1702,
    kTexture2D = 0x0de1, kAlphaTest = 0x0bc0, kFog = 0x0b60, kClipPlane0 = 0x3000,
    kVertexArray = 0x8074, kNormalArray = 0x8075, kColorArray = 0x8076, kTexCoordArray = 0x8078,
    kModulate = 0x2100, kDecal = 0x2101, kBlendEnv = 0x0be2, kReplace = 0x1e01, kAdd = 0x0104,
    kQuads = 7, kQuadStrip = 8, kPolygon = 9, kBgr = 0x80e0, kBgra = 0x80e1, kClamp = 0x2900,
};

struct Mat {
    float m[16];
    static Mat identity() { return {{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}}; }
};
Mat mul(const Mat& a, const Mat& b) {  // a * b, column-major as OpenGL keeps them
    Mat r;
    for (int col = 0; col < 4; col++)
        for (int row = 0; row < 4; row++) {
            float s = 0;
            for (int k = 0; k < 4; k++) s += a.m[k * 4 + row] * b.m[col * 4 + k];
            r.m[col * 4 + row] = s;
        }
    return r;
}
bool invert(const Mat& in, Mat& out) {
    double a[4][8];
    for (int r = 0; r < 4; r++)
        for (int k = 0; k < 4; k++) a[r][k] = in.m[k * 4 + r], a[r][4 + k] = r == k;
    for (int col = 0; col < 4; col++) {
        int best = col;
        for (int r = col + 1; r < 4; r++)
            if (std::fabs(a[r][col]) > std::fabs(a[best][col])) best = r;
        if (std::fabs(a[best][col]) < 1e-12) return false;
        std::swap(a[col], a[best]);
        const double d = a[col][col];
        for (int k = 0; k < 8; k++) a[col][k] /= d;
        for (int r = 0; r < 4; r++)
            if (r != col) {
                const double f = a[r][col];
                for (int k = 0; k < 8; k++) a[r][k] -= f * a[col][k];
            }
    }
    for (int r = 0; r < 4; r++)
        for (int k = 0; k < 4; k++) out.m[k * 4 + r] = (float)a[r][4 + k];
    return true;
}

struct Array {
    bool on = false;
    int size = 4;
    uint32_t type = GL_FLOAT, stride = 0, pointer = 0;
};
struct Unit {
    bool on = false;
    uint32_t env = kModulate, bound = 0;
    float env_color[4] = {};
    float coord[4] = {0, 0, 0, 1};
    Array array;
    std::vector<Mat> matrix{Mat::identity()};
};
struct Tex {
    GLuint real = 0;
    bool no_alpha = false;
};
struct Vertex {
    float pos[4], color[4], tc[2][2];
};
struct Program {
    GLuint id = 0;
    GLint mvp, mv, tm[2], ref, fog, fog_color, clip, env_color[2];
    uint32_t seen_matrices = 0;
};

struct State {
    std::vector<Mat> modelview{Mat::identity()}, projection{Mat::identity()};
    uint32_t matrix_mode = kModelview, matrices = 1;  // `matrices` counts changes
    Unit unit[2];
    int active = 0, client_active = 0;
    Array vertex, color;
    float current[4] = {1, 1, 1, 1};
    bool alpha_test = false, fog = false, clip = false;
    uint32_t alpha_func = GL_ALWAYS, fog_mode = 0x0800;
    float alpha_ref = 0, fog_density = 1, fog_start = 0, fog_end = 1, fog_color[4] = {}, clip_plane[4] = {};
    int unpack = 4, pack = 4;
    std::unordered_map<uint32_t, Tex> textures;
    std::unordered_map<uint32_t, Program> programs;
    uint32_t begun = 0;
    bool in_begin = false;
    std::vector<Vertex> verts;
    std::vector<uint32_t> indices;
    bool texture_matrix_used = false;
    uint64_t draws = 0;
};
State g;
bool g_check = false;
// The game draws into a 16:9 picture of its own (its menus and films are made for that shape); each finished
// frame is copied to the middle of the screen.
GLuint g_frame = 0;
bool g_scissor = false, g_color_mask[4] = {true, true, true, true};
float g_clear[4] = {};

void make_frame() {
    if (g_frame) return;
    int w, h;
    port::game_size(&w, &h);
    GLuint color, depth;
    glGenFramebuffers(1, &g_frame);
    glBindFramebuffer(GL_FRAMEBUFFER, g_frame);
    glGenRenderbuffers(1, &color);
    glBindRenderbuffer(GL_RENDERBUFFER, color);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, w, h);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, color);
    glGenRenderbuffers(1, &depth);
    glBindRenderbuffer(GL_RENDERBUFFER, depth);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depth);
    const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    int sw, sh;
    host::size(&sw, &sh);
    std::fprintf(stderr, "gl: the game's picture is %dx%d on a screen of %dx%d%s\n", w, h, sw, sh,
                 status == GL_FRAMEBUFFER_COMPLETE ? "" : " (the frame buffer is NOT complete)");
}

std::vector<Mat>& stack() {
    if (g.matrix_mode == kProjection) return g.projection;
    if (g.matrix_mode == kTexture) return g.unit[g.active].matrix;
    return g.modelview;
}
Mat& top() { return stack().back(); }
void changed() {
    g.matrices++;
    if (g.matrix_mode == kTexture) g.texture_matrix_used = true;
}
void mult(const Mat& m) { top() = mul(top(), m), changed(); }

void once(const char* what, uint32_t v) {
    static std::vector<std::pair<std::string, uint32_t>> seen;
    for (const auto& s : seen)
        if (s.first == what && s.second == v) return;
    if (seen.size() < 200) seen.emplace_back(what, v), std::fprintf(stderr, "gl: %s %#x\n", what, v);
}

// ---- the shader for a state ----

int env_code(uint32_t env) {
    switch (env) {
    case kReplace: return 1;
    case kDecal: return 2;
    case kAdd: return 3;
    case kBlendEnv: return 4;
    }
    return 0;
}

GLuint compile(GLenum type, const std::string& src) {
    const GLuint s = glCreateShader(type);
    const char* p = src.c_str();
    glShaderSource(s, 1, &p, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char text[2000] = "";
        glGetShaderInfoLog(s, sizeof text, nullptr, text);
        std::fprintf(stderr, "gl: a shader did not compile: %s\n%s\n", text, src.c_str());
    }
    return s;
}

Program& program_for_state() {
    const bool t0 = g.unit[0].on, t1 = g.unit[1].on;
    const int e0 = env_code(g.unit[0].env), e1 = env_code(g.unit[1].env);
    const auto no_alpha = [](int u) {
        const auto it = g.textures.find(g.unit[u].bound);
        return it != g.textures.end() && it->second.no_alpha;
    };
    const int alpha = g.alpha_test ? (int)(g.alpha_func - GL_NEVER) : 7;
    const int fog = !g.fog ? 0 : g.fog_mode == 0x2601 ? 1 : g.fog_mode == 0x0800 ? 2 : 3;
    uint32_t key = 0;
    if (t0) key |= 1u | (uint32_t)e0 << 2 | (no_alpha(0) ? 1u << 8 : 0);
    if (t1) key |= 2u | (uint32_t)e1 << 5 | (no_alpha(1) ? 1u << 9 : 0);
    key |= (uint32_t)alpha << 10 | (uint32_t)fog << 13 | (g.clip ? 1u << 15 : 0);
    Program& p = g.programs[key];
    if (p.id) return p;

    const std::string vs =
        "#version 300 es\n"
        "layout(location=0) in vec4 a_pos; layout(location=1) in vec4 a_color;\n"
        "layout(location=2) in vec4 a_tc0; layout(location=3) in vec4 a_tc1;\n"
        "uniform mat4 u_mvp, u_mv, u_tm0, u_tm1;\n"
        "out vec4 v_color; out vec2 v_tc0; out vec2 v_tc1; out vec4 v_eye;\n"
        "void main() {\n"
        "  gl_Position = u_mvp * a_pos; v_color = a_color; v_eye = u_mv * a_pos;\n"
        "  v_tc0 = (u_tm0 * a_tc0).xy; v_tc1 = (u_tm1 * a_tc1).xy;\n"
        "}\n";
    std::string fs =
        "#version 300 es\nprecision highp float;\n"
        "uniform sampler2D u_tex0, u_tex1; uniform float u_ref; uniform vec4 u_fog, u_fog_color, u_clip, u_env0, u_env1;\n"
        "in vec4 v_color; in vec2 v_tc0; in vec2 v_tc1; in vec4 v_eye;\n"
        "out vec4 o_color;\n"
        "void main() {\n"
        "  vec4 c = v_color; vec4 t;\n";
    if (g.clip) fs += "  if (dot(v_eye, u_clip) < 0.0) discard;\n";
    for (int u = 0; u < 2; u++) {
        if (!(u ? t1 : t0)) continue;
        const std::string n = std::to_string(u);
        fs += "  t = texture(u_tex" + n + ", v_tc" + n + ");\n";
        const bool opaque = (key >> (8 + u)) & 1;
        switch (u ? e1 : e0) {
        case 0: fs += "  c *= t;\n"; break;
        case 1: fs += opaque ? "  c.rgb = t.rgb;\n" : "  c = t;\n"; break;
        case 2: fs += opaque ? "  c.rgb = t.rgb;\n" : "  c.rgb = mix(c.rgb, t.rgb, t.a);\n"; break;
        case 3: fs += "  c.rgb += t.rgb; c.a *= t.a;\n"; break;
        case 4: fs += "  c.rgb = mix(c.rgb, u_env" + n + ".rgb, t.rgb); c.a *= t.a;\n"; break;
        }
    }
    static const char* const kTests[] = {"true", "c.a >= u_ref", "c.a != u_ref", "c.a > u_ref", "c.a <= u_ref",
                                         "c.a == u_ref", "c.a < u_ref", "false"};  // when to discard
    if (alpha != 7) fs += std::string("  if (") + kTests[alpha] + ") discard;\n";
    if (fog) {
        fs += "  float z = abs(v_eye.z);\n";
        fs += fog == 1 ? "  float f = (u_fog.z - z) / (u_fog.z - u_fog.y);\n"
            : fog == 2 ? "  float f = exp(-u_fog.x * z);\n" : "  float f = exp(-u_fog.x * u_fog.x * z * z);\n";
        fs += "  c.rgb = mix(u_fog_color.rgb, c.rgb, clamp(f, 0.0, 1.0));\n";
    }
    fs += "  o_color = c;\n}\n";

    p.id = glCreateProgram();
    glAttachShader(p.id, compile(GL_VERTEX_SHADER, vs));
    glAttachShader(p.id, compile(GL_FRAGMENT_SHADER, fs));
    glLinkProgram(p.id);
    GLint ok = 0;
    glGetProgramiv(p.id, GL_LINK_STATUS, &ok);
    if (!ok) std::fprintf(stderr, "gl: a program did not link (state %x)\n", key);
    glUseProgram(p.id);
    glUniform1i(glGetUniformLocation(p.id, "u_tex0"), 0);
    glUniform1i(glGetUniformLocation(p.id, "u_tex1"), 1);
    p.mvp = glGetUniformLocation(p.id, "u_mvp"), p.mv = glGetUniformLocation(p.id, "u_mv");
    p.tm[0] = glGetUniformLocation(p.id, "u_tm0"), p.tm[1] = glGetUniformLocation(p.id, "u_tm1");
    p.ref = glGetUniformLocation(p.id, "u_ref"), p.fog = glGetUniformLocation(p.id, "u_fog");
    p.fog_color = glGetUniformLocation(p.id, "u_fog_color"), p.clip = glGetUniformLocation(p.id, "u_clip");
    p.env_color[0] = glGetUniformLocation(p.id, "u_env0"), p.env_color[1] = glGetUniformLocation(p.id, "u_env1");
    return p;
}

void use_program() {
    Program& p = program_for_state();
    glUseProgram(p.id);
    if (p.seen_matrices != g.matrices) {
        p.seen_matrices = g.matrices;
        const Mat mvp = mul(g.projection.back(), g.modelview.back());
        glUniformMatrix4fv(p.mvp, 1, GL_FALSE, mvp.m);
        if (p.mv >= 0) glUniformMatrix4fv(p.mv, 1, GL_FALSE, g.modelview.back().m);
        for (int u = 0; u < 2; u++)
            if (p.tm[u] >= 0) glUniformMatrix4fv(p.tm[u], 1, GL_FALSE, g.unit[u].matrix.back().m);
    }
    if (p.ref >= 0) glUniform1f(p.ref, g.alpha_ref);
    if (p.fog >= 0) glUniform4f(p.fog, g.fog_density, g.fog_start, g.fog_end, 0);
    if (p.fog_color >= 0) glUniform4fv(p.fog_color, 1, g.fog_color);
    if (p.clip >= 0) glUniform4fv(p.clip, 1, g.clip_plane);
    for (int u = 0; u < 2; u++)
        if (p.env_color[u] >= 0) glUniform4fv(p.env_color[u], 1, g.unit[u].env_color);
}

void set_attribute(GLuint index, const Array& a, const float* current) {
    if (a.on) {
        glEnableVertexAttribArray(index);
        glVertexAttribPointer(index, a.size, a.type, a.type != GL_FLOAT, (GLsizei)a.stride, gptr(a.pointer));
    } else {
        glDisableVertexAttribArray(index);
        glVertexAttrib4fv(index, current);
    }
}

void check(const char* what) {
    if (!g_check) return;
    while (const GLenum e = glGetError()) std::fprintf(stderr, "gl: error %x after %s (draw %llu)\n", e, what, (unsigned long long)g.draws);
}

// Quads as triangles: the index list for `count` vertices from `first` (or through `source`).
template <typename Get> void quad_indices(int count, Get get) {
    g.indices.clear();
    for (int k = 0; k + 3 < count; k += 4)
        for (int j : {0, 1, 2, 0, 2, 3}) g.indices.push_back(get(k + j));
}
GLenum es_mode(uint32_t mode) { return mode == kQuadStrip ? GL_TRIANGLE_STRIP : mode == kPolygon ? GL_TRIANGLE_FAN : mode; }

void draw_client_arrays(uint32_t mode, int first, int count, uint32_t index_type, uint32_t index_pointer, bool elements) {
    if (count <= 0) return;
    g.draws++;
    use_program();
    set_attribute(0, g.vertex, g.current);
    set_attribute(1, g.color, g.current);
    set_attribute(2, g.unit[0].array, g.unit[0].coord);
    set_attribute(3, g.unit[1].array, g.unit[1].coord);
    if (mode == kQuads) {
        if (elements) {
            const uint8_t* p = gptr(index_pointer);
            quad_indices(count, [&](int k) -> uint32_t {
                return index_type == GL_UNSIGNED_INT ? ((const uint32_t*)p)[k] : index_type == GL_UNSIGNED_SHORT ? ((const uint16_t*)p)[k] : p[k];
            });
        } else {
            quad_indices(count, [&](int k) { return (uint32_t)(first + k); });
        }
        glDrawElements(GL_TRIANGLES, (GLsizei)g.indices.size(), GL_UNSIGNED_INT, g.indices.data());
    } else if (elements) {
        glDrawElements(es_mode(mode), count, index_type, gptr(index_pointer));
    } else {
        glDrawArrays(es_mode(mode), first, count);
    }
    check("a draw");
}

void draw_immediate() {
    if (g.verts.empty()) return;
    g.draws++;
    use_program();
    const Vertex* v = g.verts.data();
    for (GLuint k = 0; k < 4; k++) glEnableVertexAttribArray(k);
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(Vertex), v->pos);
    glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, sizeof(Vertex), v->color);
    glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex), v->tc[0]);
    glVertexAttribPointer(3, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex), v->tc[1]);
    if (g.begun == kQuads) {
        quad_indices((int)g.verts.size(), [](int k) { return (uint32_t)k; });
        glDrawElements(GL_TRIANGLES, (GLsizei)g.indices.size(), GL_UNSIGNED_INT, g.indices.data());
    } else {
        glDrawArrays(es_mode(g.begun), 0, (GLsizei)g.verts.size());
    }
    g.verts.clear();
    check("glEnd");
}

void vertex(float x, float y, float z, float w) {
    Vertex v;
    v.pos[0] = x, v.pos[1] = y, v.pos[2] = z, v.pos[3] = w;
    std::memcpy(v.color, g.current, sizeof v.color);
    for (int u = 0; u < 2; u++) v.tc[u][0] = g.unit[u].coord[0], v.tc[u][1] = g.unit[u].coord[1];
    g.verts.push_back(v);
}

void fetch(const Array& a, int i, float* out, int n) {  // element i of a client array as floats
    const uint8_t* p = gptr(a.pointer) + (size_t)i * (a.stride ? a.stride : (uint32_t)a.size * (a.type == GL_FLOAT ? 4 : 1));
    for (int k = 0; k < n && k < a.size; k++)
        out[k] = a.type == GL_FLOAT ? ((const float*)p)[k] : a.type == GL_UNSIGNED_BYTE ? p[k] / 255.0f : 0;
}

// ---- textures ----

Tex& bound_texture() { return g.textures[g.unit[g.active].bound]; }

bool opaque_format(uint32_t internal) {
    switch (internal) {
    case 1: case 3: case GL_RGB: case GL_LUMINANCE: case 0x2a10: case 0x804f: case 0x8050: case 0x8051: case 0x8052:
    case 0x8040: case 0x83f0:
        return true;
    }
    return false;
}

// Pixels as the game gives them, as tightly packed RGBA8.
std::vector<uint8_t> to_rgba(uint32_t format, uint32_t type, int w, int h, uint32_t pixels, bool force_opaque) {
    std::vector<uint8_t> out((size_t)w * h * 4);
    if (type != GL_UNSIGNED_BYTE) return once("texture data type", type), out;
    int n = 4;
    switch (format) {
    case GL_RGB: case kBgr: case 3: n = 3; break;
    case GL_LUMINANCE: case GL_ALPHA: case 1: n = 1; break;
    case GL_LUMINANCE_ALPHA: case 2: n = 2; break;
    case GL_RGBA: case kBgra: case 4: n = 4; break;
    default: return once("texture data format", format), out;
    }
    const size_t row = ((size_t)w * n + g.unpack - 1) / g.unpack * g.unpack;
    const uint8_t* src = gptr(pixels);
    for (int y = 0; y < h; y++) {
        const uint8_t* s = src + row * y;
        uint8_t* d = &out[(size_t)y * w * 4];
        for (int x = 0; x < w; x++, s += n, d += 4) {
            switch (format) {
            case GL_RGB: case 3: d[0] = s[0], d[1] = s[1], d[2] = s[2], d[3] = 255; break;
            case kBgr: d[0] = s[2], d[1] = s[1], d[2] = s[0], d[3] = 255; break;
            case kBgra: d[0] = s[2], d[1] = s[1], d[2] = s[0], d[3] = s[3]; break;
            case GL_LUMINANCE: case 1: d[0] = d[1] = d[2] = s[0], d[3] = 255; break;
            case GL_ALPHA: d[0] = d[1] = d[2] = 255, d[3] = s[0]; break;
            case GL_LUMINANCE_ALPHA: case 2: d[0] = d[1] = d[2] = s[0], d[3] = s[1]; break;
            default: d[0] = s[0], d[1] = s[1], d[2] = s[2], d[3] = s[3];
            }
            if (force_opaque) d[3] = 255;
        }
    }
    return out;
}

uint32_t g_strings[4];
const char* const kExtensions = "GL_ARB_multitexture GL_EXT_compiled_vertex_array GL_EXT_texture_env_add";

struct Entry {
    const char* name;
    int words;
};
constexpr Entry kTable[] = {
#define GLFN(name, words) {#name, words},
#include "gl_table.inc"
#undef GLFN
};
constexpr int kTableSize = sizeof kTable / sizeof kTable[0];
template <int I> void missing(Context& c) {
    static bool told = false;
    if (!told) told = true, std::fprintf(stderr, "gl: %s is not implemented (called from %08x)\n", kTable[I].name, rd(c.esp));
    ret(c, 0, kTable[I].words);
}
template <int... I> GuestFn* missing_table(std::integer_sequence<int, I...>) {
    static GuestFn table[] = {missing<I>...};
    return table;
}

std::map<std::string, GuestFn>& implemented() {
    static std::map<std::string, GuestFn> m;
    return m;
}
struct Register {
    Register(const char* name, GuestFn fn) { implemented()[name] = fn; }
};
#define GL(name)                                   \
    void gl_##name(Context& c);                    \
    const Register reg_##name(#name, gl_##name);   \
    void gl_##name(Context& c)
inline float f(Context& c, int i) { return arg_f32(c, i); }
inline double d(Context& c, int i) { return arg_f64(c, i); }

// ---- matrices ----
GL(glMatrixMode) { g.matrix_mode = arg(c, 0), ret(c, 0, 1); }
GL(glLoadIdentity) { top() = Mat::identity(), changed(), ret(c, 0, 0); }
GL(glLoadMatrixf) { std::memcpy(top().m, gptr(arg(c, 0)), 64), changed(), ret(c, 0, 1); }
GL(glMultMatrixf) {
    Mat m;
    std::memcpy(m.m, gptr(arg(c, 0)), 64), mult(m), ret(c, 0, 1);
}
GL(glPushMatrix) { stack().push_back(stack().back()), ret(c, 0, 0); }
GL(glPopMatrix) {
    if (stack().size() > 1) stack().pop_back(), changed();
    ret(c, 0, 0);
}
GL(glTranslatef) {
    Mat m = Mat::identity();
    m.m[12] = f(c, 0), m.m[13] = f(c, 1), m.m[14] = f(c, 2), mult(m), ret(c, 0, 3);
}
GL(glScalef) {
    Mat m = Mat::identity();
    m.m[0] = f(c, 0), m.m[5] = f(c, 1), m.m[10] = f(c, 2), mult(m), ret(c, 0, 3);
}
GL(glRotatef) {
    const float a = f(c, 0) * 3.14159265358979f / 180;
    float x = f(c, 1), y = f(c, 2), z = f(c, 3);
    const float len = std::sqrt(x * x + y * y + z * z);
    if (len > 0) {
        x /= len, y /= len, z /= len;
        const float s = std::sin(a), co = std::cos(a), t = 1 - co;
        mult({{x * x * t + co, y * x * t + z * s, x * z * t - y * s, 0, x * y * t - z * s, y * y * t + co, y * z * t + x * s, 0,
               x * z * t + y * s, y * z * t - x * s, z * z * t + co, 0, 0, 0, 0, 1}});
    }
    ret(c, 0, 4);
}
GL(glOrtho) {
    const double l = d(c, 0), r = d(c, 2), b = d(c, 4), t = d(c, 6), n = d(c, 8), fa = d(c, 10);
    Mat m = Mat::identity();
    m.m[0] = (float)(2 / (r - l)), m.m[5] = (float)(2 / (t - b)), m.m[10] = (float)(-2 / (fa - n));
    m.m[12] = (float)(-(r + l) / (r - l)), m.m[13] = (float)(-(t + b) / (t - b)), m.m[14] = (float)(-(fa + n) / (fa - n));
    mult(m), ret(c, 0, 12);
}
GL(glFrustum) {
    const double l = d(c, 0), r = d(c, 2), b = d(c, 4), t = d(c, 6), n = d(c, 8), fa = d(c, 10);
    Mat m{};
    m.m[0] = (float)(2 * n / (r - l)), m.m[5] = (float)(2 * n / (t - b));
    m.m[8] = (float)((r + l) / (r - l)), m.m[9] = (float)((t + b) / (t - b)), m.m[10] = (float)(-(fa + n) / (fa - n)), m.m[11] = -1;
    m.m[14] = (float)(-2 * fa * n / (fa - n));
    mult(m), ret(c, 0, 12);
}

// ---- state ----
void enable(uint32_t cap, bool on) {
    switch (cap) {
    case kTexture2D: g.unit[g.active].on = on; break;
    case kAlphaTest: g.alpha_test = on; break;
    case kFog: g.fog = on; break;
    case kClipPlane0: g.clip = on; break;
    case GL_SCISSOR_TEST: g_scissor = on; [[fallthrough]];
    case GL_BLEND: case GL_DEPTH_TEST: case GL_CULL_FACE: case GL_STENCIL_TEST:
    case GL_POLYGON_OFFSET_FILL: case GL_DITHER:
        on ? glEnable(cap) : glDisable(cap);
        break;
    case 0x0b50: case 0x0ba1: case 0x0b57: case 0x2a02: case 0x0b20: case 0x0b10: case 0x0b41: case 0x0de0:
        break;  // lighting, normalize, colour material, offset lines, smooth lines and points, smooth polygons, 1D textures
    default:
        if (on) once("glEnable of", cap);
    }
}
GL(glEnable) { enable(arg(c, 0), true), ret(c, 0, 1); }
GL(glDisable) { enable(arg(c, 0), false), ret(c, 0, 1); }
GL(glIsEnabled) {
    const uint32_t cap = arg(c, 0);
    const bool on = cap == kTexture2D ? g.unit[g.active].on : cap == kAlphaTest ? g.alpha_test : cap == kFog ? g.fog
                  : cap == kClipPlane0 ? g.clip : glIsEnabled(cap);
    ret(c, on, 1);
}
GL(glAlphaFunc) { g.alpha_func = arg(c, 0), g.alpha_ref = f(c, 1), ret(c, 0, 2); }
GL(glBlendFunc) { glBlendFunc(arg(c, 0), arg(c, 1)), ret(c, 0, 2); }
GL(glDepthFunc) { glDepthFunc(arg(c, 0)), ret(c, 0, 1); }
GL(glDepthMask) { glDepthMask((GLboolean)(arg(c, 0) & 0xff)), ret(c, 0, 1); }
GL(glDepthRange) { glDepthRangef((float)d(c, 0), (float)d(c, 2)), ret(c, 0, 4); }
GL(glCullFace) { glCullFace(arg(c, 0)), ret(c, 0, 1); }
GL(glFrontFace) { glFrontFace(arg(c, 0)), ret(c, 0, 1); }
GL(glColorMask) {
    for (int k = 0; k < 4; k++) g_color_mask[k] = (arg(c, k) & 0xff) != 0;
    glColorMask(arg(c, 0) & 0xff, arg(c, 1) & 0xff, arg(c, 2) & 0xff, arg(c, 3) & 0xff), ret(c, 0, 4);
}
GL(glScissor) { glScissor((GLint)arg(c, 0), (GLint)arg(c, 1), (GLsizei)arg(c, 2), (GLsizei)arg(c, 3)), ret(c, 0, 4); }
GL(glViewport) { glViewport((GLint)arg(c, 0), (GLint)arg(c, 1), (GLsizei)arg(c, 2), (GLsizei)arg(c, 3)), ret(c, 0, 4); }
GL(glPolygonOffset) { glPolygonOffset(f(c, 0), f(c, 1)), ret(c, 0, 2); }
GL(glStencilFunc) { glStencilFunc(arg(c, 0), (GLint)arg(c, 1), arg(c, 2)), ret(c, 0, 3); }
GL(glStencilOp) { glStencilOp(arg(c, 0), arg(c, 1), arg(c, 2)), ret(c, 0, 3); }
GL(glStencilMask) { glStencilMask(arg(c, 0)), ret(c, 0, 1); }
GL(glClearStencil) { glClearStencil((GLint)arg(c, 0)), ret(c, 0, 1); }
GL(glClearColor) {
    for (int k = 0; k < 4; k++) g_clear[k] = f(c, k);
    glClearColor(g_clear[0], g_clear[1], g_clear[2], g_clear[3]), ret(c, 0, 4);
}
GL(glClearDepth) { glClearDepthf((float)d(c, 0)), ret(c, 0, 2); }
GL(glClear) { glClear(arg(c, 0) & (GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT)), ret(c, 0, 1); }
GL(glLineWidth) { glLineWidth(f(c, 0)), ret(c, 0, 1); }
GL(glPointSize) { ret(c, 0, 1); }
GL(glShadeModel) { ret(c, 0, 1); }
GL(glPolygonMode) { ret(c, 0, 2); }
GL(glDrawBuffer) { ret(c, 0, 1); }
GL(glReadBuffer) { ret(c, 0, 1); }
GL(glHint) { ret(c, 0, 2); }
GL(glFinish) { ret(c, 0, 0); }
GL(glFlush) { ret(c, 0, 0); }
GL(glGetError) { ret(c, 0, 0); }
GL(glLockArraysEXT) { ret(c, 0, 2); }
GL(glUnlockArraysEXT) { ret(c, 0, 0); }
GL(glPixelStorei) {
    if (arg(c, 0) == GL_UNPACK_ALIGNMENT) g.unpack = (int)arg(c, 1);
    else if (arg(c, 0) == GL_PACK_ALIGNMENT) g.pack = (int)arg(c, 1);
    else once("glPixelStorei of", arg(c, 0));
    ret(c, 0, 2);
}
// glClipPlane(plane, four doubles): kept in eye space, as OpenGL does.
GL(glClipPlane) {
    const double* e = (const double*)gptr(arg(c, 1));
    Mat inv;
    if (invert(g.modelview.back(), inv))
        for (int k = 0; k < 4; k++)
            g.clip_plane[k] = (float)(e[0] * inv.m[k * 4] + e[1] * inv.m[k * 4 + 1] + e[2] * inv.m[k * 4 + 2] + e[3] * inv.m[k * 4 + 3]);
    ret(c, 0, 2);
}
void fog_param(uint32_t name, float v) {
    switch (name) {
    case 0x0b65: g.fog_mode = (uint32_t)v; break;
    case 0x0b62: g.fog_density = v; break;
    case 0x0b63: g.fog_start = v; break;
    case 0x0b64: g.fog_end = v; break;
    }
}
GL(glFogf) { fog_param(arg(c, 0), f(c, 1)), ret(c, 0, 2); }
GL(glFogi) { fog_param(arg(c, 0), (float)(int32_t)arg(c, 1)), ret(c, 0, 2); }
GL(glFogfv) {
    if (arg(c, 0) == 0x0b66) std::memcpy(g.fog_color, gptr(arg(c, 1)), 16);
    else fog_param(arg(c, 0), *(const float*)gptr(arg(c, 1)));
    ret(c, 0, 2);
}
GL(glFogiv) { fog_param(arg(c, 0), (float)(int32_t)rd(arg(c, 1))), ret(c, 0, 2); }

GL(glGetString) {
    const uint32_t name = arg(c, 0);
    const int k = name == GL_VENDOR ? 0 : name == GL_RENDERER ? 1 : name == GL_VERSION ? 2 : name == GL_EXTENSIONS ? 3 : -1;
    if (k < 0) return ret(c, 0, 1);
    static const char* const kText[] = {"Alice port", "OpenGL ES 3", "1.1", kExtensions};
    if (!g_strings[k]) g_strings[k] = guest_strdup(kText[k]);
    ret(c, g_strings[k], 1);
}
GL(glGetIntegerv) {
    const uint32_t name = arg(c, 0), out = arg(c, 1);
    GLint v[4] = {};
    switch (name) {
    case GL_MAX_TEXTURE_SIZE: glGetIntegerv(name, v), v[0] = std::min(v[0], 4096); break;
    case 0x84e2: v[0] = 2; break;  // texture units
    case 0x0ba0: v[0] = (GLint)g.matrix_mode; break;
    case GL_VIEWPORT: case GL_SCISSOR_BOX:
        glGetIntegerv(name, v);
        for (int k = 0; k < 4; k++) wr(out + 4 * k, (uint32_t)v[k]);
        return ret(c, 0, 2);
    case GL_STENCIL_BITS: v[0] = 8; break;
    case GL_DEPTH_BITS: v[0] = 24; break;
    case GL_RED_BITS: case GL_GREEN_BITS: case GL_BLUE_BITS: case GL_ALPHA_BITS: v[0] = 8; break;
    default: once("glGetIntegerv of", name);
    }
    wr(out, (uint32_t)v[0]), ret(c, 0, 2);
}
GL(glGetFloatv) {
    const uint32_t name = arg(c, 0), out = arg(c, 1);
    if (name == 0x0ba6) std::memcpy(gptr(out), g.modelview.back().m, 64);
    else if (name == 0x0ba7) std::memcpy(gptr(out), g.projection.back().m, 64);
    else if (name == 0x0b00) std::memcpy(gptr(out), g.current, 16);
    else once("glGetFloatv of", name);
    ret(c, 0, 2);
}

// ---- textures ----
GL(glActiveTextureARB) {
    g.active = arg(c, 0) == GL_TEXTURE1 ? 1 : 0;
    glActiveTexture(GL_TEXTURE0 + g.active), ret(c, 0, 1);
}
GL(glClientActiveTextureARB) { g.client_active = arg(c, 0) == GL_TEXTURE1 ? 1 : 0, ret(c, 0, 1); }
GL(glBindTexture) {
    const uint32_t name = arg(c, 1);
    if (arg(c, 0) != kTexture2D) return once("glBindTexture target", arg(c, 0)), ret(c, 0, 2);
    g.unit[g.active].bound = name;
    Tex& t = g.textures[name];
    if (!t.real && name) glGenTextures(1, &t.real);
    glBindTexture(GL_TEXTURE_2D, t.real), ret(c, 0, 2);
}
GL(glGenTextures) {
    static uint32_t next = 0x40000000;
    for (uint32_t k = 0; k < arg(c, 0); k++) wr(arg(c, 1) + 4 * k, next++);
    ret(c, 0, 2);
}
GL(glDeleteTextures) {
    for (uint32_t k = 0; k < arg(c, 0); k++) {
        const uint32_t name = rd(arg(c, 1) + 4 * k);
        const auto it = g.textures.find(name);
        if (it == g.textures.end()) continue;
        glDeleteTextures(1, &it->second.real);
        g.textures.erase(it);
        for (Unit& u : g.unit)
            if (u.bound == name) u.bound = 0;
    }
    ret(c, 0, 2);
}
GL(glIsTexture) { ret(c, g.textures.count(arg(c, 0)) != 0, 1); }
// glTexImage2D(target, level, internal format, w, h, border, format, type, pixels)
GL(glTexImage2D) {
    const int level = (int)arg(c, 1), w = (int)arg(c, 3), h = (int)arg(c, 4);
    const uint32_t internal = arg(c, 2), pixels = arg(c, 8);
    Tex& t = bound_texture();
    if (level == 0) t.no_alpha = opaque_format(internal);
    if (!pixels) {
        glTexImage2D(GL_TEXTURE_2D, level, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    } else {
        const std::vector<uint8_t> p = to_rgba(arg(c, 6), arg(c, 7), w, h, pixels, t.no_alpha);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexImage2D(GL_TEXTURE_2D, level, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, p.data());
    }
    check("glTexImage2D"), ret(c, 0, 9);
}
// glTexSubImage2D(target, level, x, y, w, h, format, type, pixels)
GL(glTexSubImage2D) {
    const int w = (int)arg(c, 4), h = (int)arg(c, 5);
    const std::vector<uint8_t> p = to_rgba(arg(c, 6), arg(c, 7), w, h, arg(c, 8), bound_texture().no_alpha);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexSubImage2D(GL_TEXTURE_2D, (GLint)arg(c, 1), (GLint)arg(c, 2), (GLint)arg(c, 3), w, h, GL_RGBA, GL_UNSIGNED_BYTE, p.data());
    check("glTexSubImage2D"), ret(c, 0, 9);
}
GL(glCopyTexImage2D) {
    glCopyTexImage2D(GL_TEXTURE_2D, (GLint)arg(c, 1), GL_RGBA8, (GLint)arg(c, 3), (GLint)arg(c, 4), (GLsizei)arg(c, 5), (GLsizei)arg(c, 6), 0);
    check("glCopyTexImage2D"), ret(c, 0, 8);
}
GL(glCopyTexSubImage2D) {
    glCopyTexSubImage2D(GL_TEXTURE_2D, (GLint)arg(c, 1), (GLint)arg(c, 2), (GLint)arg(c, 3), (GLint)arg(c, 4), (GLint)arg(c, 5),
                        (GLsizei)arg(c, 6), (GLsizei)arg(c, 7));
    check("glCopyTexSubImage2D"), ret(c, 0, 8);
}
void tex_parameter(uint32_t name, float v) {
    GLint i = (GLint)v;
    if (name == GL_TEXTURE_WRAP_S || name == GL_TEXTURE_WRAP_T) {
        if (i == (GLint)kClamp) i = GL_CLAMP_TO_EDGE;
    } else if (name != GL_TEXTURE_MIN_FILTER && name != GL_TEXTURE_MAG_FILTER) {
        return;
    }
    glTexParameteri(GL_TEXTURE_2D, name, i);
}
GL(glTexParameterf) { tex_parameter(arg(c, 1), f(c, 2)), ret(c, 0, 3); }
GL(glTexParameteri) { tex_parameter(arg(c, 1), (float)(int32_t)arg(c, 2)), ret(c, 0, 3); }
GL(glTexParameterfv) { ret(c, 0, 3); }  // the border colour: ES has no border
void tex_env(uint32_t name, uint32_t mode) {
    if (name != 0x2200) return;  // the environment mode
    if (mode != kModulate && mode != kReplace && mode != kDecal && mode != kAdd && mode != kBlendEnv) once("texture environment", mode);
    g.unit[g.active].env = mode;
}
GL(glTexEnvf) { tex_env(arg(c, 1), (uint32_t)f(c, 2)), ret(c, 0, 3); }
GL(glTexEnvi) { tex_env(arg(c, 1), arg(c, 2)), ret(c, 0, 3); }
GL(glTexEnvfv) {
    if (arg(c, 1) == 0x2201) std::memcpy(g.unit[g.active].env_color, gptr(arg(c, 2)), 16);
    else tex_env(arg(c, 1), (uint32_t) * (const float*)gptr(arg(c, 2)));
    ret(c, 0, 3);
}
// glReadPixels(x, y, w, h, format, type, pixels)
GL(glReadPixels) {
    const int w = (int)arg(c, 2), h = (int)arg(c, 3);
    const uint32_t format = arg(c, 4), out = arg(c, 6);
    if (arg(c, 5) != GL_UNSIGNED_BYTE || w <= 0 || h <= 0) return once("glReadPixels type", arg(c, 5)), ret(c, 0, 7);
    std::vector<uint8_t> p((size_t)w * h * 4);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels((GLint)arg(c, 0), (GLint)arg(c, 1), w, h, GL_RGBA, GL_UNSIGNED_BYTE, p.data());
    const int n = format == GL_RGB || format == kBgr ? 3 : 4;
    const bool swap = format == kBgr || format == kBgra;
    const size_t row = ((size_t)w * n + g.pack - 1) / g.pack * g.pack;
    for (int y = 0; y < h; y++) {
        uint8_t* to = gptr(out) + row * y;
        const uint8_t* s = &p[(size_t)y * w * 4];
        for (int x = 0; x < w; x++, s += 4, to += n) {
            to[0] = s[swap ? 2 : 0], to[1] = s[1], to[2] = s[swap ? 0 : 2];
            if (n == 4) to[3] = s[3];
        }
    }
    ret(c, 0, 7);
}

// ---- vertex arrays ----
void client_state(uint32_t what, bool on) {
    if (what == kVertexArray) g.vertex.on = on;
    else if (what == kColorArray) g.color.on = on;
    else if (what == kTexCoordArray) g.unit[g.client_active].array.on = on;
    else if (what != kNormalArray) once("client state", what);
}
GL(glEnableClientState) { client_state(arg(c, 0), true), ret(c, 0, 1); }
GL(glDisableClientState) { client_state(arg(c, 0), false), ret(c, 0, 1); }
void set_array(Array& a, Context& c) { a.size = (int)arg(c, 0), a.type = arg(c, 1), a.stride = arg(c, 2), a.pointer = arg(c, 3); }
GL(glVertexPointer) { set_array(g.vertex, c), ret(c, 0, 4); }
GL(glColorPointer) { set_array(g.color, c), ret(c, 0, 4); }
GL(glTexCoordPointer) { set_array(g.unit[g.client_active].array, c), ret(c, 0, 4); }
GL(glNormalPointer) { ret(c, 0, 3); }
GL(glDrawElements) { draw_client_arrays(arg(c, 0), 0, (int)arg(c, 1), arg(c, 2), arg(c, 3), true), ret(c, 0, 4); }
GL(glDrawArrays) { draw_client_arrays(arg(c, 0), (int)arg(c, 1), (int)arg(c, 2), 0, 0, false), ret(c, 0, 3); }
GL(glArrayElement) {
    const int i = (int)arg(c, 0);
    if (g.color.on) g.current[3] = 1, fetch(g.color, i, g.current, 4);
    for (Unit& u : g.unit)
        if (u.array.on) fetch(u.array, i, u.coord, 2);
    float p[4] = {0, 0, 0, 1};
    fetch(g.vertex, i, p, 4);
    vertex(p[0], p[1], p[2], p[3]), ret(c, 0, 1);
}

// ---- immediate mode ----
GL(glBegin) { g.begun = arg(c, 0), g.in_begin = true, g.verts.clear(), ret(c, 0, 1); }
GL(glEnd) { draw_immediate(), g.in_begin = false, ret(c, 0, 0); }
void color(float r, float gr, float b, float a) { g.current[0] = r, g.current[1] = gr, g.current[2] = b, g.current[3] = a; }
GL(glColor3f) { color(f(c, 0), f(c, 1), f(c, 2), 1), ret(c, 0, 3); }
GL(glColor4f) { color(f(c, 0), f(c, 1), f(c, 2), f(c, 3)), ret(c, 0, 4); }
GL(glColor3fv) {
    const float* v = (const float*)gptr(arg(c, 0));
    color(v[0], v[1], v[2], 1), ret(c, 0, 1);
}
GL(glColor4fv) {
    const float* v = (const float*)gptr(arg(c, 0));
    color(v[0], v[1], v[2], v[3]), ret(c, 0, 1);
}
GL(glColor3ub) { color((arg(c, 0) & 255) / 255.f, (arg(c, 1) & 255) / 255.f, (arg(c, 2) & 255) / 255.f, 1), ret(c, 0, 3); }
GL(glColor4ub) {
    color((arg(c, 0) & 255) / 255.f, (arg(c, 1) & 255) / 255.f, (arg(c, 2) & 255) / 255.f, (arg(c, 3) & 255) / 255.f), ret(c, 0, 4);
}
GL(glColor3ubv) {
    const uint8_t* v = gptr(arg(c, 0));
    color(v[0] / 255.f, v[1] / 255.f, v[2] / 255.f, 1), ret(c, 0, 1);
}
GL(glColor4ubv) {
    const uint8_t* v = gptr(arg(c, 0));
    color(v[0] / 255.f, v[1] / 255.f, v[2] / 255.f, v[3] / 255.f), ret(c, 0, 1);
}
GL(glTexCoord2f) { g.unit[0].coord[0] = f(c, 0), g.unit[0].coord[1] = f(c, 1), ret(c, 0, 2); }
GL(glTexCoord2fv) { std::memcpy(g.unit[0].coord, gptr(arg(c, 0)), 8), ret(c, 0, 1); }
GL(glMultiTexCoord2fARB) {
    Unit& u = g.unit[arg(c, 0) == GL_TEXTURE1 ? 1 : 0];
    u.coord[0] = f(c, 1), u.coord[1] = f(c, 2), ret(c, 0, 3);
}
GL(glVertex2f) { vertex(f(c, 0), f(c, 1), 0, 1), ret(c, 0, 2); }
GL(glVertex3f) { vertex(f(c, 0), f(c, 1), f(c, 2), 1), ret(c, 0, 3); }
GL(glVertex4f) { vertex(f(c, 0), f(c, 1), f(c, 2), f(c, 3)), ret(c, 0, 4); }
GL(glVertex2fv) {
    const float* v = (const float*)gptr(arg(c, 0));
    vertex(v[0], v[1], 0, 1), ret(c, 0, 1);
}
GL(glVertex3fv) {
    const float* v = (const float*)gptr(arg(c, 0));
    vertex(v[0], v[1], v[2], 1), ret(c, 0, 1);
}
GL(glVertex2i) { vertex((float)(int32_t)arg(c, 0), (float)(int32_t)arg(c, 1), 0, 1), ret(c, 0, 2); }
GL(glNormal3f) { ret(c, 0, 3); }
GL(glNormal3fv) { ret(c, 0, 1); }

// ---- WGL ----
constexpr uint32_t kContext = 0x20000, kDc = 0x10200;
uint32_t g_current_context = 0;
GL(wglCreateContext) { ret(c, host::gl_create() ? kContext : 0, 1); }
GL(wglDeleteContext) { ret(c, 1, 1); }
GL(wglMakeCurrent) {
    const bool on = arg(c, 1) != 0;
    const bool ok = host::gl_make_current(on);
    g_current_context = on && ok ? kContext : 0;
    if (on && ok) {
        g_check = port::setting("ALICE1_GL_CHECK", false);
        int w, h;
        port::game_size(&w, &h);
        make_frame();
        glBindFramebuffer(GL_FRAMEBUFFER, g_frame);
        glViewport(0, 0, w, h);
        glDisable(GL_DITHER);
    }
    ret(c, ok, 2);
}
GL(wglGetCurrentContext) { ret(c, g_current_context, 0); }
GL(wglGetCurrentDC) { ret(c, g_current_context ? kDc : 0, 0); }
GL(wglGetProcAddress) { ret(c, port::gl_proc(gstr(arg(c, 0))), 1); }
GL(wglSwapIntervalEXT) { ret(c, 1, 1); }
GL(wglChoosePixelFormat) { ret(c, 1, 2); }
GL(wglDescribePixelFormat) { describe_pixel_format(arg(c, 3)), ret(c, 1, 4); }
GL(wglSetPixelFormat) { ret(c, 1, 3); }
GL(wglGetPixelFormat) { ret(c, 1, 1); }
GL(wglSwapBuffers) { port::gl_swap(), ret(c, 1, 1); }
GL(wglCopyContext) { ret(c, 0, 3); }
GL(wglCreateLayerContext) { ret(c, 0, 2); }
GL(wglDescribeLayerPlane) { ret(c, 0, 5); }
GL(wglGetLayerPaletteEntries) { ret(c, 0, 5); }
GL(wglRealizeLayerPalette) { ret(c, 0, 3); }
GL(wglSetLayerPaletteEntries) { ret(c, 0, 5); }
GL(wglShareLists) { ret(c, 0, 2); }
GL(wglSwapLayerBuffers) { ret(c, 0, 2); }
GL(wglUseFontBitmapsA) { ret(c, 0, 4); }
GL(wglUseFontOutlinesA) { ret(c, 0, 8); }

}  // namespace
}  // namespace scimitar::imports

uint32_t port::gl_proc(const std::string& name) {
    using namespace scimitar;
    using namespace scimitar::imports;
    static std::map<std::string, uint32_t> made;
    if (const auto it = made.find(name); it != made.end()) return it->second;
    GuestFn fn = nullptr;
    if (const auto it = implemented().find(name); it != implemented().end()) fn = it->second;
    else
        for (int k = 0; k < kTableSize; k++)
            if (name == kTable[k].name) fn = missing_table(std::make_integer_sequence<int, kTableSize>())[k];
    const uint32_t addr = fn ? register_host_function(fn, strdup(name.c_str())) : 0;
    if (!fn) std::fprintf(stderr, "gl: the game asked for %s, which is not known\n", name.c_str());
    return made[name] = addr;
}

void port::game_size(int* w, int* h) {
    int sw, sh;
    host::size(&sw, &sh);
    // The width a multiple of four, as every PC display mode: the game reads the screen back (for a save's
    // picture) into room for rows of width * 3 bytes, which OpenGL pads to four.
    *h = sh, *w = std::min(sw & ~3, (sh * 16 / 9 + 2) & ~3);
    if (*w == (sw & ~3)) *h = std::min(sh, (*w * 9 / 16 + 1) & ~1);
}

void port::gl_swap() {
    using namespace scimitar::imports;
    int w, h, sw, sh;
    game_size(&w, &h), host::size(&sw, &sh);
    const int x = (sw - w) / 2, y = (sh - h) / 2;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, g_frame);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, host::gl_default_framebuffer());
    if (g_scissor) glDisable(GL_SCISSOR_TEST);
    glColorMask(1, 1, 1, 1);
    if (w != sw || h != sh) glClearColor(0, 0, 0, 1), glClear(GL_COLOR_BUFFER_BIT);
    glBlitFramebuffer(0, 0, w, h, x, y, x + w, y + h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    host::gl_swap();
    glBindFramebuffer(GL_FRAMEBUFFER, g_frame);
    if (g_scissor) glEnable(GL_SCISSOR_TEST);
    glColorMask(g_color_mask[0], g_color_mask[1], g_color_mask[2], g_color_mask[3]);
    glClearColor(g_clear[0], g_clear[1], g_clear[2], g_clear[3]);
}
