// ============================================================
// card_cooldown.h — 非传送带关卡：在普通卡牌上方自绘冷却剩余秒数
//
// 独立模块；由根模块调用 init() 注册：
//   - lzt_settings::register_engine_ready(&on_engine_ready)（本模块自行注册）
//   - rfl_features::register_overlay_callback(&on_frame_end)（帧末 GLES2 自绘）
// 开关默认关闭，持久化键见 kConfigKey；UI 层用 config::query_bool /
// config::save_bool 读写后调用 set_enabled()。
// ============================================================
#ifndef LZT_CARD_COOLDOWN_H
#define LZT_CARD_COOLDOWN_H

namespace lzt_card_cooldown {

// 设置项持久化键（默认 false）。根模块 UI 直接使用：
//   bool on = lzt_settings::config::query_bool(kConfigKey, false);
//   lzt_card_cooldown::set_enabled(on);
//   lzt_settings::config::save_bool(kConfigKey, on);
constexpr const char* kConfigKey = "LztCardCooldown";

// 幂等：登记引擎就绪回调与帧末浮层回调。
void init();

// 开关（原子；可随时切换，下一帧生效）。set_enabled 只改内存，不写配置。
void set_enabled(bool on);
bool enabled();

// 便捷函数：读取持久化默认值（无配置时 false）。
bool read_saved_setting();

} // namespace lzt_card_cooldown

#endif // LZT_CARD_COOLDOWN_H
