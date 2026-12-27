// ============================================================
// legacy_patches.cpp — 本项目的既有 .so 修改，改为运行时字节补丁
//
// 目标：APK 里放原版 libPVZ2.so，由本库在引擎就绪后按「期望字节 → 目标字节」
// 逐条校验并写入，任何一条对不上就跳过并记日志，绝不盲写。
//
// 覆盖的修改（见 tools/gen_framework_patches.py 生成的数据表）：
//   v7a : 关卡目标空指针容错、任务过滤空项容错、CDN 外置文件覆盖、
//         地图标签「先翻译再转 UTF-8」
//   arm64: 地图标签 UTF-8 转换（翻译支持待补）
// ============================================================

#include "legacy_patches.h"

#include <cstring>
#include <cstdio>
#include <sys/mman.h>
#include <unistd.h>

#include "lzt_core.h"
#include "../offsets.h"

#if defined(__aarch64__)
#include "legacy_patch_data_arm64.h"
#else
#include "legacy_patch_data.h"
#endif

namespace legacy_patches {

#if !defined(__aarch64__)
// ---- ARM32：地图标签「翻译 + UTF-8 转换」thunk ----
// 由代码洞里的裸跳板调用：ldr r12,[pc,#0]; bx r12; .word addr
typedef void (*TranslateFn)(void*, const void*);
typedef void (*Utf8Fn)(void*, const void*);
typedef void (*OpDeleteFn)(void*);

static TranslateFn g_translate = nullptr;
static Utf8Fn g_utf8 = nullptr;
static OpDeleteFn g_opdelete = nullptr;

extern "C" void legacy_map_label_thunk(void* out, void* in) {
    struct GStr { unsigned int hdr; unsigned int size; void* ptr; } tmp;
    tmp.hdr = 0;
    tmp.size = 0;
    tmp.ptr = nullptr;
    if (g_translate) g_translate(&tmp, in);
    if (g_utf8) g_utf8(out, &tmp);
    if ((tmp.hdr & 1u) != 0 && tmp.ptr != nullptr && g_opdelete) g_opdelete(tmp.ptr);
}
#endif

namespace {

constexpr uintptr_t kMapLabelCave = 0x1741900;   // v7a 零填充区（本库独占）
constexpr uintptr_t OFF_TRANSLATE  = 0x10F6630;
constexpr uintptr_t OFF_UTF8_CONV  = 0x1127214;
constexpr uintptr_t OFF_OP_DELETE  = 0x238B7C;

inline uintptr_t page_mask() {
    long ps = ::sysconf(_SC_PAGESIZE);
    return (ps > 0 ? static_cast<uintptr_t>(ps) : 4096u) - 1;
}

bool make_writable(uintptr_t target, size_t len) {
    uintptr_t mask = page_mask();
    uintptr_t page = target & ~mask;
    uintptr_t end = (target + len + mask) & ~mask;
    return ::mprotect(reinterpret_cast<void*>(page), end - page,
                      PROT_READ | PROT_WRITE | PROT_EXEC) == 0;
}

void clear_icache(uintptr_t addr, size_t len) {
    __builtin___clear_cache(reinterpret_cast<char*>(addr),
                            reinterpret_cast<char*>(addr + len));
}

// 逐字节校验后写入；整段一致才写，避免半截替换。
bool apply_region(uintptr_t base, const char* name, uintptr_t off,
                  const uint8_t* expect, const uint8_t* want, size_t size) {
    uintptr_t site = base + off;
    if (std::memcmp(reinterpret_cast<const void*>(site), want, size) == 0) {
        lzt_core::log_write("[LGC] %s: already patched @+0x%lx", name,
                            static_cast<unsigned long>(off));
        return true;
    }
    if (std::memcmp(reinterpret_cast<const void*>(site), expect, size) != 0) {
        lzt_core::log_write("[LGC] %s: unexpected bytes @+0x%lx (skip)", name,
                            static_cast<unsigned long>(off));
        return false;
    }
    if (!make_writable(site, size)) {
        lzt_core::log_write("[LGC] %s: mprotect FAILED @+0x%lx", name,
                            static_cast<unsigned long>(off));
        return false;
    }
    std::memcpy(reinterpret_cast<void*>(site), want, size);
    clear_icache(site, size);
    lzt_core::log_write("[LGC] %s: patched %zu bytes @+0x%lx", name, size,
                        static_cast<unsigned long>(off));
    return true;
}

#if !defined(__aarch64__)
// 写地图标签代码洞跳板：ldr r12,[pc,#0] ; bx r12 ; .word thunk
bool write_map_label_stub(uintptr_t base) {
    uintptr_t site = base + kMapLabelCave;
    const uint32_t kLdrPc = 0xE59FC000u;   // ldr r12,[pc,#0]
    const uint32_t kBlxR12 = 0xE12FFF1Cu;  // bx  r12
    if (!make_writable(site, 12)) {
        lzt_core::log_write("[LGC] map_label stub: mprotect FAILED");
        return false;
    }
    *reinterpret_cast<uint32_t*>(site + 0) = kLdrPc;
    *reinterpret_cast<uint32_t*>(site + 4) = kBlxR12;
    *reinterpret_cast<uint32_t*>(site + 8) =
        static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&legacy_map_label_thunk));
    clear_icache(site, 12);
    return true;
}
#endif

} // namespace

void install(uintptr_t base) {
    if (base == 0) {
        lzt_core::log_write("[LGC] install skipped: base=0");
        return;
    }

#if defined(__aarch64__)
    int ok = 0;
    for (size_t i = 0; i < legacy_patch_data_arm64::kRegionCount; ++i) {
        const auto& r = legacy_patch_data_arm64::kRegions[i];
        if (apply_region(base, r.name, r.off, r.expect, r.want, r.size)) ++ok;
    }
    lzt_core::log_write("[LGC] arm64: %d/%zu regions applied (map label UTF-8)",
                        ok, legacy_patch_data_arm64::kRegionCount);
#else
    g_translate = reinterpret_cast<TranslateFn>(base + OFF_TRANSLATE);
    g_utf8 = reinterpret_cast<Utf8Fn>(base + OFF_UTF8_CONV);
    g_opdelete = reinterpret_cast<OpDeleteFn>(base + OFF_OP_DELETE);
    const bool stub_ok = write_map_label_stub(base);
    if (!stub_ok) {
        lzt_core::log_write("[LGC] map label stub not written; label patches will fall back to raw UTF-8");
        g_translate = nullptr;
    }
    int ok = 0;
    for (size_t i = 0; i < legacy_patch_data::kRegionCount; ++i) {
        const auto& r = legacy_patch_data::kRegions[i];
#if defined(__ANDROID__) && defined(__arm__)
        // 真机（非 LZT_EMU 模拟器）：CDN 外置覆盖 cave 只对 harness 的外部
        // No_Backup/CDN 读取环境有效；真机属性文件读取走该跳转时会在
        // properties 打开路径异常（SIGABRT）。真机保留原版函数，禁这两项。
        if (getenv("LZT_EMU") == nullptr &&
            (strcmp(r.name, "cdn_bl") == 0 || strcmp(r.name, "cdn_cave") == 0)) {
            lzt_core::log_write("[LGC] %s: skipped on device (CDN cave harness-only)", r.name);
            continue;
        }
#endif
        if (apply_region(base, r.name, r.off, r.expect, r.want, r.size)) ++ok;
    }
    lzt_core::log_write("[LGC] v7a: %d/%zu regions applied", ok, legacy_patch_data::kRegionCount);
#endif
}

} // namespace legacy_patches

// ---- CDN 读取范围运行时切换（设置页调用）----
// scope: 0 = 仅关卡, 1 = 全部, 2 = 关闭
extern "C" void legacy_patches_apply_cdn_scope(int scope) {
    uintptr_t base = lzt_core::base();
    if (base == 0) return;
#if defined(__ANDROID__) && defined(__arm__)
    if (getenv("LZT_EMU") == nullptr) {
        lzt_core::log_write("[LGC] cdn scope control disabled on device (harness-only cave)");
        return;
    }
#endif
#if defined(__aarch64__)
    (void)scope;   // arm64 侧暂无 CDN 覆盖补丁
#else
    namespace lp = legacy_patches;
    uintptr_t site = base + legacy_patch_data::kCdnSiteOff;
    uintptr_t cave = base + legacy_patch_data::kCdnCaveOff;
    uint32_t siteWord = (scope == 2)
        ? legacy_patch_data::kCdnSiteOrigBl
        : (0xEB000000u | (((cave - (site + 8)) >> 2) & 0xFFFFFFu));
    if (!lp::make_writable(site, 4)) {
        lzt_core::log_write("[LGC] cdn scope: mprotect site FAILED");
        return;
    }
    *reinterpret_cast<uint32_t*>(site) = siteWord;
    lp::clear_icache(site, 4);
    if (scope != 2) {
        uintptr_t insn = cave + legacy_patch_data::kCdnFullPathInsnOff;
        uint32_t w = (scope == 0) ? legacy_patch_data::kCdnFullPathSkip
                                  : legacy_patch_data::kCdnFullPathOrig;
        if (lp::make_writable(insn, 4)) {
            *reinterpret_cast<uint32_t*>(insn) = w;
            lp::clear_icache(insn, 4);
        }
    }
    lzt_core::log_write("[LGC] cdn scope -> %d", scope);
#endif
}
