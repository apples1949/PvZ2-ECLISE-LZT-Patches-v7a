#ifndef VIEW_ANGLE_MODULE_H
#define VIEW_ANGLE_MODULE_H

// ============================================================
// view_angle_module — "视角"设置模块
//
// Settings UI 框架的第一个接入模块：视角设置不再单独注册 Tab，
// 而是并入唯一的「补丁」页（由 patch_module.cpp 调用 append 接口）。
// 提供高/低视角切换与状态持久化，并按状态挂载/卸载高视角缩放 hook。
// 业务逻辑全部在本模块内，框架对视角语义零感知。
// ============================================================

// 初始化视角状态同步重试（不再注册独立设置 Tab）。
bool view_angle_module_init();

// 把高/低视角选项追加到「补丁」页（须在 engine_install 之后构建页面时调用）。
namespace lzt_settings { class PageBuilder; }
void view_angle_module_append_page(lzt_settings::PageBuilder& b);

// ---- 跨域查询接口（相机对齐逻辑消费）----
// 当前是否高视角。配置对象未就绪期间返回默认值 true 且不锁定缓存。
bool view_angle_state_high();

// 按当前状态重新同步高视角缩放 hook 的挂载（高=挂载，低=卸载）。
void view_angle_sync_hooks();

#endif // VIEW_ANGLE_MODULE_H
