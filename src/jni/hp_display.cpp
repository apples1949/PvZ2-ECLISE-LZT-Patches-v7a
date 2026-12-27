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
#include "zombie_vptr_table.h"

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

// ---- Zombie（v7a）逆向偏移，证据见 work/newfeat/hp/z_fields/REPORT.md 与 z_enum/REPORT.md ----
// 枚举：BoardEntity 每帧 Update 共享槽 17（base+0x30AE28）。Board::Update 遍历 PVZDB
// 表 67（当前存活 Zombie 弱引用全集），对每个对象调用该槽；128/128 个 Zombie 派生
// vtable 的槽 17 均为 0x30AE28。LawnMower/Plant/GridItem 等也走这里，故必须用白名单过滤。
constexpr uintptr_t OFF_ZOMBIE_UPDATE_SLOT   = 0x30AE28; // ARM A32: int f(Zombie* this)
constexpr uintptr_t OFF_BOARD_ENTITY_DRAW    = 0x30AF28; // ARM A32: int f(BoardEntity* this, Graphics* g)
constexpr uintptr_t Z_RAW_X = 20;          // float BoardEntity rawX
constexpr uintptr_t Z_RAW_Y = 24;          // float BoardEntity rawY（脚底/地面锚点）
constexpr uintptr_t Z_HEIGHT = 28;         // float z（离地高度；Draw 用 rawY-z）
constexpr uintptr_t Z_HELM_TYPE = 100;     // int m_helm（0=无头盔）
constexpr uintptr_t Z_HELM_HP = 104;       // float m_helmHitpoints
constexpr uintptr_t Z_STATE = 136;         // int 状态（死亡/移除 3..8,14）
constexpr uintptr_t Z_FLAGS = 240;         // uint m_zombieFlags（bit21=0x200000 已判死/秒杀）
constexpr uintptr_t Z_HP = 248;            // float m_hitpoints
constexpr uintptr_t Z_HP_MAX = 252;        // float m_maxHitpoints
constexpr uintptr_t Z_HELM_HP_MAX = 288;   // float m_maxHelmHitpoints（破盔不清零，仅日志/上限参考）
constexpr uintptr_t Z_ARMOR_BEGIN = 404;   // std::vector<RtWeakPtr<Armor>> begin/end/cap
constexpr uintptr_t Z_ARMOR_END = 408;
constexpr uintptr_t Z_BEING_DESTROYED = 764; // uint8 m_isBeingDestroyed
constexpr uintptr_t Z_WAS_MOWED_DOWN = 765;  // uint8 m_wasMowedDown
constexpr uintptr_t ARMOR_HEALTH = 40;       // float Armor::m_health
constexpr uintptr_t ARMOR_HEALTH_MAX = 44;   // float Armor::m_maxHealth
constexpr uintptr_t ARMOR_FLAGS_OVERRIDE = 56; // uint Armor::m_armorFlagsOverride（bit3=不计入）
constexpr uint32_t Z_FLAG_DOOMED = 0x00200000u;
constexpr int kMaxZombies = 128;       // 单帧快照上限
constexpr int kMaxArmorPerZombie = 8;  // 每只僵尸复制的护甲弱引用上限
constexpr float kZombieHeadLiftTiles = 1.15f; // 数字底边位于脚底上方多少“整格高”（由真机截图反推）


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
// ---- Zombie：Update 槽采集标量快照（热路径内不分配、加锁、写日志、调游戏 API）----
extern uintptr_t g_base;
using BoardEntityUpdateFn = int (*)(uintptr_t self);
using BoardEntityDrawFn   = int (*)(uintptr_t self, uintptr_t gfx);
static BoardEntityUpdateFn g_origBoardEntityUpdate = nullptr;
static BoardEntityDrawFn g_origBoardEntityDraw = nullptr;
alignas(32) uint8_t g_zUpdateTramp[lzt_hooks::TRAMPOLINE_SIZE] = {};
alignas(32) uint8_t g_entityDrawTramp[lzt_hooks::TRAMPOLINE_SIZE] = {};
static unsigned long long g_lastZombieDrawSeq = 0;
static std::atomic<unsigned> g_entityDrawCount{0};
static unsigned g_zCapturedTotal = 0; // 诊断累计（主线程写）

struct ZombieSnap {
    uintptr_t self;
    uint32_t vptrRel;
    int32_t state;
    uint32_t flags;
    int32_t helmType;
    uint8_t beingDestroyed;
    uint8_t mowedDown;
    uint8_t armorCount;
    uint8_t armorTruncated;
    float hp;
    float hpMax;
    float helmHp;
    float helmHpMax;
    float rawX;
    float rawY;
    float z;
    uint64_t armorHandles[kMaxArmorPerZombie]; // 复制 RtWeakPtr 句柄，不在 hook 内解析
};
static ZombieSnap g_zSnaps[kMaxZombies];
static volatile int g_zSnapCount = 0;

inline uint32_t z_rd_u32(uintptr_t p) { return *reinterpret_cast<volatile uint32_t*>(p); }
inline int32_t z_rd_i32(uintptr_t p) { return *reinterpret_cast<volatile int32_t*>(p); }
inline float z_rd_f32(uintptr_t p) { return *reinterpret_cast<volatile float*>(p); }
inline uint8_t z_rd_u8(uintptr_t p) { return *reinterpret_cast<volatile uint8_t*>(p); }

bool is_zombie_vptr(uint32_t vptr) {
    if (!g_base || vptr < static_cast<uint32_t>(g_base)) return false;
    uint32_t rel = vptr - static_cast<uint32_t>(g_base);
    int lo = 0, hi = static_cast<int>(kZombieVptrCount) - 1;
    while (lo <= hi) {
        int mid = (lo + hi) >> 1;
        uint32_t v = kZombieVptrOffsets[mid];
        if (v == rel) return true;
        if (v < rel) lo = mid + 1; else hi = mid - 1;
    }
    return false;
}

// 0x30AE28：所有 BoardEntity 的统一 Update 入口。仅白名单内 Zombie 拷贝快照，
// 随后无条件调用原函数（不能改变游戏更新行为）。
__attribute__((noinline)) int hk_board_entity_update(uintptr_t self) {
    if (self >= 0x10000u && (self & 3u) == 0u) {
        uint32_t vt = z_rd_u32(self);
        if (is_zombie_vptr(vt)) {
            int idx = g_zSnapCount;
            if (idx >= 0 && idx < kMaxZombies) {
                ZombieSnap& s = g_zSnaps[idx];
                s.self = self;
                s.vptrRel = vt - static_cast<uint32_t>(g_base);
                s.state = z_rd_i32(self + Z_STATE);
                s.flags = z_rd_u32(self + Z_FLAGS);
                s.helmType = z_rd_i32(self + Z_HELM_TYPE);
                s.beingDestroyed = z_rd_u8(self + Z_BEING_DESTROYED);
                s.mowedDown = z_rd_u8(self + Z_WAS_MOWED_DOWN);
                s.hp = z_rd_f32(self + Z_HP);
                s.hpMax = z_rd_f32(self + Z_HP_MAX);
                s.helmHp = z_rd_f32(self + Z_HELM_HP);
                s.helmHpMax = z_rd_f32(self + Z_HELM_HP_MAX);
                s.rawX = z_rd_f32(self + Z_RAW_X);
                s.rawY = z_rd_f32(self + Z_RAW_Y);
                s.z = z_rd_f32(self + Z_HEIGHT);
                s.armorCount = 0;
                s.armorTruncated = 0;
                uintptr_t ab = *reinterpret_cast<volatile uintptr_t*>(self + Z_ARMOR_BEGIN);
                uintptr_t ae = *reinterpret_cast<volatile uintptr_t*>(self + Z_ARMOR_END);
                if (ab && ae > ab && ((ae - ab) & 7u) == 0u) {
                    uintptr_t n = (ae - ab) >> 3;
                    if (n > kMaxArmorPerZombie) { n = kMaxArmorPerZombie; s.armorTruncated = 1; }
                    s.armorCount = static_cast<uint8_t>(n);
                    for (uintptr_t i = 0; i < n; ++i) {
                        uint32_t lo = z_rd_u32(ab + i * 8);
                        uint32_t hi = z_rd_u32(ab + i * 8 + 4);
                        s.armorHandles[i] = (static_cast<uint64_t>(hi) << 32) | lo;
                    }
                }
                g_zSnapCount = idx + 1;
                ++g_zCapturedTotal;
            }
        }
    }
    return g_origBoardEntityUpdate ? g_origBoardEntityUpdate(self) : 0;
}

// 0x30AF28：所有 BoardEntity 的统一 Draw 入口。用白名单识别本帧实际被绘制的
// Zombie（不含仅在 Update 阶段存在但未绘制的对象），作为僵尸血量可见性门控。
// 因此无植物时也能显示；奖励/结算/暂停过渡中未绘制僵尸则隐藏。
__attribute__((noinline)) int hk_board_entity_draw_brief(uintptr_t self, uintptr_t gfx) {
    if (self >= 0x10000u && (self & 3u) == 0u && is_zombie_vptr(z_rd_u32(self))) {
        g_lastZombieDrawSeq = g_frameSeq;
    }
    g_entityDrawCount.fetch_add(1, std::memory_order_relaxed);
    return g_origBoardEntityDraw ? g_origBoardEntityDraw(self, gfx) : 0;
}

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
#ifdef __arm__
    // hook 在上一帧更新阶段填满 g_zSnaps；这里取走本帧快照并清空累加器。
    const int zSnapCount = g_zSnapCount;
    g_zSnapCount = 0;
#endif
    if (!g_enabled.load(std::memory_order_acquire)) return;
#ifdef __arm__
    uintptr_t base = lzt_core::base();
    if (!base) base = g_base;
    if (!base) return;
    g_base = base;
    uintptr_t board = get_board();
    if (!board) return;

    // 每帧序号：分别看 Plant::Draw 与 BoardEntity 统一 Draw 本帧是否被调用。
    // 植物仍要求 Plant::Draw；僵尸要求任意 BoardEntity 被绘制（无需先有植物），
    // 奖励/结算/过场不绘制棋盘实体时两者都隐藏。
    ++g_frameSeq;
    const bool plantsDrawn = (g_lastPlantDrawSeq + 1ULL == g_frameSeq);
    const bool zombiesDrawnThisFrame = (g_lastZombieDrawSeq + 1ULL == g_frameSeq);
    const bool zombieDrawNeeded = zombiesDrawnThisFrame && zSnapCount > 0;
    static bool s_visHiddenLogged = false;
    if (!plantsDrawn) {
        if (!s_visHiddenLogged) {
            lzt_core::log_write("[HP][HIDE] plants not drawn this frame (seq=%llu lastPlantDraw=%llu) -> hide plant HP; zombies=%d",
                g_frameSeq, g_lastPlantDrawSeq, zSnapCount);
            s_visHiddenLogged = true;
        }
        if (!zombieDrawNeeded) return;
    } else if (s_visHiddenLogged) {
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
    if (plantsDrawn && begin && end && end > begin && (end - begin) <= 4096 * 8) {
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

    // 2) 僵尸血量：数据来自本帧 0x30AE28 Update hook 的标量快照。
    //    显示“当前有效总血”= 本体 m_hitpoints + 头盔 m_helmHitpoints + 各 Armor.m_health，
    //    与游戏内部 sub_8EF530 的当前总血口径一致。位置由 BoardEntity rawX/rawY/z 按
    //    Zombie::Draw 同源的 Board→GL 公式映射；字号跟随视口高度，置于头顶上方。
    int zombiesDrawn = 0;
    if (zombieDrawNeeded && zSnapCount > 0) {
        uintptr_t uiCtx = *reinterpret_cast<volatile uintptr_t*>(g_base + OFF_G_UIScaleContext);
        float uiScale = uiCtx ? z_rd_f32(uiCtx + UISCALE_VALUE) : 0.0f;
        int camRX = static_cast<int>(z_rd_i32(board + BOARD_CAM_RENDER_X));
        int camRY = static_cast<int>(z_rd_i32(board + 40));
        float boardScale = z_rd_f32(board + BOARD_280);
        float b281 = z_rd_f32(board + BOARD_281);
        float b282 = z_rd_f32(board + 868);
        uintptr_t disp = *reinterpret_cast<volatile uintptr_t*>(g_base + OFF_G_DisplayInfo);
        int dispW = disp ? static_cast<int>(z_rd_i32(disp + DISPLAYINFO_SCREEN_WIDTH)) : 0;
        int dispH = disp ? static_cast<int>(z_rd_i32(disp + DISPLAYINFO_SCREEN_HEIGHT)) : 0;
        const bool geomOk = dispW > 0 && dispH > 0 && std::isfinite(uiScale) && uiScale > 0.01f && uiScale < 100.0f
            && std::isfinite(boardScale) && boardScale > 0.05f && boardScale < 10.0f
            && std::isfinite(b281) && std::isfinite(b282);
        float rScaleX = dispW > 0 ? g_viewW / static_cast<float>(dispW) : 0.0f;
        float rScaleY = dispH > 0 ? g_viewH / static_cast<float>(dispH) : 0.0f;
        float tileH = 76.0f * uiScale * boardScale * rScaleY; // 一整格屏幕高度（高/低视角自动缩放）
        float zFontPx = g_viewH * 0.034f;
        if (zFontPx < 16.0f) zFontPx = 16.0f;
        if (zFontPx > 72.0f) zFontPx = 72.0f;
        if (geomOk && tileH > 4.0f && tileH < 1000.0f) {
            glUseProgram(g_texProg);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, g_tex);
            glUniform1i(g_texLocTex, 0);
            glEnableVertexAttribArray(0);
            glEnableVertexAttribArray(1);

            static uintptr_t s_seenSelf[64];
            static int s_seenTotal[64];
            static unsigned long long s_seenFrame[64];
            static int s_seenCount = 0;
            static unsigned long long s_posLastFrame = 0;
            static bool s_posFirst = true;
            static bool s_zDrawReported = false;
            const bool logPosNow = s_posFirst || (g_frameSeq - s_posLastFrame >= 180ULL);
            int posLoggedThisFrame = 0;

            for (int zi = 0; zi < zSnapCount && zi < kMaxZombies; ++zi) {
                const ZombieSnap& s = g_zSnaps[zi];
                // 存活过滤：见 z_fields/REPORT.md §3。秒杀只置 flags bit21 不清 HP，必须检查。
                if (!(s.hp > 0.0f) || !std::isfinite(s.hp) || s.hp > 1.0e7f) continue;
                if (!(s.hpMax > 0.0f) || !std::isfinite(s.hpMax) || s.hpMax > 1.0e7f) continue;
                if ((s.flags & Z_FLAG_DOOMED) != 0u) continue;
                if (s.beingDestroyed != 0 || s.mowedDown != 0) continue;
                if ((s.state >= 3 && s.state <= 8) || s.state == 14) continue;

                // 护甲层：弱引用在此解析（generation 校验防悬垂）；只读当前/最大生命。
                float armorCur = 0.0f, armorMax = 0.0f;
                int armorOk = 0;
                for (int ai = 0; ai < s.armorCount; ++ai) {
                    uintptr_t ap = resolve_weak(reinterpret_cast<uintptr_t>(&s.armorHandles[ai]));
                    if (!ap || (ap & 3u) != 0u) continue;
                    if ((z_rd_u32(ap + ARMOR_FLAGS_OVERRIDE) & 8u) != 0u) continue;
                    float ah = z_rd_f32(ap + ARMOR_HEALTH);
                    float am = z_rd_f32(ap + ARMOR_HEALTH_MAX);
                    if (!std::isfinite(ah) || ah < 0.0f || ah > 1.0e7f) continue;
                    if (!std::isfinite(am) || am < 0.0f || am > 1.0e7f) am = 0.0f;
                    armorCur += ah;
                    armorMax += am;
                    ++armorOk;
                }
                float helmHp = (std::isfinite(s.helmHp) && s.helmHp > 0.0f && s.helmHp < 1.0e7f) ? s.helmHp : 0.0f;
                float maxHelm = (s.helmType != 0 && std::isfinite(s.helmHpMax) && s.helmHpMax > 0.0f && s.helmHpMax < 1.0e7f) ? s.helmHpMax : 0.0f;
                float total = s.hp + helmHp + armorCur;
                if (!(total > 0.0f) || !std::isfinite(total) || total > 1.0e8f) continue;
                float shownMax = s.hpMax + maxHelm + armorMax;

                if (!std::isfinite(s.rawX) || !std::isfinite(s.rawY) || !std::isfinite(s.z)) continue;
                if (s.rawX <= 0.0f || s.rawX > 100000.0f || s.rawY <= 0.0f || s.rawY > 100000.0f) continue;
                if (s.z < -1000.0f || s.z > 1000.0f) continue;
                // Zombie::Draw 使用 (rawX, rawY-z)，没有植物的 -17.5 锚点修正。
                float boardX = b281 + boardScale * (uiScale * s.rawX - b281 + static_cast<float>(camRX));
                float boardY = b282 + boardScale * (uiScale * (s.rawY - s.z) - b282 + static_cast<float>(camRY));
                if (!std::isfinite(boardX) || !std::isfinite(boardY)) continue;
                float sx = boardX * rScaleX;
                float sy = boardY * rScaleY;
                if (sx < -g_viewW * 0.1f || sx > g_viewW * 1.1f || sy < -tileH || sy > g_viewH + tileH) continue;

                int shown = static_cast<int>(total + 0.5f);
                if (shown < 0) shown = 0;
                char label[24];
                snprintf(label, sizeof(label), "%d", shown);
                float tw = text_width(label, zFontPx);
                float tx = sx - tw * 0.5f;
                // 数字底边抬到脚底上方 kZombieHeadLiftTiles 格高，再上移一个字高，使整行位于头顶上方。
                float ty = sy - kZombieHeadLiftTiles * tileH - zFontPx;
                if (ty > g_viewH) continue;
                // 低视角最上方一行的头顶已贴近屏幕上沿，数字改贴屏幕上沿，不能整条丢掉。
                if (ty < 2.0f) ty = 2.0f;
                float sh = zFontPx >= 28.0f ? zFontPx * 0.045f : 1.2f;
                draw_text(tx + sh, ty + sh, label, zFontPx, 0.02f, 0.02f, 0.02f, 0.92f);
                draw_text(tx, ty, label, zFontPx, 1.0f, 0.16f, 0.12f, 1.0f);
                ++zombiesDrawn;

                // ---- 限频诊断日志：[HP][ZOMBIE] 首次出现 / [HP][ZHP] 数值变化 / [HP][ZPOS] 位置标定 ----
                int si = -1;
                for (int k = 0; k < s_seenCount; ++k) if (s_seenSelf[k] == s.self) { si = k; break; }
                if (si < 0) {
                    if (s_seenCount < 64) {
                        si = s_seenCount++;
                        s_seenSelf[si] = s.self;
                        s_seenTotal[si] = shown;
                        s_seenFrame[si] = g_frameSeq;
                    }
                    if (s_seenCount <= 24) {
                        lzt_core::log_write("[HP][ZOMBIE] first self=%p vtRel=0x%x total=%d hp=%.2f/%.2f helm=(type=%d %.2f max=%.2f) armor=%.2f/%.2f(v=%d) state=%d flags=0x%x raw=(%.2f,%.2f,%.2f) row=%d col=%d",
                            (void*)s.self, s.vptrRel, shown, (double)s.hp, (double)s.hpMax, s.helmType, (double)helmHp, (double)maxHelm,
                            (double)armorCur, (double)armorMax, armorOk, s.state, s.flags, (double)s.rawX, (double)s.rawY, (double)s.z,
                            static_cast<int>((s.rawY - 160.0f) / 76.0f), static_cast<int>((s.rawX - 200.0f) / 64.0f));
                    }
                } else if (s_seenTotal[si] != shown && (g_frameSeq - s_seenFrame[si] >= 15ULL)) {
                    lzt_core::log_write("[HP][ZHP] self=%p total %d -> %d (hp=%.2f/%.2f helm=%.2f armor=%.2f sumMax=%.2f) state=%d flags=0x%x",
                        (void*)s.self, s_seenTotal[si], shown, (double)s.hp, (double)s.hpMax, (double)helmHp, (double)armorCur, (double)shownMax, s.state, s.flags);
                    s_seenTotal[si] = shown;
                    s_seenFrame[si] = g_frameSeq;
                }
                if (logPosNow && posLoggedThisFrame < 8) {
                    ++posLoggedThisFrame;
                    lzt_core::log_write("[HP][ZPOS] f=%llu self=%p total=%d hp=%.2f helm=%.2f armor=%.2f(v=%d) state=%d flags=0x%x raw=(%.2f,%.2f,%.2f) row=%d col=%d ui=%.4f camR=(%d,%d) b280=%.4f b281=%.1f b282=%.1f board=(%.1f,%.1f) sx=%.1f sy=%.1f tileH=%.1f font=%.1f labelY=%.1f view=%.0fx%.0f disp=%dx%d",
                        g_frameSeq, (void*)s.self, shown, (double)s.hp, (double)helmHp, (double)armorCur, armorOk, s.state, s.flags,
                        (double)s.rawX, (double)s.rawY, (double)s.z, static_cast<int>((s.rawY - 160.0f) / 76.0f), static_cast<int>((s.rawX - 200.0f) / 64.0f),
                        (double)uiScale, camRX, camRY, (double)boardScale, (double)b281, (double)b282, (double)boardX, (double)boardY,
                        (double)sx, (double)sy, (double)tileH, (double)zFontPx, (double)ty, (double)g_viewW, (double)g_viewH, dispW, dispH);
                }
            }
            if (posLoggedThisFrame > 0) { s_posLastFrame = g_frameSeq; s_posFirst = false; }
            if (zombiesDrawn > 0 && !s_zDrawReported) {
                s_zDrawReported = true;
                lzt_core::log_write("[HP][ZDRAW] viewport=%dx%d captured=%d drawn=%d entityDrawCalls=%u",
                    static_cast<int>(g_viewW), static_cast<int>(g_viewH), zSnapCount, zombiesDrawn, g_entityDrawCount.load(std::memory_order_relaxed));
            }
        }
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
    lzt_core::log_write("[HP] engine ready base=%p; plant list via Board+1348 PlantGroupSubsystem; zombies via BoardEntity::Update slot 0x30AE28 (v7a)",
                        reinterpret_cast<void*>(base));
    {
        void* orig = nullptr;
        bool ok = lzt_hooks::install(base + 0xEEC318, reinterpret_cast<void*>(&hk_plant_draw_brief), &orig, g_plantDrawTramp);
        if (ok && orig) g_origPlantDraw = reinterpret_cast<PlantDrawHookFn>(orig);
        lzt_core::log_write("[HP] Plant::Draw visibility hook @+0xEEC318 ok=%d orig=%p", ok ? 1 : 0, orig);
    }
    {
        void* orig = nullptr;
        bool ok = lzt_hooks::install(base + OFF_ZOMBIE_UPDATE_SLOT, reinterpret_cast<void*>(&hk_board_entity_update), &orig, g_zUpdateTramp);
        if (ok && orig) g_origBoardEntityUpdate = reinterpret_cast<BoardEntityUpdateFn>(orig);
        lzt_core::log_write("[HP][ZOMBIE] BoardEntity::Update hook @+0x%lx ok=%d orig=%p vptrWhitelist=%u",
                            static_cast<unsigned long>(OFF_ZOMBIE_UPDATE_SLOT), ok ? 1 : 0, orig, kZombieVptrCount);
    }
    {
        void* orig = nullptr;
        bool ok = lzt_hooks::install(base + OFF_BOARD_ENTITY_DRAW, reinterpret_cast<void*>(&hk_board_entity_draw_brief), &orig, g_entityDrawTramp);
        if (ok && orig) g_origBoardEntityDraw = reinterpret_cast<BoardEntityDrawFn>(orig);
        lzt_core::log_write("[HP][ZOMBIE] BoardEntity::Draw visibility hook @+0x%lx ok=%d orig=%p",
                            static_cast<unsigned long>(OFF_BOARD_ENTITY_DRAW), ok ? 1 : 0, orig);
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
