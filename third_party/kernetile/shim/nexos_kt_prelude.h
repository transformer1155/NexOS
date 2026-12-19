// =============================================================================
//  KerneTile NexOS 移植前置头（用 -include 强制注入每个 TU）
//
//  KT_THREAD_LOCAL：内核未建立 TLS（%fs 基址未初始化），thread_local 会访问
//  未初始化的段寄存器。NEXOS_KT_NO_THREADS 下展开为 static —— 串行执行时
//  与 thread_local 语义等价（同一线程内复用 scratch 缓冲）。
//  若将来接上内核线程池，改回 thread_local 并同时去掉 NEXOS_KT_NO_THREADS。
// =============================================================================
#pragma once

#include <cstddef>

// ---- emmintrin.h 的 freestanding 兜底 ----------------------------------------
// GCC 的 <emmintrin.h> → <xmmintrin.h> → <mm_malloc.h> 会无条件 #include <stdlib.h>
// 并定义 static inline 的 _mm_malloc/_mm_free，内部直接调用 malloc/free。
// 在 -ffreestanding 下 glibc 的 stdlib.h 不会暴露 malloc/free，导致该头编译失败。
//
// KerneTile 只用 _mm_set1_ps / _mm_mul_ps / _mm_load_ps / _mm_storeu_ps 等
// 纯寄存器内建（已核对：全仓无 _mm_malloc/_mm_free 调用），这些内建本身
// 不依赖任何运行库符号。所以这里只需给出声明让 mm_malloc.h 通过编译，
// 永远不会真被链接/调用。内核自己的分配走 shim/vector 的 kt_alloc。
extern "C" {
    void* malloc(size_t __size);
    void  free(void* __ptr);
}

#if defined(NEXOS_KT_NO_THREADS)
#define KT_THREAD_LOCAL static
#else
#define KT_THREAD_LOCAL thread_local
#endif
