// ============================================================
// hp_display.cpp — 植物 / 僵尸 / 障碍物血量显示（ECLISE 9.8.1）
//
// 当前版本（v1，已静态核对 v7a 偏移）：
//   * 植物：通过 Board + 1348 的 PlantGroupSubsystem 枚举（弱引用解析），
//     读取 PlantGroup + 112 的 std::vector<RtWeakPtr<Plant>>，逐个解析为
//     Plant*，读 m_health@216 / m_healthMax@220（int），m_row@152 /
//     m_column@156 定位；帧末以 GLES2 自绘“血条 + cur/max”。
//   * 僵尸 / 障碍物：v1 尚未枚举（见文末限制），不绘制也不会触发崩溃。
//   * arm64：偏移尚未逆向，模块可编译，运行时只打印一次不支持日志。
//
// 逆向依据（work/newfeat/hp/funcs/*.c，9.8.1 armeabi-v7a）：
//   - sub_764238 (Board::InitLevel) 末尾: v112 = sub_F1A80C(v111);
//     v113 = sub_7660F8(a1, v112); if (v113) *(a1 + 1348) = v113;
//     => Board+1348 = PlantGroupSubsystem*（sub_F1ACA4 构造）。
//   - sub_F1ACA4: memset(a1+16, 0, 0x18) —— 子系统 +16 起为
//     std::vector<RtWeakPtr<PlantGroup>>（begin/end/cap 三指针）。
//   - sub_F1BB98 / sub_F1BD24: 遍历 *(a2+16) .. *(a2+20)，步长 8，
//     经 sub_11404EC / sub_11465A4 / sub_112F6AC / sub_114618C /
//     sub_1142508 解析 RtWeakPtr → 对象指针。
//   - sub_F1C0D4(PlantGroup*, weakPlant): sub_FA1B74(a1+112, weak) 入队；
//     sub_FA21A0 构造 PlantGroup 时清零 +108/+112/+116/+120。
//   - Plant 反射 funcs/ee37dc.c: m_row@152,m_column@156,m_isOnBoard@160,
//     m_isDead@163,m_health@216,m_healthMax@220。
// ============================================================
#include "hp_display.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sys/mman.h>
#include <unistd.h>

#include <GLES2/gl2.h>

#include "components/rfl_overlay_ttf.h"
#include "lzt_core.h"
#include "lzt_hooks.h"
#include "offsets.h"
#include "rfl_features.h"
#include "settings/settings_framework.h"

extern bool view_angle_state_high();

namespace lzt_hp_display {
namespace {

constexpr const char* kSettingKey = "LztShowHealthBars";

#ifdef __arm__
// ---- 9.8.1 armeabi-v7a 逆向偏移（见文件头证据）----
constexpr uintptr_t OFF_GET_PLANT_GROUP_SUBSYSTEM_FROM_BOARD = 1348;
constexpr uintptr_t PGSUBSYS_GROUPS_BEGIN = 16;
constexpr uintptr_t PGSUBSYS_GROUPS_END   = 20;
constexpr uintptr_t PLANTGROUP_PLANTS_BEGIN = 112;
constexpr uintptr_t PLANTGROUP_PLANTS_END   = 116;
constexpr uintptr_t PLANT_ROW    = 152; // int
constexpr uintptr_t PLANT_COLUMN = 156; // int
constexpr uintptr_t PLANT_ON_BOARD = 160; // bool
constexpr uintptr_t PLANT_IS_DEAD  = 163; // bool
constexpr uintptr_t PLANT_HEALTH     = 216; // int
constexpr uintptr_t PLANT_HEALTH_MAX = 220; // int
constexpr uintptr_t PLANT_HEALTH_F32 = 132; // float m_PlantHealth


// 植物本帧是否实际被绘制：Plant::Draw = v7a sub_EEC318（vtable slot28）。
// 奖励/过关道具展示、暂停等界面不绘制棋盘植物时，血量浮层也必须隐藏。
using PlantDrawHookFn = int (*)(uintptr_t self, uintptr_t gfx);
static PlantDrawHookFn g_origPlantDraw = nullptr;
alignas(32) uint8_t g_plantDrawTramp[lzt_hooks::TRAMPOLINE_SIZE] = {};
static unsigned long long g_frameSeq = 0;
static unsigned long long g_lastPlantDrawSeq = 0;
static std::atomic<unsigned> g_plantDrawCount{0};
__attribute__((noinline)) int hk_plant_draw_brief(uintptr_t self, uintptr_t gfx) {
    g_lastPlantDrawSeq = g_frameSeq;
    g_plantDrawCount.fetch_add(1, std::memory_order_relaxed);
    return g_origPlantDraw ? g_origPlantDraw(self, gfx) : 0;
}

// RtWeakPtr 解析辅助（9.8.1 v7a；被编译器内联到所有弱引用使用点的公共子函数）
using WeakIsValidFn = int (*)(uintptr_t wp);
using RegistryFn    = int (*)();
using MakeIterFn    = void (*)(uintptr_t out, int reg, uintptr_t wp);
using IterIsEndFn   = int (*)(uintptr_t it);
using IterGetKeyFn  = uintptr_t (*)(uintptr_t it);
using RegLookupFn   = int (*)(int reg, uintptr_t key);
using NodeGetObjFn  = int (*)(int node, uintptr_t it);
using WeakDtorFn    = void (*)(uintptr_t wp);
constexpr uintptr_t OFF_WEAK_IS_VALID = 0x2B9CB0; // sub_2B9CB0
constexpr uintptr_t OFF_REGISTRY      = 0x11404EC; // sub_11404EC
constexpr uintptr_t OFF_MAKE_ITER     = 0x11465A4; // sub_11465A4
constexpr uintptr_t OFF_ITER_IS_END   = 0x112F7A8; // sub_112F7A8
constexpr uintptr_t OFF_ITER_GET_KEY  = 0x112F6AC; // sub_112F6AC
constexpr uintptr_t OFF_REG_LOOKUP    = 0x114618C; // sub_114618C
constexpr uintptr_t OFF_NODE_GET_OBJ  = 0x1142508; // sub_1142508
constexpr uintptr_t OFF_WEAK_DTOR     = 0x112F680; // sub_112F680
#elif defined(__aarch64__)
constexpr uintptr_t OFF_GET_PLANT_GROUP_SUBSYSTEM_FROM_BOARD = 0;
constexpr uintptr_t PGSUBSYS_GROUPS_BEGIN = 16;
constexpr uintptr_t PGSUBSYS_GROUPS_END   = 20;
constexpr uintptr_t PLANTGROUP_PLANTS_BEGIN = 112;
constexpr uintptr_t PLANTGROUP_PLANTS_END   = 116;
constexpr uintptr_t PLANT_ROW    = 152;
constexpr uintptr_t PLANT_COLUMN = 156;
constexpr uintptr_t PLANT_ON_BOARD = 160;
constexpr uintptr_t PLANT_IS_DEAD  = 163;
constexpr uintptr_t PLANT_HEALTH     = 216;
constexpr uintptr_t PLANT_HEALTH_MAX = 220;
constexpr uintptr_t PLANT_HEALTH_F32 = 132;
#else
#error "hp_display: unsupported architecture"
#endif

std::atomic<bool> g_enabled{false};
std::atomic<bool> g_settingLoaded{false};
std::atomic<bool> g_inited{false};
std::atomic<bool> g_reportedNoSub{false};
std::atomic<bool> g_reportedDraw{false};
uintptr_t g_base = 0;

// 解析 RtWeakPtr（8 字节句柄）→ 对象指针；等价于各处内联的
// sub_2B9CB0 + sub_11404EC + sub_11465A4 + ... 序列。
uintptr_t resolve_weak(uintptr_t wp) {
#ifdef __arm__
    if (!wp || !g_base) return 0;
    if (!reinterpret_cast<WeakIsValidFn>(g_base + OFF_WEAK_IS_VALID)(wp)) return 0;
    int reg = reinterpret_cast<RegistryFn>(g_base + OFF_REGISTRY)();
    if (!reg) return 0;
    uint64_t it = 0;
    reinterpret_cast<MakeIterFn>(g_base + OFF_MAKE_ITER)(reinterpret_cast<uintptr_t>(&it), reg, wp);
    int obj = 0;
    if (!reinterpret_cast<IterIsEndFn>(g_base + OFF_ITER_IS_END)(reinterpret_cast<uintptr_t>(&it))) {
        uintptr_t key = reinterpret_cast<IterGetKeyFn>(g_base + OFF_ITER_GET_KEY)(reinterpret_cast<uintptr_t>(&it));
        int node = reinterpret_cast<RegLookupFn>(g_base + OFF_REG_LOOKUP)(reg, key);
        if (node) obj = reinterpret_cast<NodeGetObjFn>(g_base + OFF_NODE_GET_OBJ)(node, reinterpret_cast<uintptr_t>(&it));
    }
    reinterpret_cast<WeakDtorFn>(g_base + OFF_WEAK_DTOR)(reinterpret_cast<uintptr_t>(&it));
    return static_cast<uintptr_t>(obj);
#else
    (void)wp;
    return 0;
#endif
}


uintptr_t get_board() {
    if (!g_base) return 0;
    uintptr_t disp = *reinterpret_cast<volatile uintptr_t*>(g_base + OFF_G_DisplayInfo);
    if (!disp) return 0;
    return *reinterpret_cast<volatile uintptr_t*>(disp + DISPLAYINFO_BOARD);
}

void load_persisted_if_needed() {
    if (g_settingLoaded.load(std::memory_order_acquire)) return;
    if (lzt_core::base() == 0) return;
    bool on = lzt_settings::config::query_bool(kSettingKey, false);
    g_enabled.store(on, std::memory_order_release);
    g_settingLoaded.store(true, std::memory_order_release);
    lzt_core::log_write("[HP] persisted setting loaded: showHealthBars=%d", on ? 1 : 0);
}

// ============================================================
// GLES2：纯色 program（血条/底衬/边缘）+ 纹理 program（TTF 数字）
// ============================================================
struct ColorVertex { float x, y; };
struct TexVertex { float x, y, u, v; };

GLuint g_colorProg = 0; GLint g_colorLocColor = -1;
GLuint g_texProg = 0, g_tex = 0; GLint g_texLocColor = -1, g_texLocTex = -1;
bool g_glReady = false;
float g_viewW = 960.0f, g_viewH = 540.0f;

GLuint compile_shader(GLenum type, const char* src) {
    GLuint sh = glCreateShader(type);
    if (!sh) return 0;
    glShaderSource(sh, 1, &src, nullptr);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        glDeleteShader(sh);
        return 0;
    }
    return sh;
}

GLuint link_program(const char* vsrc, const char* fsrc) {
    GLuint vs = compile_shader(GL_VERTEX_SHADER, vsrc);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fsrc);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        return 0;
    }
    GLuint prog = glCreateProgram();
    if (!prog) { glDeleteShader(vs); glDeleteShader(fs); return 0; }
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glBindAttribLocation(prog, 0, "aPos");
    if (strstr(vsrc, "aTex")) glBindAttribLocation(prog, 1, "aTex");
    glLinkProgram(prog);
    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    glDeleteShader(vs);
    glDeleteShader(fs);
    if (!ok) { glDeleteProgram(prog); return 0; }
    return prog;
}

const char* kColorVs =
    "attribute vec4 aPos;\n"
    "void main() { gl_Position = vec4(aPos.xy, 0.0, 1.0); }\n";
const char* kColorFs =
    "precision mediump float;\n"
    "uniform vec4 uColor;\n"
    "void main() { gl_FragColor = uColor; }\n";
const char* kTexVs =
    "attribute vec4 aPos;\n"
    "attribute vec2 aTex;\n"
    "varying vec2 vTex;\n"
    "void main() { gl_Position = vec4(aPos.xy, 0.0, 1.0); vTex = aTex; }\n";
const char* kTexFs =
    "precision mediump float;\n"
    "varying vec2 vTex;\n"
    "uniform sampler2D uTex;\n"
    "uniform vec4 uColor;\n"
    "void main() {\n"
    "  float a = texture2D(uTex, vTex).a;\n"
    "  gl_FragColor = vec4(uColor.rgb, uColor.a * a);\n"
    "}\n";

bool gl_init() {
    g_colorProg = link_program(kColorVs, kColorFs);
    g_texProg = link_program(kTexVs, kTexFs);
    if (!g_colorProg || !g_texProg) {
        if (g_colorProg) glDeleteProgram(g_colorProg);
        if (g_texProg) glDeleteProgram(g_texProg);
        g_colorProg = g_texProg = 0;
        return false;
    }
    g_colorLocColor = glGetUniformLocation(g_colorProg, "uColor");
    g_texLocColor = glGetUniformLocation(g_texProg, "uColor");
    g_texLocTex = glGetUniformLocation(g_texProg, "uTex");
    glGenTextures(1, &g_tex);
    if (!g_tex) return false;
    glBindTexture(GL_TEXTURE_2D, g_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_ALPHA, kRflOverlayAtlasW, kRflOverlayAtlasH, 0,
                 GL_ALPHA, GL_UNSIGNED_BYTE, kRflOverlayAtlas);
    glBindTexture(GL_TEXTURE_2D, 0);
    lzt_core::log_write("[HP] gl_init colorProg=%u texProg=%u locColor=%d locTex=%d tex=%u err=0x%x",
                        (unsigned)g_colorProg, (unsigned)g_texProg, (int)g_colorLocColor, (int)g_texLocTex, (unsigned)g_tex, (unsigned)glGetError());
    return g_colorLocColor >= 0 && g_texLocColor >= 0 && g_texLocTex >= 0;
}

inline float px_to_ndc_x(float px) { return px / g_viewW * 2.0f - 1.0f; }
inline float px_to_ndc_y(float py) { return 1.0f - py / g_viewH * 2.0f; }

// 以像素矩形画纯色 quad（top-left 原点）
void color_rect(float x, float y, float w, float h, float r, float g, float b, float a) {
    if (w <= 0.0f || h <= 0.0f) return;
    float x0 = px_to_ndc_x(x), y0 = px_to_ndc_y(y);
    float x1 = px_to_ndc_x(x + w), y1 = px_to_ndc_y(y + h);
    ColorVertex vtx[6] = {
        {x0, y0}, {x1, y0}, {x0, y1},
        {x1, y0}, {x1, y1}, {x0, y1},
    };
    glUniform4f(g_colorLocColor, r, g, b, a);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(ColorVertex), &vtx[0].x);
    glEnableVertexAttribArray(0);
    glDrawArrays(GL_TRIANGLES, 0, 6);
}

float text_width(const char* s, float fontPx) {
    float sc = fontPx / kRflOverlayBaseSize;
    float w = 0.0f;
    for (const char* p = s; *p; ++p) {
        unsigned char ch = static_cast<unsigned char>(*p);
        if (ch < 32 || ch > 126) ch = '?';
        w += kRflOverlayGlyphs[ch - 32].advance * sc;
    }
    return w;
}

// 画一段文本（TTF 图集），单次绘制，颜色由 uColor 决定。
// 外层调用方自行以 +1,+1 偏移画一次深色阴影，避免把阴影画成“第二个数值”。
void draw_text(float x, float y, const char* s, float fontPx, float r, float g, float b, float a) {
    const float sc = fontPx / kRflOverlayBaseSize;
    static TexVertex buf[6 * 256];
    int vc = 0;
    float cx = x;
    for (const char* p = s; *p && vc + 6 <= 6 * 256; ++p) {
        unsigned char ch = static_cast<unsigned char>(*p);
        if (ch < 32 || ch > 126) ch = '?';
        const RflOverlayGlyph& gl = kRflOverlayGlyphs[ch - 32];
        float gw = gl.w * sc, gh = gl.h * sc;
        float u0 = static_cast<float>(gl.x) / kRflOverlayAtlasW;
        float v0 = static_cast<float>(gl.y) / kRflOverlayAtlasH;
        float u1 = static_cast<float>(gl.x + gl.w) / kRflOverlayAtlasW;
        float v1 = static_cast<float>(gl.y + gl.h) / kRflOverlayAtlasH;
        float x0 = px_to_ndc_x(cx), y0 = px_to_ndc_y(y);
        float x1 = px_to_ndc_x(cx + gw), y1 = px_to_ndc_y(y + gh);
        TexVertex* v = &buf[vc];
        v[0] = {x0, y0, u0, v0};
        v[1] = {x1, y0, u1, v0};
        v[2] = {x0, y1, u0, v1};
        v[3] = {x1, y0, u1, v0};
        v[4] = {x1, y1, u1, v1};
        v[5] = {x0, y1, u0, v1};
        vc += 6;
        cx += gl.advance * sc;
    }
    if (vc <= 0) return;
    GLfloat col[4] = {r, g, b, a};
    glUniform4fv(g_texLocColor, 1, col);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(TexVertex), &buf[0].x);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(TexVertex), &buf[0].u);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glDrawArrays(GL_TRIANGLES, 0, vc);
}

// grid(col,row) → 屏幕像素（top-left 原点）。v1 初版采用标准 9×5 草坪的
// 归一化布局估算（棋盘约位于屏宽 12%..89% / 屏高 24%..80%）；实际设备若
// 有黑边/挖孔/非 16:9，此处是唯一需要按截图标定的函数。
void grid_to_screen(int col, int row, float* outX, float* outY) {
    if (col < 0) col = 0; if (col > 8) col = 8;
    if (row < 0) row = 0; if (row > 4) row = 4;
    // 宽屏手机(>1.95:1，2700x1224 截图实测)：植物贴图中心列间距约 0.0635W，
    // 第0列中心约 0.4317W（豌豆射手/寒冰射手等实测），行中心 0.1656H+0.16135H*row。
    // 16:9 模拟器沿用 960x540 实测标定。
    if (g_viewW / g_viewH > 1.95f) {
        *outX = g_viewW * (0.4317f + 0.0635f * static_cast<float>(col));
        *outY = g_viewH * (0.1656f + 0.16135f * static_cast<float>(row));
    } else {
        *outX = g_viewW * (0.397f + 0.531f * (static_cast<float>(col) + 0.5f) / 9.0f);
        static const float kRows169[5] = {0.3222f, 0.4481f, 0.5741f, 0.7000f, 0.8259f};
        *outY = g_viewH * kRows169[row];
    }
}

void draw_bar_at(float cx, float cy, float frac, const char* label) {
    const float barW = (g_viewW >= 1200.0f) ? 58.0f : 42.0f;
    const float barH = (g_viewH >= 650.0f) ? 7.0f : 5.0f;
    const float fontPx = (g_viewW >= 1200.0f) ? 17.0f : 13.0f;
    const float pad = 2.0f;
    // 血条放在实体上方（cy 是实体中心估算，上移 52px 左右）
    float bx = cx - barW * 0.5f;
    float by = cy - (g_viewH >= 650.0f ? 76.0f : 56.0f);
    if (frac < 0.0f) frac = 0.0f;
    if (frac > 1.0f) frac = 1.0f;

    // 颜色档位：绿 ≥50% / 黄 ≥25% / 红
    float r = 0.95f, g = 0.22f, b = 0.18f;
    if (frac >= 0.5f) { r = 0.22f; g = 0.86f; b = 0.30f; }
    else if (frac >= 0.25f) { r = 0.98f; g = 0.80f; b = 0.16f; }

    // 底衬（半透明黑 + 亮边）+ 填充
    color_rect(bx - pad, by - pad, barW + 2 * pad, barH + 2 * pad, 0.04f, 0.05f, 0.07f, 0.78f);
    color_rect(bx, by, barW, barH, 0.16f, 0.17f, 0.20f, 0.92f);
    float fw = (barW - 2.0f) * frac;
    if (fw > 0.0f) color_rect(bx + 1.0f, by + 1.0f, fw, barH - 2.0f, r, g, b, 0.98f);

    // 数字 cur/max：水平居中在血条上方
    float tw = text_width(label, fontPx);
    draw_text(bx + (barW - tw) * 0.5f, by - fontPx - 1.0f, label, fontPx, 0.97f, 0.98f, 0.93f, 1.0f);
}

// 读取一个 Plant 的血量并绘制；返回 true 表示画了。
bool draw_plant(uintptr_t plant) {
    if (!plant) return false;
    // 未上草皮 / 已死亡：不显示（保留 m_isOnBoard 判断，避免育婴/卡片态）
    if (*reinterpret_cast<volatile uint8_t*>(plant + PLANT_ON_BOARD) == 0) return false;
    if (*reinterpret_cast<volatile uint8_t*>(plant + PLANT_IS_DEAD) != 0) return false;
    int cur = *reinterpret_cast<volatile int*>(plant + PLANT_HEALTH);
    int max = *reinterpret_cast<volatile int*>(plant + PLANT_HEALTH_MAX);
    if (max <= 0 || max > 100000000) return false;
    if (cur < 0) cur = 0;
    if (cur > max) cur = max;
    int col = *reinterpret_cast<volatile int*>(plant + PLANT_COLUMN);
    int row = *reinterpret_cast<volatile int*>(plant + PLANT_ROW);
    if (col < 0 || col > 8 || row < 0 || row > 4) return false;
    float sx = 0.0f, sy = 0.0f;
    grid_to_screen(col, row, &sx, &sy);
    char label[32];
    snprintf(label, sizeof(label), "%d/%d", cur, max);
    draw_bar_at(sx, sy, static_cast<float>(cur) / static_cast<float>(max), label);
    return true;
}

void overlay_draw() {
    load_persisted_if_needed();
    if (!g_enabled.load(std::memory_order_acquire)) return;
#ifdef __arm__
    uintptr_t base = lzt_core::base();
    if (!base) base = g_base;
    if (!base) return;
    g_base = base;
    uintptr_t board = get_board();
    if (!board) return;

#ifdef __arm__
    // 每帧序号：本帧原 Draw 中若未调用 Plant::Draw（奖励/道具展示、过场等），
    // g_lastPlantDrawSeq 不会等于刚自增后的 seq-1，则不绘制血量。
    ++g_frameSeq;
    static bool s_visHiddenLogged = false;
    if (g_lastPlantDrawSeq + 1ULL != g_frameSeq) {
        if (!s_visHiddenLogged) {
            lzt_core::log_write("[HP][HIDE] plants not drawn this frame (seq=%llu lastPlantDraw=%llu) -> hide HP",
                g_frameSeq, g_lastPlantDrawSeq);
            s_visHiddenLogged = true;
        }
        return;
    }
    if (s_visHiddenLogged) {
        lzt_core::log_write("[HP][SHOW] plants drawn again (seq=%llu) -> show HP", g_frameSeq);
        s_visHiddenLogged = false;
    }

    // 暂停隐藏：游戏暂停时全局时钟(dword_1E474F4+36)停止推进（冷却也冻结）。
    // 连续 4 帧时钟不变判定为暂停/暂停页，隐藏血量；恢复推进后自动重新显示。
    {
        uintptr_t clk = *reinterpret_cast<volatile uintptr_t*>(g_base + 0x1E474F4);
        float nowGame = clk ? *reinterpret_cast<volatile float*>(clk + 36) : 0.0f;
        static float s_lastClk = -1.0f;
        static unsigned s_staleFrames = 0;
        static bool s_pauseLogged = false;
        if (clk && nowGame > 0.0f && nowGame < 1.0e9f) {
            if (s_lastClk >= 0.0f && nowGame == s_lastClk) {
                if (s_staleFrames < 1000000u) ++s_staleFrames;
            } else {
                if (s_pauseLogged) {
                    lzt_core::log_write("[HP][PAUSE] clock resumed now=%.4f -> show HP", (double)nowGame);
                    s_pauseLogged = false;
                }
                s_staleFrames = 0;
            }
            s_lastClk = nowGame;
            if (s_staleFrames >= 4u) {
                if (!s_pauseLogged) {
                    lzt_core::log_write("[HP][PAUSE] clock frozen %.4f for %u frames -> hide HP", (double)nowGame, s_staleFrames);
                    s_pauseLogged = true;
                }
                return;
            }
        }
    }
#endif

    GLint prevProg = 0, prevActive = GL_TEXTURE0, prevTex = 0, prevFbo = 0;
    GLint prevVp[4] = {0, 0, 0, 0};
    glGetIntegerv(GL_CURRENT_PROGRAM, &prevProg);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prevActive);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prevFbo);
    glGetIntegerv(GL_VIEWPORT, prevVp);
    if (prevVp[2] <= 0 || prevVp[3] <= 0) return;
    g_viewW = static_cast<float>(prevVp[2]);
    g_viewH = static_cast<float>(prevVp[3]);

    if (!g_glReady || !glIsProgram(g_colorProg) || !glIsProgram(g_texProg) || !glIsTexture(g_tex)) {
        g_glReady = false;
        if (!gl_init()) return;
        g_glReady = true;
    }

    // 取出 Board+1348 的 PlantGroupSubsystem；可能尚未创建（菜单/加载态）
    uintptr_t subsys = *reinterpret_cast<volatile uintptr_t*>(board + OFF_GET_PLANT_GROUP_SUBSYSTEM_FROM_BOARD);
    if (!subsys) {
        if (!g_reportedNoSub.exchange(true)) {
            lzt_core::log_write("[HP] enabled but Board+%lu PlantGroupSubsystem is null; wait for level",
                                static_cast<unsigned long>(OFF_GET_PLANT_GROUP_SUBSYSTEM_FROM_BOARD));
        }
        return;
    }

    // 保存并设置 GL 状态（与 rfl overlay 相同的安全子集）
    GLint prevArrBuf = 0, prevElemBuf = 0;
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &prevArrBuf);
    glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &prevElemBuf);
    GLboolean prevBlend = glIsEnabled(GL_BLEND);
    GLboolean prevDepth = glIsEnabled(GL_DEPTH_TEST);
    GLboolean prevCull = glIsEnabled(GL_CULL_FACE);
    GLboolean prevScissor = glIsEnabled(GL_SCISSOR_TEST);
    GLboolean prevStencil = glIsEnabled(GL_STENCIL_TEST);

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, static_cast<GLsizei>(g_viewW), static_cast<GLsizei>(g_viewH));
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_STENCIL_TEST);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);

    // 1) 收集植物血量数字
    uintptr_t begin = *reinterpret_cast<volatile uintptr_t*>(subsys + PGSUBSYS_GROUPS_BEGIN);
    uintptr_t end = *reinterpret_cast<volatile uintptr_t*>(subsys + PGSUBSYS_GROUPS_END);
    int drawn = 0, groups = 0, plants = 0;
    if (begin && end && end > begin && (end - begin) <= 4096 * 8) {
        // 先把要画的 label 收集起来，再统一切到纹理 program 画数字。
        struct BarItem { float x, y, frac; float halfTile; char label[32]; };
        static BarItem items[256];
        int nItems = 0;
        for (uintptr_t p = begin; p + 8 <= end && groups < 512; p += 8, ++groups) {
            uintptr_t pg = resolve_weak(p);
            if (!pg) continue;
            uintptr_t pb = *reinterpret_cast<volatile uintptr_t*>(pg + PLANTGROUP_PLANTS_BEGIN);
            uintptr_t pe = *reinterpret_cast<volatile uintptr_t*>(pg + PLANTGROUP_PLANTS_END);
            if (!pb || !pe || pe <= pb || (pe - pb) > 1024 * 8) continue;
            for (uintptr_t q = pb; q + 8 <= pe && plants < 2048; q += 8, ++plants) {
                uintptr_t plant = resolve_weak(q);
                if (!plant) continue;
                if (*reinterpret_cast<volatile uint8_t*>(plant + PLANT_ON_BOARD) == 0) continue;
                if (*reinterpret_cast<volatile uint8_t*>(plant + PLANT_IS_DEAD) != 0) continue;
                // Plant 实际血量在 m_PlantHealth(+132, float)；BoardEntity +216/+220 对 Plant 未使用(0/-1)。
                float fhp = *reinterpret_cast<volatile float*>(plant + PLANT_HEALTH_F32);
                if (!(fhp > 0.0f) || fhp > 1.0e7f) continue;
                int cur = static_cast<int>(fhp + 0.5f);
                int col = *reinterpret_cast<volatile int*>(plant + PLANT_COLUMN);
                int row = *reinterpret_cast<volatile int*>(plant + PLANT_ROW);
                if (col < 0 || col > 8 || row < 0 || row > 4) continue;
                if (nItems >= 256) break;
                float sx = 0.0f, sy = 0.0f;
                grid_to_screen(col, row, &sx, &sy);
                // 水平定位：按当前相机渲染X(b36)+UI缩放后的 Plant 原始坐标(raw +20)，
                // 再乘引擎最终坐标系数 45/64（模拟器实测）。相机平移时血量跟随植物；
                // 纵向沿用静态行布局（两版手机截图纵向均正确）。
#ifdef __arm__
                float rawX = *reinterpret_cast<volatile float*>(plant + 20);
                float rawY = *reinterpret_cast<volatile float*>(plant + 24);
                uintptr_t uic = *reinterpret_cast<volatile uintptr_t*>(g_base + OFF_G_UIScaleContext);
                float uis = uic ? *reinterpret_cast<volatile float*>(uic + UISCALE_VALUE) : 0.0f;
                int camRX = *reinterpret_cast<volatile int*>(board + BOARD_CAM_RENDER_X);
                int camRY = *reinterpret_cast<volatile int*>(board + 40);
                float boardScale = *reinterpret_cast<volatile float*>(board + BOARD_280);
                if (boardScale < 0.1f || boardScale > 10.0f) boardScale = 1.0f;
                if (rawX > 0.0f && rawX < 100000.0f && uis > 0.01f && uis < 100.0f) {
                    float staticX = sx;
                    // 精确还原引擎屏幕坐标（v7a）：
                    //   boardX = b281 + b280*(uiScale*rawX - b281 + camR36)
                    //   screenX = boardX * (GL目标宽 / DisplayInfo.screenWidth)
                    // 其中 b281/b280/camR36 是 Board 字段；DisplayInfo.screenW 与 GL 视口不同
                    // （模拟器1365 vs 960，手机3388 vs 2700），所以不能把 boardX 直接当屏幕像素。
                    float b281 = *reinterpret_cast<volatile float*>(board + BOARD_281);
                    uintptr_t disp = *reinterpret_cast<volatile uintptr_t*>(g_base + OFF_G_DisplayInfo);
                    int dispW = disp ? *reinterpret_cast<volatile int*>(disp + DISPLAYINFO_SCREEN_WIDTH) : 0;
                    float boardX = b281 + boardScale * (uis * rawX - b281 + static_cast<float>(camRX));
                    float renderScale = dispW > 0 ? (g_viewW / static_cast<float>(dispW)) : 1.0f;
                    sx = boardX * renderScale;
                    // 调试日志（约每 180 次植物绘制一条）：完整相机/原始坐标/缩放/推导值。
                    static unsigned s_posTick = 0;
                    // 垂直同源公式：rawY 是贴图锚点，实测格中心 rawY≈锚点-17.5；
                    // boardY=b282+b280*(ui*(rawY-17.5)-b282+camRY)，再乘 GLH/DisplayInfo.screenH；
                    // 半格高=38(原始格高76的一半)*ui*b280*rScaleY（高/低视角自动适配）。
                    int dispH = disp ? *reinterpret_cast<volatile int*>(disp + DISPLAYINFO_SCREEN_HEIGHT) : 0;
                    float rScaleY = dispH > 0 ? (g_viewH / static_cast<float>(dispH)) : 1.0f;
                    float b282 = *reinterpret_cast<volatile float*>(board + 868);
                    float tileCenterRawY = rawY - 17.5f;
                    float boardY = b282 + boardScale * (uis * tileCenterRawY - b282 + static_cast<float>(camRY));
                    float dynamicSy = boardY * rScaleY;
                    float dynamicHalfTile = 38.0f * uis * boardScale * rScaleY;
                    if (dynamicSy > 0.0f && dynamicSy < 100000.0f && dynamicHalfTile > 4.0f && dynamicHalfTile < 1000.0f) {
                        sy = dynamicSy;
                    }
                    if ((s_posTick++ % 180u) == 0u) {
                        lzt_core::log_write("[HP][POS] plant=%p col=%d row=%d hp=%d raw=(%.1f,%.1f) ui=%.3f "
                            "camR=(%d,%d) b280=%.4f b281=%.1f b282=%.1f b283=%d b284=%d viewHigh=%d dispW=%d view=%.0fx%.0f "
                            "boardX=%.1f rScale=%.5f sx: static=%.1f -> dyn=%.1f sy=%.1f boardY=%.1f dispH=%d rScaleY=%.5f halfTile=%.1f",
                            (void*)plant, col, row, cur, (double)rawX, (double)rawY, (double)uis,
                            camRX, camRY, (double)boardScale, (double)b281,
                            (double)*(volatile float*)(board + 868),
                            (int)*(volatile int*)(board + BOARD_283), (int)*(volatile int*)(board + BOARD_284),
                            view_angle_state_high() ? 1 : 0, dispW, (double)g_viewW, (double)g_viewH,
                            (double)boardX, (double)renderScale, (double)staticX, (double)sx, (double)sy,
                            (double)boardY, dispH, (double)rScaleY, (double)dynamicHalfTile);
                    }
                }
#endif
                BarItem& it = items[nItems++];
                it.x = sx; it.y = sy;
                it.halfTile = 0.0f;
#ifdef __arm__
                if (rawY > 0.0f && rawY < 100000.0f && uis > 0.01f && uis < 100.0f) {
                    uintptr_t disp2 = *reinterpret_cast<volatile uintptr_t*>(g_base + OFF_G_DisplayInfo);
                    int dh = disp2 ? *reinterpret_cast<volatile int*>(disp2 + DISPLAYINFO_SCREEN_HEIGHT) : 0;
                    if (dh > 0) {
                        float rsy = g_viewH / static_cast<float>(dh);
                        float ht = 38.0f * uis * boardScale * rsy;
                        if (ht > 4.0f && ht < 1000.0f) it.halfTile = ht;
                    }
                }
#endif
                it.frac = -1.0f; // 仅数字（最大血量尚未定位）
                snprintf(it.label, sizeof(it.label), "%d", cur);
            }
        }
        // 纯色部分（数字模式 frac<0 时跳过）
        const float barW = (g_viewW >= 1200.0f) ? 58.0f : 42.0f;
        const float barH = (g_viewH >= 650.0f) ? 7.0f : 5.0f;
        const float pad = 2.0f;
        for (int i = 0; i < nItems; ++i) {
            const BarItem& it = items[i];
            if (it.frac < 0.0f) continue; // 仅数字
            float bx = it.x - barW * 0.5f;
            float by = it.y - (g_viewH >= 650.0f ? 76.0f : 56.0f);
            float frac = it.frac > 1.0f ? 1.0f : it.frac;
            float r = 0.95f, g = 0.22f, b = 0.18f;
            if (frac >= 0.5f) { r = 0.22f; g = 0.86f; b = 0.30f; }
            else if (frac >= 0.25f) { r = 0.98f; g = 0.80f; b = 0.16f; }
            color_rect(bx - pad, by - pad, barW + 2 * pad, barH + 2 * pad, 0.04f, 0.05f, 0.07f, 0.78f);
            color_rect(bx, by, barW, barH, 0.16f, 0.17f, 0.20f, 0.92f);
            float fw = (barW - 2.0f) * frac;
            if (fw > 0.0f) color_rect(bx + 1.0f, by + 1.0f, fw, barH - 2.0f, r, g, b, 0.98f);
        }
        // 数字部分
        glUseProgram(g_texProg);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, g_tex);
        glUniform1i(g_texLocTex, 0);
        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(1);
        const float fontPx = (g_viewW >= 1200.0f) ? 17.0f : 13.0f;
        // 血量数字随屏幕高度缩放（真机高频/高分辨率下原先固定 15px 过小）。
        float hpFontPx = g_viewH * 0.034f;
        if (hpFontPx < 16.0f) hpFontPx = 16.0f;
        if (hpFontPx > 72.0f) hpFontPx = 72.0f;
        for (int i = 0; i < nItems; ++i) {
            const BarItem& it = items[i];
            const float labelPx = it.frac < 0.0f ? hpFontPx : fontPx;
            float bx = it.x - barW * 0.5f;
            float by = it.y - (g_viewH >= 650.0f ? 76.0f : 56.0f);
            float tw = text_width(it.label, labelPx);
            float tx = bx + (barW - tw) * 0.5f;
            float ty = by - labelPx - 1.0f;
            // 植物血量：红色字体，显示在植物所在格子的内部底端（贴图下方、贴近格底但留边距）。
            if (it.frac < 0.0f) {
                tx = it.x - tw * 0.5f;
                // 半格高优先取当前视角/缩放动态值；异常时才退回旧宽屏固定比例。
                const float halfTile = it.halfTile > 0.0f ? it.halfTile
                    : (((g_viewW / g_viewH) > 1.95f ? 0.0807f : 0.0657f) * g_viewH);
                // 图集字形墨迹在 48px 单元内约 12..44px；底边对齐：字形顶 = 格底 - 边距 - 44/48*fontPx。
                ty = it.y + halfTile - labelPx * 0.12f - labelPx * (44.0f / 48.0f);
            }
            float sh = labelPx >= 28.0f ? labelPx * 0.045f : 1.2f;
            draw_text(tx + sh, ty + sh, it.label, labelPx, 0.02f, 0.02f, 0.02f, 0.92f);
            draw_text(tx, ty, it.label, labelPx, 1.0f, 0.16f, 0.12f, 1.0f);
        }
        drawn = nItems;
        static int s_logged = 0;
        if (s_logged < 2) { ++s_logged; lzt_core::log_write("[HP] text drawn=%d glerr=0x%x locColor=%d locTex=%d", drawn, (unsigned)glGetError(), (int)g_texLocColor, (int)g_texLocTex); }
    }

    // 还原 GL 状态
    glDisableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
    glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(prevArrBuf));
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLuint>(prevElemBuf));
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));
    glActiveTexture(static_cast<GLenum>(prevActive));
    glUseProgram(static_cast<GLuint>(prevProg));
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(prevFbo));
    glViewport(prevVp[0], prevVp[1], prevVp[2], prevVp[3]);
    if (prevBlend) glEnable(GL_BLEND); else glDisable(GL_BLEND);
    if (prevDepth) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
    if (prevCull) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
    if (prevScissor) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
    if (prevStencil) glEnable(GL_STENCIL_TEST); else glDisable(GL_STENCIL_TEST);

    if (drawn > 0 && !g_reportedDraw.exchange(true)) {
        lzt_core::log_write("[HP] drawing: viewport=%dx%d groups=%d plants=%d bars=%d",
                            static_cast<int>(g_viewW), static_cast<int>(g_viewH), groups, plants, drawn);
    }
#else
    // arm64：偏移未逆向，v1 仅保证可编译。
#endif
}

void on_engine_ready(uintptr_t base) {
    if (!base) return;
    g_base = base;
#ifdef __arm__
    lzt_core::log_write("[HP] engine ready base=%p; plant list via Board+1348 PlantGroupSubsystem (v7a)",
                        reinterpret_cast<void*>(base));
    {
        void* orig = nullptr;
        bool ok = lzt_hooks::install(base + 0xEEC318, reinterpret_cast<void*>(&hk_plant_draw_brief), &orig, g_plantDrawTramp);
        if (ok && orig) g_origPlantDraw = reinterpret_cast<PlantDrawHookFn>(orig);
        lzt_core::log_write("[HP] Plant::Draw visibility hook @+0xEEC318 ok=%d orig=%p", ok ? 1 : 0, orig);
    }

#else
    lzt_core::log_write("[HP] engine ready base=%p; arm64 offsets not reversed yet (v1 disabled)",
                        reinterpret_cast<void*>(base));
#endif
}

} // namespace

void init() {
    if (g_inited.exchange(true)) return;
    lzt_settings::register_engine_ready(&on_engine_ready);
    rfl_features::register_overlay_callback(&overlay_draw);
    lzt_core::log_write("[HP] hp_display init: engine-ready + overlay callback registered (key=%s default=false)", kSettingKey);
}

void set_enabled(bool on) {
    g_settingLoaded.store(true, std::memory_order_release);
    g_enabled.store(on, std::memory_order_release);
    lzt_settings::config::save_bool(kSettingKey, on);
    lzt_core::log_write("[HP] enabled -> %d", on ? 1 : 0);
}

bool enabled() {
    return g_enabled.load(std::memory_order_acquire);
}

} // namespace lzt_hp_display
