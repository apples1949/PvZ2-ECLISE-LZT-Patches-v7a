// ============================================================
// patch_module.cpp — 「补丁」设置页
//
// 提供本项目补丁的运行时开关（按需求 4：除 CDN 外其余补丁默认常开、不设开关）：
//   - 字形缓存：图鉴翻页自动清理（默认开）+ 立即清理一次
//   - CDN 读取范围：仅关卡 / 全部 / 关闭（三选一，默认全部）
// 其余补丁（关卡目标容错、任务过滤容错、地图 UTF-8）始终生效，页内仅作文本说明。
// ============================================================

#include "patch_module.h"

#include "lzt_runtime.h"
#include "rfl_features.h"
#include "i18n_runtime.h"
#include "auto_pickup.h"
#include "card_cooldown.h"
#include "hp_display.h"
#include "settings/settings_framework.h"
#include "lzt_core.h"
#include "offsets.h"

#include <atomic>

// 定义在 rfl_module.cpp：把 RFL 风格开关追加到「补丁」页
void rfl_module_append_page(lzt_settings::PageBuilder& b);
// 定义在 view_angle_module.cpp：把高/低视角选项并入「补丁」页
void view_angle_module_append_page(lzt_settings::PageBuilder& b);

namespace {

// 本地化键 + 硬编码英文回退（语言表无该键文本时由 lzt_i18n::ui_text 直接显示英文）
constexpr wchar_t kTitleKey[]       = L"[LZT_PATCH_TITLE]";
constexpr wchar_t kTitleEn[]        = L"Patches";
constexpr wchar_t kPromptLang[]     = L"[LZT_PATCH_LANG_HEADER]";
constexpr wchar_t kPromptLangEn[]   = L"Language";
constexpr wchar_t kLabelLangEn[]    = L"[LZT_PATCH_LANG_EN]";
constexpr wchar_t kLabelLangEnFb[]  = L"English";
constexpr wchar_t kLabelLangZh[]    = L"[LZT_PATCH_LANG_ZH]";
constexpr wchar_t kLabelLangZhFb[]  = L"简体中文";
constexpr wchar_t kPromptLangNote[] = L"[LZT_PATCH_LANG_NOTE]";
constexpr wchar_t kPromptLangNoteEn[] = L"Switch game text instantly. Missing language keys fall back to built-in English.";
constexpr wchar_t kPromptGlyph[]    = L"[LZT_PATCH_GLYPH_HEADER]";
constexpr wchar_t kPromptGlyphEn[]  = L"Glyph Cache";
constexpr wchar_t kLabelGlyphOn[]   = L"[LZT_PATCH_GLYPH_AUTO]";
constexpr wchar_t kLabelGlyphOnEn[] = L"Auto-clear glyph cache when browsing Almanac";
constexpr wchar_t kLabelGlyphNow[]  = L"[LZT_PATCH_GLYPH_NOW]";
constexpr wchar_t kLabelGlyphNowEn[]= L"Clear glyph cache now";
constexpr wchar_t kPromptCdn[]      = L"[LZT_PATCH_CDN_HEADER]";
constexpr wchar_t kPromptCdnEn[]    = L"CDN directory read scope";
constexpr wchar_t kLabelCdnLevels[] = L"[LZT_PATCH_CDN_LEVELS]";
constexpr wchar_t kLabelCdnLevelsEn[] = L"Levels only";
constexpr wchar_t kLabelCdnAll[]    = L"[LZT_PATCH_CDN_ALL]";
constexpr wchar_t kLabelCdnAllEn[]  = L"Read all files";
constexpr wchar_t kLabelCdnOff[]    = L"[LZT_PATCH_CDN_OFF]";
constexpr wchar_t kLabelCdnOffEn[]  = L"Do not read CDN files";
constexpr wchar_t kPromptOthers[]   = L"[LZT_PATCH_OTHERS_HEADER]";
constexpr wchar_t kPromptOthersEn[] = L"Other Patches";
constexpr wchar_t kLabelAutoPick[]  = L"[LZT_PATCH_AUTO_PICKUP]";
constexpr wchar_t kLabelAutoPickEn[]= L"Auto Pickup (except Sun Bomb)";
constexpr wchar_t kPromptPickDelay[]   = L"[LZT_PATCH_PICK_DELAY]";
constexpr wchar_t kPromptPickDelayEn[] = L"Auto Pickup Delay (after drop appears)";
constexpr wchar_t kLabelPick500[]      = L"[LZT_PATCH_PICK_500]";
constexpr wchar_t kLabelPick500En[]    = L"0.5 s (default)";
constexpr wchar_t kLabelPick1000[]     = L"[LZT_PATCH_PICK_1000]";
constexpr wchar_t kLabelPick1000En[]   = L"1 s";
constexpr wchar_t kLabelPick1500[]     = L"[LZT_PATCH_PICK_1500]";
constexpr wchar_t kLabelPick1500En[]   = L"1.5 s";
constexpr wchar_t kLabelPick2000[]     = L"[LZT_PATCH_PICK_2000]";
constexpr wchar_t kLabelPick2000En[]   = L"2 s";
constexpr wchar_t kLabelCardCd[]        = L"[LZT_PATCH_CARD_COOLDOWN]";
constexpr wchar_t kLabelCardCdEn[]      = L"Show card cooldown countdown (non-conveyor modes)";
constexpr wchar_t kLabelHp[]            = L"[LZT_PATCH_HP_DISPLAY]";
constexpr wchar_t kLabelHpEn[]          = L"Show health of plants, zombies and obstacles";
constexpr wchar_t kPromptNote[]     = L"[LZT_PATCH_NOTE]";
constexpr wchar_t kPromptNoteEn[]   = L"Other patches are enabled by default.";

constexpr const char* kKeyGlyphAuto = "LztGlyphAutoFlush";
constexpr const char* kKeyAutoPick  = "LztAutoPickup";
constexpr int kPickDelaysMs[4] = {500, 1000, 1500, 2000};
constexpr const char* kCdnKeys[3] = {
    "LztCdnScopeLevels", "LztCdnScopeAll", "LztCdnScopeOff",
};

std::atomic<bool> g_loaded{false};
std::atomic<bool> g_glyphAuto{true};
std::atomic<int>  g_cdnScope{lzt_runtime::CDN_ALL};
std::atomic<bool> g_autoPickup{false};
std::atomic<int>  g_pickDelayMs{500};
std::atomic<bool> g_cardCooldown{false};
std::atomic<bool> g_hpDisplay{false};

bool config_ready() {
    uintptr_t base = lzt_core::base();
    if (base == 0) return false;
    return *reinterpret_cast<uintptr_t*>(base + OFF_G_DisplayInfo) != 0;
}

void load_once() {
    if (g_loaded.load(std::memory_order_acquire)) return;
    if (!config_ready()) return;   // 未就绪时保持默认值，不锁定
    bool glyph = lzt_settings::config::query_bool(kKeyGlyphAuto, true);
    int scope = lzt_settings::config::query_radio(kCdnKeys, 3);
    if (scope < 0) scope = lzt_runtime::CDN_ALL;
    g_glyphAuto.store(glyph, std::memory_order_release);
    g_cdnScope.store(scope, std::memory_order_release);
    bool autoPickup = lzt_auto_pickup::read_saved_setting();
    g_autoPickup.store(autoPickup, std::memory_order_release);
    int pickDelay = lzt_auto_pickup::read_saved_delay_ms();
    g_pickDelayMs.store(pickDelay, std::memory_order_release);
    lzt_auto_pickup::set_delay_ms(pickDelay);
    bool cardCd = lzt_card_cooldown::read_saved_setting();
    bool hpOn = lzt_settings::config::query_bool("LztShowHealthBars", false);
    g_cardCooldown.store(cardCd, std::memory_order_release);
    g_hpDisplay.store(hpOn, std::memory_order_release);
    lzt_card_cooldown::set_enabled(cardCd);
    lzt_hp_display::set_enabled(hpOn);
    g_loaded.store(true, std::memory_order_release);
    lzt_runtime::set_glyph_auto_flush(glyph);
    lzt_runtime::set_cdn_scope(scope);
    lzt_auto_pickup::set_enabled(autoPickup);
    lzt_core::log_write("[PATCH] loaded: glyphAuto=%d cdnScope=%d autoPickup=%d pickDelay=%d cardCd=%d hp=%d", glyph ? 1 : 0, scope, autoPickup ? 1 : 0, pickDelay, cardCd ? 1 : 0, hpOn ? 1 : 0);
}

void on_glyph_toggle(bool on) {
    if (!config_ready()) return;
    // 框架复选框回调的 on 恒为“选中”语义；开关状态由模块自行翻转。
    (void)on;
    bool nv = !g_glyphAuto.load(std::memory_order_acquire);
    lzt_core::log_write("[PATCH] glyph auto click -> %d", nv ? 1 : 0);
    g_glyphAuto.store(nv, std::memory_order_release);
    lzt_settings::config::save_bool(kKeyGlyphAuto, nv);
    lzt_runtime::set_glyph_auto_flush(nv);
}

void on_flush_now(bool checked) {
    (void)checked;
    lzt_core::log_write("[PATCH] flush now clicked");
    lzt_runtime::request_glyph_flush_now();
}

void on_auto_pickup(bool checked) {
    (void)checked;
    if (!config_ready()) return;
    bool nv = !g_autoPickup.load(std::memory_order_acquire);
    g_autoPickup.store(nv, std::memory_order_release);
    lzt_settings::config::save_bool(kKeyAutoPick, nv);
    lzt_auto_pickup::set_enabled(nv);
    lzt_core::log_write("[PATCH] auto pickup toggle -> %d", nv ? 1 : 0);
}

void select_pick_delay(int index) {
    if (index < 0 || index > 3) return;
    if (!config_ready()) return;
    int ms = kPickDelaysMs[index];
    g_pickDelayMs.store(ms, std::memory_order_release);
    lzt_auto_pickup::set_delay_ms(ms);
    lzt_core::log_write("[PATCH] auto pickup delay select=%dms", ms);
}
void on_card_cooldown(bool checked) {
    (void)checked;
    if (!config_ready()) return;
    bool nv = !g_cardCooldown.load(std::memory_order_acquire);
    g_cardCooldown.store(nv, std::memory_order_release);
    lzt_settings::config::save_bool(lzt_card_cooldown::kConfigKey, nv);
    lzt_card_cooldown::set_enabled(nv);
    lzt_core::log_write("[PATCH] card cooldown toggle -> %d", nv ? 1 : 0);
}

void on_hp_display(bool checked) {
    (void)checked;
    if (!config_ready()) return;
    bool nv = !g_hpDisplay.load(std::memory_order_acquire);
    g_hpDisplay.store(nv, std::memory_order_release);
    lzt_settings::config::save_bool("LztShowHealthBars", nv);
    lzt_hp_display::set_enabled(nv);
    lzt_core::log_write("[PATCH] hp display toggle -> %d", nv ? 1 : 0);
}

void on_pick_500(bool checked)  { (void)checked; select_pick_delay(0); }
void on_pick_1000(bool checked) { (void)checked; select_pick_delay(1); }
void on_pick_1500(bool checked) { (void)checked; select_pick_delay(2); }
void on_pick_2000(bool checked) { (void)checked; select_pick_delay(3); }

void select_cdn_scope(int index) {
    lzt_core::log_write("[PATCH] cdn scope select=%d", index);
    if (index < 0 || index > 2) return;
    if (!config_ready()) return;
    g_cdnScope.store(index, std::memory_order_release);
    lzt_settings::config::save_radio(kCdnKeys, 3, index);
    lzt_runtime::set_cdn_scope(index);
}

// 注意：onClickIndexed 的 index 是“本模块全部复选框中的构建序号”，
// 不是 CDN 三选一的局部序号；CDN 前有语言/视角/字形等多个复选框，
// 之前把 6/7/8 当 0/1/2 过滤掉，导致点击全部无效。这里用独立回调固定语义。
void on_cdn_levels(bool checked) { (void)checked; select_cdn_scope(lzt_runtime::CDN_LEVELS); }
void on_cdn_all(bool checked)    { (void)checked; select_cdn_scope(lzt_runtime::CDN_ALL); }
void on_cdn_off(bool checked)    { (void)checked; select_cdn_scope(lzt_runtime::CDN_OFF); }

void on_lang_english(bool checked) {
    (void)checked;
    lzt_core::log_write("[PATCH] language button: English clicked");
    lzt_i18n::select_locale("en-us");
}

void on_lang_chinese(bool checked) {
    (void)checked;
    lzt_core::log_write("[PATCH] language button: 简体中文 clicked");
    lzt_i18n::select_locale("zh-cn");
}

void build_page(lzt_settings::PageBuilder& b) {
    load_once();
    const bool glyph = g_glyphAuto.load(std::memory_order_acquire);
    const int scope = g_cdnScope.load(std::memory_order_acquire);

    // 多语言切换：按钮就在补丁页内，即时生效并持久化。
    b.add_prompt(lzt_i18n::ui_text(kPromptLang, kPromptLangEn));
    b.add_checkbox(lzt_i18n::ui_text(kLabelLangEn, kLabelLangEnFb),
                   lzt_i18n::is_locale("en-us"), &on_lang_english);
    b.add_checkbox(lzt_i18n::ui_text(kLabelLangZh, kLabelLangZhFb),
                   lzt_i18n::is_locale("zh-cn"), &on_lang_chinese);
    b.add_prompt(lzt_i18n::ui_text(kPromptLangNote, kPromptLangNoteEn));

    // 视角选项：并入本页，不再作为单独的设置列表入口。
    view_angle_module_append_page(b);

    b.add_prompt(lzt_i18n::ui_text(kPromptGlyph, kPromptGlyphEn));
    b.add_checkbox(lzt_i18n::ui_text(kLabelGlyphOn, kLabelGlyphOnEn), glyph, &on_glyph_toggle);
    b.add_checkbox(lzt_i18n::ui_text(kLabelGlyphNow, kLabelGlyphNowEn), false, &on_flush_now);

    b.add_prompt(lzt_i18n::ui_text(kPromptCdn, kPromptCdnEn));
    b.add_checkbox(lzt_settings::CheckboxDesc{lzt_i18n::ui_text(kLabelCdnLevels, kLabelCdnLevelsEn), scope == 0,
                                              &on_cdn_levels});
    b.add_checkbox(lzt_settings::CheckboxDesc{lzt_i18n::ui_text(kLabelCdnAll, kLabelCdnAllEn), scope == 1,
                                              &on_cdn_all});
    b.add_checkbox(lzt_settings::CheckboxDesc{lzt_i18n::ui_text(kLabelCdnOff, kLabelCdnOffEn), scope == 2,
                                              &on_cdn_off});

    // 其他补丁栏目：自动拾取属于补丁，不再混在视角/字形缓存区域。
    b.add_prompt(lzt_i18n::ui_text(kPromptOthers, kPromptOthersEn));
    b.add_checkbox(lzt_i18n::ui_text(kLabelAutoPick, kLabelAutoPickEn),
                   g_autoPickup.load(std::memory_order_acquire), &on_auto_pickup);
    const int pickDelay = g_pickDelayMs.load(std::memory_order_acquire);
    b.add_prompt(lzt_i18n::ui_text(kPromptPickDelay, kPromptPickDelayEn));
    b.add_checkbox(lzt_i18n::ui_text(kLabelPick500, kLabelPick500En), pickDelay == 500, &on_pick_500);
    b.add_checkbox(lzt_i18n::ui_text(kLabelPick1000, kLabelPick1000En), pickDelay == 1000, &on_pick_1000);
    b.add_checkbox(lzt_i18n::ui_text(kLabelPick1500, kLabelPick1500En), pickDelay == 1500, &on_pick_1500);
    b.add_checkbox(lzt_i18n::ui_text(kLabelPick2000, kLabelPick2000En), pickDelay == 2000, &on_pick_2000);
    b.add_prompt(lzt_i18n::ui_text(kPromptNote, kPromptNoteEn));

    // Reflourished 风格功能开关（统一并入「补丁」页）
    rfl_module_append_page(b);

    // 新增显示类功能：卡牌冷却倒计时（仅非传送带模式）、植物/僵尸/障碍物血量显示
    b.add_checkbox(lzt_i18n::ui_text(kLabelCardCd, kLabelCardCdEn),
                   g_cardCooldown.load(std::memory_order_acquire), &on_card_cooldown);
    b.add_checkbox(lzt_i18n::ui_text(kLabelHp, kLabelHpEn),
                   g_hpDisplay.load(std::memory_order_acquire), &on_hp_display);
}

} // namespace

// 启动时由帧 hook 调用：补丁/冷却等开关不依赖先打开 Patches 页。
void patch_module_ensure_loaded() { load_once(); }

bool patch_module_init() {
    // 登记 RFL 行为 hook（Target60/性能浮层的帧 hook 等在 engine_ready 时安装）
    rfl_features::init();
    lzt_auto_pickup::init();
    lzt_card_cooldown::init();
    lzt_hp_display::init();
    lzt_settings::ModuleDesc desc{};
    desc.titleKey = lzt_i18n::ui_text(kTitleKey, kTitleEn);
    desc.iconNormalOffset = OFF_SettingsBuildVersionIconNormal;
    desc.iconSelectedOffset = OFF_SettingsBuildVersionIconSelected;
    desc.anchorTabId = SETTINGS_BUILDVERSION_ID;
    desc.slotAfterAnchor = 1;      // 设置列表唯一额外入口「补丁 / Patches」
    desc.requestedTabId = 0;
    desc.onBuildPage = &build_page;

    if (!lzt_settings::register_module(desc)) {
        lzt_core::log_write("[PATCH] module register failed");
        return false;
    }
    lzt_core::log_write("[PATCH] module registered");
    return true;
}
