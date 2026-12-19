// =============================================================================
//  KerneTile 分配器胶水 —— 接到 NexOS 内核堆
//
//  约定（沿用 M-066 新硬件模块的自包含风格）：
//    * 只依赖 kernel64.cpp 的 extern "C" kmalloc/kfree，不碰任何 kernel64 static。
//    * 串口诊断自备（0x3F8 轮询），不链接 kernel64 的 serial_puts，避免与
//      COM1 锁/镜像逻辑耦合。
//    * OOM 立即停机 —— 渲染路径不做降级（与 NexOS 既有约定一致）。
//
//  注意：kmalloc 是 first-fit 线性扫描 + 8 字节对齐，堆总量 ~15.875 MiB。
//  KerneTile 的图集/模糊缓冲是调用方按需分配的，胶水层必须控制图集尺寸，
//  否则 4096x4096 RGBA（64 MiB）会直接 OOM。
// =============================================================================
#include <cstdint>
#include <cstddef>

extern "C" {
    void* kmalloc(uint32_t size);
    void  kfree(void* ptr);
}

// ---- 自备 COM1 轮询输出 ------------------------------------------------------
namespace {

constexpr uint16_t kCom1 = 0x3F8;

inline void out8(uint16_t port, uint8_t v) noexcept {
    __asm__ __volatile__("outb %0, %1" : : "a"(v), "Nd"(port) : "memory");
}
inline uint8_t in8(uint16_t port) noexcept {
    uint8_t v = 0;
    __asm__ __volatile__("inb %1, %0" : "=a"(v) : "Nd"(port) : "memory");
    return v;
}

void kt_serial_init() noexcept {
    out8(kCom1 + 1, 0x00);   // 关中断
    out8(kCom1 + 3, 0x80);   // DLAB
    out8(kCom1 + 0, 0x03);   // 38400 低字节
    out8(kCom1 + 1, 0x00);   // 38400 高字节
    out8(kCom1 + 3, 0x03);   // 8N1
    out8(kCom1 + 2, 0xC7);   // FIFO
    out8(kCom1 + 4, 0x0B);   // DTR|RTS|OUT2
}

void kt_putc(char c) noexcept {
    // 最多等 ~1ms，避免 UART 不存在时死等
    for (uint32_t spin = 0; spin < 100000u; ++spin) {
        if ((in8(kCom1 + 5) & 0x20u) != 0u) break;
    }
    out8(kCom1, static_cast<uint8_t>(c));
}

void kt_puts(const char* s) noexcept {
    if (s == nullptr) return;
    while (*s != '\0') {
        if (*s == '\n') kt_putc('\r');
        kt_putc(*s++);
    }
}

void kt_put_hex(uint64_t v) noexcept {
    kt_puts("0x");
    bool started = false;
    for (int shift = 60; shift >= 0; shift -= 4) {
        const uint32_t nib = static_cast<uint32_t>((v >> shift) & 0xFu);
        if (nib == 0u && !started && shift != 0) continue;
        started = true;
        kt_putc(nib < 10u ? static_cast<char>('0' + nib)
                          : static_cast<char>('a' + (nib - 10u)));
    }
}

} // namespace

// ---- 对外接口（被 shim/vector 声明为 extern "C"）----------------------------

// 必须给 16 字节对齐，不是 8！
//
// 踩过的坑（M-067 首次实机自测）：kernetile::core::UiPrimitive 与 ClipRect 都是
// alignas(16)，std::allocator 语义下 vector 的 data() 必须满足 alignof(T)。
// 内核 kmalloc 只保证 8 字节对齐，于是编译器对 vector 元素生成的
//     movaps %xmm1, 0x10(%rbx)
// 在 8 对齐的目标上触发 #GP（vec=13），整条 `kt selftest` 直接崩在第一个
// make_rect() 上。std::allocator 在 x86-64 上承诺的是 alignof(max_align_t)==16，
// 这里按同样的契约实现。
//
// 布局：多申请 32 字节，返回 16 对齐地址，并把原始 kmalloc 指针存在
// [aligned - 8] 供 kt_free 还原。
extern "C" void* kt_alloc(size_t bytes) noexcept {
    if (bytes == 0) return nullptr;
    // kmalloc 只吃 uint32_t；超大请求直接判失败，避免截断成小分配造成越界
    if (bytes > 0x7FFFFF00u) return nullptr;

    const size_t total = bytes + 32u;      // 16 对齐余量 + 8 字节头部 + 冗余
    uint8_t* raw = static_cast<uint8_t*>(kmalloc(static_cast<uint32_t>(total)));
    if (raw == nullptr) return nullptr;

    const uintptr_t rawp    = reinterpret_cast<uintptr_t>(raw);
    uintptr_t       aligned = (rawp + 15u) & ~static_cast<uintptr_t>(15u);
    // 头部要写在 aligned-8，必须保证它仍落在本次 kmalloc 的块内
    if (aligned < rawp + 8u) aligned += 16u;

    reinterpret_cast<void**>(aligned)[-1] = raw;
    return reinterpret_cast<void*>(aligned);
}

extern "C" void kt_free(void* p) noexcept {
    if (p == nullptr) return;
    void* raw = reinterpret_cast<void**>(p)[-1];
    kfree(raw);
}

extern "C" void kt_oom(size_t bytes) noexcept {
    kt_serial_init();
    kt_puts("\n[KT-OOM] KerneTile allocation failed, bytes=");
    kt_put_hex(static_cast<uint64_t>(bytes));
    kt_puts(" -- halting\n");
    for (;;) {
        __asm__ __volatile__("cli; hlt");
    }
}

// ---- C++ ABI 兜底 ------------------------------------------------------------
// KerneTile 的 cpu_rasterizer / dual_kawase_blur 里有函数内静态局部
// （static const ColorSpaceLuts / FastGlyphLuts / CtGamma18Luts），若类型带
// 非平凡析构，GCC 会生成 __cxa_atexit 注册调用。内核永不退出，析构永不执行，
// 因此这里返回成功并故意不保存回调（零开销、零泄漏风险）。
//
// 注：__cxa_guard_acquire/__cxa_guard_release 已通过 -fno-threadsafe-statics 消除，
//     不需要桩（cpu_rasterizer.o 的未定义符号表里确实没有它们）。
extern "C" {

void* __dso_handle = nullptr;

int __cxa_atexit(void (*fn)(void*), void* arg, void* dso) noexcept {
    (void)fn; (void)arg; (void)dso;
    return 0;   // 成功；析构永不调用
}

// 同族符号，一并给桩，避免将来放开线程/静态初始化时链接静默失败
void __cxa_pure_virtual() noexcept {
    kt_serial_init();
    kt_puts("\n[KT-ABI] pure virtual call -- halting\n");
    for (;;) {
        __asm__ __volatile__("cli; hlt");
    }
}

int __cxa_guard_acquire(unsigned long long* g) noexcept {
    if ((*g & 1ull) != 0ull) return 0;      // 已初始化
    return 1;                                 // 需要初始化（调用方负责置位）
}
void __cxa_guard_release(unsigned long long* g) noexcept { *g |= 1ull; }
void __cxa_guard_abort(unsigned long long*) noexcept { }

} // extern "C"
