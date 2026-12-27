// ============================================================
// hp_display — 在植物 / 僵尸 / 障碍物上方绘制血量（血条 + 当前/最大数字）
//
// 自包含模块：只通过 lzt_settings::register_engine_ready 安装自己的 inline
// hook，并通过 rfl_features::register_overlay_callback 在 Native_onDrawFrame
// 原函数返回之后做 GLES2 自绘（不自己 hook 绘制帧）。
//
// 持久化键：LztShowHealthBars（bool，默认 false）
//   lzt_settings::config::query_bool("LztShowHealthBars", false) 读
//   lzt_settings::config::save_bool("LztShowHealthBars", on) 写
// ============================================================
#ifndef LZT_HP_DISPLAY_H
#define LZT_HP_DISPLAY_H

namespace lzt_hp_display {

// 框架初始化阶段调用一次：登记 engine_ready 与帧末浮层回调。
void init();

// 设置页/配置层调用：立即生效并写入持久化键 LztShowHealthBars。
void set_enabled(bool on);

// 当前是否开启（首次访问会在基址就绪后从持久化配置懒加载默认值）。
bool enabled();

} // namespace lzt_hp_display

#endif // LZT_HP_DISPLAY_H
