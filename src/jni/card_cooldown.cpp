// ============================================================
// card_cooldown.cpp — 非传送带模式：卡牌上方显示冷却倒计时
//
// 逆向结论（ECLISE 9.8.1 libPVZ2.so, armeabi-v7a / ARM 模式）：
//   * 关卡内真正显示的卡牌是 UIWidget 派生类 SeedPacket
//     (_ZTV10SeedPacket @0x1DBE7C0，主 vtable 地址点 0x1DBE7C8)。
//     HotUISeedPacket 仅用于 HotUI 商城/奖励/Joust 界面，不是关卡选卡栏。
//   * SeedPacket 的 Draw 槽（vtable slot 13）为 sub_EA3324；它调用
//     sub_2A1040 -> sub_2A07C4(widget, out) 取得卡牌绝对屏幕矩形
//     （rect 四 int 存在 SeedPacket+56/+60/+64/+68），随后把
//     Graphics 状态 x/y 设为该矩形并绘制卡面。
//     → 在 sub_EA3324 入口把 sub_2A07C4 的结果记为 card rect（原生像素）。
//   * 冷却：m_cooldownEndTime@+296(float)，m_usesCooldownTimer@+308(byte)；
//     全局游戏时钟对象指针在 base+0x1E474F4，当前时间(秒) = *(float*)(clk+36)。
//     剩余 = cooldownEndTime - now；usesCooldownTimer==0 / 非有限 / <=0 不画。
//     依据：SeedPacket ctor sub_E9F3AC 反射字段偏移；sub_EA3DE0/EA5354/
//     EA53D4 读写 +296 并与全局时钟 +36 比较；sub_EA5454 置 FLT_MAX。
//   * 传送带模式：ConveyorSeedBank(ctor sub_5FC948) 调用 SeedBankNew 基类
//     构造(sub_F42924) 后覆盖 vtable。普通 SeedBankNew 直接走 sub_F42924。
//     因此 hook 两个构造：基类构造清 flag，传送带构造体返回前置 flag。
//     flag 置位时完全不采集/不绘制（传送带卡牌不走 SeedPacket::Draw 也不显示）。
//
// 帧末 GLES2 文本自绘（复用 components/rfl_overlay_ttf.h 游戏 TTF 图集）：
//   rfl_features::register_overlay_callback 注册 on_frame_end；它由
//   hk_on_draw_frame 原函数返回后统一调用。不自行 hook Native_onDrawFrame。
//
// 架构：仅 ARM32(v7a) 安装 hook；ARM64 可编译但功能为 no-op（尚未逆 arm64 偏移）。
// ============================================================
#include "card_cooldown.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <sys/mman.h>
#include <unistd.h>

#include <GLES2/gl2.h>

#include "components/rfl_overlay_ttf.h"
#include "lzt_core.h"
#include "lzt_hooks.h"
#include "rfl_features.h"
#include "settings/settings_framework.h"

namespace lzt_card_cooldown {
namespace {

#ifdef __arm__
// ---- v7a (ECLISE 9.8.1 / ARM32) 地址（相对 base）----
constexpr uintptr_t OFF_SEEDPACKET_DRAW   = 0xEA3324; // SeedPacket::Draw (vtable slot 13)
constexpr uintptr_t OFF_SEEDBANKNEW_CTOR  = 0xF42924; // SeedBankNew 基类构造（普通+传送带都经过）
constexpr uintptr_t OFF_CONVEYOR_CTOR     = 0x5FC948; // ConveyorSeedBank 构造
constexpr uintptr_t OFF_WIDGET_RECT       = 0x2A07C4; // UIWidget 绝对矩形计算(out[4], widget)
constexpr uintptr_t OFF_CLOCK_PTR         = 0x1E474F4; // 全局时钟对象指针 (dword_1E474F4)
constexpr uintptr_t OFF_CLOCK_NOW         = 36;        // 当前时间 float（秒）
constexpr uintptr_t PACKET_COOLDOWN_END   = 296;       // +0x128 m_cooldownEndTime (float)
constexpr uintptr_t PACKET_USES_TIMER     = 308;       // +0x134 m_usesCooldownTimer (byte)
#endif

std::atomic<bool> g_enabled{false};
std::atomic<bool> g_inited{false};
#ifdef __arm__
std::atomic<bool> g_conveyorMode{false};
std::atomic<bool> g_convHookOk{false};
#endif
std::atomic<bool> g_loggedSample{false};
std::atomic<bool> g_loggedDrawFail{false};

uintptr_t g_base = 0;

// 每帧 Draw 采集的卡牌快照（仅在单帧内有效；帧末回调消费后清空）
struct CardRecord {
    uintptr_t packet;
    float endTime;
    float now;
    int x, y, w, h;
};
constexpr int kMaxCards = 32;
CardRecord g_cards[kMaxCards] = {};
std::atomic<int> g_cardCount{0};

bool enabled_flag() { return g_enabled.load(std::memory_order_acquire); }

#ifdef __arm__
uintptr_t clock_now_ptr() {
    if (!g_base) return 0;
    uintptr_t clk = *reinterpret_cast<volatile uintptr_t*>(g_base + OFF_CLOCK_PTR);
    return clk;
}

float read_clock_now(uintptr_t clk) {
    return *reinterpret_cast<volatile float*>(clk + OFF_CLOCK_NOW);
}

// 把本帧的一张卡写入快照（按 packet 去重；满则丢弃）
void record_card(uintptr_t self, const int rect[4], float endTime, float now) {
    int n = g_cardCount.load(std::memory_order_relaxed);
    for (int i = 0; i < n; ++i) {
        if (g_cards[i].packet == self) {
            g_cards[i].endTime = endTime;
            g_cards[i].now = now;
            g_cards[i].x = rect[0]; g_cards[i].y = rect[1];
            g_cards[i].w = rect[2]; g_cards[i].h = rect[3];
            return;
        }
    }
    if (n >= kMaxCards) return;
    g_cards[n].packet = self;
    g_cards[n].endTime = endTime;
    g_cards[n].now = now;
    g_cards[n].x = rect[0]; g_cards[n].y = rect[1];
    g_cards[n].w = rect[2]; g_cards[n].h = rect[3];
    g_cardCount.store(n + 1, std::memory_order_release);
}
#endif // __arm__

// ------------------------------------------------------------
// GLES2 浮层资源 / 绘制（参考 rfl_features.cpp overlay_draw 的保存恢复）
// ------------------------------------------------------------
struct Vertex { float x, y, u, v; };

constexpr int kMaxGlyphsPerLine = 12;
constexpr int kMaxVertsPerCard = 6 * kMaxGlyphsPerLine * 9;

const char* kVertSrc =
    "attribute vec4 aPos;\n"
    "attribute vec2 aTex;\n"
    "varying vec2 vTex;\n"
    "void main() {\n"
    "  gl_Position = aPos;\n"
    "  vTex = aTex;\n"
    "}\n";
const char* kFragSrc =
    "precision mediump float;\n"
    "varying vec2 vTex;\n"
    "uniform sampler2D uTex;\n"
    "uniform vec4 uColor;\n"
    "void main() {\n"
    "  float a = texture2D(uTex, vTex).a;\n"
    "  gl_FragColor = vec4(uColor.rgb, uColor.a * a);\n"
    "}\n";

GLuint g_prog = 0, g_tex = 0;
GLint g_locColor = -1, g_locTex = -1;
bool g_glInitialized = false;
bool g_glFailed = false;
uint64_t g_lastFailedRetryMs = 0;
float g_viewW = 960.0f, g_viewH = 540.0f;

uint64_t mono_ms() {
    struct timespec ts = {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000ull + static_cast<uint64_t>(ts.tv_nsec) / 1000000ull;
}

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

bool gl_init() {
    GLuint vs = compile_shader(GL_VERTEX_SHADER, kVertSrc);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, kFragSrc);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        return false;
    }
    g_prog = glCreateProgram();
    if (!g_prog) return false;
    glAttachShader(g_prog, vs);
    glAttachShader(g_prog, fs);
    glBindAttribLocation(g_prog, 0, "aPos");
    glBindAttribLocation(g_prog, 1, "aTex");
    glLinkProgram(g_prog);
    GLint ok = 0;
    glGetProgramiv(g_prog, GL_LINK_STATUS, &ok);
    glDeleteShader(vs);
    glDeleteShader(fs);
    if (!ok) {
        glDeleteProgram(g_prog);
        g_prog = 0;
        return false;
    }
    g_locColor = glGetUniformLocation(g_prog, "uColor");
    g_locTex = glGetUniformLocation(g_prog, "uTex");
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
    return g_locColor >= 0 && g_locTex >= 0;
}

struct DrawList { Vertex* buf; int vcount; };

void emit_ndc_quad(Vertex* buf, int* vcount, float px, float py, float pw, float ph,
                   float u0, float v0, float u1, float v1) {
    if (*vcount + 6 > kMaxVertsPerCard) return;
    float x0 = px / g_viewW * 2.0f - 1.0f;
    float y0 = 1.0f - py / g_viewH * 2.0f;
    float x1 = (px + pw) / g_viewW * 2.0f - 1.0f;
    float y1 = 1.0f - (py + ph) / g_viewH * 2.0f;
    Vertex* v = &buf[*vcount];
    v[0] = {x0, y0, u0, v0};
    v[1] = {x1, y0, u1, v0};
    v[2] = {x0, y1, u0, v1};
    v[3] = {x1, y0, u1, v0};
    v[4] = {x1, y1, u1, v1};
    v[5] = {x0, y1, u0, v1};
    *vcount += 6;
}

void emit_text_quads(DrawList& dl, float x, float y, float fontPx, const char* s) {
    const float scale = fontPx / kRflOverlayBaseSize;
    for (const char* p = s; *p; ++p) {
        unsigned char ch = static_cast<unsigned char>(*p);
        if (ch < 32 || ch > 126) ch = '?';
        const RflOverlayGlyph& g = kRflOverlayGlyphs[ch - 32];
        float u0 = static_cast<float>(g.x) / kRflOverlayAtlasW;
        float v0 = static_cast<float>(g.y) / kRflOverlayAtlasH;
        float u1 = static_cast<float>(g.x + g.w) / kRflOverlayAtlasW;
        float v1 = static_cast<float>(g.y + g.h) / kRflOverlayAtlasH;
        emit_ndc_quad(dl.buf, &dl.vcount, x, y, g.w * scale, g.h * scale, u0, v0, u1, v1);
        x += g.advance * scale;
    }
}

float measure_text(const char* s, float fontPx) {
    const float scale = fontPx / kRflOverlayBaseSize;
    float w = 0.0f;
    for (const char* p = s; *p; ++p) {
        unsigned char ch = static_cast<unsigned char>(*p);
        if (ch < 32 || ch > 126) ch = '?';
        w += kRflOverlayGlyphs[ch - 32].advance * scale;
    }
    return w;
}

void draw_batch(const DrawList& dl, float r, float g, float b, float a) {
    if (dl.vcount <= 0) return;
    GLfloat color[4] = {r, g, b, a};
    glUniform4fv(g_locColor, 1, color);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex), &dl.buf[0].x);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex), &dl.buf[0].u);
    glDrawArrays(GL_TRIANGLES, 0, dl.vcount);
}

// 黑色描边 + 亮黄色文字（卡牌上方清晰可见）
void draw_outlined_text(float x, float y, float fontPx, const char* text) {
    static Vertex s_outline[kMaxVertsPerCard];
    static Vertex s_face[kMaxVertsPerCard];
    const float o = fontPx >= 24.0f ? (fontPx / 18.0f) : 1.0f;
    static const float dirs[8][2] = {
        {1, 0}, {-1, 0}, {0, 1}, {0, -1}, {1, 1}, {-1, 1}, {1, -1}, {-1, -1}
    };
    for (int i = 0; i < 8; ++i) {
        DrawList outline = {s_outline, 0};
        emit_text_quads(outline, x + dirs[i][0] * o, y + dirs[i][1] * o, fontPx, text);
        draw_batch(outline, 0.0f, 0.0f, 0.0f, 0.95f);
    }
    DrawList face = {s_face, 0};
    emit_text_quads(face, x, y, fontPx, text);
    draw_batch(face, 1.0f, 0.90f, 0.20f, 1.0f);
}

// 计算并绘制一帧所有倒计时。返回绘制条数。
int render_overlay(const CardRecord* cards, int count, int vpW, int vpH) {
    if (vpW <= 0 || vpH <= 0) return 0;
    g_viewW = static_cast<float>(vpW);
    g_viewH = static_cast<float>(vpH);

    if (g_glFailed) {
        uint64_t nowMs = mono_ms();
        if (g_lastFailedRetryMs != 0 && nowMs - g_lastFailedRetryMs < 1000ull) return 0;
        g_lastFailedRetryMs = nowMs;
        g_glFailed = false;
        g_glInitialized = false;
    }
    if (!g_glInitialized) {
        g_prog = 0; g_tex = 0; g_locColor = -1; g_locTex = -1;
        if (!gl_init()) {
            g_glFailed = true;
            return 0;
        }
        g_glInitialized = true;
    }
    // 切后台/EGL 重建后 program/texture 名可能失效：每帧校验并重建
    if (!glIsProgram(g_prog) || !glIsTexture(g_tex)) {
        g_glInitialized = false;
        g_prog = 0; g_tex = 0;
        if (!gl_init()) {
            g_glFailed = true;
            return 0;
        }
        g_glInitialized = true;
    }

    // 保存 GL 状态
    GLint prevProg = 0, prevActive = GL_TEXTURE0, prevTex = 0, prevFbo = 0;
    GLint prevArrBuf = 0, prevElemBuf = 0;
    GLint prevVp[4] = {0, 0, 0, 0};
    GLint prevSrcRGB = GL_ONE, prevDstRGB = GL_ZERO, prevSrcA = GL_ONE, prevDstA = GL_ZERO;
    GLboolean prevMask[4] = {GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE};
    glGetIntegerv(GL_CURRENT_PROGRAM, &prevProg);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prevActive);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prevFbo);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &prevArrBuf);
    glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &prevElemBuf);
    glGetIntegerv(GL_VIEWPORT, prevVp);
    glGetIntegerv(GL_BLEND_SRC_RGB, &prevSrcRGB);
    glGetIntegerv(GL_BLEND_DST_RGB, &prevDstRGB);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &prevSrcA);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &prevDstA);
    glGetBooleanv(GL_COLOR_WRITEMASK, prevMask);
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
    glUseProgram(g_prog);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, g_tex);
    glUniform1i(g_locTex, 0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);

    // 按当帧原始 rect 的 y（再 x）排序映射到左侧选卡栏第 0..7 个真实卡槽。
    // 原始 rect 是含触摸余量/宝石徽章的布局框，真机上与可视卡面中心并不重合；
    // 故只用于排序，绘制位置改用可视卡槽的视口归一化布局（960x540 与 2700x1224 实测标定）。
    CardRecord ordered[kMaxCards];
    int n = count < kMaxCards ? count : kMaxCards;
    for (int i = 0; i < n; ++i) ordered[i] = cards[i];
    for (int i = 1; i < n; ++i) {
        CardRecord key = ordered[i];
        int j = i - 1;
        while (j >= 0 && (ordered[j].y > key.y || (ordered[j].y == key.y && ordered[j].x > key.x))) {
            ordered[j + 1] = ordered[j]; --j;
        }
        ordered[j + 1] = key;
    }

    // 可视卡槽布局：左侧竖排 8 槽；宽度随屏宽、高度/间距随屏高；宽屏(>16:9)时按实测偏移右移。
    const float aspect = g_viewW / g_viewH;
    const float extraW = g_viewW - (16.0f / 9.0f) * g_viewH;
    const float extra = extraW > 0.0f ? extraW : 0.0f;
    const float visualW = g_viewW * 0.0835f;
    const float left = g_viewW * 0.0065f + extra * 0.355f;
    const float centerX = left + visualW * 0.5f;
    float fontPx = visualW * 0.30f;
    if (fontPx < 12.0f) fontPx = 12.0f;
    if (fontPx > 120.0f) fontPx = 120.0f;
    float linePitch = g_viewH * 0.0990f;
    float firstCenterY = g_viewH * 0.1630f;
    (void)aspect;

    int drawn = 0;
    int firstX = 0, firstY = 0, firstW = 0, firstH = 0;
    float firstRem = 0.0f;
    char firstText[20] = {0};
    for (int i = 0; i < n && i < 8; ++i) {
        const CardRecord& c = ordered[i];
        float remaining = c.endTime - c.now;
        if (!(remaining > 0.0f) || remaining > 3600.0f) continue;
        // 显示的剩余秒进位到 0.1（倒计时最后 0.1s 不会提前显示 0.0；不依赖 libm ceil）
        float tenthsF = remaining * 10.0f + 0.999f;
        if (tenthsF > 9999.0f) tenthsF = 9999.0f;
        int tenths = static_cast<int>(tenthsF);
        if (tenths < 1) tenths = 1;
        char text[20];
        snprintf(text, sizeof(text), "%d.%d", tenths / 10, tenths % 10);
        if (text[0] == '\0') continue;

        const float scale = fontPx / kRflOverlayBaseSize;
        const float glyphH = 57.0f * scale;
        const float textW = measure_text(text, fontPx);
        const float cy = firstCenterY + static_cast<float>(i) * linePitch;
        float tx = centerX - textW * 0.5f;
        float ty = cy - glyphH * 0.5f;
        if (tx < 1.0f) tx = 1.0f;
        if (tx + textW > g_viewW - 1.0f) tx = g_viewW - 1.0f - textW;
        if (ty < 1.0f) ty = 1.0f;
        draw_outlined_text(tx, ty, fontPx, text);
        if (drawn == 0) {
            firstX = c.x; firstY = c.y; firstW = c.w; firstH = c.h; firstRem = remaining;
            snprintf(firstText, sizeof(firstText), "%s", text);
        }
        ++drawn;
    }

    glDisableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
    glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(prevArrBuf));
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLuint>(prevElemBuf));
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));
    glActiveTexture(static_cast<GLenum>(prevActive));
    glUseProgram(static_cast<GLuint>(prevProg));
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(prevFbo));
    glViewport(prevVp[0], prevVp[1], prevVp[2], prevVp[3]);
    glBlendFuncSeparate(static_cast<GLenum>(prevSrcRGB), static_cast<GLenum>(prevDstRGB),
                        static_cast<GLenum>(prevSrcA), static_cast<GLenum>(prevDstA));
    glColorMask(prevMask[0], prevMask[1], prevMask[2], prevMask[3]);
    if (prevBlend) glEnable(GL_BLEND); else glDisable(GL_BLEND);
    if (prevDepth) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
    if (prevCull) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
    if (prevScissor) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
    if (prevStencil) glEnable(GL_STENCIL_TEST); else glDisable(GL_STENCIL_TEST);

    if (drawn > 0 && !g_loggedSample.exchange(true)) {
        lzt_core::log_write("[CARDCD] overlay draw: vp=%dx%d drawn=%d first=\"%s\" rem=%.2fs rect=(%d,%d,%d,%d)",
                            vpW, vpH, drawn, firstText, static_cast<double>(firstRem),
                            firstX, firstY, firstW, firstH);
    }
    return drawn;
}

// ------------------------------------------------------------
// 帧末回调：由 rfl_features 在 Native_onDrawFrame 原函数返回后调用
// ------------------------------------------------------------
void on_frame_end() {
    int n = g_cardCount.exchange(0, std::memory_order_acq_rel);
    if (n <= 0) return;
    CardRecord local[kMaxCards];
    for (int i = 0; i < n; ++i) local[i] = g_cards[i];
    if (!enabled_flag()) return;
    if (n > kMaxCards) n = kMaxCards;

    GLint vp[4] = {0, 0, 0, 0};
    glGetIntegerv(GL_VIEWPORT, vp);
    if (vp[2] <= 0 || vp[3] <= 0) return;
    int drawn = render_overlay(local, n, vp[2], vp[3]);
    if (drawn == 0 && !g_loggedDrawFail.exchange(true)) {
        lzt_core::log_write("[CARDCD] overlay skipped: cards=%d vp=%dx%d (cooldown not active or GL init failed)",
                            n, vp[2], vp[3]);
        // 允许下次真正绘制时再打印样例日志
        g_loggedDrawFail.store(false, std::memory_order_relaxed);
    }
}

// ------------------------------------------------------------
// ARM32 hook 实体
// ------------------------------------------------------------
#ifdef __arm__
typedef int (*SeedPacketDrawFn)(uintptr_t self, uintptr_t gfx);
typedef int (*CtorFn)(uintptr_t self);
typedef void (*WidgetRectFn)(int* out, uintptr_t widget);

SeedPacketDrawFn g_origDraw = nullptr;
CtorFn g_origBankCtor = nullptr;
CtorFn g_origConveyorCtor = nullptr;
alignas(32) uint8_t g_drawTramp[lzt_hooks::TRAMPOLINE_SIZE] = {};
alignas(32) uint8_t g_bankTramp[lzt_hooks::TRAMPOLINE_SIZE] = {};
alignas(32) uint8_t g_convTramp[lzt_hooks::TRAMPOLINE_SIZE] = {};

__attribute__((noinline)) int hk_seedpacket_draw(uintptr_t self, uintptr_t gfx) {
    // 先完整执行原 Draw（卡槽布局/位移动画/新种植后的重排在此更新），再取当帧最新矩形。
    int ret = g_origDraw(self, gfx);
    if (enabled_flag() && !g_conveyorMode.load(std::memory_order_relaxed) && g_base && self && gfx) {
        uintptr_t clk = clock_now_ptr();
        if (clk) {
            uint8_t uses = *reinterpret_cast<volatile uint8_t*>(self + PACKET_USES_TIMER);
            float endTime = *reinterpret_cast<volatile float*>(self + PACKET_COOLDOWN_END);
            float now = read_clock_now(clk);
            bool cooling = uses != 0 && endTime < 1.0e30f && std::isfinite(endTime) &&
                           (endTime - now) > 0.0f && (endTime - now) <= 3600.0f;
            int rect[4] = {0, 0, 0, 0};
            WidgetRectFn rectFn = reinterpret_cast<WidgetRectFn>(g_base + OFF_WIDGET_RECT);
            rectFn(rect, self);
            if (rect[2] > 0 && rect[2] <= 2000 && rect[3] > 0 && rect[3] <= 2000 &&
                rect[0] > -500 && rect[0] < 5000 && rect[1] > -500 && rect[1] < 5000) {
                // 冷却中的卡记录真实结束时间；非冷却卡 endTime=0，仅用于占据槽位序号。
                record_card(self, rect, cooling ? endTime : 0.0f, now);
            }
        }
    }
    return ret;
}

// SeedBankNew 基类构造：每次构造普通卡槽都先清除传送带标志
__attribute__((noinline)) int hk_banknew_ctor(uintptr_t self) {
    g_conveyorMode.store(false, std::memory_order_relaxed);
    return g_origBankCtor(self);
}

// ConveyorSeedBank 构造（内部先调用 SeedBankNew 基类构造，再覆盖 vtable）
__attribute__((noinline)) int hk_conveyor_ctor(uintptr_t self) {
    int ret = g_origConveyorCtor(self);
    g_conveyorMode.store(true, std::memory_order_relaxed);
    return ret;
}
#endif // __arm__

// ------------------------------------------------------------
// engine ready：安装本模块 hook
// ------------------------------------------------------------
void on_engine_ready(uintptr_t base) {
    if (!base) return;
    g_base = base;
#ifdef __arm__
    if (g_origDraw == nullptr) {
        void* orig = nullptr;
        bool ok = lzt_hooks::install(base + OFF_SEEDPACKET_DRAW,
                                     reinterpret_cast<void*>(&hk_seedpacket_draw),
                                     &orig, g_drawTramp);
        if (ok && orig) {
            g_origDraw = reinterpret_cast<SeedPacketDrawFn>(orig);
            // 模拟器 JIT 需丢弃已翻译块（真机 mprotect 无效但无害），与 auto_pickup 一致
            long ps = ::sysconf(_SC_PAGESIZE);
            uintptr_t pageSize = ps > 0 ? static_cast<uintptr_t>(ps) : 4096u;
            uintptr_t site = base + OFF_SEEDPACKET_DRAW;
            uintptr_t lo = site & ~(pageSize - 1);
            uintptr_t hi = (site + 16 + pageSize - 1) & ~(pageSize - 1);
            (void)::mprotect(reinterpret_cast<void*>(lo), hi - lo, 0x40000007u);
            lzt_core::log_write("[CARDCD] SeedPacket::Draw hook installed @+0x%lx orig=%p",
                                static_cast<unsigned long>(OFF_SEEDPACKET_DRAW), orig);
        } else {
            lzt_core::log_write("[CARDCD] SeedPacket::Draw hook FAILED @+0x%lx",
                                static_cast<unsigned long>(OFF_SEEDPACKET_DRAW));
        }
    }
    if (g_origBankCtor == nullptr) {
        void* orig = nullptr;
        bool ok = lzt_hooks::install(base + OFF_SEEDBANKNEW_CTOR,
                                     reinterpret_cast<void*>(&hk_banknew_ctor),
                                     &orig, g_bankTramp);
        if (ok && orig) {
            g_origBankCtor = reinterpret_cast<CtorFn>(orig);
            lzt_core::log_write("[CARDCD] SeedBankNew ctor hook installed @+0x%lx orig=%p",
                                static_cast<unsigned long>(OFF_SEEDBANKNEW_CTOR), orig);
        } else {
            lzt_core::log_write("[CARDCD] SeedBankNew ctor hook FAILED @+0x%lx",
                                static_cast<unsigned long>(OFF_SEEDBANKNEW_CTOR));
        }
    }
    if (g_origConveyorCtor == nullptr) {
        void* orig = nullptr;
        bool ok = lzt_hooks::install(base + OFF_CONVEYOR_CTOR,
                                     reinterpret_cast<void*>(&hk_conveyor_ctor),
                                     &orig, g_convTramp);
        if (ok && orig) {
            g_origConveyorCtor = reinterpret_cast<CtorFn>(orig);
            g_convHookOk.store(true, std::memory_order_release);
            lzt_core::log_write("[CARDCD] ConveyorSeedBank ctor hook installed @+0x%lx orig=%p",
                                static_cast<unsigned long>(OFF_CONVEYOR_CTOR), orig);
        } else {
            lzt_core::log_write("[CARDCD] ConveyorSeedBank ctor hook FAILED @+0x%lx",
                                static_cast<unsigned long>(OFF_CONVEYOR_CTOR));
        }
    }
#else
    (void)base;
    lzt_core::log_write("[CARDCD] arm64 not supported yet: module compiled as no-op");
#endif
}

} // namespace

// ============================================================
// 公开接口
// ============================================================
void init() {
    if (g_inited.exchange(true)) return;
    rfl_features::register_overlay_callback(&on_frame_end);
    lzt_settings::register_engine_ready(&on_engine_ready);
    lzt_core::log_write("[CARDCD] init: overlay callback + engine-ready registered (key=%s)",
                        kConfigKey);
}

void set_enabled(bool on) {
    g_enabled.store(on, std::memory_order_release);
    if (!on) g_cardCount.store(0, std::memory_order_relaxed);
    lzt_core::log_write("[CARDCD] enabled -> %d", on ? 1 : 0);
}

bool enabled() { return g_enabled.load(std::memory_order_acquire); }

bool read_saved_setting() {
    return lzt_settings::config::query_bool(kConfigKey, false);
}

} // namespace lzt_card_cooldown
