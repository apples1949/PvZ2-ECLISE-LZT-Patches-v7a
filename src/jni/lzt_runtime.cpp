// ============================================================
// lzt_runtime.cpp — 补丁运行时开关实现
//
// 真实动作落在两个组件里：
//   - 字形缓存刷新：components/component_patches.cpp 暴露的 C 接口
//   - CDN 读取范围：components/legacy_patches.cpp 改写代码洞分支/调用点
// 本文件只保存状态并提供统一入口，设置页与业务都只依赖这里。
// ============================================================

#include "lzt_runtime.h"

#include <atomic>

#include "lzt_core.h"

// 组件层接口（C 链接，避免头文件互相包含）
extern "C" void lzt_component_glyph_set_auto_flush(int on);
extern "C" int  lzt_component_glyph_auto_flush();
extern "C" void lzt_component_glyph_flush_now();
extern "C" int lzt_component_glyph_get_info(int* size, int* limit, int* growth,
                                             unsigned* generation, unsigned long* ptr);
extern "C" void legacy_patches_apply_cdn_scope(int scope);
extern "C" unsigned lzt_component_glyph_flush_count();

namespace lzt_runtime {
namespace {
std::atomic<int> g_cdnScope{CDN_ALL};
} // namespace

bool glyph_auto_flush() {
    return lzt_component_glyph_auto_flush() != 0;
}

void set_glyph_auto_flush(bool on) {
    lzt_component_glyph_set_auto_flush(on ? 1 : 0);
    lzt_core::log_write("[RT] glyph auto flush = %d", on ? 1 : 0);
}

void request_glyph_flush_now() {
    lzt_component_glyph_flush_now();
    lzt_core::log_write("[RT] glyph flush requested");
}

void glyph_cache_info(GlyphCacheInfo* out) {
    if (out == nullptr) return;
    *out = GlyphCacheInfo{};
    int size = 0, limit = 0, growth = 0;
    unsigned gen = 0;
    unsigned long ptr = 0;
    if (lzt_component_glyph_get_info(&size, &limit, &growth, &gen, &ptr)) {
        out->available = 1;
        out->buffer_size = size;
        out->page_limit = limit;
        out->growth = growth;
        out->generation = gen;
        out->cache_ptr = ptr;
        out->flush_count = lzt_component_glyph_flush_count();
    }
}

int cdn_scope() {
    return g_cdnScope.load(std::memory_order_acquire);
}

void set_cdn_scope(int scope) {
    if (scope < CDN_LEVELS || scope > CDN_OFF) scope = CDN_ALL;
    g_cdnScope.store(scope, std::memory_order_release);
    legacy_patches_apply_cdn_scope(scope);
    lzt_core::log_write("[RT] cdn scope = %d", scope);
}

} // namespace lzt_runtime
