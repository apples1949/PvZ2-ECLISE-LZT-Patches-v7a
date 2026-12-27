// ============================================================
// i18n_runtime — 真正生效的多语言切换（English / 简体中文）
//
// 与旧 language_module 的 CDN/RSB 换表路线不同：本模块不依赖
// LANGUAGETYPES/LawnStrings 外置文件，也不修改 OBB。它在游戏统一
// 本地化读取口安装 hook，当前语言对应的内嵌词库命中时返回翻译后的
// wstring；未命中则原样放行游戏自己的结果（数据驱动文本/自定义内容
// 不会被破坏）。
//
// 切换入口位于「补丁」页（由 patch_module.cpp 构建两个互斥按钮）。
// 状态持久化键：lzt.lang.en-us / lzt.lang.zh-cn。
//
// 补丁/设置页自有文案通过 ui_text(key, hardcoded_english) 取得：
//   1) 经游戏本地化口读取当前语言文本（会命中内嵌词库中的 LZT_* 键）；
//   2) 若游戏返回空、缺失占位符(<...>)或原样键名 → 回退硬编码英文。
// ============================================================
#ifndef LZT_I18N_RUNTIME_H
#define LZT_I18N_RUNTIME_H

#include <stddef.h>

namespace lzt_i18n {

// 注册 engine_ready 回调并安装 LocalizeKey hook（幂等）。
void init();

// 取补丁页/模块文案：key 形如 L"[LZT_PATCH_TITLE]"；缺失时返回 english_fallback。
// 返回值指向模块内稳定缓冲（同 key 复用），可供 PageBuilder 保存到物化。
const wchar_t* ui_text(const wchar_t* key, const wchar_t* english_fallback);

// 切换并持久化语言（"en-us" / "zh-cn"）；返回是否识别。
bool select_locale(const char* locale);
bool is_locale(const char* locale);
const char* current_locale();   // "en-us" or "zh-cn"

} // namespace lzt_i18n

#endif // LZT_I18N_RUNTIME_H
