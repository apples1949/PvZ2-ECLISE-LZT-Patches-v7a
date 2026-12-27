// ============================================================
// view_angle_module.cpp — "视角"设置模块
//
// Settings UI 框架的第一个接入模块。本文件拥有视角业务的全部：
//   - Tab 声明（标题键/图标/锚点槽位）
//   - 页面内容编排（prompt 随状态切换 + 两个互斥 checkbox）
//   - 状态持久化（UseHighViewAngle，经框架可选工具 config）
//   - 游戏内联动（高视角挂 BoardZoom2 强制缩放 hook，低视角卸载）
//
// 框架对以上语义零感知——本模块就是"如何写一个设置模块"的范例。
//
/// === 状态语义 ===
///   true  = 高视角：BoardZoom2 hook 挂载，board[280] 恒被强制为 1.0
///   false = 低视角：BoardZoom2 hook 卸载，保留游戏原生低视角缩放；
///           对齐修正 Hook（BoardLayout）始终生效，与本开关无关
///
/// === 初始化时序（与历史版本一致的三重保险） ===
///   init 注册模块 + 启动重试线程；配置对象未就绪期间按默认高视角，
///   不锁定缓存；就绪后重新读取真实配置并同步 hook 挂载状态。
// ============================================================

#include "view_angle_module.h"

#include "settings/settings_framework.h"
#include "lzt_core.h"
#include "i18n_runtime.h"
#include "offsets.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cerrno>
#include <thread>

// 主文件导出的视角 hook 挂载门面（机制在主模块，业务调用在此）
extern bool lzt_view_hooks_set_enabled(bool enable);

namespace {

// ---- 本地化键 + 硬编码英文回退 ----
constexpr wchar_t kTitleKey[]     = L"[LZT_VIEW_TITLE]";
constexpr wchar_t kTitleEn[]      = L"View Angle";
constexpr wchar_t kPromptHigh[]   = L"[LZT_VIEW_PROMPT_HIGH]";
constexpr wchar_t kPromptHighEn[] = L"High view: shows more of the scene, suited to widescreen.";
constexpr wchar_t kPromptLow[]    = L"[LZT_VIEW_PROMPT_LOW]";
constexpr wchar_t kPromptLowEn[]  = L"Low view: closer to the original look.";
constexpr wchar_t kLabelHigh[]    = L"[LZT_VIEW_LABEL_HIGH]";
constexpr wchar_t kLabelHighEn[]  = L"High view";
constexpr wchar_t kLabelLow[]     = L"[LZT_VIEW_LABEL_LOW]";
constexpr wchar_t kLabelLowEn[]   = L"Low view";

constexpr const char* kConfigKey = "UseHighViewAngle";      // 持久化键（勿改，影响老存档）

// ---- 状态缓存（UI 线程写、游戏逻辑线程/重试线程读）----
std::atomic<bool> g_stateCache{true};     // 默认高视角，与 iOS 一致
std::atomic<bool> g_stateLoaded{false};

// 配置对象（g_DisplayInfo 解引用）是否就绪
bool config_object_ready() {
    uintptr_t base = lzt_core::base();
    if (base == 0) return false;
    return *reinterpret_cast<uintptr_t*>(base + OFF_G_DisplayInfo) != 0;
}

// 可靠持久化：游戏 PersistSaveBool 后端在模拟器/部分退出路径下未落盘
// （实测本页 saved=0 后强制重启读回默认 1，prefs.dat 无 UseHighViewAngle）。
// 改为像 auto_pickup 一样同步写框架自己的小文件，后端只作旧配置迁移/兜底。
constexpr const char* kLocalFile = "lzt_view_angle.cfg";
bool view_file_path(char* out, size_t cap) {
    if (!out || cap < 32) return false;
    char dir[256] = {0};
    if (lzt_core::files_dir(dir, sizeof(dir))) {
        snprintf(out, cap, "%s/%s", dir, kLocalFile);
        return true;
    }
    snprintf(out, cap, "./%s", kLocalFile);
    return true;
}
int read_view_file() {
    char path[384];
    if (!view_file_path(path, sizeof(path))) return -1;
    FILE* f = fopen(path, "rb");
    if (!f) {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true))
            lzt_core::log_write("View Angle local file missing: %s (will migrate from config)", path);
        return -1;
    }
    int c = fgetc(f);
    fclose(f);
    lzt_core::log_write("View Angle local file read: %s -> %c", path, c);
    if (c == '1') return 1;
    if (c == '0') return 0;
    return -1;
}
bool write_view_file(bool high) {
    char path[384];
    if (!view_file_path(path, sizeof(path))) return false;
    FILE* f = fopen(path, "wb");
    if (!f) {
        lzt_core::log_write("View Angle local file write FAILED: %s (errno=%d)", path, errno);
        return false;
    }
    fputc(high ? '1' : '0', f);
    fputc('\n', f);
    fflush(f);
    fclose(f);
    lzt_core::log_write("View Angle local file wrote: %s <- %d", path, high ? 1 : 0);
    return true;
}

// 读取状态：优先框架同步文件；无文件时迁移读取游戏偏好后端。
// 配置对象未就绪期间返回默认高视角且不锁定缓存。
bool read_state() {
    if (g_stateLoaded.load(std::memory_order_acquire)) {
        return g_stateCache.load(std::memory_order_acquire);
    }
    int fv = read_view_file();
    if (fv >= 0) {
        bool value = fv != 0;
        g_stateCache.store(value, std::memory_order_release);
        g_stateLoaded.store(true, std::memory_order_release);
        lzt_core::log_write("View Angle get_state: loaded from local file = %d", value);
        return value;
    }
    if (!config_object_ready()) {
        return g_stateCache.load(std::memory_order_acquire);
    }
    bool value = lzt_settings::config::read_bool(kConfigKey, true,
                                                 CONFIG_USE_HIGH_VIEW_ANGLE);
    g_stateCache.store(value, std::memory_order_release);
    g_stateLoaded.store(true, std::memory_order_release);
    lzt_core::log_write("View Angle get_state: loaded from config = %d", value);
    return value;
}

// 按当前状态挂载/卸载高视角缩放 hook（高=挂载，低=卸载）
void sync_hooks() {
    bool high = read_state();
    lzt_view_hooks_set_enabled(high);
    lzt_core::log_write("sync_view_hooks: highView=%d", high);
}

// 写状态：变化时持久化并联动 hook；无变化直接返回
void write_state(bool high) {
    if (!config_object_ready()) {
        lzt_core::log_write("View Angle set_state: config object null");
        return;
    }
    if (read_state() == high) {
        lzt_core::log_write("View Angle set_state: no change (current=%d)", high);
        return;
    }
    bool saved_file = write_view_file(high);
    lzt_settings::config::write_bool(kConfigKey, high, CONFIG_USE_HIGH_VIEW_ANGLE);
    g_stateCache.store(high, std::memory_order_release);
    g_stateLoaded.store(true, std::memory_order_release);
    sync_hooks();
    lzt_core::log_write("View Angle set_state: saved = %d (local_file=%d, config backend also attempted)", high, saved_file ? 1 : 0);
}

// ---- checkbox 点击回调（checked=true 表示该选项被选中；互斥由重建刷新）----
void on_click_low(bool checked) {
    lzt_core::log_write("View Angle checkbox LOW clicked checked=%d", checked ? 1 : 0);
    if (checked) write_state(false);   // LOW = 低视角
}

void on_click_high(bool checked) {
    lzt_core::log_write("View Angle checkbox HIGH clicked checked=%d", checked ? 1 : 0);
    if (checked) write_state(true);    // HIGH = 高视角
}

// ---- 页面内容构建（每次创建/dirty 重建都会重新执行）----
// prompt 文案随状态切换：dirty 重建会重跑本函数，prompt 自然读到最新状态。
void build_page(lzt_settings::PageBuilder& b) {
    bool high = read_state();
    // 刷新标题槽（语言切换后页面重建可读到新语言）
    const wchar_t* title = lzt_i18n::ui_text(kTitleKey, kTitleEn);
    (void)title;
    b.add_prompt(high ? lzt_i18n::ui_text(kPromptHigh, kPromptHighEn)
                      : lzt_i18n::ui_text(kPromptLow, kPromptLowEn));
    b.add_checkbox(lzt_i18n::ui_text(kLabelLow, kLabelLowEn), !high, &on_click_low);
    b.add_checkbox(lzt_i18n::ui_text(kLabelHigh, kLabelHighEn), high, &on_click_high);
}

} // namespace

// ============================================================
// 视角 hook 同步重试线程（迁移自主文件 start_view_hook_sync_retry）
// applyHooks 时配置对象可能未就绪，get_state 会返回默认高视角并挂
// 载 hook；若用户此前选过低视角，需在配置就绪后重新同步以卸载。
// ============================================================
static void start_hook_sync_retry() {
    std::thread([]() {
        for (int i = 0; i < 60; ++i) {
            if (i > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
            }
            if (!config_object_ready()) continue;   // 配置对象还没就绪，继续等待
            lzt_core::log_write("View hook sync: config object ready, syncing view hooks");
            sync_hooks();
            return;
        }
        lzt_core::log_write("View hook sync: timeout waiting for config object");
    }).detach();
}

bool view_angle_module_init() {
    // 设置列表只保留唯一额外入口「补丁 / Patches」；高/低视角选项并入补丁页。
    // 本函数只启动视角 hook 状态的同步重试，不再注册独立 Tab。
    // 配置就绪后按真实状态同步 hook 挂载（与历史版本时序一致）
    start_hook_sync_retry();
    lzt_core::log_write("View Angle: controls folded into single Patches page (no separate tab)");
    return true;
}

// 由 patch_module.cpp 的补丁页构建函数调用：追加高/低视角选项。
void view_angle_module_append_page(lzt_settings::PageBuilder& b) {
    build_page(b);
}

// ---- 跨域查询接口（供相机对齐逻辑消费；实现转发到内部状态管理）----
bool view_angle_state_high() {
    return read_state();
}

void view_angle_sync_hooks() {
    sync_hooks();
}
