// ============================================================
// auto_pickup.cpp — 自动拾取
//
// 逆向依据（Shuttle PvZ 2 SHUTTLE_V.26.11.1，libczProject.so）：
//   - Shuttle 把 Collectable 基类每帧调用的 Update 虚方法（vtable slot 29）
//     替换成 sub_431F2C：先运行原 Update，再检查 AutomaticCollection 开关，
//     对符合条件的掉落物调用原版“拾取”处理函数（libPVZ2 的 collect handler）。
//   - 本实现采用同等结构：inline hook Collectable::Update 基类实现，原函数
//     返回后调用一次游戏自己的 collect handler。
//   - 与 Shuttle 只挑 Sun/Gem/Coin/Sprout/Plantfood 不同，按用户需求对
//     全部可拾取掉落物生效（含胜利后的钱袋/卡片等），但明确排除阳光炸弹。
//
// ECLISE 9.8.1 对应（同一 9.8.1 源码，ROW 9.8.1 只有字形初始化 3 处差异）：
//   v7a  Collectable::Update 基类入口 0x32E4A4；collect handler 0x7598E8；
//        Collectable 状态字段 +0x78(120)；CollectableSunBomb 类型 getter 0x73E3E0；
//        IsA 为对象 vtable+16（slot 4）。
//   arm64 基类入口 0x6877A0；collect handler 0xADA76C；状态 +0x90(144)；
//        CollectableSunBomb 类型 getter 0xABD008；IsA 为 vtable+32（slot 4）。
//   （arm64 仅静态逆向后编译，尚未真机/模拟器运行验证。）
// ============================================================
#include "auto_pickup.h"

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "lzt_core.h"
#include "lzt_hooks.h"
#include "offsets.h"
#include "settings/settings_framework.h"

namespace lzt_auto_pickup {
namespace {

#ifdef __arm__
constexpr uintptr_t OFF_COLLECTABLE_UPDATE = 0x32E4A4;
constexpr uintptr_t OFF_COLLECT_HANDLER    = 0x7598E8;
constexpr uintptr_t OFF_COLLECT_BASE_VT    = 0x1D26EB8; // 基类 Collectable 的 vtable 地址点
constexpr uintptr_t OFF_SUNBOMB_TYPE_GET   = 0x73E3E0;
constexpr uintptr_t COLLECTABLE_STATE_OFF  = 0x78;
constexpr uintptr_t COLLECTABLE_FLAGS_OFF  = 0x70;
constexpr uintptr_t VT_ISA_OFF             = 16;
// 正常左键点击 Collectable 时，基类鼠标事件 sub_32EBC8 命中后调用虚表槽 51
// (sub_32ED88：state!=1 时通过事件系统广播点击，回调即 sub_7598E8)。
constexpr uintptr_t VT_CLICK_OFF           = 51 * 4;
#elif defined(__aarch64__)
constexpr uintptr_t OFF_COLLECTABLE_UPDATE = 0x6877A0;
constexpr uintptr_t OFF_COLLECT_HANDLER    = 0xADA76C;
constexpr uintptr_t OFF_COLLECT_BASE_VT    = 0x24A45D0;
constexpr uintptr_t OFF_SUNBOMB_TYPE_GET   = 0xABD008;
constexpr uintptr_t COLLECTABLE_STATE_OFF  = 0x90;
constexpr uintptr_t COLLECTABLE_FLAGS_OFF  = 0x88;
constexpr uintptr_t VT_ISA_OFF             = 32;
constexpr uintptr_t VT_CLICK_OFF           = 51 * 8;
#else
#error "auto_pickup: unsupported architecture"
#endif

typedef void (*CollectableUpdateFn)(uintptr_t self);
typedef void (*ClickCollectFn)(uintptr_t collectable);
typedef uintptr_t (*TypeGetterFn)();
typedef bool (*IsAFn)(uintptr_t self, uintptr_t type);

std::atomic<bool> g_enabled{false};
std::atomic<bool> g_inited{false};
std::atomic<bool> g_settingLoaded{false};
bool g_hooked = false;
uintptr_t g_base = 0;
uintptr_t g_sunbombType = 0;
CollectableUpdateFn g_origUpdate = nullptr;
alignas(32) uint8_t g_updateTramp[lzt_hooks::TRAMPOLINE_SIZE];

// 观察/去重统计
std::atomic<unsigned long> g_hookCalls{0};
unsigned long g_collectCalls = 0;
unsigned long g_stateSkips = 0;
unsigned long g_flagSkips = 0;
unsigned long g_animSkips = 0;
unsigned long g_sunbombSkips = 0;
unsigned long g_noBoardSkips = 0;
unsigned long g_isAFailures = 0;
unsigned long g_lastSummary = 0;

uintptr_t g_lastBoard = 0;

// 用户期望：资源生成后约半秒再自动拾取（生成瞬间不点，避免显得“秒没”）。
// 从每个新对象首次以空闲态进入 Update 起计时，满 500ms 后再点。
constexpr long long kCollectDelayMs = 500; // 默认延迟（ms）
std::atomic<int> g_delayMs{500};
constexpr const char* kDelayKeys[4] = {
    "LztAutoPickupDelay500", "LztAutoPickupDelay1000",
    "LztAutoPickupDelay1500", "LztAutoPickupDelay2000",
};
constexpr int kDelayValuesMs[4] = {500, 1000, 1500, 2000};
constexpr unsigned long kDetailLogLimit = 256;
constexpr int kPendingSlots = 64;
struct PendingPickup {
    uintptr_t obj;
    long long firstMs;
    long long lastSeenMs;
};
PendingPickup g_pending[kPendingSlots] = {};

long long now_monotonic_ms() {
    struct timespec ts = {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<long long>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

PendingPickup* pending_find(uintptr_t obj) {
    for (int i = 0; i < kPendingSlots; ++i) {
        if (g_pending[i].obj == obj) return &g_pending[i];
    }
    return nullptr;
}

void pending_clear(uintptr_t obj) {
    for (int i = 0; i < kPendingSlots; ++i) {
        if (g_pending[i].obj == obj) {
            g_pending[i].obj = 0;
            g_pending[i].firstMs = 0;
            g_pending[i].lastSeenMs = 0;
        }
    }
}

PendingPickup* pending_add(uintptr_t obj, long long now) {
    int slot = 0;
    long long oldest = ~0LL;
    for (int i = 0; i < kPendingSlots; ++i) {
        if (g_pending[i].obj == 0) {
            slot = i;
            break;
        }
        if (g_pending[i].firstMs < oldest) {
            oldest = g_pending[i].firstMs;
            slot = i;
        }
    }
    g_pending[slot].obj = obj;
    g_pending[slot].firstMs = now;
    g_pending[slot].lastSeenMs = now;
    return &g_pending[slot];
}

void pending_clear_all() {
    for (int i = 0; i < kPendingSlots; ++i) {
        g_pending[i].obj = 0;
        g_pending[i].firstMs = 0;
        g_pending[i].lastSeenMs = 0;
    }
}

// 点击后仍未见“已开始收集”标记的异常对象：拉黑到换 Board，避免重复发奖。
// 正常对象使用 state/flags 生命周期去重；绝不按地址设 TTL（游戏会快速析构
// 并复用地址，TTL 会误伤新生成的阳光/金币，造成手机端可见的数秒延迟）。
constexpr int kBlockedSlots = 32;
uintptr_t g_blockedObj[kBlockedSlots] = {};
void log_new(const char* fmt, ...);

bool blocked_contains(uintptr_t obj) {
    for (int i = 0; i < kBlockedSlots; ++i) {
        if (g_blockedObj[i] == obj) return true;
    }
    return false;
}

void blocked_add(uintptr_t obj) {
    for (int i = 0; i < kBlockedSlots; ++i) {
        if (g_blockedObj[i] == 0 || g_blockedObj[i] == obj) {
            g_blockedObj[i] = obj;
            return;
        }
    }
    for (int i = 0; i < kBlockedSlots - 1; ++i) g_blockedObj[i] = g_blockedObj[i + 1];
    g_blockedObj[kBlockedSlots - 1] = obj;
}

void log_new(const char* fmt, ...) {
    // 直接走 lzt_core::log_write 的可变参数入口
    va_list ap;
    va_start(ap, fmt);
    char buf[256];
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    lzt_core::log_write("[AUTO] %s", buf);
}

uintptr_t get_board() {
    uintptr_t base = g_base;
    if (!base) return 0;
    uintptr_t disp = *reinterpret_cast<volatile uintptr_t*>(base + OFF_G_DisplayInfo);
    if (!disp) return 0;
    return *reinterpret_cast<volatile uintptr_t*>(disp + DISPLAYINFO_BOARD);
}

// 返回 true 表示无法确认是否阳光炸弹 → 保守跳过，绝不误收。
bool is_sunbomb(uintptr_t obj) {
    uintptr_t type = g_sunbombType;
    if (!type) {
        type = reinterpret_cast<TypeGetterFn>(g_base + OFF_SUNBOMB_TYPE_GET)();
        if (!type) {
            if (g_isAFailures++ < 4) {
                log_new("cannot get CollectableSunBomb type @+0x%lx; skip obj=%p",
                        static_cast<unsigned long>(OFF_SUNBOMB_TYPE_GET),
                        reinterpret_cast<void*>(obj));
            }
            return true;
        }
        g_sunbombType = type;
    }
    uintptr_t vt = *reinterpret_cast<volatile uintptr_t*>(obj);
    if (!vt) return true;
    IsAFn isa = *reinterpret_cast<const IsAFn*>(vt + VT_ISA_OFF);
    if (!isa) return true;
    bool is = isa(obj, type);
    return is;
}

void summary_if_needed() {
#ifdef __arm__
    const char* arch = "v7a";
#else
    const char* arch = "arm64";
#endif
    unsigned long n = g_hookCalls.load(std::memory_order_relaxed);
    if (n - g_lastSummary >= 600) {
        g_lastSummary = n;
        log_new("stats %s: calls=%lu collect=%lu sunbomb_skips=%lu state_skips=%lu flag_skips=%lu anim_skips=%lu no_board=%lu",
                arch, n, g_collectCalls, g_sunbombSkips, g_stateSkips, g_flagSkips, g_animSkips, g_noBoardSkips);
    }
}

bool setting_file_path(char* out, size_t cap) {
    if (!out || cap < 16) return false;
    char dir[256] = {0};
    if (lzt_core::files_dir(dir, sizeof(dir))) {
        snprintf(out, cap, "%s/lzt_auto_pickup.cfg", dir);
        return true;
    }
    snprintf(out, cap, "./lzt_auto_pickup.cfg");
    return true;
}

int read_setting_file() {
    char path[384];
    if (!setting_file_path(path, sizeof(path))) return -1;
    FILE* f = fopen(path, "rb");
    if (!f) return -1;
    int c = fgetc(f);
    fclose(f);
    if (c == '1') return 1;
    if (c == '0') return 0;
    return -1;
}

void save_setting_file(bool on) {
    char path[384];
    if (!setting_file_path(path, sizeof(path))) return;
    FILE* f = fopen(path, "wb");
    if (!f) return;
    fputc(on ? '1' : '0', f);
    fputc('\n', f);
    fflush(f);
    fclose(f);
}

bool read_saved_setting_impl() {
    int v = read_setting_file();
    if (v >= 0) return v != 0;
    return lzt_settings::config::query_bool("LztAutoPickup", false);
}

// 首次进入可收集物 Update 时持久层必已就绪（设置页提前打开时由 set_enabled 标记）。
void load_persisted_if_needed() {
    if (g_settingLoaded.load(std::memory_order_acquire)) return;
    uintptr_t base = lzt_core::base();
    if (base == 0) return;
    uintptr_t disp = *reinterpret_cast<volatile uintptr_t*>(base + OFF_G_DisplayInfo);
    if (disp == 0) return;
    bool on = read_saved_setting_impl();
    g_enabled.store(on, std::memory_order_release);
    g_delayMs.store(read_saved_delay_ms(), std::memory_order_release);
    g_settingLoaded.store(true, std::memory_order_release);
    lzt_core::log_write("[AUTO] persisted setting loaded: autoPickup=%d", on ? 1 : 0);
}

// hook：先完整执行游戏原 Update（动画/状态机/生命周期），再做自动拾取。
__attribute__((noinline))
void hk_collectable_update(uintptr_t self) {
    uint32_t stateBefore = 0;
    if (self) stateBefore = *reinterpret_cast<volatile uint32_t*>(self + COLLECTABLE_STATE_OFF);
    CollectableUpdateFn orig = g_origUpdate;
    if (orig) orig(self);
    if (!self) return;
    load_persisted_if_needed();
    if (!g_enabled.load(std::memory_order_acquire)) return;
    if (!g_base) return;

    g_hookCalls.fetch_add(1, std::memory_order_relaxed);
    summary_if_needed();

    // 仅对处于初始/可交互状态的 Collectable 触发；收集开始后
    // collect handler 会通过 Collectable 状态机把状态置为 1。
    uint32_t state = *reinterpret_cast<volatile uint32_t*>(self + COLLECTABLE_STATE_OFF);
    // 必须在进入游戏原 Update 之前已是空闲态：已收集对象在飞行动画结束的
    // 最后一帧会把 state 从 1 复位为 0 并随即销毁，若只看更新后的 state
    // 会把这一帧误判成新资源而重复收集/发奖。
    // 新生成的资源（含对象析构后复用的同一地址）进入原 Update 前为 state=0。
    if (stateBefore != 0 || state != 0) {
        pending_clear(self);
        ++g_stateSkips;
        return;
    }
    // Collectable flags +0x02：sub_32EDEC(this,1) 置位的“已开始收集”标记。
    // 某些掉落物（例如金币）在飞向 UI 的动画期间 state 会回到 0；仅看 state
    // 会重复调用收集逻辑，因此再检查该标记，直到对象销毁、新实例复用地址。
    uint8_t preFlags = *reinterpret_cast<volatile uint8_t*>(self + COLLECTABLE_FLAGS_OFF);
    if ((preFlags & 0x02u) != 0) {
        pending_clear(self);
        ++g_flagSkips;
        return;
    }
    // flags bit7：游戏已经为该掉落物安排了自动收集动画/延迟点击任务
    // （例如钱袋喷出的金币：sub_2D6304 置位 0x80，并在 1 秒后自行点击）。
    // 若抢先点掉它，任务的弱引用查找会落空并在 slot51 调用处崩溃；交给游戏即可。
    if ((preFlags & 0x80u) != 0) {
        pending_clear(self);
        ++g_animSkips;
        return;
    }
    uintptr_t board = get_board();
    if (!board) {
        if (g_noBoardSkips++ < 4) log_new("no active board yet; skip obj=%p", reinterpret_cast<void*>(self));
        return;
    }
    if (board != g_lastBoard) {
        // 换关卡/换 Board：清空上一局的对象记录，防止地址复用误伤。
        pending_clear_all();
        for (int i = 0; i < kBlockedSlots; ++i) g_blockedObj[i] = 0;
        g_lastBoard = board;
    }
    if (blocked_contains(self)) {
        pending_clear(self);
        return;
    }

    if (is_sunbomb(self)) {
        pending_clear(self);
        if (g_sunbombSkips++ < 8) {
            log_new("skip CollectableSunBomb obj=%p state=%u board=%p (never auto-collect sun bomb)",
                    reinterpret_cast<void*>(self), state, reinterpret_cast<void*>(board));
        }
        return;
    }

    // 生成后延迟（默认 500ms，可配 1/1.5/2s）：同一对象首次见到只登记，满时且仍空闲才点击。
    const long long delayMs = static_cast<long long>(g_delayMs.load(std::memory_order_acquire));
    long long now = now_monotonic_ms();
    PendingPickup* pending = pending_find(self);
    if (pending == nullptr) {
        pending = pending_add(self, now);
        if (g_collectCalls < kDetailLogLimit) {
            log_new("scheduled obj=%p vt=%p delay=%lldms",
                    reinterpret_cast<void*>(self),
                    *reinterpret_cast<void**>(self), delayMs);
        }
        return;
    }
    long long waited = now - pending->firstMs;
    if (now - pending->lastSeenMs > 200) {
        // 地址在无状态更新时被释放并复用为新实例：重新起算延迟。
        pending->firstMs = now;
        pending->lastSeenMs = now;
        return;
    }
    pending->lastSeenMs = now;
    if (waited < delayMs) return;
    pending_clear(self);

    // 记录并调用原版点击收集处理（提供收集动画/加钱/卡片等全部逻辑）。
    uintptr_t vt = *reinterpret_cast<volatile uintptr_t*>(self);
    unsigned long callNo = ++g_collectCalls;
    if (callNo <= kDetailLogLimit) {
        log_new("collect #%lu obj=%p vt=%p preState=%u preFlags=0x%02x waited=%lldms",
                callNo, reinterpret_cast<void*>(self),
                reinterpret_cast<void*>(vt), state, preFlags, waited);
    }
    // 走真实的点击虚方法（vtable slot 51），而不是直接调用事件回调：
    // 钱袋/卡片等数据驱动掉落的收尾动作在点击分发链中，直接调回调会漏掉。
    ClickCollectFn clickFn = *reinterpret_cast<const ClickCollectFn*>(vt + VT_CLICK_OFF);
    if (clickFn) {
        clickFn(self);
    }
    uint32_t postState = *reinterpret_cast<volatile uint32_t*>(self + COLLECTABLE_STATE_OFF);
    uint8_t postFlags = *reinterpret_cast<volatile uint8_t*>(self + COLLECTABLE_FLAGS_OFF);
    if ((postFlags & 0x02u) == 0) {
        // 点击后仍未见“已开始收集”标记：不再重试，避免重复发奖。
        blocked_add(self);
    }
    if (callNo <= kDetailLogLimit) {
        log_new("collect #%lu done obj=%p postState=%u postFlags=0x%02x",
                callNo, reinterpret_cast<void*>(self), postState, postFlags);
    }
}

void on_engine_ready(uintptr_t base) {
    if (!base || g_hooked) return;
    g_base = base;
    void* orig = nullptr;
#ifdef __arm__
    bool ok = lzt_hooks::install(base + OFF_COLLECTABLE_UPDATE,
                                 reinterpret_cast<void*>(&hk_collectable_update),
                                 &orig, g_updateTramp);
#else
    bool ok = lzt_hooks::install(base + OFF_COLLECTABLE_UPDATE,
                                 reinterpret_cast<void*>(&hk_collectable_update),
                                 &orig, nullptr);
#endif
    if (!ok || !orig) {
        lzt_core::log_write("[AUTO] Collectable::Update hook install FAILED @+0x%lx",
                            static_cast<unsigned long>(OFF_COLLECTABLE_UPDATE));
        return;
    }
    g_origUpdate = reinterpret_cast<CollectableUpdateFn>(orig);
#ifdef __arm__
    // 模拟器需通知 JIT 丢弃已翻译块；真实 Android 上该 mprotect 无效但无害。
    long ps = ::sysconf(_SC_PAGESIZE);
    uintptr_t pageSize = ps > 0 ? static_cast<uintptr_t>(ps) : 4096u;
    uintptr_t site = base + OFF_COLLECTABLE_UPDATE;
    uintptr_t lo = site & ~(pageSize - 1);
    uintptr_t hi = (site + 16 + pageSize - 1) & ~(pageSize - 1);
    (void)::mprotect(reinterpret_cast<void*>(lo), hi - lo, 0x40000007u);
#endif
    g_hooked = true;
    lzt_core::log_write("[AUTO] Collectable::Update hook installed @+0x%lx orig=%p handler=+0x%lx sunbombGet=+0x%lx stateOff=+0x%lx",
                        static_cast<unsigned long>(OFF_COLLECTABLE_UPDATE), orig,
                        static_cast<unsigned long>(OFF_COLLECT_HANDLER),
                        static_cast<unsigned long>(OFF_SUNBOMB_TYPE_GET),
                        static_cast<unsigned long>(COLLECTABLE_STATE_OFF));
}

} // namespace

void init() {
    if (g_inited.exchange(true)) return;
    lzt_settings::register_engine_ready(&on_engine_ready);
    lzt_core::log_write("[AUTO] auto pickup init: engine-ready hook registered");
}

void set_enabled(bool on) {
    g_settingLoaded.store(true, std::memory_order_release);
    g_enabled.store(on, std::memory_order_release);
    save_setting_file(on);
    lzt_core::log_write("[AUTO] enabled -> %d", on ? 1 : 0);
}

bool enabled() {
    return g_enabled.load(std::memory_order_acquire);
}

bool read_saved_setting() {
    return read_saved_setting_impl();
}

int read_saved_delay_ms() {
    int idx = lzt_settings::config::query_radio(kDelayKeys, 4);
    if (idx < 0 || idx > 3) return static_cast<int>(kCollectDelayMs);
    return kDelayValuesMs[idx];
}

void set_delay_ms(int ms) {
    int idx = 0;
    int best = 0x7fffffff;
    for (int i = 0; i < 4; ++i) {
        int d = kDelayValuesMs[i] - ms; if (d < 0) d = -d;
        if (d < best) { best = d; idx = i; }
    }
    g_delayMs.store(kDelayValuesMs[idx], std::memory_order_release);
    lzt_core::log_write("[AUTO] delay -> %dms", kDelayValuesMs[idx]);
}

int delay_ms() { return g_delayMs.load(std::memory_order_acquire); }

} // namespace lzt_auto_pickup
