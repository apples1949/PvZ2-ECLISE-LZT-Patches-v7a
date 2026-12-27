// ============================================================
// rfl_features — Reflourished 设置项在 ECLISE 9.8.1 上的真实行为
//
// 与 rfl_module.cpp（设置页 UI / 持久化）分离：本模块只负责把开关状态
// 应用到游戏（inline hook / 帧调度 / 浮层绘制）。
// ============================================================
#ifndef RFL_FEATURES_H
#define RFL_FEATURES_H

#include <cstdint>

namespace rfl_features {

// 在框架初始化阶段调用一次：登记 engine_ready 回调，等基址就绪后安装 hook。
void init();

// 以下 setter 可在 hook 安装前/后任意时刻调用；状态保存在原子变量里，
// 帧 hook 每帧读取。
void set_target60(bool on);          // RFL 键 Use60FPS：true→60fps，false→30fps
void set_center_cam(bool on);        // CenterLawnCamera
void set_replay_dialogue(bool on);   // AlwaysReplayLevelDialogue
void set_disable_purchases(bool on); // DisablePowerups
void set_perf_overlay(bool on);      // EnablePerfOverlay：绘制真实 FPS 浮层
// 性能浮层显示角落：0=左上 1=右上 2=左下 3=右下
void set_perf_corner(int corner);
int  perf_corner();
bool center_cam_enabled();

// 额外帧末浮层回调（卡牌冷却倒计时、血量显示等）：在 Native_onDrawFrame 原函数
// 返回后、swap 前按注册顺序调用；回调内自行保存/恢复 GL 状态。
typedef void (*OverlayCallback)();
void register_overlay_callback(OverlayCallback cb);

// 由现有 BoardZoom hook（hkBoardZoom，目标即 CenterCamera 的原函数）在原函数
// 与视角对齐完成后调用，应用 CenterLawnCamera 的居中覆盖。
// hidden：仅库内调用；避免模拟器对自身 JUMP_SLOT(PLT) 解析失败跳回 ELF 基址。
__attribute__((visibility("hidden"))) void center_camera_apply(uintptr_t board,
                                                              int origSum,
                                                              int orig368,
                                                              int orig370);

} // namespace rfl_features

#endif
