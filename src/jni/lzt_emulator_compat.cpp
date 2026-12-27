// ============================================================
// lzt_emulator_compat.cpp — 模拟器（PvZ2Native）专用兼容层
//
// ARM32 的 __builtin___clear_cache 由编译器内建 __clear_cache 实现，内部是
// `svc #0`（cacheflush 系统调用）。模拟器把 svc #0 当作「返回宿主」的哨兵，
// 于是 hook 里第一次 clear_cache 就把整个构造函数调用提前结束了。
//
// 这里提供自己的 __clear_cache：真机上经 libc 的 syscall 走内核 cacheflush
// （ARM32 __ARM_NR_cacheflush = 0x0f0002），在模拟器里（环境变量 LZT_EMU=1）
// 直接返回。
// ============================================================

#include <cstdint>
#include <cstdlib>

extern "C" long syscall(long number, ...);

extern "C" void __clear_cache(void *begin, void *end) {
#if defined(__arm__) && !defined(__aarch64__)
    if (getenv("LZT_EMU") != nullptr) {
        (void)begin;
        (void)end;
        return;
    }
    syscall(0x0f0002L, begin, end, 0L);
#else
    (void)begin;
    (void)end;
#endif
}
