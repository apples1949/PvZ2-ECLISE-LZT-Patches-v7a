#ifndef LZT_RUNTIME_H
#define LZT_RUNTIME_H

// ============================================================
// lzt_runtime — 各补丁的运行时开关（设置页读写）
//
// 语义边界：
//   - 字形缓存自动清理：默认开，关闭后图鉴翻页不再刷新缓存
//   - CDN 读取范围：0=仅关卡 1=全部 2=关闭
//   - 其余补丁（关卡目标容错/任务容错/地图 UTF-8）默认常开，无开关
// ============================================================

namespace lzt_runtime {

// 只读快照：供性能浮层显示 PrimeGlyphCache 实时状态。
struct GlyphCacheInfo {
    int available;       // 1 = 已取得活动 EAText/PrimeGlyphCache
    int buffer_size;     // 配置的缓冲区尺寸（arm64 cache+0xA4 / v7a cache+0x58）
    int page_limit;      // 页数上限（arm64 cache+0xA0 / v7a cache+0x54）
    int growth;          // 页增长开关（arm64 cache+0x134 / v7a cache+0xE8）
    unsigned generation; // EAText 代次（arm64 g+0x24 / v7a g+0x14），rebuild 递增
    unsigned long cache_ptr;
    unsigned flush_count; // 框架触发的 clear+rebuild 次数（立即清理 + 图鉴自动清理，v7a 统计）
};

// ---- 字形缓存 ----
bool glyph_auto_flush();
void set_glyph_auto_flush(bool on);
void request_glyph_flush_now();   // 立即执行一次「清 + 重建」
void glyph_cache_info(GlyphCacheInfo* out);

// ---- CDN 读取范围 ----
enum CdnScope { CDN_LEVELS = 0, CDN_ALL = 1, CDN_OFF = 2 };
int  cdn_scope();
void set_cdn_scope(int scope);

} // namespace lzt_runtime

#endif
