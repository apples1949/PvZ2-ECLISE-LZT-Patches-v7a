// ============================================================
// rfl_module.cpp — Reflourished 风格的功能开关页
//
// 复刻 RFL 设置页里的自定义项（键名与 RFL 保持一致，便于对照）：
//   UseMaxLawnZoom            强制最大草坪缩放（接现有的视角 hook）
//   CenterLawnCamera          镜头居中（rfl_features: Board 相机居中 hook）
//   Use60FPS                  目标 60 FPS（RFL 真键；true→60 / false→30）
//   AlwaysReplayLevelDialogue 每关重播对话（rfl_features: 对话槽 hook）
//   DisablePowerups           禁用内购/叶绿素购买提示（RFL 真键）
//   EnablePerfOverlay         显示性能浮层（rfl_features: 真实 FPS 浮层）
//
// 所有开关行为由 rfl_features.cpp 实现；本文件负责 UI 与配置持久化。
// ============================================================

#include "rfl_module.h"
#include "rfl_features.h"

#include "settings/settings_framework.h"
#include "lzt_core.h"
#include "i18n_runtime.h"
#include "offsets.h"

#include <atomic>

extern bool lzt_view_hooks_set_enabled(bool enable);
bool view_angle_state_high();

namespace {

constexpr wchar_t kTitleKey[]        = L"[LZT_RFL_TITLE]";
constexpr wchar_t kTitleEn[]         = L"RFL Features";
constexpr wchar_t kLabelMaxZoom[]    = L"[LZT_RFL_MAX_ZOOM]";
constexpr wchar_t kLabelMaxZoomEn[]  = L"Force Max Lawn Zoom";
constexpr wchar_t kLabelCenterCam[]  = L"[LZT_RFL_CENTER_CAM]";
constexpr wchar_t kLabelCenterCamEn[]= L"Center Lawn Camera";
constexpr wchar_t kLabelTarget60[]   = L"[LZT_RFL_TARGET60]";
constexpr wchar_t kLabelTarget60En[] = L"Target 60 FPS";
constexpr wchar_t kLabelReplayDlg[]  = L"[LZT_RFL_REPLAY_DLG]";
constexpr wchar_t kLabelReplayDlgEn[]= L"Replay Level Dialogue Every Time";
constexpr wchar_t kLabelNoPurchase[] = L"[LZT_RFL_NO_PURCHASE]";
constexpr wchar_t kLabelNoPurchaseEn[] = L"Disable Power-Up and Plant Food Purchases";
constexpr wchar_t kLabelPerfOverlay[] = L"[LZT_RFL_PERF_OVERLAY]";
constexpr wchar_t kLabelPerfOverlayEn[] = L"Show Performance Overlay";
constexpr wchar_t kPromptPerfCorner[] = L"[LZT_RFL_PERF_CORNER_HEADER]";
constexpr wchar_t kPromptPerfCornerEn[] = L"Performance Overlay Position";
constexpr wchar_t kLabelPerfTL[] = L"[LZT_RFL_PERF_CORNER_TL]";
constexpr wchar_t kLabelPerfTLEn[] = L"Top-Left";
constexpr wchar_t kLabelPerfTR[] = L"[LZT_RFL_PERF_CORNER_TR]";
constexpr wchar_t kLabelPerfTREn[] = L"Top-Right";
constexpr wchar_t kLabelPerfBL[] = L"[LZT_RFL_PERF_CORNER_BL]";
constexpr wchar_t kLabelPerfBLEn[] = L"Bottom-Left";
constexpr wchar_t kLabelPerfBR[] = L"[LZT_RFL_PERF_CORNER_BR]";
constexpr wchar_t kLabelPerfBREn[] = L"Bottom-Right";

// 键名与 RFL 保持一致
constexpr const char* kKeyMaxZoom    = "UseMaxLawnZoom";
constexpr const char* kKeyCenterCam  = "CenterLawnCamera";
constexpr const char* kKeyTarget60   = "Use60FPS";         // RFL 实际持久化键
constexpr const char* kKeyReplayDlg  = "AlwaysReplayLevelDialogue";
constexpr const char* kKeyNoPurchase = "DisablePowerups";  // RFL 实际持久化键
constexpr const char* kKeyPerfOverlay = "EnablePerfOverlay";
constexpr const char* kPerfCornerKeys[4] = {
    "LztPerfCornerTopLeft", "LztPerfCornerTopRight",
    "LztPerfCornerBottomLeft", "LztPerfCornerBottomRight",
};
// 兼容早期本框架占位版保存的旧键
constexpr const char* kLegacyTarget60   = "Target60FPS";
constexpr const char* kLegacyNoPurchase = "DisablePurchases";

std::atomic<bool> g_loaded{false};
std::atomic<bool> g_maxZoom{false};
std::atomic<bool> g_centerCam{false};
std::atomic<bool> g_target60{false};
std::atomic<bool> g_replayDlg{false};
std::atomic<bool> g_noPurchase{false};
std::atomic<bool> g_perfOverlay{false};
std::atomic<int>  g_perfCorner{0};

bool config_ready() {
    uintptr_t base = lzt_core::base();
    if (base == 0) return false;
    return *reinterpret_cast<uintptr_t*>(base + OFF_G_DisplayInfo) != 0;
}

void load_once() {
    if (g_loaded.load(std::memory_order_acquire)) return;
    if (!config_ready()) return;
    g_maxZoom.store(lzt_settings::config::query_bool(kKeyMaxZoom, false));
    g_centerCam.store(lzt_settings::config::query_bool(kKeyCenterCam, false));
    bool target60 = lzt_settings::config::query_bool(kKeyTarget60, false);
    if (!target60 && lzt_settings::config::query_bool(kLegacyTarget60, false)) {
        target60 = true;
        lzt_settings::config::save_bool(kKeyTarget60, true);
    }
    g_target60.store(target60);
    g_replayDlg.store(lzt_settings::config::query_bool(kKeyReplayDlg, false));
    bool noPurchase = lzt_settings::config::query_bool(kKeyNoPurchase, false);
    if (!noPurchase && lzt_settings::config::query_bool(kLegacyNoPurchase, false)) {
        noPurchase = true;
        lzt_settings::config::save_bool(kKeyNoPurchase, true);
    }
    g_noPurchase.store(noPurchase);
    g_perfOverlay.store(lzt_settings::config::query_bool(kKeyPerfOverlay, false));
    int corner = lzt_settings::config::query_radio(kPerfCornerKeys, 4);
    if (corner < 0 || corner > 3) corner = 0; // 默认左上
    g_perfCorner.store(corner, std::memory_order_release);
    g_loaded.store(true, std::memory_order_release);
    // maxZoom 是旧版“强制高视角”开关；不得覆盖用户已持久化的低视角选择，
    // 否则重启后视角设置看似丢失（低视角被强制回高视角）。
    if (g_maxZoom.load()) {
        if (view_angle_state_high()) {
            lzt_view_hooks_set_enabled(true);
        } else {
            lzt_core::log_write("[RFL] maxZoom persisted but low view is selected; respecting low view");
        }
    }
    rfl_features::set_center_cam(g_centerCam.load());
    rfl_features::set_target60(g_target60.load());
    rfl_features::set_replay_dialogue(g_replayDlg.load());
    rfl_features::set_disable_purchases(g_noPurchase.load());
    rfl_features::set_perf_overlay(g_perfOverlay.load());
    rfl_features::set_perf_corner(g_perfCorner.load());
    lzt_core::log_write("[RFL] loaded: maxZoom=%d centerCam=%d target60=%d replay=%d noPurchase=%d perf=%d perfCorner=%d",
                        g_maxZoom.load() ? 1 : 0, g_centerCam.load() ? 1 : 0,
                        g_target60.load() ? 1 : 0, g_replayDlg.load() ? 1 : 0,
                        g_noPurchase.load() ? 1 : 0, g_perfOverlay.load() ? 1 : 0,
                        g_perfCorner.load());
}

void apply_max_zoom(bool on) {
    // 高视角 hook 即“强制最大缩放”：挂载时 board[280] 恒 1.0
    if (on) {
        lzt_view_hooks_set_enabled(true);
    } else {
        lzt_view_hooks_set_enabled(view_angle_state_high());
    }
    lzt_core::log_write("[RFL] max zoom -> %d", on ? 1 : 0);
}

void on_max_zoom(bool checked) {
    (void)checked; // 框架复选框回调只通知“被点击”，实际状态由模块翻转
    if (!config_ready()) return;
    bool nv = !g_maxZoom.load(std::memory_order_acquire);
    g_maxZoom.store(nv, std::memory_order_release);
    lzt_settings::config::save_bool(kKeyMaxZoom, nv);
    apply_max_zoom(nv);
}

void on_target60(bool checked) {
    (void)checked;
    if (!config_ready()) return;
    bool nv = !g_target60.load(std::memory_order_acquire);
    g_target60.store(nv, std::memory_order_release);
    lzt_settings::config::save_bool(kKeyTarget60, nv);
    rfl_features::set_target60(nv);
}

void on_replay_dialogue(bool checked) {
    (void)checked;
    if (!config_ready()) return;
    bool nv = !g_replayDlg.load(std::memory_order_acquire);
    g_replayDlg.store(nv, std::memory_order_release);
    lzt_settings::config::save_bool(kKeyReplayDlg, nv);
    rfl_features::set_replay_dialogue(nv);
}

void on_no_purchase(bool checked) {
    (void)checked;
    if (!config_ready()) return;
    bool nv = !g_noPurchase.load(std::memory_order_acquire);
    g_noPurchase.store(nv, std::memory_order_release);
    lzt_settings::config::save_bool(kKeyNoPurchase, nv);
    rfl_features::set_disable_purchases(nv);
}

void on_perf_overlay(bool checked) {
    (void)checked;
    if (!config_ready()) return;
    bool nv = !g_perfOverlay.load(std::memory_order_acquire);
    g_perfOverlay.store(nv, std::memory_order_release);
    lzt_settings::config::save_bool(kKeyPerfOverlay, nv);
    rfl_features::set_perf_overlay(nv);
}

void select_perf_corner(int corner) {
    if (!config_ready()) return;
    if (corner < 0 || corner > 3) return;
    g_perfCorner.store(corner, std::memory_order_release);
    lzt_settings::config::save_radio(kPerfCornerKeys, 4, corner);
    rfl_features::set_perf_corner(corner);
    lzt_core::log_write("[RFL] perf overlay corner -> %d", corner);
}
void on_perf_tl(bool checked) { (void)checked; select_perf_corner(0); }
void on_perf_tr(bool checked) { (void)checked; select_perf_corner(1); }
void on_perf_bl(bool checked) { (void)checked; select_perf_corner(2); }
void on_perf_br(bool checked) { (void)checked; select_perf_corner(3); }

void on_center_cam(bool checked) {
    (void)checked;
    if (!config_ready()) return;
    bool nv = !g_centerCam.load(std::memory_order_acquire);
    g_centerCam.store(nv, std::memory_order_release);
    lzt_settings::config::save_bool(kKeyCenterCam, nv);
    rfl_features::set_center_cam(nv);
}

void build_page(lzt_settings::PageBuilder& b) {
    load_once();
    b.add_checkbox(lzt_i18n::ui_text(kLabelMaxZoom, kLabelMaxZoomEn), g_maxZoom.load(), &on_max_zoom);
    b.add_checkbox(lzt_i18n::ui_text(kLabelCenterCam, kLabelCenterCamEn), g_centerCam.load(), &on_center_cam);
    b.add_checkbox(lzt_i18n::ui_text(kLabelTarget60, kLabelTarget60En), g_target60.load(), &on_target60);
    b.add_checkbox(lzt_i18n::ui_text(kLabelReplayDlg, kLabelReplayDlgEn), g_replayDlg.load(), &on_replay_dialogue);
    b.add_checkbox(lzt_i18n::ui_text(kLabelNoPurchase, kLabelNoPurchaseEn), g_noPurchase.load(), &on_no_purchase);
    b.add_checkbox(lzt_i18n::ui_text(kLabelPerfOverlay, kLabelPerfOverlayEn), g_perfOverlay.load(), &on_perf_overlay);
    const int corner = g_perfCorner.load(std::memory_order_acquire);
    b.add_prompt(lzt_i18n::ui_text(kPromptPerfCorner, kPromptPerfCornerEn));
    b.add_checkbox(lzt_i18n::ui_text(kLabelPerfTL, kLabelPerfTLEn), corner == 0, &on_perf_tl);
    b.add_checkbox(lzt_i18n::ui_text(kLabelPerfTR, kLabelPerfTREn), corner == 1, &on_perf_tr);
    b.add_checkbox(lzt_i18n::ui_text(kLabelPerfBL, kLabelPerfBLEn), corner == 2, &on_perf_bl);
    b.add_checkbox(lzt_i18n::ui_text(kLabelPerfBR, kLabelPerfBREn), corner == 3, &on_perf_br);
}

} // namespace

/* 供 rfl_features 性能浮层在启动首帧读取持久化状态（无需先打开 Patches 页）。 */
void rfl_module_ensure_loaded() { load_once(); }

/* Appended into the single 「补丁」 page (see patch_module.cpp). */
void rfl_module_append_page(lzt_settings::PageBuilder& b) {
    build_page(b);
}

bool rfl_module_init() {
    rfl_features::init();
    lzt_settings::ModuleDesc desc{};
    desc.titleKey = lzt_i18n::ui_text(kTitleKey, kTitleEn);
    desc.iconNormalOffset = OFF_SettingsBuildVersionIconNormal;
    desc.iconSelectedOffset = OFF_SettingsBuildVersionIconSelected;
    desc.anchorTabId = SETTINGS_BUILDVERSION_ID;
    desc.slotAfterAnchor = 4;
    desc.requestedTabId = 0;
    desc.onBuildPage = &build_page;
    if (!lzt_settings::register_module(desc)) {
        lzt_core::log_write("[RFL] module register failed");
        return false;
    }
    lzt_core::log_write("[RFL] module registered");
    return true;
}
