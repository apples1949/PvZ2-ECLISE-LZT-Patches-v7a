// ============================================================
// i18n_runtime.cpp — 内嵌词库 + LocalizeKey hook 的运行期多语言切换
//
// ARM32(v7a): OFF_LocalizeKey=0x10F6754，签名 void(out12B, const wchar_t* key)。
// ARM64     : OFF_LocalizeKey=0x14F3354，返回 24B wstring（x8 sret）。
// 两个口径下游戏 wstring 的“长串”均为 {flag=1, size, heap}；短串数据在
// 对象 +4（wchar 4 字节），flag>>1 为长度（与 settings/localizer.cpp 同源）。
// 替换时释放原长串缓冲，返回框架 new[] 分配的长串；调用方按原 ABI 析构。
// ============================================================
#include "i18n_runtime.h"

#include <atomic>
#include <cstdlib>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <new>
#include <string>
#include <unistd.h>
#include <sys/mman.h>

#include "i18n_packs_generated.h"
#include "lzt_core.h"
#include "lzt_hooks.h"
#include "offsets.h"
#include "settings/settings_framework.h"

namespace lzt_i18n {
namespace {

#ifdef __aarch64__
struct GameWString {
    uint64_t flag;
    uint64_t size;
    uint64_t heap;
};
#else
struct GameWString {
    uint32_t flag;
    uint32_t size;
    uint32_t heap;
};
#endif

std::atomic<bool> g_ready{false};
std::atomic<int> g_lang{0};          // 0 = en-us, 1 = zh-cn
std::atomic<bool> g_initDone{false};
uintptr_t g_base = 0;
int g_nativeLang = 0;
bool g_nativeDetected = false;
bool g_langExplicit = false;

#ifdef __arm__
typedef void (*Loc32Fn)(GameWString*, const wchar_t*);
Loc32Fn g_orig32 = nullptr;
alignas(32) uint8_t g_tr_loc32[lzt_hooks::TRAMPOLINE_SIZE];
#elif defined(__aarch64__)
typedef GameWString (*Loc64Fn)(const wchar_t*);
Loc64Fn g_orig64 = nullptr;
#endif

// ---- UTF-8 → wchar_t(UTF-32) ---------------------------------------------
void utf8_to_wstring(const char* s, std::wstring& out) {
    out.clear();
    if (!s) return;
    const unsigned char* p = reinterpret_cast<const unsigned char*>(s);
    while (*p) {
        uint32_t cp = 0;
        unsigned char c = *p++;
        if (c < 0x80) {
            cp = c;
        } else if ((c & 0xE0) == 0xC0) {
            cp = (c & 0x1F) << 6;
            if ((*p & 0xC0) == 0x80) cp |= *p++ & 0x3F;
        } else if ((c & 0xF0) == 0xE0) {
            cp = (c & 0x0F) << 12;
            if ((*p & 0xC0) == 0x80) { cp |= (*p++ & 0x3F) << 6; }
            if ((*p & 0xC0) == 0x80) { cp |= *p++ & 0x3F; }
        } else if ((c & 0xF8) == 0xF0) {
            cp = (c & 0x07) << 18;
            if ((*p & 0xC0) == 0x80) { cp |= (*p++ & 0x3F) << 12; }
            if ((*p & 0xC0) == 0x80) { cp |= (*p++ & 0x3F) << 6; }
            if ((*p & 0xC0) == 0x80) { cp |= *p++ & 0x3F; }
        } else {
            cp = 0xFFFD;
        }
        if (cp > 0x10FFFF) cp = 0xFFFD;
        if (cp >= 0xD800 && cp <= 0xDFFF) cp = 0xFFFD;
        out.push_back(static_cast<wchar_t>(cp));
    }
}

bool key_to_ascii(const wchar_t* key, char* out, size_t cap) {
    if (!key || !out || cap < 2) return false;
    if (*key == L'[') ++key;
    size_t n = 0;
    for (; *key && *key != L']'; ++key) {
        wchar_t c = *key;
        if (c < 0x21 || c > 0x7E || n + 1 >= cap) return false;
        out[n++] = static_cast<char>(c);
    }
    out[n] = 0;
    return n > 0;
}

const LztLangEntry* find_entry(int lang, const char* key) {
    const LztLangEntry* arr = (lang == 1) ? kLztLangZh : kLztLangEn;
    const size_t count = (lang == 1) ? kLztLangZhCount : kLztLangEnCount;
    size_t lo = 0, hi = count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int c = strcmp(key, arr[mid].key);
        if (c == 0) return &arr[mid];
        if (c < 0) hi = mid; else lo = mid + 1;
    }
    return nullptr;
}

// 替换 GameWString 为 UTF-8 词条对应的长串。成功返回 true。
bool replace_with_utf8(GameWString* s, const char* utf8) {
    if (!s || !utf8 || !*utf8) return false;
    std::wstring ws;
    utf8_to_wstring(utf8, ws);
    if (ws.empty()) return false;
    wchar_t* buf = new (std::nothrow) wchar_t[ws.size() + 1];
    if (!buf) return false;
    memcpy(buf, ws.c_str(), (ws.size() + 1) * sizeof(wchar_t));
    if ((s->flag & 1u) && s->heap) {
        operator delete[] (reinterpret_cast<wchar_t*>(static_cast<uintptr_t>(s->heap)));
    }
    s->flag = 1;
    s->size = static_cast<decltype(s->size)>(ws.size());
    s->heap = reinterpret_cast<uintptr_t>(buf);
    return true;
}

// 对原函数返回的对象应用当前语言的词库覆盖；未命中保持原结果不变。
void apply_override(GameWString* s, const wchar_t* key) {
    if (!g_ready.load(std::memory_order_acquire) || !s) return;
    char kbuf[160];
    if (!key_to_ascii(key, kbuf, sizeof(kbuf))) return;
    const LztLangEntry* e = find_entry(g_lang.load(std::memory_order_acquire), kbuf);
    if (!e || !e->val) return;
    if (e->val[0]) {
        replace_with_utf8(s, e->val);
        return;
    }
    // 显式空词条（汉化包用空串隐藏某些原版提示）：清空原函数返回值，
    // 而不是退回英文包/保留英文文本。
    if ((s->flag & 1u) && s->heap) {
        operator delete[] (reinterpret_cast<wchar_t*>(static_cast<uintptr_t>(s->heap)));
    }
    s->flag = 0;
    s->size = 0;
    s->heap = 0;
}

void free_result(GameWString* s) {
    if (s && (s->flag & 1u) && s->heap) {
        operator delete[] (reinterpret_cast<wchar_t*>(static_cast<uintptr_t>(s->heap)));
        s->flag = 0; s->size = 0; s->heap = 0;
    }
}

// 调用未被 hook 的原函数，得到游戏自身语言的文本。
bool call_original(const wchar_t* key, GameWString* out) {
    if (!out) return false;
    *out = GameWString{};
#ifdef __arm__
    if (!g_orig32) return false;
    g_orig32(out, key);
    return true;
#elif defined(__aarch64__)
    if (!g_orig64) return false;
    *out = g_orig64(key);
    return true;
#else
    (void)key; return false;
#endif
}

const wchar_t* result_data(const GameWString* s, size_t* len) {
    if ((s->flag & 1u) != 0) {
        *len = static_cast<size_t>(s->size);
        return reinterpret_cast<const wchar_t*>(static_cast<uintptr_t>(s->heap));
    }
    *len = static_cast<size_t>(s->flag >> 1);
    return reinterpret_cast<const wchar_t*>(reinterpret_cast<const uint8_t*>(s) + 4);
}

#ifdef __arm__
__attribute__((noinline))
void hk_localize32(GameWString* out, const wchar_t* key) {
    if (!g_orig32) return;
    g_orig32(out, key);
    apply_override(out, key);
}
#elif defined(__aarch64__)
__attribute__((noinline))
GameWString hk_localize64(const wchar_t* key) {
    GameWString r{};
    if (g_orig64) r = g_orig64(key);
    apply_override(&r, key);
    return r;
}
#endif

void notify_code_patched(uintptr_t site, size_t len) {
#ifdef __arm__
    long ps = ::sysconf(_SC_PAGESIZE);
    uintptr_t pageSize = ps > 0 ? static_cast<uintptr_t>(ps) : 4096u;
    uintptr_t lo = site & ~(pageSize - 1);
    uintptr_t hi = (site + len + pageSize - 1) & ~(pageSize - 1);
    (void)::mprotect(reinterpret_cast<void*>(lo), hi - lo, 0x40000007u);
#else
    (void)site; (void)len;
#endif
}

int detect_native_language() {
    GameWString tmp{};
    if (!call_original(L"[SETTINGS_TITLE]", &tmp)) return 0;
    size_t len = 0;
    const wchar_t* data = result_data(&tmp, &len);
    bool cjk = false;
    if (data && len > 0 && len < 256) {
        for (size_t i = 0; i < len; ++i) {
            uint32_t cp = static_cast<uint32_t>(data[i]);
            if (cp >= 0x2E80 && cp <= 0x9FFF) { cjk = true; break; }
        }
    }
    free_result(&tmp);
    return cjk ? 1 : 0;
}

bool locale_file_path(char* out, size_t cap) {
    if (!out || cap < 16) return false;
    char dir[256] = {0};
    if (lzt_core::files_dir(dir, sizeof(dir))) {
        snprintf(out, cap, "%s/lzt_i18n.cfg", dir);
        return true;
    }
    // 模拟器/无包名环境：cwd（prj/run_ecl）可写，且 run_harness 不会清理。
    snprintf(out, cap, "./lzt_i18n.cfg");
    return true;
}

void save_locale_file(int idx) {
    char path[384];
    if (!locale_file_path(path, sizeof(path))) return;
    FILE* f = fopen(path, "wb");
    if (!f) {
        lzt_core::log_write("[I18N] locale file write failed: %s", path);
        return;
    }
    const char* s = idx == 1 ? "zh-cn\n" : "en-us\n";
    fwrite(s, 1, strlen(s), f);
    fflush(f);
    fclose(f);
    lzt_core::log_write("[I18N] locale file saved: %s -> %s", path, idx == 1 ? "zh-cn" : "en-us");
}

int read_locale_file() {
    char path[384];
    if (!locale_file_path(path, sizeof(path))) return -1;
    FILE* f = fopen(path, "rb");
    if (!f) return -1;
    char buf[16] = {0};
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    if (n == 0) return -1;
    if (buf[0] == 'z' || buf[0] == 'Z') return 1;
    if (buf[0] == 'e' || buf[0] == 'E') return 0;
    return -1;
}

void load_selection() {
    bool en = lzt_settings::config::query_bool("lzt.lang.en-us", false);
    bool zh = lzt_settings::config::query_bool("lzt.lang.zh-cn", false);
    int idx = g_nativeLang;
    bool explicitPref = false;
    if (en && !zh) { idx = 0; explicitPref = true; }
    else if (zh && !en) { idx = 1; explicitPref = true; }
    int fileIdx = read_locale_file();
    if (fileIdx >= 0) { idx = fileIdx; explicitPref = true; }
    g_langExplicit = explicitPref;
    g_lang.store(idx, std::memory_order_release);
    lzt_core::log_write("[I18N] loaded: saved_en=%d saved_zh=%d file=%d native=%s active=%s (en=%zu zh=%zu entries)",
                        en ? 1 : 0, zh ? 1 : 0, fileIdx, g_nativeLang == 1 ? "zh-cn" : "en-us",
                        idx == 1 ? "zh-cn" : "en-us", kLztLangEnCount, kLztLangZhCount);
}

void on_engine_ready(uintptr_t base) {
    g_base = base;
#ifdef __arm__
    void* orig = nullptr;
    if (lzt_hooks::install(base + OFF_LocalizeKey,
                           reinterpret_cast<void*>(&hk_localize32),
                           &orig, g_tr_loc32)) {
        g_orig32 = reinterpret_cast<Loc32Fn>(orig);
        notify_code_patched(base + OFF_LocalizeKey, 16);
        lzt_core::log_write("[I18N] LocalizeKey hook installed @+0x%lx orig=%p",
                            static_cast<unsigned long>(OFF_LocalizeKey), orig);
    } else {
        lzt_core::log_write("[I18N] LocalizeKey hook install FAILED @+0x%lx",
                            static_cast<unsigned long>(OFF_LocalizeKey));
    }
#elif defined(__aarch64__)
    void* orig = nullptr;
    if (lzt_hooks::install(base + OFF_LocalizeKey,
                           reinterpret_cast<void*>(&hk_localize64), &orig, nullptr)) {
        g_orig64 = reinterpret_cast<Loc64Fn>(orig);
        lzt_core::log_write("[I18N] LocalizeKey64 hook installed @+0x%lx orig=%p",
                            static_cast<unsigned long>(OFF_LocalizeKey), orig);
    } else {
        lzt_core::log_write("[I18N] LocalizeKey64 hook install FAILED @+0x%lx",
                            static_cast<unsigned long>(OFF_LocalizeKey));
    }
#endif
    // 真机不能在引擎 worker 线程里调用游戏 LocalizeKey：此时语言管理器尚未
    // 初始化（真机实测原函数会在 +0x554 取字典崩溃）；模拟器（LZT_EMU）
    // 仍保持启动即探测。真机延迟到 UI 线程首次 ui_text 再安全探测。
    bool deferDetect = false;
#if defined(__ANDROID__)
    deferDetect = (std::getenv("LZT_EMU") == nullptr);
#endif
    if (deferDetect) {
        // 真机：原生语言未探测前完全透传游戏原文本（保持 ECLISE 原版中文
        // 主菜单与空词条隐藏行为）；第一次 UI 构建时在 UI 线程探测后再启用。
        g_nativeLang = 0;
        g_nativeDetected = false;
        g_ready.store(false, std::memory_order_release);
        lzt_core::log_write("[I18N] real-device override deferred until UI language probe");
    } else {
        g_nativeLang = detect_native_language();
        g_nativeDetected = true;
        // 先装载状态再置 ready：装载期间 hook 透传原结果，不产生半态。
        g_ready.store(true, std::memory_order_release);
        load_selection();
    }
}

// ---- ui_text 稳定槽 -------------------------------------------------------
struct UiSlot {
    wchar_t key[64];
    wchar_t text[384];
    bool used;
};
UiSlot g_slots[64];
int g_slotCount = 0;
int g_fallbackLogs = 0;

UiSlot* slot_for(const wchar_t* key) {
    for (int i = 0; i < g_slotCount; ++i) {
        if (g_slots[i].used && wcscmp(g_slots[i].key, key) == 0) return &g_slots[i];
    }
    if (g_slotCount >= 64) return nullptr;
    UiSlot* s = &g_slots[g_slotCount++];
    wcsncpy(s->key, key, 63);
    s->key[63] = 0;
    s->text[0] = 0;
    s->used = true;
    return s;
}

} // namespace

void init() {
    if (g_initDone.exchange(true)) return;
    lzt_settings::register_engine_ready(&on_engine_ready);
    lzt_core::log_write("[I18N] runtime init: LocalizeKey override + embedded en/zh packs");
}

const wchar_t* ui_text(const wchar_t* key, const wchar_t* english_fallback) {
    if (!key || !english_fallback) return english_fallback;
    // 首轮模块注册早于 hook 安装：返回稳定槽并填硬编码英文，后续调用同一 key
    // 会原位更新该槽（ModuleDesc.titleKey 指针保持有效）。
    UiSlot* slot = slot_for(key);
    if (!slot) return english_fallback;
    if (!g_base) {
        wcsncpy(slot->text, english_fallback, 383);
        slot->text[383] = 0;
        return slot->text;
    }
    if (!g_nativeDetected) {
        g_nativeDetected = true;
        g_nativeLang = detect_native_language();
        load_selection();
        g_ready.store(true, std::memory_order_release);
        lzt_core::log_write("[I18N] native language detected lazily on UI: %s",
                            g_nativeLang == 1 ? "zh-cn" : "en-us");
    }
    GameWString tmp{};
    bool ok = call_original(key, &tmp);
    if (ok) apply_override(&tmp, key);
    bool valid = false;
    if (ok) {
        size_t len = 0;
        const wchar_t* data = result_data(&tmp, &len);
        if (data && len > 0 && len < 380) {
            valid = true;
            if (data[0] == L'<') valid = false;              // <KEY> 缺失占位
            if (wcscmp(data, key) == 0) valid = false;       // 原样返回 [KEY]
            // 可能带方括号形式缺失：比较去掉一端的 key
            const wchar_t* k2 = (key[0] == L'[') ? key + 1 : key;
            if (wcscmp(data, k2) == 0) valid = false;
            if (valid) {
                wcsncpy(slot->text, data, 383);
                slot->text[383] = 0;
            }
        }
        free_result(&tmp);
    }
    if (!valid) {
        wcsncpy(slot->text, english_fallback, 383);
        slot->text[383] = 0;
        if (g_fallbackLogs < 12) {
            ++g_fallbackLogs;
            lzt_core::log_write("[I18N] ui_text: key=%ls has no localized text -> hardcoded English fallback",
                                key);
        }
    }
    return slot->text;
}

bool select_locale(const char* locale) {
    if (!locale || !*locale) return false;
    int idx = 1;
    if (locale[0] == 'e' || locale[0] == 'E') idx = 0;
    else if (locale[0] == 'z' || locale[0] == 'Z') idx = 1;
    else return false;
    int prev = g_lang.exchange(idx, std::memory_order_acq_rel);
    // 写入单选配置；另一个置 false，确保重启后能恢复。
    lzt_settings::config::save_bool(idx == 0 ? "lzt.lang.en-us" : "lzt.lang.zh-cn", true);
    lzt_settings::config::save_bool(idx == 0 ? "lzt.lang.zh-cn" : "lzt.lang.en-us", false);
    save_locale_file(idx);
    lzt_core::log_write("[I18N] switch: %s -> %s (native=%s prev=%s) entries en=%zu zh=%zu",
                        prev == idx ? "same" : "change", idx == 1 ? "zh-cn" : "en-us",
                        g_nativeLang == 1 ? "zh-cn" : "en-us", prev == 1 ? "zh-cn" : "en-us",
                        kLztLangEnCount, kLztLangZhCount);
    return true;
}

bool is_locale(const char* locale) {
    if (!locale || !*locale) return false;
    int idx = (locale[0] == 'z' || locale[0] == 'Z') ? 1 : 0;
    return g_lang.load(std::memory_order_acquire) == idx;
}

const char* current_locale() {
    return g_lang.load(std::memory_order_acquire) == 1 ? "zh-cn" : "en-us";
}

} // namespace lzt_i18n
