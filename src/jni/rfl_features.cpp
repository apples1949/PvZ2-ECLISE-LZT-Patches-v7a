// ============================================================
// rfl_features.cpp — Reflourished 五项行为在 ECLISE 9.8.1 上的实现
//
// 逆向依据见 work/re/rfl_notes/RFL_REPORT.md：
//   - Target 60 FPS（Use60FPS）：RFL 在 Java 渲染循环中把目标帧率设为
//     true→60 / false→30。ECLISE 原生库没有对应 setter，这里在
//     Native_onDrawFrame 真实体入口用单调时钟对 off 状态补 30fps 门控，
//     on 状态不额外限帧（由游戏/Java 渲染层按 60fps 走）。
//   - EnablePerfOverlay：RFL 完全自绘性能浮层（单调时钟采样 + 两行文字）。
//     ECLISE 的 lastFPS/averageFPS 等只是 Glu 分析 JNI 反射字段，无内置
//     浮层。这里在同一帧 hook 内用真实 guest 帧间隔统计 FPS/AVG/MIN/MAX，
//     并在原函数返回后（swap 之前）用 GLES2 在默认 framebuffer 画半透明
//     文本浮层；只在本开关开启时绘制。
// ============================================================
#include "rfl_features.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <errno.h>
#include <sys/resource.h>
#include <sys/mman.h>
#include <unistd.h>

#include <GLES2/gl2.h>

#include "components/rfl_overlay_ttf.h"
#include "lzt_core.h"
#include "lzt_hooks.h"
#include "lzt_runtime.h"
#include "settings/settings_framework.h"

extern void rfl_module_ensure_loaded(); // rfl_module.cpp
extern void patch_module_ensure_loaded(); // patch_module.cpp

namespace rfl_features {
namespace {

// ---- v7a (ARM32) ECLISE 9.8.1 偏移（基址 0x100000 之外由 lzt_core::base 加）----
#ifdef __arm__
constexpr uintptr_t OFF_ON_DRAW_FRAME_V7A = 0x12EC3D0; // Native_onDrawFrame 真实体
constexpr uintptr_t OFF_POWER_ALLOWED_V7A = 0xEBE020;
constexpr uintptr_t OFF_UPDATE_FLAG_V7A = 0xF81398;
constexpr uintptr_t OFF_POWER_UI_V7A = 0xE6BD08;
constexpr uintptr_t OFF_FIND_UI_V7A = 0x2A1E08;
constexpr uintptr_t OFF_POWER_FLAG = 0x115;
#elif defined(__aarch64__)
constexpr uintptr_t OFF_ON_DRAW_FRAME_ARM64 = 0x16CF1C0; // ECLISE arm64 对应真实体
constexpr uintptr_t OFF_POWER_ALLOWED_ARM64 = 0x1292FF4;
constexpr uintptr_t OFF_UPDATE_FLAG_ARM64 = 0x135F51C;
constexpr uintptr_t OFF_POWER_FLAG_A64 = 0x1a5;
#endif

std::atomic<bool> g_target60{false};
std::atomic<bool> g_centerCam{false};
std::atomic<bool> g_replayDlg{false};
std::atomic<bool> g_disablePurchases{false};
std::atomic<bool> g_perfOverlay{false};
std::atomic<int> g_perfCorner{0};
std::atomic<bool> g_hooksRegistered{false};
OverlayCallback g_overlayCbs[8] = {};
int g_overlayCbCount = 0;
std::atomic<bool> g_frameHookInstalled{false};
std::atomic<bool> g_glFailed{false};
std::atomic<bool> g_glLogged{false};
uintptr_t g_rflBase = 0;

// 模拟器（PvZ2Native）里热函数可能已有缓存翻译块；写完代码后通过带私有高位
// 标志的 mprotect 通知 harness 丢弃该页翻译缓存。真实 Android 会忽略/拒绝
// 此标志（返回 -1，无副作用），其自身由 __builtin___clear_cache 负责 icache。
void notify_code_patched(uintptr_t site, size_t len) {
    if (g_rflBase == 0 || site == 0) return;
    long ps = ::sysconf(_SC_PAGESIZE);
    uintptr_t pageSize = ps > 0 ? static_cast<uintptr_t>(ps) : 4096u;
    uintptr_t page = site & ~(pageSize - 1);
    uintptr_t end = (site + len + pageSize - 1) & ~(pageSize - 1);
    (void)::mprotect(reinterpret_cast<void*>(page), end - page, 0x40000007u);
}

typedef void (*DrawFrame_t)(uintptr_t);
DrawFrame_t oOnDrawFrame = nullptr;
alignas(32) uint8_t g_tr_draw_frame[lzt_hooks::TRAMPOLINE_SIZE];

uint64_t now_ns() {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull +
           static_cast<uint64_t>(ts.tv_nsec);
}

void sleep_until_ns(uint64_t deadline) {
    for (int i = 0; i < 4; ++i) {
        uint64_t now = now_ns();
        if (now == 0 || now >= deadline) return;
        uint64_t remain = deadline - now;
        struct timespec req;
        req.tv_sec = static_cast<time_t>(remain / 1000000000ull);
        req.tv_nsec = static_cast<long>(remain % 1000000000ull);
        if (nanosleep(&req, nullptr) == 0) return;
        if (errno != EINTR) return;
    }
}

// ============================================================
// 帧统计（真实帧间隔，独立于 RFL 的游戏内存分析）
// ============================================================
constexpr int kStatsHistory = 120;
uint64_t g_frameTs[kStatsHistory];   // 最近帧入口时间戳（环形）
int g_tsHead = 0;
int g_tsCount = 0;
uint64_t g_lastFrameNs = 0;
bool g_haveLastFrame = false;
uint64_t g_lastLogNs = 0;
uint64_t g_lastDtNs = 16666667;
std::atomic<unsigned long> g_cbTotal{0};
std::atomic<unsigned long> g_skipTotal{0};

// 将时间戳写入环形历史（仅统计真正放行渲染的帧）
void stats_record_frame(uint64_t ts) {
    g_frameTs[g_tsHead] = ts;
    g_tsHead = (g_tsHead + 1) % kStatsHistory;
    if (g_tsCount < kStatsHistory) ++g_tsCount;
    if (g_haveLastFrame && ts > g_lastFrameNs) {
        g_lastDtNs = ts - g_lastFrameNs;
    }
    g_lastFrameNs = ts;
    g_haveLastFrame = true;
}

struct FrameStats {
    double fps = 0.0;
    double avg = 0.0;
    double minFps = 0.0;
    double maxFps = 0.0;
    double dtMs = 0.0;
    int samples = 0;
};

// 使用最近 min(count, 60) 个帧间隔计算当前平均/最小/最大 FPS。
FrameStats stats_compute() {
    FrameStats s;
    if (g_tsCount < 2) return s;
    int k = g_tsCount < 61 ? g_tsCount : 61; // 60 intervals
    // 时间戳按环形写入；尾部最新
    uint64_t newest = g_frameTs[(g_tsHead - 1 + kStatsHistory) % kStatsHistory];
    uint64_t oldest = g_frameTs[(g_tsHead - k + kStatsHistory) % kStatsHistory];
    if (newest > oldest) {
        s.fps = static_cast<double>(k - 1) * 1e9 / static_cast<double>(newest - oldest);
    }
    double sumDt = 0.0, minDt = 1e30, maxDt = 0.0;
    int n = k - 1;
    for (int i = 1; i <= n; ++i) {
        int idxPrev = (g_tsHead - k + i - 1 + kStatsHistory * 2) % kStatsHistory;
        int idxCur = (idxPrev + 1) % kStatsHistory;
        uint64_t a = g_frameTs[idxPrev], b = g_frameTs[idxCur];
        if (b <= a) continue;
        double dt = static_cast<double>(b - a);
        sumDt += dt;
        if (dt < minDt) minDt = dt;
        if (dt > maxDt) maxDt = dt;
    }
    if (sumDt > 0.0 && maxDt > 0.0 && minDt > 0.0) {
        double avgDt = sumDt / static_cast<double>(n);
        s.avg = 1e9 / avgDt;
        s.dtMs = avgDt / 1e6;
        s.minFps = 1e9 / maxDt;
        s.maxFps = 1e9 / minDt;
        s.samples = n;
    }
    return s;
}

// ============================================================
// GLES2 自绘浮层
// ============================================================
// RFL 风格无底色浮层：使用游戏自带 TTF (PRIMEFONTS/FBUSV8C5EI.TTF) 以 48px
// 预渲染的抗锯齿 alpha 图集。运行期按视口宽度等比缩小，字高约为上一版
// 点阵字的 3/4（2700 宽约 34px，960 宽 12px），并整体向右下移开原点。
float g_fontPx = 12.0f;
float g_lineHeight = 17.0f;
float g_fontOutline = 1.0f;
constexpr int kTextMax = 256;

GLuint g_prog = 0;
GLuint g_tex = 0;
GLint g_locColor = -1;
GLint g_locTex = -1;
bool g_glInitialized = false;

struct Vertex {
    float x, y, u, v;
};

GLuint compile_shader(GLenum type, const char* src) {
    GLuint sh = glCreateShader(type);
    if (!sh) return 0;
    const char* s = src;
    glShaderSource(sh, 1, &s, nullptr);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        lzt_core::log_write("[RFL][PERF] shader compile failed type=0x%x", (unsigned)type);
        glDeleteShader(sh);
        return 0;
    }
    return sh;
}

static const char* kVertSrc =
    "attribute vec4 aPos;\n"
    "attribute vec2 aTex;\n"
    "varying vec2 vTex;\n"
    "void main() {\n"
    "  gl_Position = aPos;\n"
    "  vTex = aTex;\n"
    "}\n";
static const char* kFragSrc =
    "precision mediump float;\n"
    "varying vec2 vTex;\n"
    "uniform sampler2D uTex;\n"
    "uniform vec4 uColor;\n"
    "void main() {\n"
    "  float a = texture2D(uTex, vTex).a;\n"
    "  gl_FragColor = vec4(uColor.rgb, uColor.a * a);\n"
    "}\n";

float g_viewW = 960.0f, g_viewH = 540.0f;

void emit_ndc_quad(Vertex* buf, int* vcount, float px, float py, float pw, float ph,
                   float u0, float v0, float u1, float v1) {
    // convert pixel rect (top-left origin) to NDC before adding
    float x0 = px / g_viewW * 2.0f - 1.0f;
    float y0 = 1.0f - py / g_viewH * 2.0f;
    float x1 = (px + pw) / g_viewW * 2.0f - 1.0f;
    float y1 = 1.0f - (py + ph) / g_viewH * 2.0f;
    if (*vcount + 6 > 6 * kTextMax) return;
    Vertex* v = &buf[*vcount];
    v[0] = {x0, y0, u0, v0};
    v[1] = {x1, y0, u1, v0};
    v[2] = {x0, y1, u0, v1};
    v[3] = {x1, y0, u1, v0};
    v[4] = {x1, y1, u1, v1};
    v[5] = {x0, y1, u0, v1};
    *vcount += 6;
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
        lzt_core::log_write("[RFL][PERF] program link failed");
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
    lzt_core::log_write("[RFL][PERF] GLES2 overlay initialized prog=%u tex=%u locColor=%d locTex=%d",
                        (unsigned)g_prog, (unsigned)g_tex, (int)g_locColor, (int)g_locTex);
    return g_locColor >= 0 && g_locTex >= 0;
}

// 文本排版/绘制描述：先收集所有要画的 quad（背景+阴影+文字），分批 draw。
struct DrawList {
    Vertex* buf;
    int vcount = 0;
};

void emit_text_quads(DrawList& dl, float x, float y, const char* s) {
    const float scale = g_fontPx / kRflOverlayBaseSize;
    for (const char* p = s; *p; ++p) {
        unsigned char ch = (unsigned char)*p;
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

float overlay_text_width(const char* s, float fontPx) {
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

double recent_fps_half_second() {
    if (g_tsCount < 2) return 0.0;
    uint64_t newest = g_frameTs[(g_tsHead - 1 + kStatsHistory) % kStatsHistory];
    int k = 1; // 包含 newest 的采样点数量
    while (k < g_tsCount) {
        uint64_t oldest = g_frameTs[(g_tsHead - 1 - k + kStatsHistory * 2) % kStatsHistory];
        ++k;
        if (newest > oldest && newest - oldest >= 500000000ull) break;
    }
    if (k < 2) return 0.0;
    uint64_t oldest = g_frameTs[(g_tsHead - k + kStatsHistory) % kStatsHistory];
    if (newest <= oldest) return 0.0;
    return static_cast<double>(k - 1) * 1e9 / static_cast<double>(newest - oldest);
}

// 系统内存：已用 = MemTotal - MemAvailable。结果缓存 1 秒，避免每帧读文件。
void read_memory_mb(long* usedMb, long* totalMb) {
    static long s_used = 0, s_total = 0;
    static uint64_t s_lastNs = 0;
    uint64_t now = now_ns();
    if (s_total > 0 && now - s_lastNs < 1000000000ull) {
        *usedMb = s_used; *totalMb = s_total; return;
    }
    long pages = sysconf(_SC_PHYS_PAGES);
    long availPages = sysconf(_SC_AVPHYS_PAGES);
    long pageSize = sysconf(_SC_PAGE_SIZE);
    if (pages > 0 && availPages >= 0 && availPages <= pages && pageSize > 0) {
        double bytesPerMb = 1024.0 * 1024.0;
        s_total = static_cast<long>((static_cast<double>(pages) * pageSize) / bytesPerMb + 0.5);
        s_used = static_cast<long>((static_cast<double>(pages - availPages) * pageSize) / bytesPerMb + 0.5);
    }
    if (s_total <= 0) {
        FILE* f = fopen("/proc/meminfo", "r");
        if (f) {
            char key[64]; long val = 0; char unit[16];
            long memTotalKb = 0, memAvailKb = 0;
            while (fscanf(f, "%63s %ld %15s", key, &val, unit) >= 2) {
                if (strcmp(key, "MemTotal:") == 0) memTotalKb = val;
                else if (strcmp(key, "MemAvailable:") == 0) memAvailKb = val;
            }
            fclose(f);
            if (memTotalKb > 0) {
                s_total = (memTotalKb + 512) / 1024;
                s_used = memAvailKb > 0 ? ((memTotalKb - memAvailKb) + 512) / 1024 : 0;
            }
        }
    }
    if (s_total <= 0) {
        // 某些模拟环境不提供 /proc/meminfo 或 sysconf 物理页查询；退化为进程峰值 RSS。
        struct rusage ru = {};
        if (getrusage(RUSAGE_SELF, &ru) == 0 && ru.ru_maxrss > 0) {
            long mb = static_cast<long>((ru.ru_maxrss + 512) / 1024);
            if (mb > 0) { s_total = mb; s_used = mb; }
        }
    }
    if (now != 0) s_lastNs = now;
    *usedMb = s_used; *totalMb = s_total;
}

static void draw_outlined_line(float x, float y, const char* text,
                               float r, float g, float b, float a) {
    static Vertex s_outline[6 * kTextMax];
    static Vertex s_face[6 * kTextMax];
    const float o = g_fontOutline;
    static const float dirs[8][2] = {
        {1,0},{-1,0},{0,1},{0,-1},{1,1},{-1,1},{1,-1},{-1,-1}
    };
    DrawList outline = {s_outline, 0};
    for (int i = 0; i < 8; ++i)
        emit_text_quads(outline, x + dirs[i][0] * o, y + dirs[i][1] * o, text);
    draw_batch(outline, 0.0f, 0.0f, 0.0f, 0.92f);
    DrawList face = {s_face, 0};
    emit_text_quads(face, x, y, text);
    draw_batch(face, r, g, b, a);
}

void overlay_draw() {
    // 补丁页可能从未打开：首帧主动读取持久化 RFL 开关（含性能浮层/四角），
    // 否则 EnablePerfOverlay 等只在进入 Patches 页 load_once 后才生效。
    rfl_module_ensure_loaded();
    if (g_glFailed.load(std::memory_order_relaxed)) {
        // context 重建后的第一两帧可能暂时不能建 shader；每秒重试，恢复后自动出现。
        static uint64_t s_lastFailedRetryNs = 0;
        uint64_t t = now_ns();
        if (t != 0 && s_lastFailedRetryNs != 0 && t - s_lastFailedRetryNs < 1000000000ull) return;
        s_lastFailedRetryNs = t;
        g_glFailed.store(false, std::memory_order_relaxed);
        g_glInitialized = false;
    }
    if (!g_glInitialized) {
        g_prog = 0; g_tex = 0; g_locColor = -1; g_locTex = -1;
        if (!gl_init()) {
            g_glFailed.store(true, std::memory_order_relaxed);
            lzt_core::log_write("[RFL][PERF] overlay disabled: GL init failed");
            return;
        }
        g_glInitialized = true;
    }
    // Android 切后台再回来可能重建 EGL context：旧 program/texture 名会失效。
    // 不能用一次性的 g_glInitialized 假定资源一直可用；每帧校验，失效则重建。
    if (!glIsProgram(g_prog) || !glIsTexture(g_tex)) {
        lzt_core::log_write("[RFL][PERF] GL context changed; recreating overlay resources prog=%u tex=%u",
                            (unsigned)g_prog, (unsigned)g_tex);
        g_glInitialized = false; g_prog = 0; g_tex = 0;
        g_glLogged.store(false, std::memory_order_relaxed);
        if (!gl_init()) {
            g_glFailed.store(true, std::memory_order_relaxed);
            return;
        }
        g_glInitialized = true;
    }

    double currentFps = recent_fps_half_second();
    int fpsRounded = static_cast<int>(currentFps + 0.5);
    long memUsedMb = 0, memTotalMb = 0;
    read_memory_mb(&memUsedMb, &memTotalMb);

    // 用户定稿：去掉字形行，只保留两行；内存行去掉 "Memory" 字样。
    char line1[64], line2[96];
    snprintf(line1, sizeof(line1), "FPS: %d", fpsRounded);
    snprintf(line2, sizeof(line2), "%ld/%ldMB", memUsedMb, memTotalMb);
    const int corner = g_perfCorner.load(std::memory_order_relaxed) & 3;

    // 保存 GL 状态
    GLint prevProg = 0, prevActive = GL_TEXTURE0, prevTex = 0, prevFbo = 0;
    GLint prevVp[4] = {0, 0, 960, 540};
    glGetIntegerv(GL_CURRENT_PROGRAM, &prevProg);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prevActive);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prevFbo);
    glGetIntegerv(GL_VIEWPORT, prevVp);
    g_viewW = prevVp[2] > 0 ? static_cast<float>(prevVp[2]) : 960.0f;
    g_viewH = prevVp[3] > 0 ? static_cast<float>(prevVp[3]) : 540.0f;
    // 恢复旧点阵版字号：旧版 7×7 字模按 s=max(3,round(W/300)) 缩放（960→21px，2700→63px）。
    // 游戏 TTF 48px 下数字实际墨高 32px，故 fontPx=10.5*s 使墨高=7*s（与旧版一致）。
    float oldScale = g_viewW / 300.0f;
    if (oldScale < 3.0f) oldScale = 3.0f;
    oldScale = static_cast<float>(static_cast<int>(oldScale + 0.5f));
    // 用户反馈：当前恢复后的字号仍偏大，改为原恢复字号的 75%。
    g_fontPx = oldScale * 7.875f;
    g_lineHeight = oldScale * 6.75f;
    g_fontOutline = g_fontPx >= 24.0f ? (g_fontPx / 16.0f) : 1.0f;

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, (GLsizei)g_viewW, (GLsizei)g_viewH);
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
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);

    // 四角位置：边距沿用横向约3%屏宽(最小24px)、纵向约5%屏高(最小24px)。
    const float marginX = g_viewW * 0.03f > 24.0f ? g_viewW * 0.03f : 24.0f;
    const float marginY = g_viewH * 0.05f > 24.0f ? g_viewH * 0.05f : 24.0f;
    const float glyphH = 57.0f * (g_fontPx / kRflOverlayBaseSize);
    const float blockH = g_lineHeight + glyphH;
    const float w1 = overlay_text_width(line1, g_fontPx);
    const float w2 = overlay_text_width(line2, g_fontPx);
    const float blockW = w1 > w2 ? w1 : w2;
    float x0 = (corner == 1 || corner == 3) ? (g_viewW - marginX - blockW) : marginX;
    float y0 = (corner == 2 || corner == 3) ? (g_viewH - marginY - blockH) : marginY;
    if (x0 < 0.0f) x0 = 0.0f;
    if (y0 < 0.0f) y0 = 0.0f;

    // FPS 颜色档位与 RFL 一致：目标 60/30 对应绿、黄、红。
    const bool t60 = g_target60.load(std::memory_order_relaxed);
    float fr = 1.0f, fg = 0.28f, fb = 0.25f;
    if (t60) {
        if (currentFps >= 58.0) { fr = 0.35f; fg = 1.0f; fb = 0.45f; }
        else if (currentFps >= 50.0) { fr = 1.0f; fg = 0.82f; fb = 0.25f; }
    } else {
        if (currentFps >= 30.0) { fr = 0.35f; fg = 1.0f; fb = 0.45f; }
        else if (currentFps >= 27.0) { fr = 1.0f; fg = 0.82f; fb = 0.25f; }
    }
    draw_outlined_line(x0, y0, line1, fr, fg, fb, 1.0f);

    float mr = 0.4f, mg = 1.0f, mb = 0.45f;
    if (memTotalMb <= 0) { mr = 0.85f; mg = 0.9f; mb = 1.0f; }
    else {
        double ratio = static_cast<double>(memUsedMb) / static_cast<double>(memTotalMb);
        if (ratio >= 0.8) { mr = 1.0f; mg = 0.3f; mb = 0.25f; }
        else if (ratio >= 0.5) { mr = 1.0f; mg = 0.82f; mb = 0.25f; }
    }
    // 内存行与第一行左对齐；在右侧角落时按各自文本宽也可选择右对齐，这里统一块对齐。
    draw_outlined_line(x0, y0 + g_lineHeight, line2, mr, mg, mb, 1.0f);
    (void)w1; (void)w2;

    glDisableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
    glBindTexture(GL_TEXTURE_2D, (GLuint)prevTex);
    glActiveTexture((GLenum)prevActive);
    glUseProgram((GLuint)prevProg);
    glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)prevFbo);
    glViewport(prevVp[0], prevVp[1], prevVp[2], prevVp[3]);

    if (!g_glLogged.exchange(true)) {
        lzt_core::log_write("[RFL][PERF] overlay drawing: viewport=%dx%d font=%.0fpx corner=%d x=%.0f y=%.0f fps=%.1f mem=%ld/%ldMB",
                            (int)g_viewW, (int)g_viewH, (double)g_fontPx, corner, (double)x0, (double)y0, currentFps,
                            memUsedMb, memTotalMb);
    }
}

// ============================================================
// Native_onDrawFrame 帧 hook（目标 60FPS 门控 + 性能浮层采样/绘制）
// ============================================================
__attribute__((noinline))
void hk_on_draw_frame(uintptr_t driver) {
    // 首帧尽早读取持久化 RFL 开关：此前只有打开 Patches 页或 overlay_draw
    // 被调用后才 load_once，而 overlay_draw 本身又以 perf=true 为前提，
    // 导致重启后性能浮层（及其他 RFL 持久化开关）不生效。
    rfl_module_ensure_loaded();
    patch_module_ensure_loaded();
    uint64_t entry = now_ns();
    bool t60 = g_target60.load(std::memory_order_acquire);
    // 回调计数（诊断：calls 与 dropped 一致说明每帧原函数都执行）
    g_cbTotal.fetch_add(1, std::memory_order_relaxed);
    // RFL 语义：Use60FPS false→30fps / true→60fps。ECLISE 的 Java 渲染层
    // 已固定 60fps；这里在原生帧入口对 false 做节拍门控，但仍每帧执行原
    // 函数（保持引擎逻辑/输入/呈现完整，避免隔帧跳过导致状态机异常）。
    // 周期 33.333ms；ON 时不做任何等待。
    static uint64_t s_nextDeadlineNs = 0;
    if (!t60) {
        if (entry != 0 && s_nextDeadlineNs != 0 && entry < s_nextDeadlineNs) {
            sleep_until_ns(s_nextDeadlineNs);
            entry = now_ns();
        }
        // 实测 harness 的 nanosleep/宿主帧调度有约 1~3ms 余量；按 32ms
        // 名义间隔门控得到约 30fps 的真实帧间隔（日志 measured≈30、frame_ms≈33）。
        if (entry != 0) s_nextDeadlineNs = entry + 32000000ull;
    } else {
        s_nextDeadlineNs = 0;
    }
    if (entry == 0) entry = 1;
    stats_record_frame(entry);

    oOnDrawFrame(driver);

    // 每秒一条 FPS 实测日志（便于模拟器/真机验证开关生效）
    if (g_lastLogNs == 0) g_lastLogNs = entry;
    if (entry - g_lastLogNs >= 1000000000ull) {
        g_lastLogNs = entry;
        FrameStats st = stats_compute();
        int avg10 = static_cast<int>(st.avg * 10.0 + 0.5);
        int cur10 = static_cast<int>(st.fps * 10.0 + 0.5);
        int ms10 = static_cast<int>(st.dtMs * 10.0 + 0.5);
        unsigned long cb = static_cast<unsigned long>(g_cbTotal.load(std::memory_order_relaxed));
        unsigned long sk = static_cast<unsigned long>(g_skipTotal.load(std::memory_order_relaxed));
        lzt_core::log_write("[RFL][FPS] target=%d measured=%d.%d avg=%d.%d frame_ms=%d.%d samples=%d calls=%lu dropped=%lu perf=%d",
                            t60 ? 60 : 30, cur10 / 10, cur10 % 10, avg10 / 10, avg10 % 10,
                            ms10 / 10, ms10 % 10, st.samples, cb, sk,
                            g_perfOverlay.load(std::memory_order_relaxed) ? 1 : 0);
    }

    for (int i = 0; i < g_overlayCbCount; ++i) {
        if (g_overlayCbs[i]) g_overlayCbs[i]();
    }
    if (g_perfOverlay.load(std::memory_order_acquire)) {
        overlay_draw();
    }
}

// ============================================================
// AlwaysReplayLevelDialogue（RFL 键 AlwaysReplayLevelDialogue）
//
// RFL 语义：配置开且“已看过”标志非零时，强制走未 replay/首次分支。
// ECLISE 的 Get/Check/Setup 共用两处 4 字节标志读取：
//   Get 内联 ldrb 标志；Check/Setup 调 getter。
// 运行时切换 = 在这两条指令的“原始读取”与“恒返回 0”之间改写 4 字节，
// mprotect(RWX) 后原子写入并 clear_cache；关闭时恢复原始字节。
// ============================================================
struct SitePatch {
    uintptr_t site = 0;
    uint32_t orig = 0;
    uint32_t want = 0;
    bool ready = false;
    bool active = false;
    const char* name = "";
};
SitePatch g_replayGetPatch;
SitePatch g_replayGetterPatch;

bool init_site_patch(SitePatch& p, uintptr_t site, uint32_t expect,
                     uint32_t want, const char* name) {
    p.site = site;
    p.orig = *reinterpret_cast<volatile uint32_t*>(site);
    p.want = want;
    p.name = name;
    if (p.orig == want) {
        p.ready = true;
        p.active = true;
        lzt_core::log_write("[RFL][REPLAY] %s already patched @+0x%lx", name,
                            static_cast<unsigned long>(site - lzt_core::base()));
        return true;
    }
    if (p.orig != expect) {
        p.ready = false;
        lzt_core::log_write("[RFL][REPLAY] %s unexpected insn 0x%08x @+0x%lx (skip)", name,
                            p.orig, static_cast<unsigned long>(site - lzt_core::base()));
        return false;
    }
    p.ready = true;
    p.active = false;
    lzt_core::log_write("[RFL][REPLAY] %s site ready @+0x%lx orig=0x%08x want=0x%08x", name,
                        static_cast<unsigned long>(site - lzt_core::base()), p.orig, p.want);
    return true;
}

void apply_site_patch(SitePatch& p, bool on) {
    if (!p.ready || p.active == on) return;
    long ps = ::sysconf(_SC_PAGESIZE);
    uintptr_t pageSize = ps > 0 ? static_cast<uintptr_t>(ps) : 4096u;
    uintptr_t page = p.site & ~(pageSize - 1);
    if (::mprotect(reinterpret_cast<void*>(page), pageSize,
                   PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        lzt_core::log_write("[RFL][REPLAY] %s mprotect FAILED @%p", p.name,
                            reinterpret_cast<void*>(p.site));
        return;
    }
    __atomic_store_n(reinterpret_cast<uint32_t*>(p.site), on ? p.want : p.orig,
                     __ATOMIC_RELEASE);
    __builtin___clear_cache(reinterpret_cast<char*>(p.site),
                            reinterpret_cast<char*>(p.site) + 4);
    notify_code_patched(p.site, 4);
    p.active = on;
    lzt_core::log_write("[RFL][REPLAY] %s -> %s @+0x%lx", p.name,
                        on ? "forced-first-branch" : "original",
                        static_cast<unsigned long>(p.site - lzt_core::base()));
}

void apply_replay_runtime(bool on) {
    apply_site_patch(g_replayGetPatch, on);
    apply_site_patch(g_replayGetterPatch, on);
}

// ============================================================
// DisablePowerups（RFL 键 DisablePowerups）
// ============================================================
typedef bool (*PowerAllowedFn)(uintptr_t, const void*);
typedef void (*VoidOneFn)(uintptr_t);
typedef uintptr_t (*FindUiFn)(const void*);

PowerAllowedFn oPowerAllowed = nullptr;
VoidOneFn oUpdateFlag = nullptr;
VoidOneFn oPowerUI = nullptr;
FindUiFn oFindUi = nullptr;
[[maybe_unused]] alignas(32) uint8_t g_tr_power_allowed[lzt_hooks::TRAMPOLINE_SIZE];
[[maybe_unused]] alignas(32) uint8_t g_tr_update_flag[lzt_hooks::TRAMPOLINE_SIZE];
[[maybe_unused]] alignas(32) uint8_t g_tr_power_ui[lzt_hooks::TRAMPOLINE_SIZE];

bool std_string_is_powerupcannon(const void* p) {
    if (!p) return false;
    const uint8_t* b = reinterpret_cast<const uint8_t*>(p);
    size_t len = 0;
    const char* data = nullptr;
#ifdef __aarch64__
    if (b[0] & 1) {
        uint64_t sz = 0; memcpy(&sz, b + 8, sizeof(sz)); len = static_cast<size_t>(sz);
        const char* dp = nullptr; memcpy(&dp, b + 16, sizeof(dp)); data = dp;
    } else {
        len = b[0] >> 1; data = reinterpret_cast<const char*>(b + 1);
    }
#else
    if (b[0] & 1) {
        uint32_t sz = 0; memcpy(&sz, b + 4, sizeof(sz)); len = sz;
        const char* dp = nullptr; memcpy(&dp, b + 8, sizeof(dp)); data = dp;
    } else {
        len = b[0] >> 1; data = reinterpret_cast<const char*>(b + 1);
    }
#endif
    return data != nullptr && len == 13 && memcmp(data, "powerupcannon", 13) == 0;
}

__attribute__((noinline))
bool hk_power_allowed(uintptr_t a1, const void* a2) {
    if (!g_disablePurchases.load(std::memory_order_acquire)) {
        return oPowerAllowed(a1, a2);
    }
    if (a2 && std_string_is_powerupcannon(a2)) {
        return oPowerAllowed(a1, a2);
    }
    static std::atomic<int> s_blocked{0};
    int n = s_blocked.fetch_add(1, std::memory_order_relaxed);
    if (n < 4) {
        lzt_core::log_write("[RFL][POWER] PowerAllowed blocked non-cannon powerup (a1=%p a2=%p)",
                            reinterpret_cast<void*>(a1), a2);
    }
    return false;
}

constexpr uintptr_t power_flag_offset() {
#ifdef __aarch64__
    return OFF_POWER_FLAG_A64;
#else
    return OFF_POWER_FLAG;
#endif
}

__attribute__((noinline))
void hk_update_flag(uintptr_t a1) {
    oUpdateFlag(a1);
    if (g_disablePurchases.load(std::memory_order_acquire) && a1 != 0) {
        *reinterpret_cast<volatile uint8_t*>(a1 + power_flag_offset()) = 0;
        static std::atomic<int> s_n{0};
        if (s_n.fetch_add(1, std::memory_order_relaxed) < 4) {
            lzt_core::log_write("[RFL][POWER] UpdateFlag cleared +0x%lx on %p",
                                static_cast<unsigned long>(power_flag_offset()),
                                reinterpret_cast<void*>(a1));
        }
    }
}

__attribute__((noinline))
void hk_power_ui(uintptr_t a1) {
    oPowerUI(a1);
    if (!g_disablePurchases.load(std::memory_order_acquire) || !oFindUi) return;
    // 以 libc++ 长串布局构造只读名字对象：size=11, data="UIPlantfood"。
#ifdef __aarch64__
    struct RawLongString { uint64_t cap; uint64_t size; const char* data; };
    RawLongString name = {1, 11, "UIPlantfood"};
#else
    struct RawLongString { uint32_t cap; uint32_t size; const char* data; };
    RawLongString name = {1, 11, "UIPlantfood"};
#endif
    uintptr_t obj = oFindUi(&name);
    static std::atomic<int> s_n{0};
    if (s_n.fetch_add(1, std::memory_order_relaxed) < 4) {
        lzt_core::log_write("[RFL][POWER] PowerUI lookup UIPlantfood -> %p flag_before=%d",
                            reinterpret_cast<void*>(obj),
                            obj ? (int)*reinterpret_cast<volatile uint8_t*>(obj + power_flag_offset()) : -1);
    }
    if (obj) {
        *reinterpret_cast<volatile uint8_t*>(obj + power_flag_offset()) = 0;
    }
}

// ============================================================
// CenterLawnCamera（RFL 键 CenterLawnCamera）
// 其原函数就是框架已挂载的 BoardZoom hook 目标；由 hkBoardZoom 在调用原函数
// 与视角对齐后调用本函数。原函数已完成属性解析/基础写回，开启时覆盖居中字段。
// ============================================================
// RFL CenterLawnCamera（v7a真机反馈修复）：
// 旧实现误把 layout+58/48/50 当成最终像素值；实际上这些是属性 ID，原版
// BoardZoom 会经多级属性表解析后写入 board 字段（实测原始读取为66544等垃圾）。
// 现在直接采用“游戏原 BoardZoom 刚算好的结果”反推三个真实值，再按 RFL
// 覆盖 camera X；不再重复/误读属性表。
//   origSum = board+2c = v19+v13
//   orig368 = board+368 = -(float)c112 * zoom
//   orig370 = board+370 = scaled235 + c96 - screenW
// 因此 c96(即 v13) = orig370 + screenW - scaled235。
void center_camera_apply_impl(uintptr_t board, int origSum, int orig368, int orig370) {
    if (!g_centerCam.load(std::memory_order_acquire) || board == 0) return;
    uintptr_t base = g_rflBase;
    if (base == 0) return;
#ifdef __arm__
    uintptr_t mgr = *reinterpret_cast<uintptr_t*>(base + 0x1E5DCEC);
    uintptr_t scaler = *reinterpret_cast<uintptr_t*>(base + 0x1E67CBC);
    if (mgr == 0 || scaler == 0) return;
    int screenW = *reinterpret_cast<int*>(mgr + 0x51c);
    if (screenW <= 0) return;
    int dispW = *reinterpret_cast<int*>(mgr + 0x88);
    int dispH = *reinterpret_cast<int*>(mgr + 0x8c);
    float uiScale = *reinterpret_cast<float*>(scaler + 0x698);
    uintptr_t vtable = *reinterpret_cast<uintptr_t*>(board);
    if (vtable == 0) return;
    uintptr_t setter = *reinterpret_cast<uintptr_t*>(vtable + 0xD8);
    if (setter == 0) return;
    float aspect = dispH > 0 ? static_cast<float>(dispW) / static_cast<float>(dispH) : 0.0f;
    int v44 = (aspect > 1.4f && (aspect < 1.41f || aspect > 1.85f)) ? 415 : 235;
    int scaled235 = static_cast<int>(235.0f * uiScale);
    int c96 = orig370 + screenW - scaled235;        // 原版 v13（layout+72属性解析值）
    int halfScreen = (screenW >= 0 ? screenW : screenW + 1) / 2;
    int halfC96 = (c96 >= 0 ? c96 : c96 + 1) / 2;
    int centeredX = halfScreen - halfC96 - 125;
    if (centeredX < 0) centeredX = 0;               // 防止异常属性导致把镜头推到屏外
    *reinterpret_cast<int*>(board + 0x2c) = origSum;
    *reinterpret_cast<int*>(board + 0x368) = orig368;
    *reinterpret_cast<int*>(board + 0x36c) = centeredX;
    *reinterpret_cast<int*>(board + 0x374) = origSum - screenW;
    *reinterpret_cast<int*>(board + 0x370) = c96 - screenW + static_cast<int>(static_cast<float>(v44) * uiScale);
    static std::atomic<int> s_logged{0};
    if (s_logged.fetch_add(1, std::memory_order_relaxed) < 4) {
        lzt_core::log_write("[RFL][CAM] centered board=%p sum=%d orig368=%d orig370=%d c96=%d screenW=%d aspect=%.3f v44=%d scale=%.3f x=%d setter=%p",
                            reinterpret_cast<void*>(board), origSum, orig368, orig370, c96,
                            screenW, (double)aspect, v44, (double)uiScale, centeredX,
                            reinterpret_cast<void*>(setter));
    }
    typedef void (*SetterFn)(uintptr_t, int, int);
    reinterpret_cast<SetterFn>(setter)(board, centeredX, 0);
#elif defined(__aarch64__)
    uintptr_t mgr = *reinterpret_cast<uintptr_t*>(base + 0x26BFC10);
    uintptr_t scaler = *reinterpret_cast<uintptr_t*>(base + 0x26D0B58);
    if (mgr == 0 || scaler == 0) return;
    int screenW = *reinterpret_cast<int*>(mgr + 0x71c);
    if (screenW <= 0) return;
    int dispW = *reinterpret_cast<int*>(mgr + 244);
    int dispH = *reinterpret_cast<int*>(mgr + 248);
    float uiScale = *reinterpret_cast<float*>(scaler + 2432);
    uintptr_t vtable = *reinterpret_cast<uintptr_t*>(board);
    if (vtable == 0) return;
    uintptr_t setter = *reinterpret_cast<uintptr_t*>(vtable + 432);
    if (setter == 0) return;
    float aspect = dispH > 0 ? static_cast<float>(dispW) / static_cast<float>(dispH) : 0.0f;
    int v44 = (aspect > 1.4f && (aspect < 1.41f || aspect > 1.85f)) ? 415 : 235;
    int scaled235 = static_cast<int>(235.0f * uiScale);
    int c96 = orig370 + screenW - scaled235;
    int halfScreen = (screenW >= 0 ? screenW : screenW + 1) / 2;
    int halfC96 = (c96 >= 0 ? c96 : c96 + 1) / 2;
    int centeredX = halfScreen - halfC96 - 125;
    if (centeredX < 0) centeredX = 0;
    *reinterpret_cast<int*>(board + 76) = origSum;
    *reinterpret_cast<int*>(board + 1132) = orig368;
    *reinterpret_cast<int*>(board + 1136) = centeredX;
    *reinterpret_cast<int*>(board + 1144) = origSum - screenW;
    *reinterpret_cast<int*>(board + 1140) = c96 - screenW + static_cast<int>(static_cast<float>(v44) * uiScale);
    lzt_core::log_write("[RFL][CAM] arm64 centered board=%p sum=%d orig368=%d orig370=%d c96=%d screenW=%d x=%d",
                        reinterpret_cast<void*>(board), origSum, orig368, orig370, c96, screenW, centeredX);
    typedef void (*SetterFn64)(uintptr_t, int, int);
    reinterpret_cast<SetterFn64>(setter)(board, centeredX, 0);
#else
    (void)origSum; (void)orig368; (void)orig370;
#endif
}

void on_engine_ready(uintptr_t base) {
    if (base == 0) return;
    g_rflBase = base;
    static bool s_rflHooksDone = false;
    if (s_rflHooksDone) return;
#ifdef __arm__
    // Replay 指令补丁：校验原始字节
    init_site_patch(g_replayGetPatch, base + 0x76F098, 0xE5D5027Cu, 0xE3A00000u, "replay-get-ldrb");
    init_site_patch(g_replayGetterPatch, base + 0x75D714, 0xE5D0027Cu, 0xE3A00000u, "replay-getter-ldrb");
    apply_replay_runtime(g_replayDlg.load(std::memory_order_acquire));
    // DisablePowerups hooks
    void* orig = nullptr;
    if (lzt_hooks::install(base + OFF_POWER_ALLOWED_V7A,
                           reinterpret_cast<void*>(&hk_power_allowed), &orig,
                           g_tr_power_allowed)) {
        oPowerAllowed = reinterpret_cast<PowerAllowedFn>(orig);
        notify_code_patched(base + OFF_POWER_ALLOWED_V7A, 16);
        lzt_core::log_write("[RFL][POWER] PowerAllowed hook installed @+0x%lx", static_cast<unsigned long>(OFF_POWER_ALLOWED_V7A));
    } else {
        lzt_core::log_write("[RFL][POWER] PowerAllowed hook install FAILED");
    }
    orig = nullptr;
    if (lzt_hooks::install(base + OFF_UPDATE_FLAG_V7A,
                           reinterpret_cast<void*>(&hk_update_flag), &orig,
                           g_tr_update_flag)) {
        oUpdateFlag = reinterpret_cast<VoidOneFn>(orig);
        notify_code_patched(base + OFF_UPDATE_FLAG_V7A, 16);
        lzt_core::log_write("[RFL][POWER] UpdateFlag hook installed @+0x%lx", static_cast<unsigned long>(OFF_UPDATE_FLAG_V7A));
    } else {
        lzt_core::log_write("[RFL][POWER] UpdateFlag hook install FAILED");
    }
    orig = nullptr;
    if (lzt_hooks::install(base + OFF_POWER_UI_V7A,
                           reinterpret_cast<void*>(&hk_power_ui), &orig,
                           g_tr_power_ui)) {
        oPowerUI = reinterpret_cast<VoidOneFn>(orig);
        oFindUi = reinterpret_cast<FindUiFn>(base + OFF_FIND_UI_V7A);
        notify_code_patched(base + OFF_POWER_UI_V7A, 16);
        lzt_core::log_write("[RFL][POWER] PowerUI hook installed @+0x%lx (lookup=+0x%lx)", static_cast<unsigned long>(OFF_POWER_UI_V7A), static_cast<unsigned long>(OFF_FIND_UI_V7A));
    } else {
        lzt_core::log_write("[RFL][POWER] PowerUI hook install FAILED");
    }
#elif defined(__aarch64__)
    init_site_patch(g_replayGetPatch, base + 0xAF26FC, 0x394C2288u, 0x2A1F03E8u, "replay-get-ldrb64");
    init_site_patch(g_replayGetterPatch, base + 0xADF4D4, 0x394C2000u, 0x52800000u, "replay-getter-ldrb64");
    apply_replay_runtime(g_replayDlg.load(std::memory_order_acquire));
    void* orig = nullptr;
    if (lzt_hooks::install(base + OFF_POWER_ALLOWED_ARM64,
                           reinterpret_cast<void*>(&hk_power_allowed), &orig, nullptr)) {
        oPowerAllowed = reinterpret_cast<PowerAllowedFn>(orig);
        lzt_core::log_write("[RFL][POWER] arm64 PowerAllowed hook installed @+0x%lx", static_cast<unsigned long>(OFF_POWER_ALLOWED_ARM64));
    } else {
        lzt_core::log_write("[RFL][POWER] arm64 PowerAllowed hook install FAILED");
    }
    orig = nullptr;
    if (lzt_hooks::install(base + OFF_UPDATE_FLAG_ARM64,
                           reinterpret_cast<void*>(&hk_update_flag), &orig, nullptr)) {
        oUpdateFlag = reinterpret_cast<VoidOneFn>(orig);
        lzt_core::log_write("[RFL][POWER] arm64 UpdateFlag hook installed @+0x%lx", static_cast<unsigned long>(OFF_UPDATE_FLAG_ARM64));
    } else {
        lzt_core::log_write("[RFL][POWER] arm64 UpdateFlag hook install FAILED");
    }
    orig = nullptr;
    if (lzt_hooks::install(base + 0x123B5CC,
                           reinterpret_cast<void*>(&hk_power_ui), &orig, nullptr)) {
        oPowerUI = reinterpret_cast<VoidOneFn>(orig);
        oFindUi = reinterpret_cast<FindUiFn>(base + 0x5F5720);
        lzt_core::log_write("[RFL][POWER] arm64 PowerUI hook installed @+0x123b5cc (lookup=+0x5f5720)");
    } else {
        lzt_core::log_write("[RFL][POWER] arm64 PowerUI hook install FAILED");
    }
#endif
    s_rflHooksDone = true;
    uintptr_t target = 0;
#ifdef __arm__
    target = base + OFF_ON_DRAW_FRAME_V7A;
#elif defined(__aarch64__)
    target = base + OFF_ON_DRAW_FRAME_ARM64;
#endif
    if (target == 0) {
        lzt_core::log_write("[RFL][FPS] frame hook not installed: arch offset unavailable");
        return;
    }
    void* frameOrig = nullptr;
    if (lzt_hooks::install(target, reinterpret_cast<void*>(&hk_on_draw_frame),
                           &frameOrig, g_tr_draw_frame)) {
        oOnDrawFrame = reinterpret_cast<DrawFrame_t>(frameOrig);
        notify_code_patched(target, 16);
        g_frameHookInstalled.store(true, std::memory_order_release);
        lzt_core::log_write("[RFL][FPS] Native_onDrawFrame hook installed @+0x%lx orig=%p",
                            static_cast<unsigned long>(target - base), frameOrig);
    } else {
        lzt_core::log_write("[RFL][FPS] Native_onDrawFrame hook install FAILED @+0x%lx",
                            static_cast<unsigned long>(target - base));
    }
    // 其余 RFL 行为的 hook 在此按平台安装（见下方各行为实现）。
}

} // namespace

void register_overlay_callback(OverlayCallback cb) {
    if (!cb) return;
    for (int i = 0; i < g_overlayCbCount; ++i) if (g_overlayCbs[i] == cb) return;
    if (g_overlayCbCount < 8) g_overlayCbs[g_overlayCbCount++] = cb;
}

void init() {
    if (g_hooksRegistered.exchange(true)) return;
    lzt_settings::register_engine_ready(&on_engine_ready);
    lzt_core::log_write("[RFL] features init: engine-ready hook registered");
}

void set_target60(bool on) {
    g_target60.store(on, std::memory_order_release);
    lzt_core::log_write("[RFL] target fps -> %d (%s)", on ? 60 : 30,
                        on ? "60fps: no native gate" : "30fps: native frame pacing");
}

void set_center_cam(bool on) {
    g_centerCam.store(on, std::memory_order_release);
    lzt_core::log_write("[RFL] center camera -> %d", on ? 1 : 0);
}

void set_replay_dialogue(bool on) {
    g_replayDlg.store(on, std::memory_order_release);
    apply_replay_runtime(on);
    lzt_core::log_write("[RFL] replay dialogue -> %d", on ? 1 : 0);
}

void set_disable_purchases(bool on) {
    g_disablePurchases.store(on, std::memory_order_release);
    lzt_core::log_write("[RFL] disable purchases -> %d", on ? 1 : 0);
}

void set_perf_corner(int corner) {
    if (corner < 0 || corner > 3) corner = 0;
    g_perfCorner.store(corner, std::memory_order_release);
}

int perf_corner() { return g_perfCorner.load(std::memory_order_acquire); }
bool center_cam_enabled() { return g_centerCam.load(std::memory_order_acquire); }

void set_perf_overlay(bool on) {
    g_perfOverlay.store(on, std::memory_order_release);
    lzt_core::log_write("[RFL][PERF] overlay -> %d", on ? 1 : 0);
}

void center_camera_apply(uintptr_t board, int origSum, int orig368, int orig370) {
    center_camera_apply_impl(board, origSum, orig368, orig370);
}

} // namespace rfl_features
